/* ============================================================================
 * CFabric - Direct IA-32 (i386 / i686) Machine-Code Bitstream Generator
 *
 * First milestone: the 32-bit integer subset with the SysV i386 (cdecl)
 * calling convention and a flat bare-metal image.  Encodings are emitted
 * directly; there is no textual assembly step.
 *
 * Register model:
 *   esp        stack pointer (reserved)
 *   ebp        frame pointer (reserved; locals are ebp-relative)
 *   eax/ecx/edx  emitter scratch and combinational wires
 *   ebx/esi/edi  callee-saved Flip-Flops
 *
 * The x86 instruction set is two-address, so every operation computes into
 * either the destination's home register or a scratch register that no
 * operand occupies.  Operations with fixed register constraints (mul/div,
 * variable shifts) save and restore the scratch registers around the
 * sequence instead of trying to colour around them.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "policy.h"
#include "object.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* IA-32 GPR indices */
enum X86Reg {
    X_EAX = 0, X_ECX = 1, X_EDX = 2, X_EBX = 3,
    X_ESP = 4, X_EBP = 5, X_ESI = 6, X_EDI = 7
};

enum X86FixKind {
    XF_LBL_REL32    = CF_X86_FIX_LBL_REL32,
    XF_LBL_REL16    = CF_X86_FIX_LBL_REL16,
    XF_CORE_REL32   = CF_X86_FIX_CORE_REL32,
    XF_EXTERN_REL32 = CF_X86_FIX_EXTERN_REL32,
    XF_ABS_DATA     = CF_X86_FIX_ABS_DATA,
    XF_ABS_STRING   = CF_X86_FIX_ABS_STRING,
    XF_ABS_CORE     = CF_X86_FIX_ABS_CORE,
    XF_ABS_EXTERN   = CF_X86_FIX_ABS_EXTERN,
    XF_LBL_ABS32    = CF_X86_FIX_LBL_ABS32,
    XF_ABS_TLS      = CF_X86_FIX_ABS_TLS,
    XF_TLS_INDEX    = CF_X86_FIX_TLS_INDEX
};

/* Relocatable ELF32 output: absolute references and cross-symbol calls become
 * relocations for the linker instead of being patched to runtime addresses. */
static bool x86_object_mode(void) {
    return (g_cf.cli_flags & CLI_HOSTED) != 0;
}

typedef struct {
    uint32_t patch_off;
    uint32_t kind;
    uint32_t target_id;
    int32_t  addend;
    char     extern_name[CF_IDENT_SIZE];
} X86Fixup;

static uint32_t s_off;
static uint32_t s_end = JIT_BUF_SIZE;
static X86Fixup s_fix[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static uint32_t s_lbl[MAX_LABELS];
static uint8_t  s_lbl_seen[MAX_LABELS];

/* Recorded local branches allow a post-emission relaxation pass to shorten
 * forward rel16 branches to rel8 once every function's layout is known. */
#define X86_BR_OFF_TARGET 0x80000000u
typedef struct {
    uint32_t start;     /* offset of the first instruction byte */
    uint32_t label;     /* target label id, or buffer offset | FLAG */
    uint8_t  kind;      /* 0 = jmp, 1 = jcc */
    uint8_t  cc;        /* condition code for jcc */
    uint8_t  len;       /* emitted length before relaxation: 2/3/4/6 */
    uint8_t  converted; /* long rel16 branch shortened to rel8 */
} X86BrRec;
static X86BrRec *s_br;
static uint32_t s_br_cnt, s_br_cap;

static void x86_br_record(uint32_t start, uint32_t target, uint8_t kind,
                          uint8_t cc, uint8_t len) {
    if (s_br_cnt == s_br_cap) {
        uint32_t cap = s_br_cap ? s_br_cap * 2u : 512u;
        X86BrRec *p = realloc(s_br, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "IA-32: cannot allocate branch table");
        s_br = p;
        s_br_cap = cap;
    }
    s_br[s_br_cnt++] = (X86BrRec){ start, target, kind, cc, len, 0 };
}
static bool x86_br_target_pos(const X86BrRec *r, uint32_t *pos) {
    if (r->label & X86_BR_OFF_TARGET) {
        *pos = r->label & ~X86_BR_OFF_TARGET;
        return true;
    }
    if (!s_lbl_seen[r->label]) return false;
    *pos = s_lbl[r->label];
    return true;
}

/* Frame geometry for the core being emitted, all distances below ebp. */
static int32_t  s_frame;
static uint32_t s_extra_base;
static uint32_t s_spill_base;
static uint32_t s_local_base;
static uint32_t s_local_top;   /* local_base + local_mem_bytes: the region's low end */
static uint32_t s_slot_stride = 8;

typedef struct {
    uint16_t wire;
    uint8_t  idx;
    bool     wide;      /* 64-bit integer or double: the value is 8 bytes */
    bool     f32;       /* 4-byte float */
    bool     fp;        /* floating point: read from its spill home */
    uint32_t bytes;     /* struct passed by value: size in bytes */
} X86Arg;
static X86Arg s_args[MAX_CALL_ARGS];
static int    s_argc;

/* --- Low-level byte emitters ------------------------------------------------ */
static inline void eb(uint8_t b) {
    if (s_off + 1 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    g_cf.jit_buf[s_off++] = b;
}

static inline void e16(uint16_t v) {
    if (s_off + 2 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &v, 2);
    s_off += 2;
}

static inline void e32(uint32_t v) {
    if (s_off + 4 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &v, 4);
    s_off += 4;
}

/* -m16 (code16gcc): the CPU stays in 16-bit real mode while this backend
 * keeps its 32-bit register model.  In 16-bit mode the defaults are 16-bit
 * operands and 16-bit addresses, so 0x66 selects the 32-bit operand size
 * and 0x67 selects 32-bit addressing (all locals and args are ebp-relative).
 * In 32-bit mode the defaults are already 32-bit and the same helpers emit
 * 0x66 for the few explicit 16-bit operand accesses. */
static bool s_code16;
static bool s_use_rel16;

static inline void p_op32(void) { if (s_code16) eb(0x66); }
static inline void p_op16(void) { if (!s_code16) eb(0x66); }
static inline void p_addr32(void) { if (s_code16) eb(0x67); }
/* Emit the address-size prefix (if any) before the opcode.  Frame-relative
 * accesses in -m16 mode use 16-bit [bp+disp] and need no 0x67 prefix. */
static inline void p_addr(int base, int index) {
    if (!(s_code16 && base == X_EBP && index < 0)) p_addr32();
}

static inline bool is_gpr(uint32_t r) { return r < 8u; }

static uint32_t s_cur_node;
static uint32_t s_busy_mask;
static uint32_t s_saved_callee_mask;
static bool     s_frame_omit;
static bool     s_shared_epi;
static bool     s_epi_emitted;
static uint32_t s_epi_off;
static uint8_t  s_const_fold[MAX_NODES];
static uint8_t  s_stack_fold[MAX_NODES];
static uint8_t  s_mem_fold[MAX_NODES];
static uint8_t  s_flop_fold[MAX_NODES];
static uint8_t  s_rmw_op[MAX_NODES];
static uint8_t  s_rmw_wr[MAX_NODES];
static uint8_t  s_abs_fold[MAX_NODES];
static uint8_t  s_selfcopy_wr[MAX_NODES];
static uint16_t s_wire_use_count[MAX_NODES];
static uint16_t s_wire_unique_user[MAX_NODES];
static FlopSlot *s_cur_slots;

/* Pick one of the scratch registers eax/ecx/edx that none of a, b, c occupy.
 * Values >= 8 (not a GPR) never collide. */
static uint32_t pick_scratch(uint32_t a, uint32_t b, uint32_t c) {
    static const uint32_t cand[3] = { X_EAX, X_ECX, X_EDX };
    for (int i = 0; i < 3; i++) {
        uint32_t r = cand[i];
        if (r != a && r != b && r != c && !(s_busy_mask & (1u << r)))
            return r;
    }
    /* A saved callee-saved register (already used by PnR) is a last resort;
     * fixed-register sequences reserve eax/ecx/edx via the clobber table. */
    static const uint32_t callee[3] = { X_EBX, X_ESI, X_EDI };
    for (int i = 0; i < 3; i++) {
        uint32_t r = callee[i];
        if (!(s_saved_callee_mask & (1u << r))) continue;
        if (r != a && r != b && r != c && !(s_busy_mask & (1u << r)))
            return r;
    }
    cf_die(0, "IA-32: no free scratch register (a=%u b=%u c=%u node=%u op=%s busy=%03x saved=%03x)",
           a, b, c, s_cur_node, cf_op_name(g_cf.nodes[s_cur_node].op),
           s_busy_mask, s_saved_callee_mask);
    return X_EAX;
}


/* --- ModRM / SIB ------------------------------------------------------------ */
static void modrm_rr(uint8_t reg, uint8_t rm) {
    eb((uint8_t)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}

static void modrm_mem(uint8_t reg, int base, int index, int scale, int32_t disp) {
    /* In 16-bit real mode, frame-relative accesses using bp need no 0x67
     * address-size prefix and use a 16-bit displacement.  All frame offsets
     * are small (the setup image is < 64 KiB) and the stack pointer is a real
     * mode sp, so [bp+disp8/16] addresses the same bytes as [ebp+disp32]. */
    if (s_code16 && base == X_EBP && index < 0) {
        /* 16-bit addressing: mod=01/10 rm=110 is [bp+disp8/16]. */
        uint8_t mod = (disp == 0 || (disp >= -128 && disp <= 127)) ? 1u : 2u;
        eb((uint8_t)((mod << 6) | ((reg & 7u) << 3) | 6u));
        if (mod == 1) eb((uint8_t)(int8_t)disp);
        else e16((uint16_t)(int16_t)disp);
        return;
    }
    if (base < 0) {
        if (index < 0) {
            eb((uint8_t)(((reg & 7u) << 3) | 5u)); /* mod=00 rm=101: disp32 */
            e32((uint32_t)disp);
        } else {
            eb((uint8_t)(((reg & 7u) << 3) | 4u));
            eb((uint8_t)(((scale & 3) << 6) | ((index & 7) << 3) | 5u));
            e32((uint32_t)disp);
        }
        return;
    }
    bool sib = index >= 0 || base == X_ESP;
    uint8_t mod;
    if (disp == 0 && base != X_EBP)      mod = 0;
    else if (disp >= -128 && disp <= 127) mod = 1;
    else                                 mod = 2;
    eb((uint8_t)((mod << 6) | ((reg & 7u) << 3) | (sib ? 4u : (uint8_t)base)));
    if (sib)
        eb((uint8_t)(((scale & 3) << 6) | (((index >= 0) ? index : 4) << 3) | (base & 7)));
    if (mod == 1) eb((uint8_t)(int8_t)disp);
    else if (mod == 2) e32((uint32_t)disp);
}

/* --- Instruction primitives ------------------------------------------------- */
static void mov_rr(uint8_t d, uint8_t s) { p_op32(); eb(0x89); modrm_rr(s, d); }
static void mov_ri_keep(uint8_t d, uint32_t v) { p_op32(); eb((uint8_t)(0xB8u + (d & 7u))); e32(v); }
static void mov_ri(uint8_t d, uint32_t v) {
    if (v == 0) { p_op32(); eb(0x31); modrm_rr(d, d); }
    else mov_ri_keep(d, v);
}
static void mov_rm(uint8_t d, int base, int index, int scale, int32_t disp) {
    p_addr(base, index); p_op32(); eb(0x8B); modrm_mem(d, base, index, scale, disp);
}
static void mov_mr(int base, int index, int scale, int32_t disp, uint8_t s) {
    p_addr(base, index); p_op32(); eb(0x89); modrm_mem(s, base, index, scale, disp);
}

static void alu_rr(unsigned idx, uint8_t d, uint8_t s) {
    /* 0=add 1=or 4=and 5=sub 6=xor 7=cmp */
    p_op32();
    eb((uint8_t)(0x01u | (idx << 3))); modrm_rr(s, d);
}
static void alu_ri(unsigned idx, uint8_t d, int32_t imm) {
    p_op32();
    if (imm == 1 && (idx == 0 || idx == 5)) {
        eb((uint8_t)((idx == 0 ? 0x40u : 0x48u) + d));
    } else if (imm == -1 && (idx == 0 || idx == 5)) {
        eb((uint8_t)((idx == 0 ? 0x48u : 0x40u) + d));
    } else if (imm >= -128 && imm <= 127) {
        eb(0x83); modrm_rr((uint8_t)idx, d); eb((uint8_t)(int8_t)imm);
    } else {
        eb(0x81); modrm_rr((uint8_t)idx, d); e32((uint32_t)imm);
    }
}

/* ALU with a memory operand: `op r32, r/m32` (destination in reg) or
 * `op r/m32, r32` (destination in memory, used for CMP). */
static void alu_rm(unsigned idx, uint8_t d, int base, int index, int scale, int32_t disp) {
    p_addr(base, index); p_op32();
    eb((uint8_t)(0x03u | (idx << 3)));
    modrm_mem(d, base, index, scale, disp);
}
static void alu_mr(unsigned idx, uint8_t s, int base, int index, int scale, int32_t disp) {
    p_addr(base, index); p_op32();
    eb((uint8_t)(0x01u | (idx << 3)));
    modrm_mem(s, base, index, scale, disp);
}
static void alu_rm_imm(unsigned idx, int base, int index, int scale, int32_t disp, int32_t imm) {
    p_addr(base, index);
    if (imm == 1 && (idx == 0 || idx == 5)) {
        p_op32(); eb(0xFF); modrm_mem((uint8_t)(idx == 0 ? 0u : 1u), base, index, scale, disp);
    } else if (imm == -1 && (idx == 0 || idx == 5)) {
        p_op32(); eb(0xFF); modrm_mem((uint8_t)(idx == 0 ? 1u : 0u), base, index, scale, disp);
    } else {
        p_op32();
        if (imm >= -128 && imm <= 127) {
            eb(0x83); modrm_mem((uint8_t)idx, base, index, scale, disp); eb((uint8_t)(int8_t)imm);
        } else {
            eb(0x81); modrm_mem((uint8_t)idx, base, index, scale, disp); e32((uint32_t)imm);
        }
    }
}
static void imul_rm(uint8_t d, int base, int index, int scale, int32_t disp) {
    p_addr(base, index); p_op32(); eb(0x0F); eb(0xAF); modrm_mem(d, base, index, scale, disp);
}
static void mov_mi(int base, int index, int scale, int32_t disp, uint32_t imm) {
    if ((int32_t)imm >= -128 && (int32_t)imm <= 127) {
        if ((int32_t)imm == 0) {
            /* and dword [mem], 0 clears without a scratch register and is
             * shorter than xor+store or mov [mem], imm32. */
            p_addr(base, index); p_op32(); eb(0x83);
            modrm_mem(4, base, index, scale, disp); eb(0);
            return;
        }
        if (base != X_ESP && index != X_ESP) {
            p_op32(); eb(0x6A); eb((uint8_t)(int8_t)imm);
            p_addr(base, index); p_op32(); eb(0x8F);
            modrm_mem(0, base, index, scale, disp);
            return;
        }
    }
    p_addr(base, index); p_op32(); eb(0xC7); modrm_mem(0, base, index, scale, disp); e32(imm);
}
static void mov_mi16(int base, int index, int scale, int32_t disp, uint16_t imm) {
    p_addr(base, index); p_op16(); eb(0xC7); modrm_mem(0, base, index, scale, disp); e16(imm);
}
static void mov_mi8(int base, int index, int scale, int32_t disp, uint8_t imm) {
    p_addr(base, index); eb(0xC6); modrm_mem(0, base, index, scale, disp); eb(imm);
}

static void push_r(uint8_t r) { p_op32(); eb((uint8_t)(0x50u + (r & 7u))); }
static void pop_r(uint8_t r)  { p_op32(); eb((uint8_t)(0x58u + (r & 7u))); }

static void test_rr(uint8_t a, uint8_t b) { p_op32(); eb(0x85); modrm_rr(b, a); }
static void test_rm_imm(int base, int index, int scale, int32_t disp, uint32_t imm) {
    p_addr(base, index); p_op32(); eb(0xF7); modrm_mem(0, base, index, scale, disp); e32(imm);
}

static void imul_rr(uint8_t d, uint8_t s) { p_op32(); eb(0x0F); eb(0xAF); modrm_rr(d, s); }

static void setcc_r8(uint8_t cc, uint8_t r) {
    eb(0x0F); eb((uint8_t)(0x90u + cc)); modrm_rr(0, r);
}
static void setcc_to_gpr(uint8_t cc, uint8_t d) {
    if (d < 4) {
        /* al/cl/dl/bl are directly addressable: set the low byte then
         * zero-extend it in place without touching the comparison flags. */
        setcc_r8(cc, d);
        p_op32(); eb(0x0F); eb(0xB6); modrm_rr(d, d);
    } else {
        push_r(X_EAX);
        setcc_r8(cc, X_EAX);
        p_op32(); eb(0x0F); eb(0xB6); modrm_rr(d, X_EAX);
        pop_r(X_EAX);
    }
}

static uint8_t x86_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x4;  /* e  */
    case CC_NE: return 0x5;  /* ne */
    case CC_LT: return 0xC;  /* l  */
    case CC_LE: return 0xE;  /* le */
    case CC_GT: return 0xF;  /* g  */
    case CC_GE: return 0xD;  /* ge */
    case CC_LO: return 0x2;  /* b  */
    case CC_LS: return 0x6;  /* be */
    case CC_HI: return 0x7;  /* a  */
    case CC_HS: return 0x3;  /* ae */
    default: cf_die(0, "IA-32: bad condition code %u", cc); return 0;
    }
}

static void add_fixup_add(uint32_t kind, uint32_t target_id, int32_t addend) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "IA-32 fixup table overflow");
    X86Fixup *f = &s_fix[s_fix_cnt++];
    f->patch_off = s_off;
    f->kind = kind;
    f->target_id = target_id;
    f->addend = addend;
    f->extern_name[0] = '\0';
    e32(0);
}
static void add_fixup(uint32_t kind, uint32_t target_id) {
    add_fixup_add(kind, target_id, 0);
}

static void add_fixup16(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "IA-32 fixup table overflow");
    X86Fixup *f = &s_fix[s_fix_cnt++];
    f->patch_off = s_off;
    f->kind = kind;
    f->target_id = target_id;
    f->addend = 0;
    f->extern_name[0] = '\0';
    e16(0);
}

/* mov r32, imm32 where the immediate is resolved by a fixup. */
static void mov_fix32(uint8_t rd, uint32_t kind, uint32_t target_id) {
    p_op32();
    eb((uint8_t)(0xB8u + (rd & 7u)));
    add_fixup(kind, target_id);
}

/* --- Frame slots ------------------------------------------------------------ */
/* Bases mark the high end of each downward-growing area. Slot zero must
 * fit a full double below that boundary, clear of the saved edi. */
static int32_t extra_disp(uint32_t slot) {
    return -(int32_t)(s_extra_base + (slot + 1u) * s_slot_stride);
}
static int32_t spill_disp(uint32_t slot) {
    return -(int32_t)(s_spill_base + (slot + 1u) * s_slot_stride);
}
/* Local objects are laid out upward from the low end of the local region, so
 * the object at `off` starts at [ebp - local_top + off].  Addressing them from
 * the high end instead would let an 8-byte object overlap the slot above it. */
static int32_t local_disp(uint32_t off) {
    return (int32_t)off - (int32_t)s_local_top;
}

/* --- Operand loading / result storing --------------------------------------- */
static uint32_t scratch_slot(uint32_t requested) {
    if (is_gpr(requested) && !(s_busy_mask & (1u << requested))) return requested;
    return pick_scratch(8, 8, 8);
}

static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    if (w == WIRE_NONE) cf_die(0, "IA-32: missing operand");
    const Node *m = &g_cf.nodes[w];
    if (s_flop_fold[w] && m->op == OP_FFLOP_RD && s_cur_slots) {
        uint32_t r = scratch_slot(scratch);
        mov_rm((uint8_t)r, X_EBP, -1, 0, extra_disp(s_cur_slots[m->imm].spill_idx));
        return r;
    }
    /* Folded constants emit no OP_CONST instruction, even when PnR assigned
     * a register. Materialize them for uses that still need a register. */
    if (is_gpr(m->reg) && !(m->flags & FLAG_FLOAT) && !s_const_fold[w]) return m->reg;
    if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
        uint32_t r = scratch_slot(scratch);
        mov_ri((uint8_t)r, (uint32_t)g_cf.consts[m->imm]);
        return r;
    }
    if (m->flags & FLAG_FLOAT)
        cf_die(0, "IA-32: floating-point operand used as an integer (wire=%u op=%s reg=%u consumer=%u %s aux=%u)",
               w, cf_op_name(m->op), m->reg, s_cur_node,
               cf_op_name(g_cf.nodes[s_cur_node].op), g_cf.nodes[s_cur_node].aux);
    if (is_gpr(m->reg)) return m->reg;
    if (m->reg == REG_SPILLED) {
        uint32_t r = scratch_slot(scratch);
        mov_rm((uint8_t)r, X_EBP, -1, 0, spill_disp(m->next));
        return r;
    }
    cf_die(0, "IA-32: unallocated operand (wire=%u op=%s reg=%u flags=%02x imm=%d)",
           w, cf_op_name(m->op), m->reg, m->flags, m->imm);
    return scratch;
}

static void load_into(uint16_t w, uint32_t rd) {
    uint32_t r = load_int_op(w, rd);
    if (r != rd) mov_rr((uint8_t)rd, (uint8_t)r);
}

/* Like load_int_op() with lazy scratch selection: if the operand already
 * has a register home no scratch is picked (so all three exclusion regs may
 * be live), otherwise a free scratch excluding a, b and c is used. */
static uint32_t load_int_ex(uint16_t w, uint32_t a, uint32_t b, uint32_t c) {
    if (w == WIRE_NONE) cf_die(0, "IA-32: missing operand");
    const Node *m = &g_cf.nodes[w];
    if (s_flop_fold[w] && m->op == OP_FFLOP_RD && s_cur_slots) {
        uint32_t r = pick_scratch(a, b, c);
        mov_rm((uint8_t)r, X_EBP, -1, 0, extra_disp(s_cur_slots[m->imm].spill_idx));
        return r;
    }
    if (is_gpr(m->reg) && !(m->flags & FLAG_FLOAT) && !s_const_fold[w]) return m->reg;
    if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
        uint32_t r = pick_scratch(a, b, c);
        mov_ri((uint8_t)r, (uint32_t)g_cf.consts[m->imm]);
        return r;
    }
    if (m->flags & FLAG_FLOAT)
        cf_die(0, "IA-32: floating-point operand used as an integer (wire=%u op=%s reg=%u consumer=%u %s aux=%u)",
               w, cf_op_name(m->op), m->reg, s_cur_node,
               cf_op_name(g_cf.nodes[s_cur_node].op), g_cf.nodes[s_cur_node].aux);
    if (is_gpr(m->reg)) return m->reg;
    if (m->reg == REG_SPILLED) {
        uint32_t r = pick_scratch(a, b, c);
        mov_rm((uint8_t)r, X_EBP, -1, 0, spill_disp(m->next));
        return r;
    }
    cf_die(0, "IA-32: unallocated operand (wire=%u op=%s reg=%u flags=%02x imm=%d)",
           w, cf_op_name(m->op), m->reg, m->flags, m->imm);
    return 8;
}

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    if (is_gpr(n->reg)) return n->reg;
    return scratch_slot(scratch);
}

/* A constant operand that fits a 32-bit IA-32 immediate. */
static bool x86_const32(uint16_t w, int32_t *out) {
    if (w == WIRE_NONE) return false;
    const Node *m = &g_cf.nodes[w];
    if (m->op != OP_CONST || (m->flags & FLAG_FLOAT)) return false;
    int64_t v = g_cf.consts[m->imm];
    if (v < -2147483648LL || v > 4294967295LL) return false;
    *out = (int32_t)(uint32_t)v;
    return true;
}

/* A non-float value parked in its spill slot (loadable as a memory operand). */
static bool x86_is_spill(uint16_t w) {
    if (w == WIRE_NONE) return false;
    const Node *m = &g_cf.nodes[w];
    return !(m->flags & FLAG_FLOAT) && m->reg == REG_SPILLED && m->op != OP_CONST;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (is_gpr(n->reg)) {
        if (n->reg != r) mov_rr((uint8_t)n->reg, (uint8_t)r);
    } else if (n->reg == REG_SPILLED) {
        mov_mr(X_EBP, -1, 0, spill_disp(n->next), (uint8_t)r);
    }
}

/* --- Branches --------------------------------------------------------------- */
static void jmp_rel32(uint32_t label) {
    if (s_use_rel16) {
        uint32_t start = s_off;
        if (s_lbl_seen[label]) {
            int32_t rel = (int32_t)s_lbl[label] - (int32_t)(s_off + 2);
            if (rel >= -128 && rel <= 127) {
                eb(0xEB); eb((uint8_t)(int8_t)rel);
                x86_br_record(start, label, 0, 0, 2);
                return;
            }
        }
        eb(0xE9);
        add_fixup16(XF_LBL_REL16, label);
        x86_br_record(start, label, 0, 0, 3);
        return;
    }
    p_op32();
    eb(0xE9);
    add_fixup(XF_LBL_REL32, label);
}

static void jcc_rel32(uint8_t cc, uint32_t label) {
    if (s_use_rel16) {
        uint32_t start = s_off;
        if (s_lbl_seen[label]) {
            int32_t rel = (int32_t)s_lbl[label] - (int32_t)(s_off + 2);
            if (rel >= -128 && rel <= 127) {
                eb((uint8_t)(0x70u + cc)); eb((uint8_t)(int8_t)rel);
                x86_br_record(start, label, 1, cc, 2);
                return;
            }
        }
        eb(0x0F); eb((uint8_t)(0x80u + cc));
        add_fixup16(XF_LBL_REL16, label);
        x86_br_record(start, label, 1, cc, 4);
        return;
    }
    p_op32();
    eb(0x0F); eb((uint8_t)(0x80u + cc));
    add_fixup(XF_LBL_REL32, label);
}

/* Short forward branch used inside a single lowering sequence. */
static uint32_t short_jcc(uint8_t cc) {
    eb((uint8_t)(0x70u + cc));
    uint32_t at = s_off;
    eb(0);
    return at;
}
static uint32_t short_jmp(void) {
    eb(0xEB);
    uint32_t at = s_off;
    eb(0);
    return at;
}
static void patch_short(uint32_t at) {
    int32_t rel = (int32_t)s_off - (int32_t)(at + 1);
    if (rel < -128 || rel > 127) cf_die(0, "IA-32: short branch out of range");
    g_cf.jit_buf[at] = (uint8_t)(int8_t)rel;
}

/* --- Prologue / epilogue ---------------------------------------------------- */
/* Stack bytes a cdecl argument occupies. */
/* -mregparm: integer-class arguments arrive in eax/edx/ecx.  Floats,
 * structs by value and 64-bit integers stay on the stack and do not
 * consume a register (a subset of gcc's rule, covering kernel setup). */
static const uint8_t s_regparm_regs[3] = { X_EAX, X_EDX, X_ECX };

static bool x86_regparm_eligible(CType t) {
    return !ty_is_struct(t) && !ty_is_wide_int(t) && !ty_is_float(t) &&
           !ty_is_quad(t) && cf_type_size(t) <= 4;
}

static int32_t x86_arg_bytes(CType t) {
    if (ty_is_wide_int(t)) return 8;
    if (ty_is_quad(t)) return 12;
    if (ty_is_float(t)) return ty_is_f32(t) ? 4 : 8;
    if (ty_is_struct(t)) return (int32_t)((cf_type_size(t) + 3u) & ~3u); /* by value */
    return 4;
}


/* Which callee-saved GPRs (ebx=3, esi=6, edi=7) a function actually uses.
 * Any inline asm may clobber all three (operands are staged directly into
 * physical registers), so keep all of them for asm functions. */
static uint32_t x86_callee_saved_mask(IPCore *core) {
    uint32_t mask = 0;
    for (uint16_t s = 0; s < core->num_locals; s++) {
        uint8_t p = core->slots[s].phys;
        if (p == X_EBX || p == X_ESI || p == X_EDI) mask |= (1u << p);
    }
    for (uint32_t ni = core->start_node; ni < core->end_node; ni++) {
        const Node *n = &g_cf.nodes[ni];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_ASM_FIXED || n->op == OP_ASM_SECTION_DATA)
            return (1u << X_EBX) | (1u << X_ESI) | (1u << X_EDI);
        if (n->op == OP_X86_ASM_STAGE) {
            uint32_t r = (uint32_t)n->imm;
            if (r == X_EBX || r == X_ESI || r == X_EDI) mask |= (1u << r);
            continue;
        }
        if (n->op == OP_X86_ASM_STORE) {
            uint32_t r = n->aux;
            if (r == X_EBX || r == X_ESI || r == X_EDI) mask |= (1u << r);
            continue;
        }
        if (n->op == OP_ASM_BYTES) {
            mask |= ((uint32_t)n->next) &
                    ((1u << X_EBX) | (1u << X_ESI) | (1u << X_EDI));
            continue;
        }
        if (n->op == OP_REG_READ || n->op == OP_REG_WRITE) {
            uint32_t r = (uint32_t)n->imm;
            if (r == X_EBX || r == X_ESI || r == X_EDI) mask |= (1u << r);
            continue;
        }
        if (n->reg == X_EBX || n->reg == X_ESI || n->reg == X_EDI)
            mask |= (1u << n->reg);
    }
    return mask;
}

static bool core_uses_frame_pointer(IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_FRAME_ADDR || n->op == OP_RET_ADDR ||
            n->op == OP_ALLOCA || n->op == OP_VA_BASE)
            return true;
    }
    return false;
}

static bool core_needs_wide_slots(IPCore *core) {
    for (uint16_t s = 0; s < core->num_locals; s++)
        if (core->slots[s].is_fp || core->slots[s].is_vec) return true;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if ((n->flags & FLAG_FLOAT) || cf_wire_is_vec(core, n)) return true;
    }
    return false;
}

static void emit_prologue(IPCore *core) {
    s_slot_stride = core_needs_wide_slots(core) ? 8u : 4u;
    s_saved_callee_mask = x86_callee_saved_mask(core);
    uint32_t nsave = 0;
    if (s_saved_callee_mask & (1u << X_EBX)) nsave++;
    if (s_saved_callee_mask & (1u << X_ESI)) nsave++;
    if (s_saved_callee_mask & (1u << X_EDI)) nsave++;
    uint32_t raw;
    if (s_code16) {
        s_extra_base = nsave * 4u;
        raw = s_extra_base + (uint32_t)core->num_extra_flops * s_slot_stride +
              (uint32_t)core->num_spills * s_slot_stride + core->local_mem_bytes;
        s_frame = (int32_t)((raw + 3u) & ~3u);
    } else {
        s_extra_base = 16u;
        raw = 16u + (uint32_t)core->num_extra_flops * s_slot_stride +
              (uint32_t)core->num_spills * s_slot_stride + core->local_mem_bytes;
        s_frame = (int32_t)((raw + 8u + 15u) & ~15u);
    }
    s_spill_base = s_extra_base + (uint32_t)core->num_extra_flops * s_slot_stride;
    s_local_base = s_spill_base + (uint32_t)core->num_spills * s_slot_stride;
    s_local_top  = s_local_base + core->local_mem_bytes;
    if (cf_safe_getenv("CF_PNR_CHECK") != NULL &&
        s_local_base + core->local_mem_bytes > (uint32_t)s_frame)
        cf_die(0, "IA-32 core '%s': locals end at %u but the frame is only %d bytes",
               core->name, s_local_base + core->local_mem_bytes, s_frame);

    s_frame_omit = s_code16 && s_frame == 0 && nsave == 0 &&
                   !core_uses_frame_pointer(core);
    if (!s_frame_omit) {
        p_op32();
        eb(0x55);              /* push ebp */
        p_op32();
        eb(0x89); eb(0xE5);    /* mov ebp, esp */
        g_cf.dos_stack_bytes += (uint64_t)s_frame + 128u;
        if (s_code16) {
            if (s_saved_callee_mask & (1u << X_EBX)) push_r(X_EBX);
            if (s_saved_callee_mask & (1u << X_ESI)) push_r(X_ESI);
            if (s_saved_callee_mask & (1u << X_EDI)) push_r(X_EDI);
            int32_t rem = s_frame - (int32_t)(nsave * 4u);
            if (rem > 0) {
                p_op32();
                if (rem <= 127) { eb(0x83); eb(0xEC); eb((uint8_t)rem); }
                else { eb(0x81); eb(0xEC); e32((uint32_t)rem); }
            }
        } else {
            if (s_frame) {
                p_op32();
                if (s_frame <= 127) { eb(0x83); eb(0xEC); eb((uint8_t)s_frame); }
                else { eb(0x81); eb(0xEC); e32((uint32_t)s_frame); }
            }
            if (s_saved_callee_mask & (1u << X_EBX)) mov_mr(X_EBP, -1, 0, -4,  X_EBX);
            if (s_saved_callee_mask & (1u << X_ESI)) mov_mr(X_EBP, -1, 0, -8,  X_ESI);
            if (s_saved_callee_mask & (1u << X_EDI)) mov_mr(X_EBP, -1, 0, -12, X_EDI);
        }
    }

    /* Incoming arguments: [ebp+8], [ebp+12], ... (cdecl).  Each argument
     * occupies its ABI size rounded to 4 bytes.  With -mregparm the first
     * eligible integer arguments arrive in eax/edx/ecx instead. */
    int32_t src = 8;
    int rp = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        CType pty = g_cf.param_types[core->param_offset + p];
        if (ty_is_wide_int(pty) || ty_is_quad(pty)) {
            uint32_t qoff = g_cf.body_params[core->body_param_offset + p].quad_offset;
            int32_t d = local_disp(qoff);
            for (unsigned off = 0; off < cf_type_size(pty); off += 4) {
                mov_rm(X_EAX, X_EBP, -1, 0, src);
                mov_mr(X_EBP, -1, 0, d + off, X_EAX);
                src += 4;
            }
            continue;
        }
        uint8_t phys = core->slots[p].phys;
        if (g_cf.regparm > 0 && rp < g_cf.regparm && x86_regparm_eligible(pty)) {
            uint8_t rr = s_regparm_regs[rp++];
            if (phys == REG_SPILLED)
                mov_mr(X_EBP, -1, 0, extra_disp(core->slots[p].spill_idx), rr);
            else if (phys != REG_NONE && phys != rr)
                mov_rr(phys, rr);
            continue;
        }
        if (ty_is_struct(pty)) {
            /* Struct by value occupies its padded size in the arg area.  The
             * callee's struct-param code expects an address to copy from, so
             * hand it the address of the incoming bytes. */
            uint32_t sz = (cf_type_size(pty) + 3u) & ~3u;
            p_addr(X_EBP, -1); p_op32(); eb(0x8D); modrm_mem(X_EAX, X_EBP, -1, 0, src); /* lea eax, [ebp+src] */
            if (phys == REG_SPILLED)
                mov_mr(X_EBP, -1, 0, extra_disp(core->slots[p].spill_idx), X_EAX);
            else if (phys != REG_NONE) {
                mov_rr(phys, X_EAX);                       /* mov phys, eax */
            }
            src += (int32_t)sz;
            continue;
        }
        if (phys == REG_SPILLED) {
            int32_t dst = extra_disp(core->slots[p].spill_idx);
            mov_rm(X_EAX, X_EBP, -1, 0, src);
            mov_mr(X_EBP, -1, 0, dst, X_EAX);
            if (ty_is_float(pty) && !ty_is_f32(pty)) {
                mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
                mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
            }
        } else if (phys != REG_NONE) {
            mov_rm(phys, X_EBP, -1, 0, src);
        }
        src += (int32_t)x86_arg_bytes(pty);
    }
}

static void emit_epilogue(void) {
    if (s_frame_omit) {
        p_op32(); eb(0xC3);
        return;
    }
    if (s_code16) {
        if (s_saved_callee_mask) {
            uint32_t nsave = 0;
            if (s_saved_callee_mask & (1u << X_EBX)) nsave++;
            if (s_saved_callee_mask & (1u << X_ESI)) nsave++;
            if (s_saved_callee_mask & (1u << X_EDI)) nsave++;
            p_op32(); eb(0x8D);
            modrm_mem(X_ESP, X_EBP, -1, 0, -(int32_t)nsave * 4);
            if (s_saved_callee_mask & (1u << X_EDI)) pop_r(X_EDI);
            if (s_saved_callee_mask & (1u << X_ESI)) pop_r(X_ESI);
            if (s_saved_callee_mask & (1u << X_EBX)) pop_r(X_EBX);
            pop_r(X_EBP);
            p_op32(); eb(0xC3);
            return;
        }
        p_op32(); eb(0xC9);
        p_op32(); eb(0xC3);
        return;
    }
    if (s_saved_callee_mask & (1u << X_EBX)) mov_rm(X_EBX, X_EBP, -1, 0, -4);
    if (s_saved_callee_mask & (1u << X_ESI)) mov_rm(X_ESI, X_EBP, -1, 0, -8);
    if (s_saved_callee_mask & (1u << X_EDI)) mov_rm(X_EDI, X_EBP, -1, 0, -12);
    p_op32(); eb(0xC9); /* leave */
    p_op32(); eb(0xC3); /* ret */
}

/* --- Memory operands -------------------------------------------------------- */
/* Byte stores can only name al/cl/dl/bl directly; a value living in esi/edi
 * is swapped through eax.  The address is first materialised in ecx if it
 * uses eax, so the swap cannot corrupt it. */
static void byte_store(int base, int index, int scale, int32_t disp, uint8_t value) {
    int b = base, idx = index, sc = scale;
    int32_t d = disp;
    if (value > 3) {
        if (b == X_EAX || idx == X_EAX) {
            p_addr(b, idx); p_op32(); eb(0x8D); modrm_mem(X_ECX, b, idx, sc, d); /* lea ecx, [addr] */
            b = X_ECX; idx = -1; sc = 0; d = 0;
        }
        p_op32(); eb((uint8_t)(0x90u + value)); /* xchg eax, value */
        p_addr(b, idx); eb(0x88); modrm_mem(X_EAX, b, idx, sc, d);
        p_op32(); eb((uint8_t)(0x90u + value));
    } else {
        p_addr(b, idx); eb(0x88); modrm_mem(value, b, idx, sc, d);
    }
}

/* --- x87 floating point -----------------------------------------------------
 * Every FP value is spilled by PnR, so operands are memory operands and each
 * operation is a short x87 sequence: load, compute, store.  The x87 stack is
 * never relied on across IR nodes.
 */
static int32_t fp_disp(const Node *m) {
    if (m->reg == REG_SPILLED) return spill_disp(m->next);
    cf_die(0, "IA-32: floating-point value is not in a spill slot (reg=%u)", m->reg);
    return 0;
}

static int32_t dst_fp_disp(const Node *n) {
    if (n->reg == REG_SPILLED) return spill_disp(n->next);
    if (n->reg == REG_NONE) return INT32_MIN;
    cf_die(0, "IA-32: floating-point result is not in a spill slot (reg=%u)", n->reg);
    return INT32_MIN;
}

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static void x87_mem(uint8_t opcode, uint8_t reg, int32_t disp) {
    p_addr(X_EBP, -1); eb(opcode); modrm_mem(reg, X_EBP, -1, 0, disp);
}
static void fp_load(int32_t disp, bool f32)  { x87_mem(f32 ? 0xD9 : 0xDD, 0, disp); } /* fld  */
static void fp_store(int32_t disp, bool f32) { x87_mem(f32 ? 0xD9 : 0xDD, 3, disp); } /* fstp */
static void fp_arith(uint8_t sub, int32_t disp, bool f32) {
    /* sub: 0 add, 1 mul, 4 sub, 6 div */
    p_addr(X_EBP, -1); eb(f32 ? 0xD8 : 0xDC); modrm_mem(sub, X_EBP, -1, 0, disp);
}

static bool abs_mem_info(uint16_t base_w, uint32_t *kind, uint32_t *target);

static bool fold_const_index(uint16_t index_w, uint8_t scale, int32_t *disp) {
    if (index_w == WIRE_NONE) return false;
    int32_t ci;
    if (!x86_const32(index_w, &ci)) return false;
    *disp = (int32_t)((uint32_t)*disp + ((uint32_t)ci << scale));
    return true;
}

/* Load `kind` from [base + index*scale + disp] into `dst`. */
static void emit_load_mem(uint32_t dst, uint8_t kind, uint16_t base_w,
                          uint16_t index_w, uint8_t scale, int32_t disp) {
    uint32_t base = 0;
    int32_t mdisp = disp;
    uint32_t abs_kind = 0, abs_target = 0;
    bool absf = abs_mem_info(base_w, &abs_kind, &abs_target);
    bool folded = !absf && base_w != WIRE_NONE &&
                  g_cf.nodes[base_w].op == OP_STACK_ADDR && s_stack_fold[base_w];
    if (absf) {
        /* absolute [disp32] operand with a relocation in the displacement */
        if (index_w != WIRE_NONE) cf_die(0, "IA-32: indexed absolute load");
    } else if (folded) {
        base = X_EBP;
        mdisp += local_disp((uint32_t)g_cf.nodes[base_w].imm);
    } else {
        /* If dst is a free scratch, the base may be loaded straight into it
         * and then overwritten by the final load from [base+...]. */
        base = load_int_ex(base_w, 8, 8, 8);
    }
    int index = -1;
    if (!fold_const_index(index_w, scale, &mdisp) && index_w != WIRE_NONE)
        index = (int)load_int_ex(index_w, dst, folded ? X_EBP : base, 8);

    p_addr(absf ? -1 : (int)base, index);
    switch (kind) {
    case MEM_U8:  p_op32(); eb(0x0F); eb(0xB6); break;
    case MEM_I8:  p_op32(); eb(0x0F); eb(0xBE); break;
    case MEM_U16: p_op32(); eb(0x0F); eb(0xB7); break;
    case MEM_I16: p_op32(); eb(0x0F); eb(0xBF); break;
    case MEM_I32: case MEM_U32: p_op32(); eb(0x8B); break;
    default: cf_die(0, "IA-32: unsupported memory kind %u for a scalar load", kind);
    }
    if (absf) {
        eb((uint8_t)(((dst & 7u) << 3) | 5u));
        add_fixup_add(abs_kind, abs_target, mdisp);
    } else {
        modrm_mem((uint8_t)dst, (int)base, index, scale, mdisp);
    }
}

/* Store `value_w` to [base + index*scale + disp].  Base and index are
 * materialised first so the value load cannot clobber them. */
static void emit_store_mem(uint8_t kind, uint16_t value_w, uint16_t base_w,
                           uint16_t index_w, uint8_t scale, int32_t disp) {
    const Node *vn = &g_cf.nodes[value_w];
    uint32_t abs_kind = 0, abs_target = 0;
    bool absf = abs_mem_info(base_w, &abs_kind, &abs_target);
    if (absf) {
        int32_t cimm;
        bool vconst = x86_const32(value_w, &cimm) &&
                      (!is_gpr(vn->reg) || s_const_fold[value_w]);
        if (vconst) {
            uint32_t width = cf_mem_width(kind);
            p_addr(-1, -1);
            if (kind == MEM_U16 || kind == MEM_I16) {
                p_op16(); eb(0xC7); eb(5u); add_fixup_add(abs_kind, abs_target, disp); e16((uint16_t)cimm);
            } else {
                p_op32(); eb(0xC7); eb(5u); add_fixup_add(abs_kind, abs_target, disp); e32((uint32_t)cimm);
            }
            (void)width;
            return;
        }
        uint32_t value = load_int_ex(value_w, 8, 8, 8);
        p_addr(-1, -1);
        if (kind == MEM_U16 || kind == MEM_I16) {
            p_op16(); eb(0x89); eb((uint8_t)(((value & 7u) << 3) | 5u));
        } else {
            p_op32(); eb(0x89); eb((uint8_t)(((value & 7u) << 3) | 5u));
        }
        add_fixup_add(abs_kind, abs_target, disp);
        return;
    }
    bool folded = base_w != WIRE_NONE &&
                  g_cf.nodes[base_w].op == OP_STACK_ADDR && s_stack_fold[base_w];
    int32_t mdisp = disp;
    if (folded) mdisp += local_disp((uint32_t)g_cf.nodes[base_w].imm);
    uint32_t vhome = is_gpr(vn->reg) ? vn->reg : 8;
    uint32_t base;
    int index = -1;
    if (folded) {
        base = X_EBP;
        if (index_w != WIRE_NONE && !fold_const_index(index_w, scale, &mdisp)) {
            int32_t cimm;
            bool vconst = x86_const32(value_w, &cimm) &&
                          (!is_gpr(vn->reg) || s_const_fold[value_w]);
            if (vconst) {
                uint32_t tmpidx = load_int_ex(index_w, 8, 8, 8);
                index = (int)tmpidx;
                switch (kind) {
                case MEM_U8: case MEM_I8:  mov_mi8((int)base, index, scale, mdisp, (uint8_t)cimm); return;
                case MEM_U16: case MEM_I16: mov_mi16((int)base, index, scale, mdisp, (uint16_t)cimm); return;
                case MEM_I32: case MEM_U32: mov_mi((int)base, index, scale, mdisp, (uint32_t)cimm); return;
                default: cf_die(0, "IA-32: unsupported memory kind %u for a scalar store", kind);
                }
            }
            index = (int)load_int_ex(index_w, vhome, 8, 8);
        }
    } else {
        base = load_int_op(base_w, pick_scratch(vhome, 8, 8));
        if (index_w != WIRE_NONE && !fold_const_index(index_w, scale, &mdisp)) {
            int32_t cimm;
            bool vconst = x86_const32(value_w, &cimm) &&
                          (!is_gpr(vn->reg) || s_const_fold[value_w]);
            if (vconst) {
                int idx = (int)load_int_ex(index_w, base, 8, 8);
                switch (kind) {
                case MEM_U8: case MEM_I8:  mov_mi8((int)base, idx, scale, mdisp, (uint8_t)cimm); return;
                case MEM_U16: case MEM_I16: mov_mi16((int)base, idx, scale, mdisp, (uint16_t)cimm); return;
                case MEM_I32: case MEM_U32: mov_mi((int)base, idx, scale, mdisp, (uint32_t)cimm); return;
                default: cf_die(0, "IA-32: unsupported memory kind %u for a scalar store", kind);
                }
            }
            index = (int)load_int_ex(index_w, base, 8, 8);
        }
    }
    int32_t cimm;
    if (x86_const32(value_w, &cimm) &&
        (!is_gpr(vn->reg) || s_const_fold[value_w])) {
        switch (kind) {
        case MEM_U8: case MEM_I8:  mov_mi8((int)base, index, scale, mdisp, (uint8_t)cimm); return;
        case MEM_U16: case MEM_I16: mov_mi16((int)base, index, scale, mdisp, (uint16_t)cimm); return;
        case MEM_I32: case MEM_U32: mov_mi((int)base, index, scale, mdisp, (uint32_t)cimm); return;
        default: cf_die(0, "IA-32: unsupported memory kind %u for a scalar store", kind);
        }
    }
    uint32_t value = load_int_ex(value_w, base, index >= 0 ? (uint32_t)index : 8, 8);
    switch (kind) {
    case MEM_U8: case MEM_I8:
        byte_store((int)base, index, scale, mdisp, (uint8_t)value);
        break;
    case MEM_U16: case MEM_I16:
        p_addr((int)base, index); p_op16(); eb(0x89); modrm_mem((uint8_t)value, (int)base, index, scale, mdisp);
        break;
    case MEM_I32: case MEM_U32:
        p_addr((int)base, index); p_op32(); eb(0x89); modrm_mem((uint8_t)value, (int)base, index, scale, mdisp);
        break;
    default:
        cf_die(0, "IA-32: unsupported memory kind %u for a scalar store", kind);
    }
}

/* Opcodes whose FLAG_FLOAT form this backend lowers. */
static bool x86_handles_fp(uint8_t op) {
    switch (op) {
    case OP_CONST: case OP_FFLOP_RD: case OP_FFLOP_WR: case OP_RET:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
    case OP_X87: case OP_FMIN: case OP_FMAX:
    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FCMP:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU:
    case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_MUX: case OP_DSP_FMADD: case OP_DSP_FMSUB:
    case OP_MEM_LD: case OP_MEM_ST:
    case OP_CORE_CALL: case OP_CALL_IND: case OP_EXTERN_CALL:
        return true;
    default:
        return false;
    }
}

/* --- Per-core emission ------------------------------------------------------ */
/* Which integer CONST nodes can be dropped entirely because every use encodes
 * the immediate in the instruction (ALU/CMP immediate, MOV [mem],imm,
 * FLOP-store immediate, push imm, ...).  Skipping the OP_CONST materialisation
 * removes a `mov reg, imm32` per constant. */
static bool x86_const_use_foldable(const Node *u, int pos) {
    switch (u->op) {
    case OP_ADD: case OP_AND: case OP_OR: case OP_XOR:
        return pos == 1;
    case OP_SUB:
        return pos == 1;
    case OP_CMP: case OP_BR_CMP:
        return pos == 1;
    case OP_MEM_ST:
        if (pos == 1) return true; /* constant index folded into displacement */
        if (pos != 2) return false;
        if (MEM_AUX_KIND(u->aux) == MEM_F32 || MEM_AUX_KIND(u->aux) == MEM_F64)
            return false;
        return true;
    case OP_MEM_LD:
        return pos == 1;
    case OP_FFLOP_WR:
        return pos == 0 && !(u->flags & FLAG_FLOAT);
    case OP_RET:
        return pos == 0 && u->imm != 8 && !(u->flags & FLAG_FLOAT);
    case OP_ARG:
        return pos == 0 && u->imm != 8 && u->imm >= 0 &&
               !(u->aux & ARG_QUAD) && !(u->flags & FLAG_FLOAT);
    case OP_X86_ASM_STAGE:
        return pos == 0;
    default:
        return false;
    }
}

static bool mem_fold_no_barrier_between(uint32_t from, uint32_t to) {
    for (uint32_t k = from + 1; k < to; k++) {
        const Node *n = &g_cf.nodes[k];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        if (op == OP_MEM_ST || op == OP_ATOMIC_ST || op == OP_ATOMIC_ADD ||
            op == OP_ATOMIC_RMW || op == OP_ATOMIC_CAS ||
            cf_op_is_inline_asm(op) || op == OP_COMPILER_BARRIER ||
            op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_CALL_IND ||
            op == OP_EXTERN_CALL || op == OP_LABEL || op == OP_JMP ||
            op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_RET ||
            op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
            op == OP_BR_CMP_IMM || op == OP_BR_FCMP || op == OP_MEM_BLOCK ||
            op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 || op == OP_VSTORE ||
            op == OP_WFI || op == OP_POWEROFF || op == OP_BREAKPOINT)
            return false;
    }
    return true;
}

/* Returns the frame displacement when wire w is available directly in a
 * spilled memory slot (either an already-spilled value or a single-use
 * FFLOP_RD being folded into its consumer). */
static bool x86_mem_operand(uint16_t w, int32_t *disp) {
    if (w == WIRE_NONE) return false;
    const Node *m = &g_cf.nodes[w];
    if (s_flop_fold[w] && m->op == OP_FFLOP_RD && s_cur_slots) {
        *disp = extra_disp(s_cur_slots[m->imm].spill_idx);
        return true;
    }
    if (!(m->flags & FLAG_FLOAT) && m->op != OP_CONST && m->reg == REG_SPILLED) {
        *disp = spill_disp(m->next);
        return true;
    }
    return false;
}

static bool abs_mem_info(uint16_t base_w, uint32_t *kind, uint32_t *target) {
    if (base_w == WIRE_NONE || !s_abs_fold[base_w]) return false;
    const Node *n = &g_cf.nodes[base_w];
    *target = (uint32_t)n->imm;
    if (n->op == OP_GLOB_ADDR) *kind = XF_ABS_DATA;
    else if (n->op == OP_CORE_ADDR && n->aux == 1) *kind = XF_ABS_EXTERN;
    else return false;
    return true;
}

static bool flop_fold_scan_safe(uint32_t from, uint32_t to, int slot) {
    for (uint32_t k = from + 1; k < to; k++) {
        const Node *n = &g_cf.nodes[k];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_FFLOP_WR && n->imm == slot) return false;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_JMP_IND ||
            n->op == OP_SWITCH_TBL || n->op == OP_RET || n->op == OP_CORE_TAIL ||
            n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP ||
            n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP ||
            cf_op_is_inline_asm(n->op) || n->op == OP_COMPILER_BARRIER ||
            n->op == OP_MEM_BLOCK || cf_op_is_atomic(n->op))
            return false;
    }
    return true;
}

static void compute_const_fold(IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        Node *n = &g_cf.nodes[i];
        s_const_fold[i] = (n->op == OP_CONST && !(n->flags & FLAG_FLOAT) &&
                           !(n->flags & FLAG_DEAD)) ? 1 : 0;
        s_stack_fold[i] = (n->op == OP_STACK_ADDR && !(n->flags & FLAG_DEAD)) ? 1 : 0;
        s_mem_fold[i] = 0;
        s_flop_fold[i] = 0;
        s_abs_fold[i] = ((n->op == OP_GLOB_ADDR ||
                          (n->op == OP_CORE_ADDR && n->aux == 1)) &&
                         !(n->flags & FLAG_DEAD)) ? 1 : 0;
        s_wire_use_count[i] = 0;
        s_wire_unique_user[i] = 0;
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ws[3] = { n->in0, n->in1, n->in2 };
        for (int pos = 0; pos < 3; pos++) {
            uint16_t w = ws[pos];
            if (w == WIRE_NONE || w >= core->end_node) continue;
            if (s_wire_use_count[w] < 65535) s_wire_use_count[w]++;
            s_wire_unique_user[w] = (uint16_t)i;
        }
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        s_rmw_op[i] = 0; s_rmw_wr[i] = 0; s_selfcopy_wr[i] = 0;
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *wr = &g_cf.nodes[i];
        if ((wr->flags & FLAG_DEAD) || wr->op != OP_FFLOP_WR ||
            (wr->flags & FLAG_FLOAT) || wr->in0 == WIRE_NONE || wr->in0 >= i)
            continue;
        const Node *src = &g_cf.nodes[wr->in0];
        if (src->op != OP_FFLOP_RD || src->imm != wr->imm) continue;
        bool safe = true;
        for (uint32_t k = wr->in0 + 1; k < i; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (kn->op == OP_FFLOP_WR && kn->imm == wr->imm) { safe = false; break; }
            if (kn->op == OP_LABEL || kn->op == OP_JMP || kn->op == OP_JMP_IND ||
                kn->op == OP_SWITCH_TBL || kn->op == OP_RET || kn->op == OP_CORE_TAIL ||
                kn->op == OP_BRZ || kn->op == OP_BRNZ || kn->op == OP_BR_CMP ||
                kn->op == OP_BR_CMP_IMM || kn->op == OP_BR_FCMP ||
                cf_op_is_inline_asm(kn->op) || kn->op == OP_COMPILER_BARRIER) {
                safe = false; break;
            }
        }
        if (safe) s_selfcopy_wr[i] = 1;
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *wr = &g_cf.nodes[i];
        if ((wr->flags & FLAG_DEAD) || wr->op != OP_FFLOP_WR ||
            (wr->flags & FLAG_FLOAT)) continue;
        int slot = wr->imm;
        if (slot < 0 || (uint32_t)slot >= core->num_locals) continue;
        if (wr->in0 == WIRE_NONE || wr->in0 >= i ||
            s_wire_use_count[wr->in0] != 1 ||
            s_wire_unique_user[wr->in0] != i) continue;
        uint32_t opi = wr->in0;
        const Node *on = &g_cf.nodes[opi];
        if ((on->flags & FLAG_DEAD) ||
            (on->op != OP_ADD_IMM && on->op != OP_SUB_IMM && on->op != OP_AND_IMM))
            continue;
        if (on->in0 == WIRE_NONE || on->in0 >= opi ||
            s_wire_use_count[on->in0] != 1 ||
            s_wire_unique_user[on->in0] != opi) continue;
        const Node *rd = &g_cf.nodes[on->in0];
        if (rd->op != OP_FFLOP_RD || rd->imm != slot || (rd->flags & FLAG_FLOAT)) continue;
        bool safe = true;
        for (uint32_t k = on->in0 + 1; k < i; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (kn->op == OP_FFLOP_RD || kn->op == OP_FFLOP_WR) {
                if (kn->imm == slot) { safe = false; break; }
            }
            if (kn->op == OP_LABEL || kn->op == OP_JMP || kn->op == OP_JMP_IND ||
                kn->op == OP_SWITCH_TBL || kn->op == OP_RET || kn->op == OP_CORE_TAIL ||
                kn->op == OP_BRZ || kn->op == OP_BRNZ || kn->op == OP_BR_CMP ||
                kn->op == OP_BR_CMP_IMM || kn->op == OP_BR_FCMP ||
                cf_op_is_inline_asm(kn->op) || kn->op == OP_COMPILER_BARRIER ||
                kn->op == OP_MEM_BLOCK || cf_op_is_atomic(kn->op)) {
                safe = false; break;
            }
        }
        if (!safe) continue;
        s_rmw_op[opi] = 1;
        s_rmw_wr[i] = 1;
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_RD ||
            (n->flags & FLAG_FLOAT)) continue;
        int slot = n->imm;
        if (slot < 0 || (uint32_t)slot >= core->num_locals) continue;
        if (core->slots[slot].phys != REG_SPILLED) continue;
        if (s_wire_use_count[i] != 1) continue;
        uint32_t u = s_wire_unique_user[i];
        if (u <= i || u >= core->end_node) continue;
        const Node *user = &g_cf.nodes[u];
        if (user->flags & FLAG_DEAD) continue;
        if (!flop_fold_scan_safe(i, u, slot)) continue;
        s_flop_fold[i] = 1;
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ws[3] = { n->in0, n->in1, n->in2 };
        for (int pos = 0; pos < 3; pos++) {
            uint16_t w = ws[pos];
            if (w == WIRE_NONE || w >= i) continue;
            const Node *m = &g_cf.nodes[w];
            if (s_abs_fold[w]) {
                uint8_t mop = n->op;
                bool ok = pos == 0 && n->in1 == WIRE_NONE &&
                          (mop == OP_MEM_LD || mop == OP_MEM_ST) &&
                          MEM_AUX_KIND(n->aux) != MEM_F32 &&
                          MEM_AUX_KIND(n->aux) != MEM_F64 &&
                          (mop != OP_MEM_ST ||
                           cf_mem_width(MEM_AUX_KIND(n->aux)) >= 2);
                if (!ok) s_abs_fold[w] = 0;
            }
            if (m->op == OP_STACK_ADDR && s_stack_fold[w]) {
                if (!(pos == 0 && (n->op == OP_MEM_LD || n->op == OP_MEM_ST ||
                                   n->op == OP_ATOMIC_LD || n->op == OP_ATOMIC_ST)))
                    s_stack_fold[w] = 0;
            }
            if (m->op == OP_MEM_LD && !(m->flags & FLAG_FLOAT) &&
                s_wire_use_count[w] == 1 && !s_mem_fold[w] &&
                mem_fold_no_barrier_between(w, i)) {
                uint8_t kind = MEM_AUX_KIND(m->aux);
                uint32_t width = cf_mem_width(kind);
                bool ok = false;
                if ((n->op == OP_BRZ || n->op == OP_BRNZ) && pos == 0 &&
                    (width == 1 || width == 2 || width == 4))
                    ok = true;
                else if ((n->op == OP_BR_CMP) && width == 4 &&
                         (pos == 0 || pos == 1)) {
                    /* Only one folded memory operand per compare. */
                    int other_pos = pos == 0 ? 1 : 0;
                    uint16_t other = other_pos == 0 ? n->in0 : n->in1;
                    if (pos == 0 || s_mem_fold[other] == 0) ok = true;
                    if (pos == 1 && other != WIRE_NONE) {
                        const Node *om = &g_cf.nodes[other];
                        if (om->op == OP_MEM_LD && s_wire_use_count[other] == 1)
                            ok = false;
                    }
                } else if (n->op == OP_BR_CMP_IMM && pos == 0 && width == 4) {
                    ok = true;
                } else if (n->op == OP_CALL_IND && pos == 0 && width == 4 &&
                           m->in1 == WIRE_NONE && m->in0 != WIRE_NONE &&
                           (g_cf.nodes[m->in0].op == OP_CORE_ADDR ||
                            g_cf.nodes[m->in0].op == OP_GLOB_ADDR) &&
                           s_wire_use_count[m->in0] == 1) {
                    ok = true;
                } else if ((n->op == OP_ADD || n->op == OP_SUB || n->op == OP_AND ||
                            n->op == OP_OR || n->op == OP_XOR || n->op == OP_MUL) &&
                           width == 4 && (pos == 0 || pos == 1)) {
                    int32_t idxci;
                    if (m->in1 != WIRE_NONE && !x86_const32(m->in1, &idxci)) break;
                    uint16_t other = pos == 0 ? n->in1 : n->in0;
                    int32_t other_const_v;
                    bool other_const = x86_const32(other, &other_const_v);
                    bool pos_ok = pos == 1 || (n->op != OP_SUB);
                    if (pos_ok && !other_const && !s_mem_fold[other]) ok = true;
                }
                /* mem_ld_address() does not handle s_abs_fold bases; only
                 * OP_CALL_IND consumes them via abs_mem_info(). */
                if (ok && n->op != OP_CALL_IND && m->in0 != WIRE_NONE && s_abs_fold[m->in0])
                    ok = false;
                if (ok) s_mem_fold[w] = 1;
            }
            if (m->op != OP_CONST || (m->flags & FLAG_FLOAT)) continue;
            int32_t cimm;
            if (!x86_const32(w, &cimm) || !x86_const_use_foldable(n, pos))
                s_const_fold[w] = 0;
        }
    }
}

static void mem_ld_address(const Node *mn, uint32_t excl_a, uint32_t excl_b,
                           uint32_t *base_out, int *idx_out, int32_t *disp_out,
                           uint8_t *scale_out) {
    uint32_t base;
    int32_t d = mn->imm;
    bool folded = mn->in0 != WIRE_NONE &&
                  g_cf.nodes[mn->in0].op == OP_STACK_ADDR && s_stack_fold[mn->in0];
    if (folded) {
        base = X_EBP;
        d += local_disp((uint32_t)g_cf.nodes[mn->in0].imm);
    } else {
        base = load_int_ex(mn->in0, excl_a, excl_b, 8);
    }
    int idx = -1;
    uint8_t sc = MEM_AUX_SCALE(mn->aux);
    if (!fold_const_index(mn->in1, sc, &d) && mn->in1 != WIRE_NONE)
        idx = (int)load_int_ex(mn->in1, base, excl_a, 8);
    *base_out = base;
    *idx_out = idx;
    *disp_out = d;
    *scale_out = sc;
}

static void load_extended(uint16_t wire) {
    unsigned src = load_int_op(wire, X_EAX);
    p_addr(src, -1); eb(0xdb); modrm_mem(5, src, -1, 0, 0); /* fldt */
}

static void store_extended(unsigned dst) {
    p_addr(dst, -1); eb(0xdb); modrm_mem(7, dst, -1, 0, 0); /* fstpt */
    p_addr(dst, -1); p_op16(); eb(0xc7); modrm_mem(0, dst, -1, 0, 10); e16(0);
}

/* Exact powers of two as binary32 constants, consumed directly from esp. */
static void x87_bias(unsigned exponent, unsigned operation) {
    p_op32(); eb(0x68); e32((127u + exponent) << 23);
    p_addr(X_ESP, -1); eb(0xd8); modrm_mem(operation, X_ESP, -1, 0, 0);
    p_op32(); eb(0x83); eb(0xc4); eb(4);
}

static void emit_extended(const Node *n) {
    switch (n->aux) {
    case X87_ADD: case X87_SUB: case X87_MUL: case X87_DIV: {
        static const uint8_t pop[] = {0xc1, 0xe9, 0xc9, 0xf9};
        load_extended(n->in0);
        load_extended(n->in1);
        eb(0xde); eb(pop[n->aux - X87_ADD]);
        break;
    }
    case X87_NEG:
        load_extended(n->in0);
        eb(0xd9); eb(0xe0);
        break;
    case X87_TRUTH: case X87_CMP_EQ: case X87_CMP_NE:
    case X87_CMP_LT: case X87_CMP_LE: case X87_CMP_GT: case X87_CMP_GE: {
        static const uint8_t cond[] = {4, 5, 2, 6, 7, 3};
        unsigned cc = n->aux == X87_TRUTH ? CC_NE : n->aux - X87_CMP_EQ;
        if (n->aux == X87_TRUTH) { eb(0xd9); eb(0xee); } /* fldz */
        else load_extended(n->in1);
        load_extended(n->in0);
        eb(0xda); eb(0xe9); /* fucompp */
        eb(0xdf); eb(0xe0); eb(0x9e); /* fnstsw ax; sahf */
        setcc_r8(cond[cc], X_ECX);
        if (cc == CC_NE || cc == CC_EQ || cc == CC_LT || cc == CC_LE) {
            setcc_r8(cc == CC_NE ? 10 : 11, X_EDX);
            eb(cc == CC_NE ? 0x08 : 0x20); modrm_rr(X_EDX, X_ECX);
        }
        p_op32(); eb(0x0f); eb(0xb6); modrm_rr(X_EAX, X_ECX);
        store_int_dst(n, X_EAX);
        return;
    }
    case X87_FROM_F32: case X87_FROM_F64:
        fp_load(fp_disp(&g_cf.nodes[n->in0]), n->aux == X87_FROM_F32);
        break;
    case X87_TO_F32: case X87_TO_F64:
        if (n->reg == REG_NONE) return;
        load_extended(n->in0);
        fp_store(dst_fp_disp(n), n->aux == X87_TO_F32);
        return;
    case X87_FROM_I64: case X87_FROM_U64: {
        unsigned src = load_int_op(n->in0, X_EAX);
        p_addr(src, -1); eb(0xdf); modrm_mem(5, src, -1, 0, 0); /* fildq */
        if (n->aux == X87_FROM_U64) {
            p_addr(src, -1); p_op32(); eb(0x83); modrm_mem(7, src, -1, 0, 4); eb(0);
            uint32_t positive = short_jcc(9);
            x87_bias(64, 0);
            patch_short(positive);
        }
        break;
    }
    case X87_TO_I64: case X87_TO_U64: {
        load_extended(n->in0);
        unsigned dst = load_int_op(n->in2, X_ECX);
        /* Truncate before rebiasing unsigned values into the signed range. */
        p_op32(); eb(0x83); eb(0xec); eb(4);
        p_addr(X_ESP, -1); eb(0xd9); modrm_mem(7, X_ESP, -1, 0, 0);
        mov_rm(X_EAX, X_ESP, -1, 0, 0);
        p_op16(); eb(0x0d); e16(0x0c00);
        p_addr(X_ESP, -1); p_op16(); eb(0x89); modrm_mem(X_EAX, X_ESP, -1, 0, 2);
        p_addr(X_ESP, -1); eb(0xd9); modrm_mem(5, X_ESP, -1, 0, 2);
        if (n->aux == X87_TO_U64) {
            eb(0xd9); eb(0xfc); /* frndint */
            x87_bias(63, 4);
        }
        p_addr(dst, -1); eb(0xdf); modrm_mem(7, dst, -1, 0, 0); /* fistpq */
        p_addr(X_ESP, -1); eb(0xd9); modrm_mem(5, X_ESP, -1, 0, 0);
        p_op32(); eb(0x83); eb(0xc4); eb(4);
        if (n->aux == X87_TO_U64) {
            p_addr(dst, -1); p_op32(); eb(0x81); modrm_mem(6, dst, -1, 0, 4); e32(0x80000000u);
        }
        store_int_dst(n, dst);
        return;
    }
    default: cf_die(0, "IA-32: unknown x87 operation");
    }
    unsigned dst = load_int_op(n->in2, X_ECX);
    store_extended(dst);
    store_int_dst(n, dst);
}

static void emit_ret_epilogue(void) {
    if (!s_shared_epi || !s_epi_emitted) {
        if (s_shared_epi && !s_epi_emitted) {
            s_epi_off = s_off;
            s_epi_emitted = true;
        }
        emit_epilogue();
        return;
    }
    uint32_t start = s_off;
    uint32_t target = s_epi_off | X86_BR_OFF_TARGET;
    int32_t rel8 = (int32_t)s_epi_off - (int32_t)(s_off + 2);
    if (rel8 >= -128 && rel8 <= 127) {
        eb(0xEB); eb((uint8_t)(int8_t)rel8);
        if (s_use_rel16) x86_br_record(start, target, 0, 0, 2);
        return;
    }
    if (s_code16) {
        int32_t rel16 = (int32_t)s_epi_off - (int32_t)(s_off + 3);
        if (rel16 >= -32768 && rel16 <= 32767) {
            eb(0xE9); e16((uint16_t)(int16_t)rel16);
            if (s_use_rel16) x86_br_record(start, target, 0, 0, 3);
            return;
        }
        p_op32();
    }
    eb(0xE9);
    e32((uint32_t)((int32_t)s_epi_off - (int32_t)(s_off + 4)));
    if (s_use_rel16) x86_br_record(start, target, 0, 0, 6);
}

static void emit_core_code(IPCore *core) {
    s_cur_slots = core->slots;
    compute_const_fold(core);
    int live_rets = 0;
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (!(kn->flags & FLAG_DEAD) && kn->op == OP_RET) live_rets++;
    }
    s_shared_epi = live_rets > 1;
    s_epi_emitted = false;
    s_epi_off = 0;
    /* 16-bit near branches shrink jumps by three bytes in -m16 mode.  Large
     * generated functions (which could exceed the +/-32 KiB rel16 range) keep
     * the rel32 encoding. */
    s_use_rel16 = s_code16 && (core->end_node - core->start_node) < 1200u;
    emit_prologue(core);
    core->body_offset = s_off;

    uint32_t reg_busy_until[8] = {0};
    uint32_t slot_min[MAX_LOCALS], slot_max[MAX_LOCALS];
    for (uint16_t s = 0; s < core->num_locals; s++) {
        slot_min[s] = UINT32_MAX; slot_max[s] = 0;
        if (s < core->num_params && is_gpr(core->slots[s].phys))
            slot_min[s] = core->start_node;
    }
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (kn->op == OP_FFLOP_RD || kn->op == OP_FFLOP_WR) {
            int sl = kn->imm;
            if (sl >= 0 && sl < core->num_locals && is_gpr(core->slots[sl].phys)) {
                if (k < slot_min[sl]) slot_min[sl] = k;
                if (k > slot_max[sl]) slot_max[sl] = k;
            }
        }
    }
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        s_cur_node = i;
        s_busy_mask = 0;
        for (int r = 0; r < 8; r++)
            if (reg_busy_until[r] > i) s_busy_mask |= (1u << r);
        for (uint16_t s = 0; s < core->num_locals; s++) {
            uint8_t p = core->slots[s].phys;
            if (is_gpr(p) && slot_min[s] <= i && i <= slot_max[s])
                s_busy_mask |= (1u << p);
        }
        if (n->flags & FLAG_DEAD) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint8_t op = n->op;
        if ((n->flags & FLAG_FLOAT) && op != OP_ARG && !x86_handles_fp(op))
            cf_die(0, "IA-32: floating point op %s is not implemented yet (core=%s node=%u)",
                   cf_op_name(op), core->name, i);

        switch (op) {
        case OP_NOP: break;

        case OP_CONST: {
            if (n->flags & FLAG_FLOAT) {
                int32_t d = fp_disp(n);
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                if (node_f32(n)) {
                    p_addr(X_EBP, -1); p_op32(); eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d); e32((uint32_t)bits);
                } else {
                    p_addr(X_EBP, -1); p_op32(); eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d);     e32((uint32_t)bits);
                    p_addr(X_EBP, -1); p_op32(); eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d + 4); e32((uint32_t)(bits >> 32));
                }
                break;
            }
            /* A folded constant is embedded in each use's instruction; a
             * spilled constant is rematerialized by load_int_op(). */
            if (s_const_fold[i] || n->reg == REG_SPILLED || n->reg == REG_NONE) break;
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_ri((uint8_t)rd, (uint32_t)g_cf.consts[n->imm]);
            store_int_dst(n, rd);
            break;
        }
        case OP_COPY: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }

        case OP_ADD: case OP_SUB: case OP_AND: case OP_OR: case OP_XOR: case OP_MUL: {
            int32_t cimm;
            bool commutative = op != OP_SUB;
            uint16_t var_w = n->in0;
            if (op != OP_MUL && x86_const32(n->in1, &cimm)) {
                /* op $imm, rd */
                uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
                uint32_t a = load_int_op(var_w, rd);
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                unsigned idx = op == OP_ADD ? 0u : op == OP_OR ? 1u : op == OP_AND ? 4u :
                               op == OP_SUB ? 5u : op == OP_XOR ? 6u : 0u;
                alu_ri(idx, (uint8_t)rd, cimm);
                store_int_dst(n, rd);
                break;
            }
            if (commutative && x86_const32(n->in0, &cimm)) {
                uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
                uint32_t a = load_int_op(n->in1, rd);
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                unsigned idx = op == OP_ADD ? 0u : op == OP_OR ? 1u : op == OP_AND ? 4u : 6u;
                alu_ri(idx, (uint8_t)rd, cimm);
                store_int_dst(n, rd);
                break;
            }
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            unsigned idx = op == OP_ADD ? 0u : op == OP_OR ? 1u : op == OP_AND ? 4u :
                           op == OP_SUB ? 5u : op == OP_XOR ? 6u : 0u;
            bool ldm0 = n->in0 != WIRE_NONE && s_mem_fold[n->in0];
            bool ldm1 = n->in1 != WIRE_NONE && s_mem_fold[n->in1];
            if (ldm0 || ldm1) {
                const Node *mn = &g_cf.nodes[ldm0 ? n->in0 : n->in1];
                uint16_t other = ldm0 ? n->in1 : n->in0;
                uint32_t a = load_int_op(other, rd);
                uint32_t base; int idxD; int32_t d; uint8_t sc;
                mem_ld_address(mn, rd, a, &base, &idxD, &d, &sc);
                if ((int)base == (int)rd && rd != a) {
                    uint32_t t = pick_scratch(rd, a, 8);
                    mov_rr((uint8_t)t, (uint8_t)rd);
                    base = t;
                }
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                if (op == OP_MUL) imul_rm((uint8_t)rd, (int)base, idxD, sc, d);
                else if (ldm0 && op != OP_SUB)
                    alu_rm(idx, (uint8_t)rd, (int)base, idxD, sc, d);
                else
                    alu_rm(idx, (uint8_t)rd, (int)base, idxD, sc, d);
                store_int_dst(n, rd);
                break;
            }
            /* Fold a memory-operand right operand (or left one for
             * commutative ops) into the ALU instruction instead of loading. */
            int32_t md0 = 0, md1 = 0;
            bool m0 = x86_mem_operand(n->in0, &md0);
            bool m1 = x86_mem_operand(n->in1, &md1);
            if (op != OP_SUB && m0 && !m1) {
                uint32_t b = load_int_op(n->in1, rd);
                if (rd != b) mov_rr((uint8_t)rd, (uint8_t)b);
                if (op == OP_MUL) imul_rm((uint8_t)rd, X_EBP, -1, 0, md0);
                else alu_rm(idx, (uint8_t)rd, X_EBP, -1, 0, md0);
            } else if (m1) {
                uint32_t a = load_int_op(n->in0, rd);
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                if (op == OP_MUL) imul_rm((uint8_t)rd, X_EBP, -1, 0, md1);
                else alu_rm(idx, (uint8_t)rd, X_EBP, -1, 0, md1);
            } else {
                uint32_t a = load_int_op(n->in0, rd);
                uint32_t b = load_int_ex(n->in1, rd, a, 8);
                if (op == OP_MUL) {
                    if (rd == b && rd != a) { uint32_t t = a; a = b; b = t; }
                    if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                    imul_rr((uint8_t)rd, (uint8_t)b);
                } else if (op == OP_SUB && rd == b && rd != a) {
                    /* rd = a - rd: negate rd then add a. */
                    p_op32(); eb(0xF7); modrm_rr(3, (uint8_t)rd); /* neg rd */
                    alu_rr(0, (uint8_t)rd, (uint8_t)a);
                } else if (rd == b && rd != a) {
                    /* Commutative: rd already holds one operand. */
                    alu_rr(idx, (uint8_t)rd, (uint8_t)a);
                } else {
                    if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                    alu_rr(idx, (uint8_t)rd, (uint8_t)b);
                }
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
            /* Fixed registers: dividend in edx:eax, divisor in ecx.
             * ecx/edx are never live homes, and the divisor is staged before
             * eax is touched, so the only value that needs saving is eax. */
            push_r(X_EAX);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            if (op == OP_SDIV || op == OP_SMOD) { p_op32(); eb(0x99); p_op32(); eb(0xF7); modrm_rr(7, X_ECX); }
            else { p_op32(); eb(0x31); modrm_rr(X_EDX, X_EDX); p_op32(); eb(0xF7); modrm_rr(6, X_ECX); }
            uint32_t res = (op == OP_SDIV || op == OP_UDIV) ? X_EAX : X_EDX;
            mov_rr(X_ECX, (uint8_t)res);
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_SHL: case OP_ASR: case OP_LSR: {
            push_r(X_EAX);
            uint32_t amt = load_int_op(n->in1, X_ECX);
            if (amt != X_ECX) mov_rr(X_ECX, (uint8_t)amt);
            uint32_t v = load_int_op(n->in0, X_EAX);
            if (v != X_EAX) mov_rr(X_EAX, (uint8_t)v);
            p_op32(); eb(0xD3); modrm_rr(op == OP_SHL ? 4u : op == OP_LSR ? 5u : 7u, X_EAX);
            mov_rr(X_ECX, X_EAX);
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            unsigned cnt = n->aux & 31u;
            /* Shift destroys its operand.  When the input is a live home in a
             * different register, shifting it in place would corrupt that
             * variable's home (a loop whose counter is shifted for indexing
             * then re-read from its register: `bitmap[f>>5]` followed by
             * `f++` spun forever).  Copy first, then shift the destination. */
            if (rd != rs) { mov_rr((uint8_t)rd, (uint8_t)rs); rs = rd; }
            if (cnt) { p_op32(); eb(0xC1); modrm_rr(op == OP_SHL_IMM ? 4u : op == OP_LSR_IMM ? 5u : 7u, (uint8_t)rs);
                       eb((uint8_t)cnt); }
            store_int_dst(n, rd);
            break;
        }

        case OP_ADD_IMM: case OP_SUB_IMM: case OP_AND_IMM: {
            if (s_rmw_op[i]) break;
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            unsigned idx = op == OP_ADD_IMM ? 0u : op == OP_SUB_IMM ? 5u : 4u;
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            /* AND_IMM keeps its mask in the constant pool; the arithmetic
             * immediate ops carry the value in `imm` directly. */
            int32_t imm = op == OP_AND_IMM ? (int32_t)g_cf.consts[n->imm] : n->imm;
            alu_ri(idx, (uint8_t)rd, imm);
            store_int_dst(n, rd);
            break;
        }

        case OP_NEG: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            p_op32(); eb(0xF7); modrm_rr(3, (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_BITNOT: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            p_op32(); eb(0xF7); modrm_rr(2, (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_ABS: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            /* Branchless in two regs; the branch form needs only rd and is
             * smaller anyway (absent from the hot path only when negative). */
            test_rr((uint8_t)rd, (uint8_t)rd);
            uint32_t at = short_jcc(0x9); /* jns done */
            p_op32(); eb(0xF7); modrm_rr(3, (uint8_t)rd); /* neg rd */
            patch_short(at);
            store_int_dst(n, rd);
            break;
        }
        case OP_CLZ: {
            /* bsr gives the index of the highest set bit; the IR contract is
             * the 64-bit leading-zero count (64 if 0), so on a 32-bit word
             * the answer is 63 - bsr, or 64 when the value is zero. */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            p_op32(); eb(0x0F); eb(0xBD); modrm_rr((uint8_t)rd, (uint8_t)rd); /* bsr rd, rd */
            uint32_t at = short_jcc(0x5);                          /* jnz found */
            mov_ri((uint8_t)rd, 0xFFFFFFFFu);                      /* 63 - (-1) = 64 */
            patch_short(at);
            p_op32(); eb(0xF7); modrm_rr(3, (uint8_t)rd);          /* neg rd */
            alu_ri(0, (uint8_t)rd, 63);                            /* rd = 63 - old */
            store_int_dst(n, rd);
            break;
        }
        case OP_CTZ: {
            /* bsf gives the index of the lowest set bit; the IR contract is
             * the 64-bit trailing-zero count (64 if 0). */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            p_op32(); eb(0x0F); eb(0xBC); modrm_rr((uint8_t)rd, (uint8_t)rd); /* bsf rd, rd */
            uint32_t at = short_jcc(0x5);                          /* jnz found */
            mov_ri((uint8_t)rd, 64);
            patch_short(at);
            store_int_dst(n, rd);
            break;
        }
        case OP_POPCNT: {
            /* Baseline IA-32 has no popcnt instruction: SWAR, needing only
             * the destination register plus one emitter scratch. */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t x = load_int_op(n->in0, rd);
            if (rd != x) mov_rr((uint8_t)rd, (uint8_t)x);
            uint32_t t = pick_scratch(rd, 8, 8);
            /* x -= (x >> 1) & 0x55555555 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            p_op32(); eb(0xC1); modrm_rr(5, (uint8_t)t); eb(1);          /* shr t, 1 */
            alu_ri(4, (uint8_t)t, (int32_t)0x55555555u);       /* and t, 0x55555555 */
            alu_rr(5, (uint8_t)rd, (uint8_t)t);                /* sub rd, t */
            /* x = (x & 0x33333333) + ((x >> 2) & 0x33333333) */
            mov_rr((uint8_t)t, (uint8_t)rd);
            p_op32(); eb(0xC1); modrm_rr(5, (uint8_t)t); eb(2);          /* shr t, 2 */
            alu_ri(4, (uint8_t)t, (int32_t)0x33333333u);
            alu_ri(4, (uint8_t)rd, (int32_t)0x33333333u);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);                /* add rd, t */
            /* x = (x + (x >> 4)) & 0x0F0F0F0F */
            mov_rr((uint8_t)t, (uint8_t)rd);
            p_op32(); eb(0xC1); modrm_rr(5, (uint8_t)t); eb(4);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            alu_ri(4, (uint8_t)rd, (int32_t)0x0F0F0F0Fu);
            /* x += x >> 8 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            p_op32(); eb(0xC1); modrm_rr(5, (uint8_t)t); eb(8);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            /* x += x >> 16 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            p_op32(); eb(0xC1); modrm_rr(5, (uint8_t)t); eb(16);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            alu_ri(4, (uint8_t)rd, 63);                        /* x &= 63 */
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTB: case OP_SXTH: case OP_UXTB: case OP_UXTH: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            bool sgn = op == OP_SXTB || op == OP_SXTH;
            bool byte = op == OP_SXTB || op == OP_UXTB;
            int32_t md = 0;
            if (x86_mem_operand(n->in0, &md)) {
                p_op32(); eb(0x0F);
                eb((uint8_t)(byte ? (sgn ? 0xBE : 0xB6) : (sgn ? 0xBF : 0xB7)));
                modrm_mem((uint8_t)rd, X_EBP, -1, 0, md);
                store_int_dst(n, rd);
                break;
            }
            uint32_t rs = load_int_op(n->in0, rd);
            /* In 32-bit encodings the byte forms of registers 4..7 are
             * AH/CH/DH/BH, not the low bytes of ESP/EBP/ESI/EDI.  A char in
             * esi/edi must be copied to a legacy byte register first. */
            if (byte && rs > X_EBX) {
                uint32_t t = pick_scratch(rd, 8, 8);
                mov_rr((uint8_t)t, (uint8_t)rs);
                rs = t;
            }
            p_op32(); eb(0x0F); eb((uint8_t)(byte ? (sgn ? 0xBE : 0xB6) : (sgn ? 0xBF : 0xB7)));
            modrm_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTW: case OP_UXTW: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_LNOT: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, rd);
            /* Zeroing must not touch the flags that `test` sets below: `xor`
             * would clear ZF and CF and make sete/setne meaningless. */
            test_rr((uint8_t)rs, (uint8_t)rs);
            setcc_to_gpr(0x4, (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }

        case OP_CMP: case OP_CMP_IMM: {
            int32_t cimm, md0 = 0, md1 = 0;
            bool m0 = x86_mem_operand(n->in0, &md0);
            bool m1 = x86_mem_operand(n->in1, &md1);
            if (op == OP_CMP_IMM) {
                if (m0)
                    alu_rm_imm(7, X_EBP, -1, 0, md0, n->imm);
                else {
                    uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                    alu_ri(7, (uint8_t)a, n->imm);
                }
            } else if (x86_const32(n->in1, &cimm)) {
                if (m0)
                    alu_rm_imm(7, X_EBP, -1, 0, md0, cimm);
                else {
                    uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                    alu_ri(7, (uint8_t)a, cimm);
                }
            } else if (m0 && m1) {
                uint32_t b = load_int_ex(n->in1, 8, 8, 8);
                alu_mr(7, (uint8_t)b, X_EBP, -1, 0, md0);
            } else if (m0) {
                uint32_t b = load_int_ex(n->in1, 8, 8, 8);
                alu_mr(7, (uint8_t)b, X_EBP, -1, 0, md0);
            } else if (m1) {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                alu_rm(7, (uint8_t)a, X_EBP, -1, 0, md1);
            } else {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                uint32_t b = load_int_ex(n->in1, a, 8, 8);
                alu_rr(7, (uint8_t)a, (uint8_t)b);
            }
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            setcc_to_gpr(x86_cc(n->aux), (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }


        case OP_FMIN: case OP_FMAX: {
            bool f32 = node_f32(n);
            /* FCOM, FNSTSW, SAHF: select the second operand on unordered
             * and equal comparisons, matching the original conditional. */
            fp_load(fp_disp(&g_cf.nodes[n->in1]), f32);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            eb(0xd8); eb(0xd1);
            eb(0xdf); eb(0xe0); eb(0x9e);
            eb(0x7a); eb(2); /* jp second */
            eb(op == OP_FMIN ? 0x72 : 0x77); eb(4);
            eb(0xdd); eb(0xd8); /* fstp st(0) */
            eb(0xeb); eb(2);
            eb(0xdd); eb(0xd9); /* fstp st(1) */
            int32_t dst = dst_fp_disp(n);
            if (dst != INT32_MIN) fp_store(dst, f32);
            else { eb(0xdd); eb(0xd8); }
            break;
        }
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
            bool f32 = node_f32(n);
            uint8_t sub = op == OP_FADD ? 0 : op == OP_FMUL ? 1 : op == OP_FSUB ? 4 : 6;
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            fp_arith(sub, fp_disp(&g_cf.nodes[n->in1]), f32);
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_DSP_FMADD: case OP_DSP_FMSUB: {
            bool f32 = node_f32(n);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            fp_arith(1, fp_disp(&g_cf.nodes[n->in1]), f32);        /* fmul */
            if (op == OP_DSP_FMADD) {
                fp_arith(0, fp_disp(&g_cf.nodes[n->in2]), f32);    /* fadd */
            } else {
                fp_load(fp_disp(&g_cf.nodes[n->in2]), f32);        /* st0 = c, st1 = a*b */
                eb(0xDE); eb(0xE1);                                /* fsubrp st(1), st */
            }
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_MUX: {
            if (n->flags & FLAG_FLOAT) {
            bool f32 = node_f32(n);
            uint32_t cond = load_int_ex(n->in2, 8, 8, 8);
            uint32_t cslot = pick_scratch(cond, 8, 8);
            (void)cslot;
            int32_t dst = dst_fp_disp(n);
            int32_t srct = fp_disp(&g_cf.nodes[n->in0]);
            int32_t srcf = fp_disp(&g_cf.nodes[n->in1]);
            test_rr((uint8_t)cond, (uint8_t)cond);
            uint32_t at = short_jcc(0x4); /* jz take-false */
            if (dst != INT32_MIN) {
                mov_rm(X_EAX, X_EBP, -1, 0, srct);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                if (!f32) {
                    mov_rm(X_EAX, X_EBP, -1, 0, srct + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
            }
            uint32_t done = short_jmp();
            patch_short(at);
            if (dst != INT32_MIN) {
                mov_rm(X_EAX, X_EBP, -1, 0, srcf);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                if (!f32) {
                    mov_rm(X_EAX, X_EBP, -1, 0, srcf + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
            }
            patch_short(done);
            break;
            }
            /* (in2 ? in0 : in1).  Branch on the condition and load only the
             * selected arm into the destination; this needs one scratch
             * register rather than keeping three values live at once. */
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            const Node *cn = &g_cf.nodes[n->in2];
            int32_t ci;
            bool cconst = !is_gpr(cn->reg) && x86_const32(n->in2, &ci);
            if (cconst) {
                load_into(ci ? n->in0 : n->in1, rd);
                store_int_dst(n, rd);
                break;
            }
            if (x86_is_spill(n->in2))
                alu_rm_imm(7, X_EBP, -1, 0, spill_disp(cn->next), 0); /* cmp c, 0 */
            else {
                uint32_t c = load_int_op(n->in2, rd);
                test_rr((uint8_t)c, (uint8_t)c);
            }
            uint32_t jtrue = short_jcc(0x5); /* jnz -> in0 */
            load_into(n->in1, rd);
            uint32_t jdone = short_jmp();
            patch_short(jtrue);
            load_into(n->in0, rd);
            patch_short(jdone);
            store_int_dst(n, rd);
            break;
        }
        case OP_FNEG: case OP_FABS: case OP_FSQRT: {
            bool f32 = node_f32(n);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            eb(0xD9);
            eb(op == OP_FNEG ? 0xE0 : op == OP_FABS ? 0xE1 : 0xFA);
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_BR_FCMP: {
            /* Compare, materialise the boolean, then branch on it. */
            bool f32 = node_f32(n);
            push_r(X_EAX);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            x87_mem(f32 ? 0xD8 : 0xDC, 3, fp_disp(&g_cf.nodes[n->in1]));
            eb(0xDF); eb(0xE0); eb(0x9E);
            switch (n->aux) {
            case CC_EQ:
                eb(0x0F); eb(0x94); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_NE:
                eb(0x0F); eb(0x95); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9A); modrm_rr(0, X_EDX);
                eb(0x08); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_LT:
                eb(0x0F); eb(0x92); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_LE:
                eb(0x0F); eb(0x96); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_GT: eb(0x0F); eb(0x97); modrm_rr(0, X_EAX); break;
            case CC_GE: eb(0x0F); eb(0x93); modrm_rr(0, X_EAX); break;
            default: cf_die(0, "IA-32: bad FP condition %u", n->aux);
            }
            p_op32(); eb(0x0F); eb(0xB6); modrm_rr(X_ECX, X_EAX);  /* movzx ecx, al */
            pop_r(X_EAX);
            test_rr(X_ECX, X_ECX);
            jcc_rel32(0x5, (uint32_t)n->imm);            /* jnz target */
            break;
        }
        case OP_FCMP: {
            bool f32 = node_f32(n);
            uint32_t rd = dst_int_reg(n, X_EAX);
            push_r(X_EAX);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            x87_mem(f32 ? 0xD8 : 0xDC, 3, fp_disp(&g_cf.nodes[n->in1])); /* fcomp */
            eb(0xDF); eb(0xE0); /* fnstsw ax */
            eb(0x9E);           /* sahf */
            switch (n->aux) {
            case CC_EQ:
                eb(0x0F); eb(0x94); modrm_rr(0, X_ECX); /* sete cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);       /* and cl, dl */
                break;
            case CC_NE:
                eb(0x0F); eb(0x95); modrm_rr(0, X_ECX); /* setne cl */
                eb(0x0F); eb(0x9A); modrm_rr(0, X_EDX); /* setp dl */
                eb(0x08); modrm_rr(X_EDX, X_ECX);       /* or cl, dl */
                break;
            case CC_LT:
                eb(0x0F); eb(0x92); modrm_rr(0, X_ECX); /* setb cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);
                break;
            case CC_LE:
                eb(0x0F); eb(0x96); modrm_rr(0, X_ECX); /* setbe cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);
                break;
            case CC_GT:
                eb(0x0F); eb(0x97); modrm_rr(0, X_ECX); /* seta cl */
                break;
            case CC_GE:
                eb(0x0F); eb(0x93); modrm_rr(0, X_ECX); /* setae cl */
                break;
            default: cf_die(0, "IA-32: bad FP condition %u", n->aux);
            }
            pop_r(X_EAX); /* A spilled comparison uses eax for its result. */
            p_op32(); eb(0x0F); eb(0xB6); modrm_rr((uint8_t)rd, X_ECX); /* movzx rd, cl */
            store_int_dst(n, rd);
            break;
        }
        case OP_F32_TO_F64: case OP_F64_TO_F32: {
            int32_t src = fp_disp(&g_cf.nodes[n->in0]);
            int32_t dst = dst_fp_disp(n);
            bool to_f32 = op == OP_F64_TO_F32;
            if (dst == INT32_MIN) { x87_mem(to_f32 ? 0xDD : 0xD9, 0, src); eb(0xDD); eb(0xD8); break; }
            x87_mem(to_f32 ? 0xDD : 0xD9, 0, src); /* fld */
            x87_mem(to_f32 ? 0xD9 : 0xDD, 3, dst); /* fstp */
            break;
        }
        case OP_ITOF: case OP_UTOF: {
            bool f32 = node_f32(n);
            uint32_t r = load_int_op(n->in0, X_EAX);
            if (op == OP_ITOF) {
                push_r((uint8_t)r);
                p_addr(X_ESP, -1); eb(0xDB); modrm_mem(0, X_ESP, -1, 0, 0); /* fild dword [esp] */
                p_op32(); eb(0x83); eb(0xC4); eb(4);
            } else {
                p_op32(); eb(0x6A); eb(0);                /* push 0 (high word) */
                push_r((uint8_t)r);
                p_addr(X_ESP, -1); eb(0xDF); modrm_mem(5, X_ESP, -1, 0, 0);  /* fild qword [esp] */
                p_op32(); eb(0x83); eb(0xC4); eb(8);
            }
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            else { eb(0xDD); eb(0xD8); }                  /* fstp st(0) */
            break;
        }
        case OP_FTOI: case OP_FTOU: {
            /* C casts truncate; x87 rounds by default, so switch the control
             * word to round-toward-zero around the store. */
            bool f32 = node_f32(n);
            int32_t src = fp_disp(&g_cf.nodes[n->in0]);
            push_r(X_EAX);
            p_op32(); eb(0x83); eb(0xEC); eb(12);             /* sub esp, 12 */
            p_addr(X_ESP, -1); eb(0xD9); modrm_mem(7, X_ESP, -1, 0, 4);          /* fnstcw [esp+4] */
            p_addr(X_ESP, -1); p_op16(); eb(0x8B); modrm_mem(0, X_ESP, -1, 0, 4);/* mov ax, [esp+4] */
            p_op16(); eb(0x0D); e16(0x0C00);                  /* or ax, 0x0C00 */
            p_addr(X_ESP, -1); p_op16(); eb(0x89); modrm_mem(0, X_ESP, -1, 0, 0);/* mov [esp], ax */
            p_addr(X_ESP, -1); eb(0xD9); modrm_mem(5, X_ESP, -1, 0, 0);          /* fldcw [esp] */
            x87_mem(f32 ? 0xD9 : 0xDD, 0, src);   /* fld */
            if (op == OP_FTOI) { p_addr(X_ESP, -1); eb(0xDB); modrm_mem(3, X_ESP, -1, 0, 8); } /* fistp dword */
            else               { p_addr(X_ESP, -1); eb(0xDF); modrm_mem(7, X_ESP, -1, 0, 8); } /* fistp qword */
            p_addr(X_ESP, -1); eb(0xD9); modrm_mem(5, X_ESP, -1, 0, 4);          /* fldcw [esp+4] */
            p_addr(X_ESP, -1); p_op32(); eb(0x8B); modrm_mem(X_ECX, X_ESP, -1, 0, 8);      /* mov ecx, [esp+8] */
            p_op32(); eb(0x83); eb(0xC4); eb(12);             /* add esp, 12 */
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_FFLOP_RD: {
            if (s_flop_fold[i]) break;
            int slot = n->imm;
            if (n->flags & FLAG_FLOAT) {
                int32_t src = extra_disp(core->slots[slot].spill_idx);
                int32_t dst = dst_fp_disp(n);
                if (dst != INT32_MIN) {
                    mov_rm(X_EAX, X_EBP, -1, 0, src);
                    mov_mr(X_EBP, -1, 0, dst, X_EAX);
                    mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
                break;
            }
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint8_t phys = core->slots[slot].phys;
            if (!(n->flags & FLAG_PINNED)) {
                if (is_gpr(phys)) {
                    if (rd != phys) mov_rr((uint8_t)rd, phys);
                } else if (phys == REG_SPILLED) {
                    mov_rm((uint8_t)rd, X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx));
                }
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            if (s_selfcopy_wr[i]) break;
            if (s_rmw_wr[i]) {
                uint32_t opi = n->in0;
                const Node *on = &g_cf.nodes[opi];
                const Node *rdn = &g_cf.nodes[on->in0];
                (void)rdn;
                int32_t imm = on->op == OP_AND_IMM
                            ? (int32_t)g_cf.consts[on->imm] : on->imm;
                unsigned idx = on->op == OP_ADD_IMM ? 0u :
                               on->op == OP_SUB_IMM ? 5u : 4u;
                uint8_t phys = core->slots[slot].phys;
                if (phys == REG_SPILLED)
                    alu_rm_imm(idx, X_EBP, -1, 0,
                               extra_disp(core->slots[slot].spill_idx), imm);
                else if (is_gpr(phys))
                    alu_ri(idx, phys, imm);
                break;
            }
            if (n->flags & FLAG_FLOAT) {
                int32_t src = fp_disp(&g_cf.nodes[n->in0]);
                int32_t dst = extra_disp(core->slots[slot].spill_idx);
                mov_rm(X_EAX, X_EBP, -1, 0, src);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
                mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                break;
            }
            uint8_t phys = core->slots[slot].phys;
            int32_t cimm;
            const Node *src = &g_cf.nodes[n->in0];
            if (x86_const32(n->in0, &cimm) &&
                (!is_gpr(src->reg) || s_const_fold[n->in0])) {
                if (phys == REG_SPILLED)
                    mov_mi(X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx), (uint32_t)cimm);
                else if (is_gpr(phys))
                    mov_ri(phys, (uint32_t)cimm);
                break;
            }
            uint32_t rs = load_int_op(n->in0, X_EAX);
            if (is_gpr(phys)) {
                if (rs != phys) mov_rr(phys, (uint8_t)rs);
            } else if (phys == REG_SPILLED) {
                mov_mr(X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx), (uint8_t)rs);
            }
            break;
        }

        case OP_ALLOCA: {
            uint32_t size = load_int_op(n->in0, X_EAX);
            if (size != X_EAX) mov_rr(X_EAX, size);
            p_op32(); eb(0x83); eb(0xc0); eb(15);   /* add eax,15 */
            p_op32(); eb(0x83); eb(0xe0); eb(0xf0); /* and eax,-16 */
            p_op32(); eb(0x29); eb(0xc4);           /* sub esp,eax */
            store_int_dst(n, X_ESP);
            break;
        }
        case OP_STACK_ADDR: {
            if (s_stack_fold[i]) break;
            uint32_t rd = dst_int_reg(n, X_EAX);
            p_addr(X_EBP, -1); p_op32(); eb(0x8D); modrm_mem((uint8_t)rd, X_EBP, -1, 0, local_disp((uint32_t)n->imm));
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            if (s_abs_fold[i]) break;
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_fix32((uint8_t)rd, XF_ABS_DATA, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_TLS_ADDR: {
            if (n->aux) cf_die(0, "IA-32 hosted TLS: extern thread-local is not supported yet");
            if (cf_target_windows()) {
                if (!x86_object_mode()) cf_die(0, "IA-32 TLS requires a hosted image or object");
                uint32_t rd = dst_int_reg(n, X_EAX);
                eb(0x64); eb(0xA1); e32(0x2C);  /* mov eax, fs:[0x2c] */
                eb(0x8B); eb(0x0D); add_fixup(XF_TLS_INDEX, 0); /* mov ecx, [_tls_index] */
                eb(0x8B); eb(0x04); eb(0x88);   /* mov eax, [eax + ecx*4] */
                eb(0x05); add_fixup(XF_ABS_TLS, (uint32_t)n->imm); /* add eax, TLS offset */
                if (rd != X_EAX) mov_rr((uint8_t)rd, X_EAX);
                store_int_dst(n, rd);
                break;
            }
            if (!x86_object_mode()) cf_die(0, "IA-32 TLS requires a hosted image or object");
            uint32_t rd = dst_int_reg(n, X_EAX);
            if (g_cf.cli_flags & CLI_SHARED) {
                /* i386 ___tls_get_addr takes &tls_index in eax (regparm). */
                mov_fix32(X_EAX, XF_ABS_TLS, (uint32_t)n->imm);
                eb(0xE8);
                add_fixup(XF_EXTERN_REL32, cf_elf32_tls_resolver());
            } else {
                eb(0x65); eb(0xA1); e32(0);          /* mov eax, gs:[0] */
                mov_fix32(X_ECX, XF_ABS_TLS, (uint32_t)n->imm);
                p_addr(X_ECX, -1); eb(0x8B); modrm_mem(X_ECX, X_ECX, -1, 0, 0); /* mov ecx,[ecx] */
                alu_rr(0, X_EAX, X_ECX);             /* add eax, ecx */
            }
            if (rd != X_EAX) mov_rr((uint8_t)rd, X_EAX);
            store_int_dst(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_fix32((uint8_t)rd, XF_ABS_STRING, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            if (s_abs_fold[i]) break;
            uint32_t rd = dst_int_reg(n, X_EAX);
            if (n->aux == 1) {
                if (!x86_object_mode())
                    cf_die(0, "IA-32: external function addresses are not available in bare-metal images");
                mov_fix32((uint8_t)rd, XF_ABS_EXTERN, (uint32_t)n->imm);
            } else {
                mov_fix32((uint8_t)rd, XF_ABS_CORE, (uint32_t)n->imm);
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_MEM_LD: {
            if (s_mem_fold[i]) break;
            uint8_t kind = MEM_AUX_KIND(n->aux);
            if (kind == MEM_F32 || kind == MEM_F64) {
                bool f32 = kind == MEM_F32;
                uint32_t base;
                int idx;
                int32_t disp;
                uint8_t scale;
                mem_ld_address(n, 8, 8, &base, &idx, &disp, &scale);
                p_addr((int)base, idx);
                eb(f32 ? 0xD9 : 0xDD);
                modrm_mem(0, (int)base, idx, scale, disp); /* fld */
                int32_t dd = dst_fp_disp(n);
                if (dd != INT32_MIN) fp_store(dd, f32);
                else { eb(0xDD); eb(0xD8); }
                break;
            }
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            emit_load_mem(rd, MEM_AUX_KIND(n->aux), n->in0, n->in1,
                          MEM_AUX_SCALE(n->aux), n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_ST: {
            uint8_t kind = MEM_AUX_KIND(n->aux);
            if (kind == MEM_F32 || kind == MEM_F64) {
                bool f32 = kind == MEM_F32;
                uint32_t base;
                int idx;
                int32_t disp;
                uint8_t scale;
                mem_ld_address(n, 8, 8, &base, &idx, &disp, &scale);
                fp_load(fp_disp(&g_cf.nodes[n->in2]), f32);
                /* fstp [base + idx*scale + disp].  fp_store only encodes an
                 * ebp base, so the store is emitted by hand - and it must be
                 * the only thing emitted: a placeholder that is rewound by
                 * the wrong length leaves a stray opcode byte in the stream. */
                p_addr((int)base, idx);
                eb(f32 ? 0xD9 : 0xDD);
                modrm_mem(3, (int)base, idx, scale, disp);
                break;
            }
            emit_store_mem(kind, n->in2, n->in0, n->in1,
                           MEM_AUX_SCALE(n->aux), n->imm);
            break;
        }

        case OP_LABEL:
            s_lbl[n->imm] = s_off;
            s_lbl_seen[n->imm] = 1;
            break;
        case OP_LABEL_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_fix32(rd, XF_LBL_ABS32, n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_JMP_IND: {
            uint32_t r = load_int_op(n->in0, X_EAX);
            p_op32(); eb(0xff); modrm_rr(4, r);
            break;
        }
        case OP_JMP:
            jmp_rel32((uint32_t)n->imm);
            break;
        case OP_BRZ: case OP_BRNZ: {
            if (n->in0 != WIRE_NONE && s_mem_fold[n->in0]) {
                const Node *mn = &g_cf.nodes[n->in0];
                uint32_t base; int idx; int32_t d; uint8_t sc;
                mem_ld_address(mn, 8, 8, &base, &idx, &d, &sc);
                uint32_t width = cf_mem_width(MEM_AUX_KIND(mn->aux));
                if (width == 1) {
                    p_addr((int)base, idx); eb(0x80); modrm_mem(7, (int)base, idx, sc, d); eb(0);
                } else if (width == 2) {
                    p_addr((int)base, idx); p_op16(); eb(0x83); modrm_mem(7, (int)base, idx, sc, d); eb(0);
                } else {
                    p_addr((int)base, idx); p_op32(); eb(0x83); modrm_mem(7, (int)base, idx, sc, d); eb(0);
                }
            } else {
                int32_t md0 = 0;
                if (x86_mem_operand(n->in0, &md0)) {
                    p_addr(X_EBP, -1); p_op32(); eb(0x83); modrm_mem(7, X_EBP, -1, 0, md0); eb(0);
                } else {
                    uint32_t rs = load_int_ex(n->in0, 8, 8, 8);
                    test_rr((uint8_t)rs, (uint8_t)rs);
                }
            }
            jcc_rel32(op == OP_BRZ ? 0x4 : 0x5, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP: {
            if (n->in0 != WIRE_NONE && s_mem_fold[n->in0]) {
                uint32_t b = load_int_ex(n->in1, 8, 8, 8);
                const Node *mn = &g_cf.nodes[n->in0];
                uint32_t base; int idx; int32_t d; uint8_t sc;
                mem_ld_address(mn, b, 8, &base, &idx, &d, &sc);
                alu_mr(7, (uint8_t)b, (int)base, idx, sc, d);
                jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
                break;
            }
            if (n->in1 != WIRE_NONE && s_mem_fold[n->in1]) {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                const Node *mn = &g_cf.nodes[n->in1];
                uint32_t base; int idxD; int32_t d; uint8_t sc;
                mem_ld_address(mn, a, 8, &base, &idxD, &d, &sc);
                alu_rm(7, (uint8_t)a, (int)base, idxD, sc, d);
                jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
                break;
            }
            int32_t cimm, md0 = 0, md1 = 0;
            bool m0 = x86_mem_operand(n->in0, &md0);
            bool m1 = x86_mem_operand(n->in1, &md1);
            if (x86_const32(n->in1, &cimm)) {
                if (m0)
                    alu_rm_imm(7, X_EBP, -1, 0, md0, cimm);
                else {
                    uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                    alu_ri(7, (uint8_t)a, cimm);
                }
            } else if (m1) {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                alu_rm(7, (uint8_t)a, X_EBP, -1, 0, md1);
            } else if (m0) {
                uint32_t b = load_int_ex(n->in1, 8, 8, 8);
                alu_mr(7, (uint8_t)b, X_EBP, -1, 0, md0);
            } else {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                uint32_t b = load_int_ex(n->in1, a, 8, 8);
                alu_rr(7, (uint8_t)a, (uint8_t)b);
            }
            jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP_IMM: {
            if (n->in0 != WIRE_NONE && s_mem_fold[n->in0]) {
                const Node *mn = &g_cf.nodes[n->in0];
                uint32_t base; int idx; int32_t d; uint8_t sc;
                mem_ld_address(mn, 8, 8, &base, &idx, &d, &sc);
                alu_rm_imm(7, (int)base, idx, sc, d, (int32_t)n->next);
                jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
                break;
            }
            int32_t md0 = 0;
            if (x86_mem_operand(n->in0, &md0))
                alu_rm_imm(7, X_EBP, -1, 0, md0, (int32_t)n->next);
            else {
                uint32_t a = load_int_ex(n->in0, 8, 8, 8);
                alu_ri(7, (uint8_t)a, (int32_t)n->next);
            }
            jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
            break;
        }

        case OP_ARG:
            if (s_argc >= MAX_CALL_ARGS) cf_die(0, "IA-32: too many call arguments");
            s_args[s_argc++] = (X86Arg){
                .wire = n->in0,
                .idx  = n->aux,
                .wide = n->imm == 8,   /* 64-bit integer: two words on the stack */
                .bytes = (n->aux & ARG_QUAD) ? 12 : n->imm < 0 ? (uint32_t)(-n->imm) : 0,  /* struct by value */
            };
            break;

        case OP_CORE_CALL: case OP_CORE_TAIL: case OP_CALL_IND: case OP_EXTERN_CALL: {
            bool dos_console = op == OP_EXTERN_CALL && !x86_object_mode();
            if (dos_console) {
                const ExternFn *fn = &g_cf.externs[n->imm];
                if (!cf_target_dos32() || s_argc != 1 || !(cf_console_puts(fn) || cf_console_putchar(fn)))
                    cf_die(0, "IA-32: extern call '%s' is not available in bare-metal mode", fn->name);
                /* These leaf wrappers use EAX for both argument and result. */
                uint32_t reg = load_int_op(s_args[0].wire, X_EAX);
                if (reg != X_EAX) mov_rr(X_EAX, (uint8_t)reg);
                s_argc = 0;
            }
            /* -mregparm: the first eligible integer arguments are loaded
             * into eax/edx/ecx after the stack pushes below. */
            int rp_assign[MAX_CALL_ARGS];
            for (int k = 0; k < MAX_CALL_ARGS; k++) rp_assign[k] = -1;
            if (g_cf.regparm > 0 && !(op == OP_EXTERN_CALL && dos_console)) {
                int rp = 0;
                for (int k = 0; k < s_argc && rp < g_cf.regparm; k++) {
                    const Node *av = &g_cf.nodes[s_args[k].wire];
                    if (s_args[k].bytes || s_args[k].wide || (av->flags & FLAG_FLOAT)) continue;
                    rp_assign[k] = rp++;
                }
            }
            /* cdecl: push the padding first (higher addresses), then the
             * arguments in reverse order so arg0 ends up at [esp]. */
            /* Resolve each argument's stack width first: cdecl alignment
             * depends on the total, including 8-byte floats and longs. */
            uint32_t words = 0;
            for (int k = 0; k < s_argc; k++) {
                const Node *av = &g_cf.nodes[s_args[k].wire];
                if (!s_args[k].bytes && (av->flags & FLAG_FLOAT)) {
                    s_args[k].fp = true;
                    s_args[k].f32 = (av->flags & FLAG_F32) != 0;
                    s_args[k].wide = !s_args[k].f32;
                }
                if (rp_assign[k] >= 0) continue;
                words += s_args[k].bytes ? (s_args[k].bytes + 3u) / 4u
                       : (s_args[k].wide ? 2u : 1u);
            }
            uint32_t pad = (4u - (words & 3u)) & 3u;
            for (uint32_t k = 0; k < pad; k++) { p_op32(); eb(0x6A); eb(0); } /* push 0 */
            for (int k = s_argc - 1; k >= 0; k--) {
                if (rp_assign[k] >= 0) continue;
                if (s_args[k].bytes) {
                    /* Struct by value: push its bytes (highest word first) so
                     * byte 0 lands at [esp], exactly as the cdecl ABI wants. */
                    uint32_t r = load_int_ex(s_args[k].wire, 8, 8, 8);
                    uint32_t nw = (s_args[k].bytes + 3u) / 4u;
                    uint32_t tmp = (r == X_EAX) ? X_ECX : X_EAX;
                    for (int w = (int)nw - 1; w >= 0; w--) {
                        mov_rm((uint8_t)tmp, (int)r, -1, 0, (int32_t)((uint32_t)w * 4u));
                        push_r((uint8_t)tmp);
                    }
                    continue;
                }
                if (s_args[k].fp) {
                    /* Doubles/floats travel on the stack from their spill home. */
                    int32_t d = fp_disp(&g_cf.nodes[s_args[k].wire]);
                    if (s_args[k].f32) {
                        p_addr(X_EBP, -1); p_op32(); eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d);   /* push [ebp+d] */
                    } else {
                        p_addr(X_EBP, -1); p_op32(); eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d + 4); /* push [ebp+d+4] */
                        p_addr(X_EBP, -1); p_op32(); eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d);     /* push [ebp+d]   */
                    }
                    continue;
                }
                int32_t pdisp;
                if (!s_args[k].wide && !(g_cf.nodes[s_args[k].wire].flags & FLAG_FLOAT) &&
                    x86_mem_operand(s_args[k].wire, &pdisp)) {
                    p_addr(X_EBP, -1); p_op32(); eb(0xFF);
                    modrm_mem(6, X_EBP, -1, 0, pdisp); /* push dword [ebp+d] */
                    continue;
                }
                int32_t pcimm;
                if (!s_args[k].wide && x86_const32(s_args[k].wire, &pcimm) &&
                    (!is_gpr(g_cf.nodes[s_args[k].wire].reg) || s_const_fold[s_args[k].wire])) {
                    p_op32();
                    if (pcimm >= -128 && pcimm <= 127) { eb(0x6A); eb((uint8_t)(int8_t)pcimm); }
                    else { eb(0x68); e32((uint32_t)pcimm); }
                    continue;
                }
                uint32_t r = load_int_ex(s_args[k].wire, 8, 8, 8);
                if (s_args[k].wide) {
                    p_addr((int)r, -1); p_op32(); eb(0xFF); modrm_mem(6, (int)r, -1, 0, 4);
                    p_addr((int)r, -1); p_op32(); eb(0xFF); modrm_mem(6, (int)r, -1, 0, 0);
                } else {
                    push_r((uint8_t)r);
                }
            }
            /* Load regparm registers last (ecx, edx, eax) so a value still
             * living in eax/edx is not clobbered before its own load. */
            for (int want = g_cf.regparm - 1; want >= 0; want--) {
                for (int k = 0; k < s_argc; k++) {
                    if (rp_assign[k] != want) continue;
                    uint32_t rr = s_regparm_regs[want];
                    int32_t pcimm;
                    if (x86_const32(s_args[k].wire, &pcimm) &&
                        (!is_gpr(g_cf.nodes[s_args[k].wire].reg) || s_const_fold[s_args[k].wire])) {
                        mov_ri((uint8_t)rr, (uint32_t)pcimm);
                        continue;
                    }
                    uint32_t r = load_int_op(s_args[k].wire, rr);
                    if (r != rr) mov_rr((uint8_t)rr, (uint8_t)r);
                }
            }
            /* Count the words actually pushed: a 64-bit integer argument
             * occupies two, so `(s_argc + pad)` under-cleans the stack. */
            uint32_t cleanup = (words + pad) * 4u;
            s_argc = 0;
            if (op == OP_CALL_IND) {
                if (n->in0 != WIRE_NONE && s_mem_fold[n->in0]) {
                    const Node *mn = &g_cf.nodes[n->in0];
                    uint32_t akind = 0, atarget = 0;
                    if (!abs_mem_info(mn->in0, &akind, &atarget))
                        cf_die(0, "IA-32: folded indirect call without absolute target");
                    p_addr(-1, -1); p_op32(); eb(0xFF); eb(0x15);
                    add_fixup_add(akind, atarget, mn->imm);
                } else {
                    uint32_t fn = load_int_ex(n->in0, 8, 8, 8);
                    p_op32(); eb(0xFF); modrm_rr(2, (uint8_t)fn);
                }
            } else {
                p_op32(); eb(0xE8);
                add_fixup(op == OP_EXTERN_CALL ? XF_EXTERN_REL32 : XF_CORE_REL32,
                          (uint32_t)n->imm);
            }
            if (cleanup) {
                if (op == OP_EXTERN_CALL && cf_target_windows() &&
                    !s_frame_omit && !core->dynamic_stack) {
                    /* Win32 API imports are __stdcall and pop their own
                     * arguments; restoring esp from ebp handles both cdecl
                     * and __stdcall externs without drifting into frame slots. */
                    p_op32(); eb(0x8D); eb(0xA5); e32((uint32_t)(-s_frame)); /* lea esp, [ebp - s_frame] */
                } else {
                    p_op32(); eb(0x81); eb(0xC4); e32(cleanup); /* add esp, cleanup */
                }
            }
            if (n->in2 != WIRE_NONE &&
                (op == OP_CALL_IND ? n->imm == 12 :
                 op == OP_EXTERN_CALL ? ty_is_quad(g_cf.externs[n->imm].ret_type) :
                                        ty_is_quad(g_cf.cores[n->imm].ret_type))) {
                store_extended(load_int_op(n->in2, X_ECX));
            } else if (n->in2 != WIRE_NONE) {
                /* 64-bit integer result in edx:eax, stored into its slot. */
                uint32_t slot = load_int_op(n->in2, X_ECX);
                if (slot != X_ECX) mov_rr(X_ECX, (uint8_t)slot);
                p_addr(X_ECX, -1); p_op32(); eb(0x89); modrm_mem(X_EAX, X_ECX, -1, 0, 0);
                p_addr(X_ECX, -1); p_op32(); eb(0x89); modrm_mem(X_EDX, X_ECX, -1, 0, 4);
            } else if (n->flags & FLAG_FLOAT) {
                /* Floating-point results come back in st(0); park them in the
                 * wire's spill home (float/double only exist as spilled). */
                if (n->reg == REG_SPILLED) fp_store(spill_disp(n->next), (n->flags & FLAG_F32) != 0);
                else { eb(0xDD); eb(0xD8); } /* fstp st(0) */
            } else if (op != OP_CORE_TAIL && n->reg != REG_NONE) {
                /* Direct, indirect and external calls all return in eax. */
                store_int_dst(n, X_EAX);
            }
            if (op == OP_CORE_TAIL) { emit_epilogue(); }
            break;
        }

        case OP_RET:
            if (n->in0 != WIRE_NONE && ty_is_quad(core->ret_type)) {
                load_extended(n->in0);
                emit_ret_epilogue();
                break;
            }
            if (n->in0 != WIRE_NONE && n->imm == 8) {
                /* 64-bit integer result: low word in eax, high word in edx. */
                uint32_t base = load_int_op(n->in0, X_ECX);
                p_addr((int)base, -1); p_op32(); eb(0x8B); modrm_mem(X_EAX, (int)base, -1, 0, 0);
                p_addr((int)base, -1); p_op32(); eb(0x8B); modrm_mem(X_EDX, (int)base, -1, 0, 4);
                emit_ret_epilogue();
                break;
            }
            if (n->in0 != WIRE_NONE) {
                if (n->flags & FLAG_FLOAT) {
                    fp_load(fp_disp(&g_cf.nodes[n->in0]), node_f32(n));
                } else {
                    int32_t cimm;
                    if (x86_const32(n->in0, &cimm) &&
                        (!is_gpr(g_cf.nodes[n->in0].reg) || s_const_fold[n->in0])) {
                        mov_ri(X_EAX, (uint32_t)cimm);
                    } else {
                        uint32_t r = load_int_op(n->in0, X_EAX);
                        if (r != X_EAX) mov_rr(X_EAX, (uint8_t)r);
                    }
                }
            }
            emit_ret_epilogue();
            break;

        case OP_MUX_CMP_IMM: {
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            const Node *cn = &g_cf.nodes[n->in2];
            if (x86_is_spill(n->in2))
                alu_rm_imm(7, X_EBP, -1, 0, spill_disp(cn->next), (int32_t)n->imm);
            else {
                uint32_t c = load_int_op(n->in2, rd);
                alu_ri(7, (uint8_t)c, (int32_t)n->imm);
            }
            uint32_t jtrue = short_jcc(x86_cc(n->aux)); /* cc -> in0 */
            load_into(n->in1, rd);
            uint32_t jdone = short_jmp();
            patch_short(jtrue);
            load_into(n->in0, rd);
            patch_short(jdone);
            store_int_dst(n, rd);
            break;
        }
        case OP_MUX_TST1: {
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            const Node *cn = &g_cf.nodes[n->in2];
            if (x86_is_spill(n->in2))
                test_rm_imm(X_EBP, -1, 0, spill_disp(cn->next), 1);
            else {
                uint32_t c = load_int_op(n->in2, rd);
                test_rm_imm((int)c, -1, 0, 0, 1); /* c is the base register */
            }
            uint32_t jzero = short_jcc(0x4); /* bit0==0 -> in0 */
            load_into(n->in1, rd);
            if (n->aux) alu_ri(0, (uint8_t)rd, (int32_t)n->aux);
            uint32_t jdone = short_jmp();
            patch_short(jzero);
            load_into(n->in0, rd);
            patch_short(jdone);
            store_int_dst(n, rd);
            break;
        }

        case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t a = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t b = load_int_ex(n->in1, rd, a, 8);
            uint32_t t = X_EAX;
            if (rd == X_EAX || a == X_EAX || b == X_EAX) {
                t = X_ECX;
                if (rd == X_ECX || a == X_ECX || b == X_ECX) t = X_EDX;
                if (rd == X_EDX || a == X_EDX || b == X_EDX) t = b; /* b is a scratch */
            }
            if (t != b) mov_rr((uint8_t)t, (uint8_t)b);
            p_op32(); eb(0xC1); modrm_rr(op == OP_DSP_ADD_SHL ? 4u : 7u, (uint8_t)t); eb(n->aux & 31u);
            alu_rr(0, (uint8_t)t, (uint8_t)a);
            store_int_dst(n, t);
            break;
        }
        case OP_DSP_MADD: case OP_DSP_MSUB: {
            /* The destination register may be reused from the last-use home
             * of any operand, including an operand materialised by its own
             * OP_CONST node.  Read the operands first and keep the addend on
             * the stack until the product has been formed, so writing rd
             * cannot invalidate an operand still waiting to be read. */
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            uint32_t c = load_int_op(n->in2, pick_scratch(rd, 8, 8));
            push_r((uint8_t)c);
            uint32_t a = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t b = load_int_ex(n->in1, rd, a, 8);
            if (b == rd) {
                imul_rr((uint8_t)rd, (uint8_t)a);
            } else {
                if (a != rd) mov_rr((uint8_t)rd, (uint8_t)a);
                imul_rr((uint8_t)rd, (uint8_t)b);
            }
            uint32_t t = pick_scratch(rd, 8, 8);
            pop_r((uint8_t)t);
            if (op == OP_DSP_MADD) {
                alu_rr(0, (uint8_t)rd, (uint8_t)t);
                store_int_dst(n, rd);
            } else {
                alu_rr(5, (uint8_t)t, (uint8_t)rd); /* c - a*b */
                store_int_dst(n, t);
            }
            break;
        }
        case OP_MULHI32: {
            /* unsigned high 32 bits of a 32x32 product */
            push_r(X_EAX); push_r(X_EDX);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            p_op32(); eb(0xF7); modrm_rr(4, X_ECX); /* mul ecx: edx:eax */
            mov_rr(X_ECX, X_EDX);
            pop_r(X_EDX); pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_SMULH: {
            push_r(X_EAX); push_r(X_EDX);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            p_op32(); eb(0xF7); modrm_rr(5, X_ECX); /* imul ecx: edx:eax */
            mov_rr(X_ECX, X_EDX);
            pop_r(X_EDX); pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_ASM_FIXED: {
            uint32_t bits = (uint32_t)n->imm;
            for (uint8_t k = 0; k < n->aux; k++) eb((uint8_t)(bits >> (8 * k)));
            break;
        }
        case OP_RET_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_rr((uint8_t)rd, X_EBP);
            for (int32_t level = 0; level < n->imm; level++)
                mov_rm((uint8_t)rd, (int)rd, -1, 0, 0);
            mov_rm((uint8_t)rd, (int)rd, -1, 0, 4); /* return address sits at [ebp+4] */
            store_int_dst(n, rd);
            break;
        }
        case OP_FRAME_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_rr((uint8_t)rd, X_EBP);
            for (int32_t level = 0; level < n->imm; level++)
                mov_rm((uint8_t)rd, (int)rd, -1, 0, 0);
            store_int_dst(n, rd);
            break;
        }
        case OP_ASM_BYTES: {
            /* Literal instruction bytes parked in the string pool. */
            const uint8_t *bytes = (const uint8_t *)g_cf.str_pool + (uint32_t)n->imm;
            for (uint8_t k = 0; k < n->aux; k++) eb(bytes[k]);
            break;
        }
        case OP_X86_ASM_STAGE: {
            /* Load a wire directly into the operand's physical register.  Each
             * form is a single instruction, so no scratch register is used and
             * already-staged operands cannot be clobbered. */
            uint8_t dst = (uint8_t)n->imm;
            const Node *m = &g_cf.nodes[n->in0];
            if (s_flop_fold[n->in0] && m->op == OP_FFLOP_RD) {
                mov_rm(dst, X_EBP, -1, 0, extra_disp(s_cur_slots[m->imm].spill_idx));
            } else if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
                mov_ri(dst, (uint32_t)g_cf.consts[m->imm]);
            } else if (m->flags & FLAG_FLOAT) {
                cf_die(0, "IA-32: floating-point inline assembly operands are not supported yet");
            } else if (is_gpr(m->reg)) {
                if (m->reg != dst) mov_rr(dst, (uint8_t)m->reg);
            } else if (m->reg == REG_SPILLED) {
                mov_rm(dst, X_EBP, -1, 0, spill_disp(m->next));
            } else {
                cf_die(0, "IA-32: cannot stage asm operand (op=%s reg=%u)", cf_op_name(m->op), m->reg);
            }
            break;
        }
        case OP_X86_ASM_STORE: {
            /* Store the operand's physical register (aux) to its frame home,
             * or directly to a flop slot when next == 0xFFFF (imm = slot). */
            if (n->next == 0xFFFFu) {
                int slot = n->imm;
                uint8_t phys = core->slots[slot].phys;
                if (is_gpr(phys)) {
                    if (phys != n->aux) mov_rr(phys, n->aux);
                } else if (phys == REG_SPILLED) {
                    mov_mr(X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx), n->aux);
                }
            } else {
                mov_mr(X_EBP, -1, 0, local_disp((uint32_t)n->imm), n->aux);
            }
            break;
        }
        case OP_REG_READ: {
            uint32_t reg = (uint32_t)n->imm;
            if (!is_gpr(reg)) cf_die(0, "IA-32: invalid register-asm register %u", reg);
            uint32_t rd = dst_int_reg(n, X_EAX);
            if (rd != reg) mov_rr((uint8_t)rd, (uint8_t)reg);
            store_int_dst(n, rd);
            break;
        }
        case OP_REG_WRITE: {
            uint32_t reg = (uint32_t)n->imm;
            if (!is_gpr(reg)) cf_die(0, "IA-32: invalid register-asm register %u", reg);
            uint32_t src = load_int_op(n->in0, X_EAX);
            if (src != reg) mov_rr((uint8_t)reg, (uint8_t)src);
            break;
        }
        case OP_COMPILER_BARRIER:
            break;
        case OP_BREAKPOINT:
            eb(0xCC);
            break;

        case OP_INB: {
            uint32_t port = load_int_op(n->in0, X_EDX);
            if (port != X_EDX) mov_rr(X_EDX, (uint8_t)port);
            push_r(X_EAX);
            eb(0xEC); /* in al, dx */
            p_op32(); eb(0x0F); eb(0xB6); modrm_rr(X_ECX, X_EAX); /* movzx ecx, al */
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_OUTB: case OP_OUTW: {
            uint32_t port = load_int_op(n->in0, X_EDX);
            if (port != X_EDX) mov_rr(X_EDX, (uint8_t)port);
            uint32_t val = load_int_op(n->in1, X_EAX);
            push_r(X_EAX);
            if (val != X_EAX) mov_rr(X_EAX, (uint8_t)val);
            if (op == OP_OUTB) eb(0xEE);              /* out dx, al */
            else { p_op16(); eb(0xEF); }              /* out dx, ax */
            pop_r(X_EAX);
            break;
        }
        case OP_WFI:
            eb(0xF4); /* hlt */
            break;
        case OP_POWEROFF: {
            /* QEMU: ACPI PM1a control at 0x604, value 0x2000. */
            p_op16(); eb(0xBA); eb(0x04); eb(0x06); /* mov dx, 0x604 */
            p_op16(); eb(0xB8); eb(0x00); eb(0x20); /* mov ax, 0x2000 */
            p_op16(); eb(0xEF);                    /* out dx, ax */
            eb(0xFA); eb(0xF4);                    /* cli; hlt */
            break;
        }

        case OP_ATOMIC_LD: {
            uint8_t kind = (uint8_t)n->aux;
            uint32_t base = load_int_ex(n->in0, 8, 8, 8);
            uint32_t rd = dst_int_reg(n, pick_scratch(base, 8, 8));
            /* n->imm is the memory order here, not a displacement. */
            emit_load_mem(rd, kind, n->in0, n->in1, 0, 0);
            store_int_dst(n, rd);
            break;
        }
        case OP_ATOMIC_ST: {
            uint32_t value = load_int_ex(n->in1, 8, 8, 8);
            /* n->imm is the memory order here, not a displacement. */
            emit_store_mem((uint8_t)n->aux, n->in1, n->in0, WIRE_NONE, 0, 0);
            (void)value;
            break;
        }
        case OP_ATOMIC_FENCE:
            if (n->imm == ATOMIC_SEQ_CST) { eb(0x0F); eb(0xAE); eb(0xF0); }
            break;
        case OP_ATOMIC_ADD: case OP_ATOMIC_RMW: case OP_ATOMIC_CAS: {
            unsigned width = cf_mem_width(n->aux);
            if (width > 4) cf_die(0, "IA-32: atomic operation wider than a word");
            bool cas = op == OP_ATOMIC_CAS;
            uint32_t base = load_int_op(n->in0, X_ECX);
            if (base != X_ECX) mov_rr(X_ECX, base);
            uint32_t val = load_int_op(cas ? n->in2 : n->in1, X_EDX);
            if (val != X_EDX) mov_rr(X_EDX, val);
            int rmw = (n->imm >> ATOMIC_ORDER_BITS) & 7;
            if (cas || (op == OP_ATOMIC_RMW && rmw != ATOMIC_RMW_EXCHANGE)) {
                /* ECX points at the object. Preserve EBX across the sequence
                 * for the expected pointer or the invariant bit mask. */
                push_r(X_EBX);
                if (cas) {
                    uint32_t ptr = load_int_op(n->in1, X_EAX);
                    if (ptr != X_EBX) mov_rr(X_EBX, ptr);
                } else mov_rr(X_EBX, X_EDX);
                p_addr(cas ? X_EBX : X_ECX, -1);
                if (width == 2) p_op16(); else if (width == 4) p_op32();
                eb(width == 1 ? 0x8a : 0x8b);
                modrm_mem(X_EAX, cas ? X_EBX : X_ECX, -1, 0, 0);
                uint32_t retry = s_off;
                if (!cas) {
                    mov_rr(X_EDX, X_EAX);
                    alu_rr(rmw == ATOMIC_RMW_AND ? 4 : rmw == ATOMIC_RMW_OR ? 1 : 6,
                           X_EDX, X_EBX);
                }
                eb(0xf0);
                p_addr(X_ECX, -1);
                if (width == 2) p_op16(); else if (width == 4) p_op32();
                eb(0x0f); eb(width == 1 ? 0xb0 : 0xb1); /* lock cmpxchg */
                modrm_mem(X_EDX, X_ECX, -1, 0, 0);
                if (cas) {
                    uint32_t ok = short_jcc(4);
                    p_addr(X_EBX, -1);
                    if (width == 2) p_op16(); else if (width == 4) p_op32();
                    eb(width == 1 ? 0x88 : 0x89);
                    modrm_mem(X_EAX, X_EBX, -1, 0, 0);
                    patch_short(ok);
                    setcc_to_gpr(4, X_EAX);
                } else {
                    eb(0x75); eb((uint8_t)(retry - s_off - 1));
                }
                pop_r(X_EBX);
            } else {
                if (op == OP_ATOMIC_ADD) eb(0xf0);
                p_addr(X_ECX, -1);
                if (width == 2) p_op16(); else if (width == 4) p_op32();
                if (op == OP_ATOMIC_ADD) { eb(0x0f); eb(width == 1 ? 0xc0 : 0xc1); }
                else eb(width == 1 ? 0x86 : 0x87);
                modrm_mem(X_EDX, X_ECX, -1, 0, 0);
                mov_rr(X_EAX, X_EDX);
            }
            if (!cas && width < 4) {
                bool sign = n->aux == MEM_I8 || n->aux == MEM_I16;
                p_op32(); eb(0x0f); eb((sign ? 0xbe : 0xb6) + (width == 2));
                modrm_rr(X_EAX, X_EAX);
            }
            store_int_dst(n, X_EAX);
            break;
        }
        case OP_VA_BASE: {
            if (n->aux != VA_STACK)
                cf_die(0, "IA-32: only the stack va_list area is supported");
            uint32_t rd = dst_int_reg(n, X_EAX);
            /* First variadic argument: right after the named ones. */
            p_addr(X_EBP, -1); p_op32(); eb(0x8D); modrm_mem((uint8_t)rd, X_EBP, -1, 0, 8 + n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_X87:
            emit_extended(n);
            break;

        default:
            cf_die(0, "IA-32: op %s is not implemented yet", cf_op_name(op));
        }
        if (is_gpr(n->reg)) {
            uint32_t lu = cf_pnr_last_use(i) + 1u;
            if (lu > reg_busy_until[n->reg]) reg_busy_until[n->reg] = lu;
        }
    }
}

/* --- Driver ---------------------------------------------------------------- */
static void emit_one_core(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    s_argc = 0;
    emit_core_code(core);
}

/* DOS32 image: absolute references become offsets from the image base and
 * are patched by the MZ writer once code/string/data bases are known. */
typedef struct {
    uint32_t off;
    uint8_t  kind;   /* 0=data, 1=string, 2=core, 3=label */
    uint32_t add;
} X86DosFix;
static X86DosFix *s_dos_fix;
static uint32_t s_dos_cnt, s_dos_cap;

static void dos_fix_add(uint8_t kind, uint32_t off, uint32_t add) {
    if (s_dos_cnt == s_dos_cap) {
        uint32_t cap = s_dos_cap ? s_dos_cap * 2u : 1024u;
        X86DosFix *p = realloc(s_dos_fix, (size_t)cap * sizeof(*p));
        if (!p) cf_die(0, "IA-32: cannot allocate DOS32 fixup table");
        s_dos_fix = p;
        s_dos_cap = cap;
    }
    s_dos_fix[s_dos_cnt++] = (X86DosFix){ off, kind, add };
}

void cf_x86_dos32_patch(uint8_t *code, uint32_t code_base, uint32_t str_base, uint32_t data_base) {
    for (uint32_t i = 0; i < s_dos_cnt; i++) {
        uint32_t val;
        switch (s_dos_fix[i].kind) {
        case 0: val = data_base + s_dos_fix[i].add; break;
        case 1: val = str_base  + s_dos_fix[i].add; break;
        default: val = code_base + s_dos_fix[i].add; break;
        }
        memcpy(code + s_dos_fix[i].off, &val, 4);
    }
}

/* Map an original buffer offset through the deletions selected by converted
 * short branches.  A branch deletion covers [start+2, start+len). */
static int64_t x86_relax_map(uint32_t pos, uint32_t self, bool include_self) {
    int64_t out = (int64_t)pos;
    for (uint32_t j = 0; j < s_br_cnt; j++) {
        const X86BrRec *r = &s_br[j];
        if (r->len <= 2) continue;
        if (!r->converted && !(include_self && j == self)) continue;
        if (pos >= r->start + r->len) out -= (int64_t)(r->len - 2u);
    }
    return out;
}

static void x86_relax_branches(void) {
    if (!s_br_cnt) return;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 0; i < s_br_cnt; i++) {
            X86BrRec *r = &s_br[i];
            uint32_t tpos;
            if ((r->len != 3 && r->len != 4) || r->converted) continue;
            if (!x86_br_target_pos(r, &tpos)) continue;
            /* Consider this branch shortened as well: its own trailing bytes
             * disappear before a forward target. */
            int64_t fs = x86_relax_map(r->start, i, true);
            int64_t ft = x86_relax_map(tpos, i, true);
            int64_t rel = ft - (fs + 2);
            if (rel >= -128 && rel <= 127) {
                r->converted = 1;
                changed = true;
            }
        }
    }
    uint32_t total_del = 0;
    for (uint32_t i = 0; i < s_br_cnt; i++)
        if (s_br[i].converted) total_del += (uint32_t)(s_br[i].len - 2u);
    if (!total_del) return;

    uint32_t old_len = s_off;
    uint8_t *nb = malloc(old_len - total_del);
    if (!nb) cf_die(0, "IA-32: relaxation out of memory");
    uint32_t pos = 0, out = 0;
    for (uint32_t i = 0; i < s_br_cnt; i++) {
        const X86BrRec *r = &s_br[i];
        if (!r->converted) continue;
        uint32_t ds = r->start + 2u;
        uint32_t dl = (uint32_t)(r->len - 2u);
        if (ds < pos) cf_die(0, "IA-32: overlapping branch relaxation ranges");
        if (ds > pos) { memcpy(nb + out, g_cf.jit_buf + pos, ds - pos); out += ds - pos; }
        pos = ds + dl;
    }
    if (pos < old_len) { memcpy(nb + out, g_cf.jit_buf + pos, old_len - pos); out += old_len - pos; }
    if (out != old_len - total_del) cf_die(0, "IA-32: branch relaxation length mismatch");

    /* Rewrite every recorded branch displacement against the compacted layout. */
    for (uint32_t i = 0; i < s_br_cnt; i++) {
        X86BrRec *r = &s_br[i];
        uint32_t tpos;
        if (!x86_br_target_pos(r, &tpos))
            cf_die(0, "IA-32: unresolved branch label %u", r->label);
        uint32_t fs = (uint32_t)x86_relax_map(r->start, 0, false);
        uint32_t ft = (uint32_t)x86_relax_map(tpos, 0, false);
        if (r->converted) {
            int32_t rel = (int32_t)ft - (int32_t)(fs + 2);
            if (rel < -128 || rel > 127)
                cf_die(0, "IA-32: relaxed branch out of range (%d)", rel);
            nb[fs] = r->kind == 0 ? 0xEB : (uint8_t)(0x70u + r->cc);
            nb[fs + 1] = (uint8_t)(int8_t)rel;
        } else if (r->len == 2) {
            int32_t rel = (int32_t)ft - (int32_t)(fs + 2);
            if (rel < -128 || rel > 127)
                cf_die(0, "IA-32: short branch out of range (%d)", rel);
            nb[fs + 1] = (uint8_t)(int8_t)rel;
        } else if (r->len == 3) {
            int32_t rel = (int32_t)ft - (int32_t)(fs + 3);
            if (rel < -32768 || rel > 32767)
                cf_die(0, "IA-32: rel16 branch out of range (%d)", rel);
            int16_t d = (int16_t)rel;
            memcpy(nb + fs + 1, &d, 2);
        } else if (r->len == 4) {
            int32_t rel = (int32_t)ft - (int32_t)(fs + 4);
            if (rel < -32768 || rel > 32767)
                cf_die(0, "IA-32: rel16 branch out of range (%d)", rel);
            int16_t d = (int16_t)rel;
            memcpy(nb + fs + 2, &d, 2);
        } else {
            int32_t rel = (int32_t)ft - (int32_t)(fs + 6);
            memcpy(nb + fs + 2, &rel, 4);
        }
    }

    memcpy(g_cf.jit_buf, nb, old_len - total_del);
    free(nb);
    s_off = old_len - total_del;

    /* Shift labels, remaining fixups, core starts and debug line offsets. */
    for (uint32_t i = 0; i < MAX_LABELS; i++)
        if (s_lbl_seen[i])
            s_lbl[i] = (uint32_t)x86_relax_map(s_lbl[i], 0, false);
    uint32_t w = 0;
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        X86Fixup *fx = &s_fix[i];
        if (fx->kind == XF_LBL_REL16) continue; /* branches are resolved above */
        fx->patch_off = (uint32_t)x86_relax_map(fx->patch_off, 0, false);
        s_fix[w++] = *fx;
    }
    s_fix_cnt = w;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->jit_offset)
            core->jit_offset = (uint32_t)x86_relax_map(core->jit_offset, 0, false);
    }
    if (CF_DEBUG) {
        for (uint32_t i = 0; i < CF_DEBUG->count; i++)
            CF_DEBUG->rows[i].offset =
                (uint32_t)x86_relax_map(CF_DEBUG->rows[i].offset, 0, false);
        for (uint32_t i = 0; i < CF_DEBUG->mark_count; i++)
            CF_DEBUG->marks[i].offset =
                (uint32_t)x86_relax_map(CF_DEBUG->marks[i].offset, 0, false);
    }
}

static void patch_fixups(void) {
    uint32_t puts_off = 0, putchar_off = 0;
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        X86Fixup *fx = &s_fix[f];
        int32_t rel = 0;
        uint32_t abs = 0;
        /* In object mode the linker owns everything except intra-core labels. */
        if (x86_object_mode() && fx->kind != XF_LBL_REL32 && fx->kind != XF_LBL_REL16) continue;
        if (cf_target_dos32()) {
            if (fx->kind == XF_EXTERN_REL32) {
                bool line = cf_console_puts(&g_cf.externs[fx->target_id]);
                uint32_t *off = line ? &puts_off : &putchar_off;
                if (!*off) {
                    uint32_t len;
                    const uint8_t *bytes = cf_dos32_wrapper(line, &len);
                    *off = s_off;
                    for (uint32_t i = 0; i < len; ++i) eb(bytes[i]);
                }
                rel = (int32_t)*off - (int32_t)(fx->patch_off + 4);
                memcpy(g_cf.jit_buf + fx->patch_off, &rel, 4);
                continue;
            }
            if (fx->kind == XF_ABS_DATA) {
                dos_fix_add(0, fx->patch_off, fx->target_id + (uint32_t)fx->addend);
                memset(g_cf.jit_buf + fx->patch_off, 0, 4);
                continue;
            }
            if (fx->kind == XF_ABS_STRING) {
                dos_fix_add(1, fx->patch_off, fx->target_id + (uint32_t)fx->addend);
                memset(g_cf.jit_buf + fx->patch_off, 0, 4);
                continue;
            }
            if (fx->kind == XF_ABS_CORE) {
                dos_fix_add(2, fx->patch_off, (uint32_t)g_cf.cores[fx->target_id].jit_offset + (uint32_t)fx->addend);
                memset(g_cf.jit_buf + fx->patch_off, 0, 4);
                continue;
            }
            if (fx->kind == XF_LBL_ABS32) {
                if (!s_lbl_seen[fx->target_id]) cf_die(0, "IA-32: unresolved label %u", fx->target_id);
                dos_fix_add(3, fx->patch_off, s_lbl[fx->target_id]);
                memset(g_cf.jit_buf + fx->patch_off, 0, 4);
                continue;
            }
        }
        switch (fx->kind) {
        case XF_LBL_REL32:
            if (!s_lbl_seen[fx->target_id]) cf_die(0, "IA-32: unresolved label %u", fx->target_id);
            rel = (int32_t)s_lbl[fx->target_id] - (int32_t)(fx->patch_off + 4);
            memcpy(g_cf.jit_buf + fx->patch_off, &rel, 4);
            break;
        case XF_LBL_REL16: {
            if (!s_lbl_seen[fx->target_id]) cf_die(0, "IA-32: unresolved label %u", fx->target_id);
            rel = (int32_t)s_lbl[fx->target_id] - (int32_t)(fx->patch_off + 2);
            if (rel < -32768 || rel > 32767)
                cf_die(0, "IA-32: rel16 branch out of range (%d) to label %u",
                       rel, fx->target_id);
            int16_t r16 = (int16_t)rel;
            memcpy(g_cf.jit_buf + fx->patch_off, &r16, 2);
            break;
        }
        case XF_CORE_REL32:
            rel = (int32_t)g_cf.cores[fx->target_id].jit_offset - (int32_t)(fx->patch_off + 4);
            memcpy(g_cf.jit_buf + fx->patch_off, &rel, 4);
            break;
        case XF_ABS_DATA:
            abs = (uint32_t)(BM_X86_DATA_BASE + fx->target_id + fx->addend);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_ABS_STRING:
            abs = (uint32_t)(BM_X86_STR_BASE + fx->target_id + fx->addend);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_ABS_CORE:
            /* jit_offset is relative to the code blob; the bare-metal image
             * puts a 0x23-byte multiboot stub in front of it. */
            abs = (uint32_t)(BM_X86_CODE_BASE + 0x23u +
                             g_cf.cores[fx->target_id].jit_offset + fx->addend);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_LBL_ABS32:
            abs = (uint32_t)(BM_X86_CODE_BASE + 0x23u + s_lbl[fx->target_id]);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        default:
            cf_die(0, "IA-32: bad fixup %u", fx->kind);
        }
    }
}

void cf_bitstream_emit_x86(void) {
    /* -m16 (code16gcc): 16-bit real-mode code with 32-bit operand and
     * address sizes selected by 0x66/0x67 prefixes (see p_op32/p_op16/
     * p_addr32). */
    s_code16 = g_cf.code16gcc;
    /* Conservative for nonrecursive calls. Include startup and interrupt space. */
    g_cf.dos_stack_bytes = 1024;
    cf_fabric_write_enable();
    s_off = 0;
    s_end = cf_jit_capacity();
    s_fix_cnt = 0;
    s_br_cnt = 0;
    s_dos_cnt = 0;
    memset((void *)s_lbl, 0, sizeof(s_lbl));
    memset((void *)s_lbl_seen, 0, sizeof(s_lbl_seen));
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (cf_core_has_body(core)) emit_one_core(core);
    }
    if (cf_safe_getenv("CF_FIXUP_TRACE"))
        for (uint32_t f = 0; f < s_fix_cnt; f++)
            fprintf(stderr, "[fixup] off=%u kind=%u target=%u\n",
                    s_fix[f].patch_off, s_fix[f].kind, s_fix[f].target_id);
    x86_relax_branches();
    patch_fixups();
    g_cf.jit_len = s_off;
}

/* --- Object-writer interface ------------------------------------------------ */
uint32_t cf_x86_fixup_count(void) { return s_fix_cnt; }

void cf_x86_fixup_get(uint32_t index, uint32_t *patch_off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) cf_die(0, "IA-32 fixup index out of range");
    *patch_off = s_fix[index].patch_off;
    *kind     = s_fix[index].kind;
    *target   = s_fix[index].target_id;
}

int32_t cf_x86_fixup_addend(uint32_t index) {
    if (index >= s_fix_cnt) cf_die(0, "IA-32 fixup index out of range");
    return s_fix[index].addend;
}

uint32_t cf_x86_label_offset(uint32_t id) {
    if (id >= MAX_LABELS || !s_lbl_seen[id]) cf_die(0, "IA-32: unknown label %u", id);
    return s_lbl[id];
}
