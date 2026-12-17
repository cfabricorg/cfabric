/* ============================================================================
 * CFabric - OpenRISC 1000 (big-endian, ILP32) Bitstream Emitter
 *
 * A spill-all emitter like ARM32/RV32/PPC32/MIPS32: every wire lives in a
 * frame slot, the frame pointer is r2 and slots hang below it at 8-byte
 * spacing. Local memory (64-bit objects, VLAs) sits below the slots.
 *
 * Calling convention (internal, modelled on the OpenRISC ELF ABI):
 *   r3-r8   integer arguments (a 64-bit integer takes an even-aligned pair,
 *           high word first), further arguments on the stack at 0(r1)
 *   r11     result (r11/r12 for 64-bit integers)
 *   r1      stack pointer (8-byte aligned), r2 frame pointer
 *   r9      link register
 * Scratch registers are r3-r8 and r10-r13 only, so nothing callee-saved
 * (r14-r31) is touched.
 *
 * OpenRISC has one branch delay slot; every branch and jump is followed by a
 * NOP for now.  Verified against QEMU's `or1k-sim` machine: the first 16550
 * console is at BM_OR1K_UART and the ELF entry point is honoured directly.
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>

/* Registers */
#define ZERO 0u
#define SP   1u   /* stack pointer */
#define FP   2u   /* frame pointer */
#define A0   3u
#define A1   4u
#define A2   5u
#define A3   6u
#define A4   7u
#define A5   8u
#define LR   9u
#define RV   11u
#define RVL  12u  /* second half of a 64-bit result */

/* Scratch (caller-saved only). */
#define S0   3u
#define S1   4u
#define S2   5u
#define S3   6u
#define S4   7u
#define S5   8u
#define S6  10u
#define S7  11u
#define S8  12u  /* address materialisation */
#define S9  13u

/* Fixup kinds. */
enum Or1kFixKind {
    OFIX_BRANCH = CF_OR1K_FIX_BRANCH,
    OFIX_JMP = CF_OR1K_FIX_JMP,
    OFIX_CORE_CALL = CF_OR1K_FIX_CORE_CALL,
    OFIX_STR = CF_OR1K_FIX_STR,
    OFIX_GLOB = CF_OR1K_FIX_GLOB,
    OFIX_CORE_ADDR = CF_OR1K_FIX_CORE_ADDR,
    OFIX_LABEL_ADDR = CF_OR1K_FIX_LABEL_ADDR,
    OFIX_TEXT_ADDR = CF_OR1K_FIX_TEXT_ADDR,
    OFIX_SWITCH_ENTRY = CF_OR1K_FIX_SWITCH_ENTRY,
    OFIX_EXTERN_CALL = CF_OR1K_FIX_EXTERN_CALL,
    OFIX_OBJ_EXTERN = CF_OR1K_FIX_OBJ_EXTERN
};

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} Or1kFixup;

typedef struct {
    uint16_t wire;
    uint8_t  wide;
    uint8_t  fp;      /* the parameter type is floating point */
} Or1kArg;

static uint8_t  *s_buf;
static uint32_t  s_off;
static uint32_t  s_cap;
static uint32_t  s_lbl[MAX_LABELS];
static uint32_t  s_all_lbl[MAX_LABELS];
static Or1kFixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static Or1kArg   s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static uint32_t  s_core_start;
static uint32_t  s_slot_base = 16;   /* linkage + saved callee-saved registers */
static int       s_saved_count;
static uint8_t   s_saved_regs[18];
static bool     s_va_home;       /* a variadic core saved r3-r8 */
static int32_t  s_va_base;       /* offset from fp to that saved block */
static int32_t  s_va_shift;      /* how far the linkage saves moved down */

static bool obj_mode(void) { return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; }

/* ---- base encoders ------------------------------------------------------- */

static void emit32(uint32_t insn) {
    if (s_off + 4u > s_cap) cf_die(0, "OR1K JIT buffer overflow");
    s_buf[s_off + 0] = (uint8_t)(insn >> 24);
    s_buf[s_off + 1] = (uint8_t)(insn >> 16);
    s_buf[s_off + 2] = (uint8_t)(insn >> 8);
    s_buf[s_off + 3] = (uint8_t)insn;
    s_off += 4u;
}

/* I-type: opcode, rd (25:21), ra (20:16), imm16. */
static inline uint32_t enc_i(uint32_t op, uint32_t rd, uint32_t ra, int32_t imm) {
    return (op << 26) | (rd << 21) | (ra << 16) | ((uint32_t)imm & 0xFFFFu);
}
/* ALU: opcode 0x38, rd (25:21), ra (20:16), rb (15:11), sub-op (10:0). */
static inline uint32_t enc_alu(uint32_t rd, uint32_t ra, uint32_t rb, uint32_t sub) {
    return (0x38u << 26) | (rd << 21) | (ra << 16) | (rb << 11) | (sub & 0x7FFu);
}
/* Compare: opcode 0x39, index (25:21), ra (20:16), rb (15:11). */
static inline uint32_t enc_cmp(uint32_t idx, uint32_t ra, uint32_t rb) {
    return (0x39u << 26) | (idx << 21) | (ra << 16) | (rb << 11);
}
/* Jump: opcode, 26-bit word offset. */
static inline uint32_t enc_j(uint32_t op, int32_t off) {
    return (op << 26) | ((uint32_t)off & 0x03FFFFFFu);
}
/* Store: opcode, imm is split 5 bits at 25:21 and 11 bits at 10:0,
 * base at 20:16, source at 15:11. */
static inline uint32_t enc_store(uint32_t op, uint32_t base, uint32_t src, int32_t imm) {
    return (op << 26) | ((((uint32_t)imm >> 11) & 0x1Fu) << 21) |
           (base << 16) | (src << 11) | ((uint32_t)imm & 0x7FFu);
}

/* ---- floating point ------------------------------------------------------ */

/* OpenRISC's FPU registers are the GPR file: a single occupies one register,
 * a double an even/odd pair with the high word in the even register. */
#define FA 4u   /* even pair 4/5  */
#define FB 6u   /* even pair 6/7  */
#define FC 10u  /* even pair 10/11 */
#define FT 12u  /* even pair 12/13 */

/* Three-operand single: sub is the 8-bit opcode tail. */
static void fp3_s(uint32_t d, uint32_t a, uint32_t b, uint32_t sub) {
    emit32((0x32u << 26) | (d << 21) | (a << 16) | (b << 11) | (sub & 0xFFu));
}
/* Three-operand double: all pair bits 0, sub includes the 0x10 double bit. */
static void fp3_d(uint32_t d, uint32_t a, uint32_t b, uint32_t sub) {
    emit32((0x32u << 26) | (d << 21) | (a << 16) | (b << 11) | (sub & 0xFFu));
}
static void fp_cvt_s(uint32_t d, uint32_t a, uint32_t sub) {
    emit32((0x32u << 26) | (d << 21) | (a << 16) | (sub & 0xFFu));
}
static void fp_cvt_d(uint32_t d, uint32_t a, uint32_t sub) {
    emit32((0x32u << 26) | (d << 21) | (a << 16) | (sub & 0xFFu));
}

/* ---- integer instructions ------------------------------------------------ */

static void m_nop(void)                    { emit32(0x15000000u); }
static void m_addi(uint32_t rd, uint32_t ra, int32_t i) { emit32(enc_i(0x27, rd, ra, i)); }
static void m_andi(uint32_t rd, uint32_t ra, uint32_t i) { emit32(enc_i(0x29, rd, ra, (int32_t)i)); }
static void m_ori(uint32_t rd, uint32_t ra, uint32_t i)  { emit32(enc_i(0x2a, rd, ra, (int32_t)i)); }
static void m_xori(uint32_t rd, uint32_t ra, uint32_t i) { emit32(enc_i(0x2b, rd, ra, (int32_t)i)); }
static void m_movhi(uint32_t rd, uint32_t k)             { emit32((0x06u << 26) | (rd << 21) | (k & 0xFFFFu)); }
static void m_slli(uint32_t rd, uint32_t ra, uint32_t l) { emit32((0x2eu << 26) | (rd << 21) | (ra << 16) | (l & 63u)); }
static void m_srli(uint32_t rd, uint32_t ra, uint32_t l) { emit32((0x2eu << 26) | (rd << 21) | (ra << 16) | (1u << 6) | (l & 63u)); }
static void m_srai(uint32_t rd, uint32_t ra, uint32_t l) { emit32((0x2eu << 26) | (rd << 21) | (ra << 16) | (2u << 6) | (l & 63u)); }

static void m_lwz(uint32_t rd, uint32_t ra, int32_t off) { emit32(enc_i(0x21, rd, ra, off)); }
static void m_lbz(uint32_t rd, uint32_t ra, int32_t off) { emit32(enc_i(0x23, rd, ra, off)); }
static void m_lbs(uint32_t rd, uint32_t ra, int32_t off) { emit32(enc_i(0x24, rd, ra, off)); }
static void m_lhz(uint32_t rd, uint32_t ra, int32_t off) { emit32(enc_i(0x25, rd, ra, off)); }
static void m_lhs(uint32_t rd, uint32_t ra, int32_t off) { emit32(enc_i(0x26, rd, ra, off)); }
static void m_sw(uint32_t base, uint32_t src, int32_t off) { emit32(enc_store(0x35, base, src, off)); }
static void m_sb(uint32_t base, uint32_t src, int32_t off) { emit32(enc_store(0x36, base, src, off)); }
static void m_sh(uint32_t base, uint32_t src, int32_t off) { emit32(enc_store(0x37, base, src, off)); }

static void m_add(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x000)); }
static void m_sub(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x002)); }
static void m_and(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x003)); }
static void m_or(uint32_t rd, uint32_t a, uint32_t b)  { emit32(enc_alu(rd, a, b, 0x004)); }
static void m_xor(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x005)); }
static void m_sll(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x008)); }
static void m_srl(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x048)); }
static void m_sra(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x088)); }
static void m_mul(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x306)); }
static void m_div(uint32_t rd, uint32_t a, uint32_t b) { emit32(enc_alu(rd, a, b, 0x309)); }
static void m_divu(uint32_t rd, uint32_t a, uint32_t b){ emit32(enc_alu(rd, a, b, 0x30a)); }
static void m_cmov(uint32_t rd, uint32_t a, uint32_t b){ emit32(enc_alu(rd, a, b, 0x00e)); }
/* l.fl1 rd, ra: index of the most significant set bit plus one (0 for 0). */
static void m_fl1(uint32_t rd, uint32_t ra)          { emit32(enc_alu(rd, ra, 0, 0x10f)); }

/* ---- pseudo-instructions ------------------------------------------------- */

static void li32(uint32_t rd, uint32_t val) {
    int32_t s = (int32_t)val;
    if (s >= -32768 && s <= 32767) { m_addi(rd, ZERO, s); return; }
    m_movhi(rd, val >> 16);
    if (val & 0xFFFFu) m_ori(rd, rd, val & 0xFFFFu);
}

static void add_imm32(uint32_t rd, uint32_t rs, int32_t imm) {
    if (imm == 0) { if (rd != rs) m_add(rd, rs, ZERO); return; }
    if (imm >= -32768 && imm <= 32767) { m_addi(rd, rs, imm); return; }
    li32(S8, (uint32_t)imm);
    m_add(rd, rs, S8);
}

static void move_reg(uint32_t rd, uint32_t rs) { m_add(rd, rs, ZERO); }

/* base-relative word load/store with 16-bit immediates, materialising the
 * address for larger displacements. */
static void lw_off(uint32_t rd, uint32_t base, int32_t off) {
    if (off >= -32768 && off <= 32767) { m_lwz(rd, base, off); return; }
    li32(S8, (uint32_t)off);
    m_add(S8, base, S8);
    m_lwz(rd, S8, 0);
}
static void sw_off(uint32_t base, uint32_t rs, int32_t off) {
    if (off >= -32768 && off <= 32767) { m_sw(base, rs, off); return; }
    li32(S8, (uint32_t)off);
    m_add(S8, base, S8);
    m_sw(S8, rs, 0);
}

/* Slots live below the linkage/register-save area.  s_slot_base grows with the
 * callee-saved registers the allocator handed out. */
static int32_t slot_disp(uint16_t slot) { return -(int32_t)s_slot_base - (int32_t)slot * 8; }
static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}
static void load_slot(uint32_t rd, uint16_t slot) { lw_off(rd, FP, slot_disp(slot)); }
static void store_slot(uint16_t slot, uint32_t rs) { sw_off(FP, rs, slot_disp(slot)); }

/* A wire (or Flip-Flop) either lives in a physical register r14..r31 chosen by
 * PnR or in a frame slot.  These helpers hide the difference: register homes
 * become moves, spilled homes become frame loads/stores. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void load_wire(const IPCore *core, uint32_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rd) move_reg(rd, w->reg); }
    else load_slot(rd, expr_slot(core, id));
}
static void store_wire(const IPCore *core, uint16_t id, uint32_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) move_reg(w->reg, rs); }
    else store_slot(expr_slot(core, id), rs);
}
static void load_local(uint32_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) move_reg(rd, f->phys); }
    else load_slot(rd, f->spill_idx);
}
static void store_local(const FlopSlot *f, uint32_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) move_reg(f->phys, rs); }
    else store_slot(f->spill_idx, rs);
}

/* Load the two words of a wide value: a floating-point double is a raw
 * pair (high word at the home, low word at home+4 - the frame order), while
 * an integer handle is the address of an 8-byte object. */
static void load_wide_pair(const IPCore *core, uint16_t wire, bool fp,
                           uint32_t rh, uint32_t rl) {
    const Node *wn = &g_cf.nodes[wire];
    if (fp) {
        if (wn->op == OP_CONST) {
            /* Rematerialised: the pool value is the f64 bit pattern. */
            uint64_t bits = (uint64_t)g_cf.consts[wn->imm];
            li32(rh, (uint32_t)(bits >> 32));
            li32(rl, (uint32_t)bits);
        } else if (reg_home(wn->reg)) {
            move_reg(rh, wn->reg);
            move_reg(rl, wn->reg + 1u);
        } else {
            int32_t d = slot_disp(expr_slot(core, wire));
            lw_off(rh, FP, d);
            lw_off(rl, FP, d + 4);
        }
        return;
    }
    load_wire(core, rh, wire);
    m_lwz(rl, rh, 4);
    m_lwz(rh, rh, 0);
}

/* fp-relative FP load/store into the GPR file (a double takes a pair). */
static void fp_ld(uint32_t r, uint16_t slot, bool f32) {
    lw_off(r, FP, slot_disp(slot));
    if (!f32) lw_off(r + 1u, FP, slot_disp(slot) + 4);
}
static void fp_st(uint16_t slot, uint32_t r, bool f32) {
    sw_off(FP, r, slot_disp(slot));
    if (!f32) sw_off(FP, r + 1u, slot_disp(slot) + 4);
}

/* A single-precision FP wire can live in a shared GPR home.  Doubles always
 * spill (their pair home is only used for Flip-Flops), so they keep using the
 * frame slot. */
static void pair_to_wire(const IPCore *core, uint16_t id, uint8_t r);
static void wire_to_pair(const IPCore *core, uint8_t r, uint16_t id);
static void fp_ld_wire(const IPCore *core, uint32_t r, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) {
        if (f32) { if (w->reg != r) move_reg(r, w->reg); }
        else     wire_to_pair(core, (uint8_t)r, id);   /* a double is a pair */
        return;
    }
    fp_ld(r, expr_slot(core, id), f32);
}
static void fp_st_wire(const IPCore *core, uint16_t id, uint32_t r, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) {
        if (f32) { if (w->reg != r) move_reg(w->reg, r); }
        else     pair_to_wire(core, id, (uint8_t)r);
        return;
    }
    fp_st(expr_slot(core, id), r, f32);
}

/* A double whose Flip-Flop home is a GPR pair occupies two consecutive words,
 * in the same order as an 8-byte frame slot.  These copy both words between a
 * pair home and a wire (which may itself have a pair home). */
static void pair_to_wire(const IPCore *core, uint16_t id, uint8_t r) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) {
        move_reg(w->reg, r);
        move_reg(w->reg + 1u, r + 1u);
    } else {
        uint16_t slot = expr_slot(core, id);
        sw_off(FP, r, slot_disp(slot));
        sw_off(FP, r + 1u, slot_disp(slot) + 4);
    }
}
static void wire_to_pair(const IPCore *core, uint8_t r, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) {
        move_reg(r, w->reg);
        move_reg(r + 1u, w->reg + 1u);
    } else {
        uint16_t slot = expr_slot(core, id);
        lw_off(r, FP, slot_disp(slot));
        lw_off(r + 1u, FP, slot_disp(slot) + 4);
    }
}


static bool node_f32(const Node *n);

/* ---- fixups -------------------------------------------------------------- */

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "OR1K fixup table overflow");
    s_fix[s_fix_cnt++] = (Or1kFixup){off, target, 0, kind};
}

/* movhi rd, 0 ; ori rd, rd, 0 - patched with an absolute address at the end. */
static void emit_addr(uint8_t kind, uint32_t target, uint32_t rd) {
    uint32_t at = s_off;
    m_movhi(rd, 0);
    m_ori(rd, rd, 0);
    add_fixup(kind, at, target);
}

static uint32_t rd_be32(uint32_t at) {
    uint32_t w;
    memcpy(&w, s_buf + at, 4);
    return __builtin_bswap32(w);
}
static void wr_be32(uint32_t at, uint32_t w) {
    w = __builtin_bswap32(w);
    memcpy(s_buf + at, &w, 4);
}

static void patch_addr(uint32_t at, uint32_t value) {
    uint32_t w0 = rd_be32(at), w1 = rd_be32(at + 4);
    w0 = (w0 & 0xFFFF0000u) | ((value >> 16) & 0xFFFFu);
    w1 = (w1 & 0xFFFF0000u) | (value & 0xFFFFu);
    wr_be32(at, w0);
    wr_be32(at + 4, w1);
}

/* Object mode: the %hi/%lo addend lives in the instruction pair itself
 * (OpenRISC ELF uses REL, not RELA). */
static void patch_pair_addend(uint32_t at, uint32_t a) {
    uint32_t w0 = rd_be32(at), w1 = rd_be32(at + 4);
    w0 = (w0 & 0xFFFF0000u) | ((a >> 16) & 0xFFFFu);
    w1 = (w1 & 0xFFFF0000u) | (a & 0xFFFFu);
    wr_be32(at, w0);
    wr_be32(at + 4, w1);
}

/* Emit a jump/branch with a placeholder offset; patch_j() fills it in. */
static uint32_t branch_placeholder(uint32_t op) {
    uint32_t at = s_off;
    emit32(enc_j(op, 0));
    m_nop();
    return at;
}

/* Patch a branch/jump word offset: OpenRISC computes target = at + n*4. */
static void patch_j(uint32_t at, uint32_t target) {
    int32_t disp = ((int32_t)target - (int32_t)at) >> 2;
    if (disp < -(1 << 25) || disp > (1 << 25) - 1)
        cf_die(0, "OR1K: branch displacement out of range (%d)", disp);
    uint32_t w = rd_be32(at);
    w = (w & 0xFC000000u) | ((uint32_t)disp & 0x03FFFFFFu);
    wr_be32(at, w);
}

/* ---- memory address ------------------------------------------------------ */

static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_wire(core, S0, n->in0);
    if (n->in1 != 0xffffu) {
        load_wire(core, S1, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) m_slli(S1, S1, sc);
        m_add(S0, S0, S1);
    }
    if (n->imm != 0) add_imm32(S0, S0, (int32_t)n->imm);
}

/* ---- epilogue ------------------------------------------------------------ */

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static void emit_epilogue(void) {
    for (int k = 0; k < s_saved_count; k++)
        m_lwz(s_saved_regs[k], FP, -12 - 4 * k + s_va_shift);
    m_addi(SP, FP, 0);
    m_lwz(LR, SP, -4 + s_va_shift);
    m_lwz(FP, SP, -8 + s_va_shift);
    emit32(0x44000000u | (LR << 11)); /* l.jr r9 */
    m_nop();
}

/* ---- argument staging ---------------------------------------------------- */

static uint32_t flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t  to_stack[MAX_CALL_ARGS];
    uint8_t  regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0;

    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        uint32_t need = s_args[k].wide ? 2u : 1u;
        if (s_args[k].wide && (reg & 1u)) reg++;
        if (reg + need <= 6u) {
            regno[k] = (uint8_t)reg;
            reg += need;
        } else {
            to_stack[k] = 1;
            if (s_args[k].wide && (stack_off & 4u)) stack_off += 4u;
            stkoff[k] = stack_off;
            stack_off += need * 4u;
        }
    }
    uint32_t total = (stack_off + 7u) & ~7u;
    if (total) m_addi(SP, SP, -(int32_t)total);

    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        if (s_args[k].wide) {
            load_wide_pair(core, s_args[k].wire, s_args[k].fp != 0, S0, S1);
            sw_off(SP, S0, (int32_t)stkoff[k]);         /* high word */
            sw_off(SP, S1, (int32_t)stkoff[k] + 4);     /* low word */
        } else {
            load_wire(core, S0, s_args[k].wire);
            sw_off(SP, S0, (int32_t)stkoff[k]);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_stack[k]) continue;
        if (s_args[k].wide) {
            load_wide_pair(core, s_args[k].wire, s_args[k].fp != 0,
                           A0 + regno[k], A0 + (uint32_t)regno[k] + 1u);  /* high word, low word */
        } else {
            load_wire(core, A0 + regno[k], s_args[k].wire);
        }
    }
    s_argc = 0;
    return total;
}

static void store_wide_pair(const IPCore *core, uint16_t id, uint32_t rh, uint32_t rl) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) {
        move_reg(w->reg, rh);
        move_reg(w->reg + 1u, rl);
    } else {
        uint16_t slot = expr_slot(core, id);
        sw_off(FP, rh, slot_disp(slot));
        sw_off(FP, rl, slot_disp(slot) + 4);
    }
}

static void store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if ((n->flags & FLAG_FLOAT) && !(n->flags & FLAG_F32)) {
        /* A double result is returned in the RV:RVL pair, high word first. */
        store_wide_pair(core, nid, RV, RVL);
        return;
    }
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        load_wire(core, S0, n->in2);
        m_sw(S0, RV, 0);    /* high word */
        m_sw(S0, RVL, 4);   /* low word */
        store_wire(core, nid, S0);
        return;
    }
    store_wire(core, nid, RV);
}

/* ---- comparisons --------------------------------------------------------- */

/* Comparison index for a condition code; *inv means branch/bit on the
 * negated result. */
static uint32_t cc_index(uint8_t cc, bool *inv) {
    *inv = false;
    switch (cc) {
    case CC_EQ: return 0;   /* sfeq  */
    case CC_NE: *inv = true; return 0;
    case CC_LT: return 12;  /* sflts */
    case CC_GE: *inv = true; return 12;
    case CC_GT: return 10;  /* sfgts */
    case CC_LE: return 13;  /* sfles */
    case CC_LO: return 4;   /* sfltu */
    case CC_HS: *inv = true; return 4;
    case CC_HI: return 2;   /* sfgtu */
    case CC_LS: return 5;   /* sfleu */
    default:    return 0;
    }
}

/* 0/1 value of `a <cc> b` in rd. */
static void cmp_value(uint8_t cc, uint32_t a, uint32_t b, uint32_t rd) {
    bool inv;
    uint32_t idx = cc_index(cc, &inv);
    emit32(enc_cmp(idx, a, b));
    m_addi(S6, ZERO, 1);
    m_cmov(rd, S6, ZERO);      /* rd = F ? 1 : 0 */
    if (inv) m_xori(rd, rd, 1);
}

/* Branch to a label id when `a <cc> b` holds. */
static void emit_branch_cc(uint8_t cc, uint32_t a, uint32_t b, uint32_t lbl) {
    bool inv;
    uint32_t idx = cc_index(cc, &inv);
    emit32(enc_cmp(idx, a, b));
    add_fixup(OFIX_BRANCH, s_off, lbl);
    emit32(enc_j(inv ? 0x03u : 0x04u, 0));   /* l.bnf / l.bf */
    m_nop();
}

/* ---- multiply high halves ------------------------------------------------ */

/* High 32 bits of ra*rb (unsigned), with the signed correction when `sign`.
 * The 16-bit decomposition uses temps S3-S9 only, so rd/ra/rb are never
 * clobbered while they are still live. */
static void emit_mulhi(uint32_t rd, uint32_t ra, uint32_t rb, bool sign) {
    uint32_t ah = S3, al = S4, bh = S5, bl = S6;
    uint32_t p1 = S7, p2 = S8, p3 = S9;
    m_srli(ah, ra, 16);
    m_andi(al, ra, 0xFFFFu);
    m_srli(bh, rb, 16);
    m_andi(bl, rb, 0xFFFFu);
    m_mul(p3, ah, bh);          /* ah*bh */
    m_mul(p1, ah, bl);          /* ah*bl */
    m_mul(p2, al, bh);          /* al*bh */
    m_mul(al, al, bl);          /* al*bl (al is dead after) */
    m_srli(al, al, 16);         /* p0 >> 16 */
    m_andi(ah, p1, 0xFFFFu);
    m_andi(bh, p2, 0xFFFFu);
    m_add(ah, ah, bh);
    m_add(ah, ah, al);
    m_srli(ah, ah, 16);         /* carry into the high word */
    m_srli(p1, p1, 16);
    m_srli(p2, p2, 16);
    m_add(p3, p3, p1);
    m_add(p3, p3, p2);
    m_add(p3, p3, ah);
    move_reg(rd, p3);
    if (sign) {
        /* signed high = unsigned high - (a<0 ? b : 0) - (b<0 ? a : 0) */
        emit32(enc_cmp(12 /* sflts */, ra, ZERO));
        m_cmov(ah, rb, ZERO);
        m_sub(rd, rd, ah);
        emit32(enc_cmp(12 /* sflts */, rb, ZERO));
        m_cmov(ah, ra, ZERO);
        m_sub(rd, rd, ah);
    }
}

/* ---- atomics ------------------------------------------------------------- */

/* l.msync: orders loads and stores (used for acquire/release and fences). */
#define M_MSYNC 0x22000000u

/* One 32-bit atomic operation on OpenRISC's l.lwa/l.swa pair.  l.swa sets
 * SR[F] on success.  in0 = address; LD/ST/ADD/RMW use in0/in1, CAS uses
 * in0 = address, in1 = expected-value pointer, in2 = desired. */
static void or1k_atomic(const IPCore *core, const Node *n) {
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(n->aux);
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    uint32_t fmask = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    bool le = !cf_target_big_endian();

    load_wire(core, S0, n->in0);   /* address */

    if (n->op == OP_ATOMIC_LD) {
        if (width == 1u) m_lbz(S1, S0, 0);
        else if (width == 2u) m_lhz(S1, S0, 0);
        else m_lwz(S1, S0, 0);
        if (acquire) emit32(M_MSYNC);
        store_wire(core, nid, S1);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        load_wire(core, S1, n->in1);
        if (release) emit32(M_MSYNC);
        if (width == 1u) m_sb(S0, S1, 0);
        else if (width == 2u) m_sh(S0, S1, 0);
        else m_sw(S0, S1, 0);
        return;
    }

    /* Sub-word objects are updated inside their aligned word, so a
     * read-modify-write on a byte is atomic with respect to the whole word.
     * A little-endian target shifts by the byte offset; a big-endian one by
     * the distance from the word's top. */
    li32(S9, (int32_t)fmask);
    if (width != 4u) {
        m_andi(S6, S0, 3);
        m_slli(S6, S6, 3);
        if (!le) { li32(S7, (uint32_t)((4u - width) * 8u)); m_sub(S6, S7, S6); }
        li32(S7, -4);              /* l.andi would zero-extend 0xfffc */
        m_and(S0, S0, S7);
    } else {
        li32(S6, 0);
    }
    m_sll(S7, S9, S6);      /* field mask, in place */
    m_xori(S8, S7, -1);     /* its complement */

    if (n->op == OP_ATOMIC_CAS) {
        load_wire(core, S4, n->in1);   /* expected pointer */
        load_wire(core, S3, n->in2);   /* desired value */
        if (width == 1u) m_lbz(S5, S4, 0);
        else if (width == 2u) m_lhz(S5, S4, 0);
        else m_lwz(S5, S4, 0);
        m_and(S3, S3, S9);
        m_sll(S3, S3, S6);             /* desired, in place */
        uint32_t retry = s_off;
        emit32(enc_i(0x1b, S2, S0, 0));            /* l.lwa s2, 0(s0) */
        m_srl(S1, S2, S6);
        m_and(S1, S1, S9);                         /* old field */
        emit32(enc_cmp(1 /* sfne */, S1, S5));
        uint32_t fail = branch_placeholder(0x04);  /* l.bf fail */
        m_and(S2, S2, S8);
        m_or(S2, S2, S3);
        emit32(enc_store(0x33, S0, S2, 0));        /* l.swa 0(s0), s2 */
        uint32_t again = branch_placeholder(0x03); /* l.bnf retry */
        m_addi(RV, ZERO, 1);
        uint32_t done = branch_placeholder(0x00);  /* l.j done */
        patch_j(fail, s_off);
        if (width == 1u) m_sb(S4, S1, 0);
        else if (width == 2u) m_sh(S4, S1, 0);
        else m_sw(S4, S1, 0);                      /* *expected = old value */
        m_addi(RV, ZERO, 0);
        patch_j(done, s_off);
        patch_j(again, retry);
        store_wire(core, nid, RV);
        return;
    }

    /* ADD / RMW: retry loop returning the old value. */
    load_wire(core, S1, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_off;
    emit32(enc_i(0x1b, S2, S0, 0));                /* l.lwa s2, 0(s0) */
    m_srl(S3, S2, S6);
    m_and(S3, S3, S9);                             /* old field */
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD: m_add(S5, S3, S1); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB: m_sub(S5, S3, S1); break;
    case ATOMIC_RMW_AND: m_and(S5, S3, S1); break;
    case ATOMIC_RMW_OR:  m_or(S5, S3, S1);  break;
    case ATOMIC_RMW_XOR: m_xor(S5, S3, S1); break;
    case ATOMIC_RMW_EXCHANGE: move_reg(S5, S1); break;
    default: cf_die(0, "OR1K: unsupported atomic RMW operation %u", rmw);
    }
    m_and(S5, S5, S9);                             /* keep it inside the field */
    m_sll(S5, S5, S6);
    m_and(S2, S2, S8);
    m_or(S2, S2, S5);
    emit32(enc_store(0x33, S0, S2, 0));            /* l.swa 0(s0), s2 */
    uint32_t again = branch_placeholder(0x03);     /* l.bnf retry */
    patch_j(again, retry);
    store_wire(core, nid, S3);
}

/* ---- per-core emission --------------------------------------------------- */


static void emit_core(IPCore *core) {
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    s_core_start = s_off;
    s_argc = 0;
    s_va_home = core->uses_va_start != 0;
    s_va_base = 0;
    s_va_shift = s_va_home ? -24 : 0;   /* the r3-r8 home */
    uint32_t core_fix_start = s_fix_cnt;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slots = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->reg < 32u) continue;   /* lives in a register: no frame slot */
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_BR_FCMP && n->op != OP_RET &&
            n->op != OP_MEM_ST && n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 7u) & ~7u;

    /* Save every callee-saved register the allocator handed out.  They sit just
     * below $fp/$lr and the slots start below them. */
    s_saved_count = 0;
    for (uint32_t r = 14; r < 32; r++)
        if (core->used_callee_mask & (1u << r)) s_saved_regs[s_saved_count++] = (uint8_t)r;
    s_slot_base = 16u + (s_va_home ? 24u : 0u) +
                  (((uint32_t)s_saved_count * 4u + 7u) & ~7u);


    s_frame_bytes = ((s_slot_base + max_slots * 8u + local_mem) + 7u) & ~7u;

    /* Prologue: allocate the frame, save $lr/$fp and the callee-saved
     * registers above it, $fp = caller $sp. */
    if (s_frame_bytes <= 32767u) {
        m_addi(SP, SP, -(int32_t)s_frame_bytes);
        sw_off(SP, LR, (int32_t)s_frame_bytes - 4 + s_va_shift);
        sw_off(SP, FP, (int32_t)s_frame_bytes - 8 + s_va_shift);
        m_addi(FP, SP, (int32_t)s_frame_bytes);
    } else {
        /* 16-bit displacement limit: r12/r13 are scratch and carry no
         * argument at entry. */
        li32(S8, s_frame_bytes);
        m_sub(SP, SP, S8);
        m_add(S9, SP, S8);              /* caller $sp */
        sw_off(S9, LR, -4 + s_va_shift);
        sw_off(S9, FP, -8 + s_va_shift);
        move_reg(FP, S9);
    }
    for (int k = 0; k < s_saved_count; k++)
        m_sw(FP, s_saved_regs[k], -12 - 4 * k + s_va_shift);
    if (s_va_home) {
        s_va_base = -24;
        for (uint32_t r = 0; r < 6u; r++) sw_off(FP, A0 + r, -24 + (int32_t)(4u * r));
    }

    {
        uint32_t reg = 0, stack_off = 0;
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            bool wide = ty_is_wide_int(pty) || (ty_is_float(pty) && !ty_is_f32(pty));
            uint32_t need = wide ? 2u : 1u;
            if (wide && (reg & 1u)) reg++;
            if (reg + need <= 6u) {
                if (wide) {
                    const FlopSlot *pf = &core->slots[p];
                    bool fpair = pf->is_fp && reg_home(pf->phys) && !pf->is_f32;
                    /* A double is an FP slot with a spill home, not a wide-int
                     * object: quad_offset is only set for the latter. */
                    int32_t off = pf->is_fp
                        ? slot_disp(pf->spill_idx)
                        : (int32_t)g_cf.body_params[core->body_param_offset + p].quad_offset -
                          (int32_t)s_frame_bytes;
                    if (fpair) {
                        /* same word order as the frame slot it replaces:
                         * high word in the first register of the pair */
                        move_reg((uint32_t)pf->phys, A0 + reg);
                        move_reg((uint32_t)pf->phys + 1u, A0 + reg + 1u);
                    } else {
                        sw_off(FP, A0 + reg, off);          /* high word first */
                        sw_off(FP, A0 + reg + 1u, off + 4); /* low word */
                    }
                } else {
                    store_local(&core->slots[p], A0 + reg);
                }
                reg += need;
            } else {
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    const FlopSlot *pf = &core->slots[p];
                    bool fpair = pf->is_fp && reg_home(pf->phys) && !pf->is_f32;
                    int32_t off = pf->is_fp
                        ? slot_disp(pf->spill_idx)
                        : (int32_t)g_cf.body_params[core->body_param_offset + p].quad_offset -
                          (int32_t)s_frame_bytes;
                    lw_off(S9, FP, (int32_t)stack_off);      /* high word */
                    lw_off(S8, FP, (int32_t)stack_off + 4);  /* low word */
                    if (fpair) {
                        move_reg((uint32_t)pf->phys, S9);
                        move_reg((uint32_t)pf->phys + 1u, S8);
                    } else {
                        sw_off(FP, S9, off);
                        sw_off(FP, S8, off + 4);
                    }
                    stack_off += 8;
                } else {
                    lw_off(S9, FP, (int32_t)stack_off);
                    store_local(&core->slots[p], S9);
                    stack_off += 4;
                }
            }
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) { s_lbl[n->imm] = s_off; s_all_lbl[n->imm] = s_off; }
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                if (n->flags & FLAG_F32) {
                    li32(S0, (uint32_t)bits);
                    store_wire(core, i, S0);
                } else {
                    /* native big-endian double: high word first */
                    li32(S0, (uint32_t)(bits >> 32));
                    store_wire(core, i, S0);
                    li32(S0, (uint32_t)bits);
                    sw_off(FP, S0, slot_disp(dst) + 4);
                }
                break;
            }
            li32(S0, (uint32_t)g_cf.consts[n->imm]);
            store_wire(core, i, S0);
            break;
        case OP_FFLOP_RD: {
            const FlopSlot *f = &core->slots[n->imm];
            if (f->is_fp && reg_home(f->phys) && !f->is_f32) {
                pair_to_wire(core, i, (uint8_t)f->phys);
            } else {
                load_local(S0, f);
                store_wire(core, i, S0);
            }
            break;
        }
        case OP_FFLOP_WR: {
            const FlopSlot *f = &core->slots[n->imm];
            if (f->is_fp && reg_home(f->phys) && !f->is_f32) {
                wire_to_pair(core, (uint8_t)f->phys, n->in0);
            } else {
                load_wire(core, S0, n->in0);
                store_local(f, S0);
            }
            break;
        }
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            load_wire(core, S0, n->in0);
            store_wire(core, i, S0);
            break;
        case OP_SXTB:
            load_wire(core, S0, n->in0);
            m_slli(S0, S0, 24);
            m_srai(S0, S0, 24);
            store_wire(core, i, S0);
            break;
        case OP_SXTH:
            load_wire(core, S0, n->in0);
            m_slli(S0, S0, 16);
            m_srai(S0, S0, 16);
            store_wire(core, i, S0);
            break;
        case OP_UXTB:
            load_wire(core, S0, n->in0);
            m_andi(S0, S0, 0xFFu);
            store_wire(core, i, S0);
            break;
        case OP_UXTH:
            load_wire(core, S0, n->in0);
            m_andi(S0, S0, 0xFFFFu);
            store_wire(core, i, S0);
            break;
        case OP_ADD:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_add(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_SUB:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_sub(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_ADD_IMM:
            load_wire(core, S0, n->in0);
            add_imm32(S0, S0, (int32_t)n->imm);
            store_wire(core, i, S0);
            break;
        case OP_SUB_IMM:
            load_wire(core, S0, n->in0);
            add_imm32(S0, S0, -(int32_t)n->imm);
            store_wire(core, i, S0);
            break;
        case OP_NEG:
            load_wire(core, S0, n->in0);
            m_sub(S0, ZERO, S0);
            store_wire(core, i, S0);
            break;
        case OP_ABS:
            load_wire(core, S0, n->in0);
            m_srai(S1, S0, 31);
            m_xor(S0, S0, S1);
            m_sub(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_BITNOT:
            load_wire(core, S0, n->in0);
            m_addi(S1, ZERO, -1);
            m_xor(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_LNOT:
            load_wire(core, S0, n->in0);
            emit32(enc_cmp(0 /* sfeq */, S0, ZERO));
            m_addi(S1, ZERO, 1);
            m_cmov(S0, S1, ZERO);
            store_wire(core, i, S0);
            break;
        case OP_MUL:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_mul(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_SDIV:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_div(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_UDIV:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_divu(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_SMOD:
        case OP_UMOD:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            if (n->op == OP_SMOD) m_div(S2, S0, S1);
            else                  m_divu(S2, S0, S1);
            m_mul(S2, S2, S1);
            m_sub(S0, S0, S2);   /* a - q*b */
            store_wire(core, i, S0);
            break;
        case OP_AND:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_and(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_OR:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_or(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_XOR:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_xor(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_AND_IMM:
            load_wire(core, S0, n->in0);
            li32(S1, (uint32_t)g_cf.consts[n->imm]);
            m_and(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_SHL_IMM:
            load_wire(core, S0, n->in0);
            m_slli(S0, S0, (uint32_t)n->aux);
            store_wire(core, i, S0);
            break;
        case OP_LSR_IMM:
            load_wire(core, S0, n->in0);
            if (n->aux) m_srli(S0, S0, (uint32_t)n->aux);
            store_wire(core, i, S0);
            break;
        case OP_ASR_IMM:
            load_wire(core, S0, n->in0);
            m_srai(S0, S0, (uint32_t)n->aux);
            store_wire(core, i, S0);
            break;
        case OP_SHL:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_sll(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_LSR:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_srl(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_ASR:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_sra(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_DSP_ADD_SHL:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_slli(S1, S1, (uint32_t)n->aux);
            m_add(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_DSP_ADD_ASR:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            m_srai(S1, S1, (uint32_t)n->aux);
            m_add(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_DSP_MADD:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            load_wire(core, S2, n->in2);
            m_mul(S0, S0, S1);
            m_add(S0, S0, S2);
            store_wire(core, i, S0);
            break;
        case OP_DSP_MSUB:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            load_wire(core, S2, n->in2);
            m_mul(S0, S0, S1);
            m_sub(S0, S2, S0);
            store_wire(core, i, S0);
            break;
        case OP_SMULH:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            emit_mulhi(S2, S0, S1, true);
            store_wire(core, i, S2);
            break;
        case OP_MULHI32:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            emit_mulhi(S2, S0, S1, false);
            store_wire(core, i, S2);
            break;
        case OP_POPCNT: {
            /* SWAR population count over 32 bits. */
            load_wire(core, S0, n->in0);
            m_srli(S1, S0, 1);
            li32(S2, 0x55555555u);
            m_and(S1, S1, S2);
            m_sub(S0, S0, S1);
            m_srli(S1, S0, 2);
            li32(S2, 0x33333333u);
            m_and(S1, S1, S2);
            m_and(S0, S0, S2);
            m_add(S0, S0, S1);
            m_srli(S1, S0, 4);
            m_add(S0, S0, S1);
            li32(S2, 0x0F0F0F0Fu);
            m_and(S0, S0, S2);
            li32(S2, 0x01010101u);
            m_mul(S0, S0, S2);
            m_srli(S0, S0, 24);
            store_wire(core, i, S0);
            break;
        }
        case OP_CLZ:
            /* The IR contract is the 64-bit leading-zero count.  Since
             * fl1(x) = 32 - clz32(x), the answer is simply 64 - fl1(x). */
            load_wire(core, S0, n->in0);
            m_fl1(S1, S0);
            li32(S0, 64);
            m_sub(S0, S0, S1);
            store_wire(core, i, S0);
            break;
        case OP_CTZ:
            /* ctz32(x) = fl1(x & -x) - 1, and 64 when x is zero. */
            load_wire(core, S0, n->in0);
            m_sub(S1, ZERO, S0);
            m_and(S1, S0, S1);
            m_fl1(S2, S1);
            m_addi(S2, S2, -1);
            emit32(enc_cmp(0 /* sfeq */, S0, ZERO));
            m_addi(S3, ZERO, 64);
            m_cmov(S2, S3, S2);                        /* zero input -> 64 */
            store_wire(core, i, S2);
            break;
        case OP_CMP:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            cmp_value((uint8_t)n->aux, S0, S1, S2);
            store_wire(core, i, S2);
            break;
        case OP_CMP_IMM:
            load_wire(core, S0, n->in0);
            li32(S1, (uint32_t)(int32_t)n->imm);
            cmp_value((uint8_t)n->aux, S0, S1, S2);
            store_wire(core, i, S2);
            break;
        case OP_MUX: {
            load_wire(core, S0, n->in2);
            load_wire(core, S1, n->in1);
            load_wire(core, S2, n->in0);
            emit32(enc_cmp(1 /* sfne */, S0, ZERO));
            m_cmov(S1, S2, S1);   /* cond != 0 ? in0 : in1 */
            store_wire(core, i, S1);
            break;
        }
        case OP_MUX_CMP_IMM: {
            load_wire(core, S0, n->in2);
            li32(S1, (uint32_t)(int32_t)n->imm);
            cmp_value((uint8_t)n->aux, S0, S1, S3);   /* 0/1 */
            load_wire(core, S1, n->in1);
            load_wire(core, S2, n->in0);
            emit32(enc_cmp(1 /* sfne */, S3, ZERO));
            m_cmov(S1, S2, S1);
            store_wire(core, i, S1);
            break;
        }
        case OP_MUX_TST1: {
            load_wire(core, S0, n->in2);
            load_wire(core, S1, n->in0);
            load_wire(core, S2, n->in1);
            m_andi(S3, S0, 1);
            if (n->aux) add_imm32(S2, S2, (int32_t)n->aux);
            emit32(enc_cmp(1 /* sfne */, S3, ZERO));
            m_cmov(S1, S2, S1);
            store_wire(core, i, S1);
            break;
        }
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            uint32_t sub = n->op == OP_FADD ? 0u : n->op == OP_FSUB ? 1u
                         : n->op == OP_FMUL ? 2u : 3u;
            if (f32) fp3_s(FC, FA, FB, sub);
            else     fp3_d(FC, FA, FB, sub + 0x10u);
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_FNEG:
        case OP_FABS: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            li32(FT, n->op == OP_FNEG ? 0x80000000u : 0x7FFFFFFFu);
            /* The high word carries the sign: flip it for neg, clear it for
             * abs (an XOR with 0x7fffffff would also invert the exponent). */
            if (n->op == OP_FNEG) m_xor(FC, FA, FT); else m_and(FC, FA, FT);
            if (!f32) move_reg(FC + 1u, FA + 1u);
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_FSQRT: {
            /* No hardware square root: Newton's iteration
             * y <- (y + x/y)/2 seeded with half the exponent, so y0 is
             * within a factor of two of the root and six steps reach the
             * full 53-bit mantissa.  f32 goes through double. */
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            if (f32) {
                emit32((0x32u << 26) | (FB << 21) | (FA << 16) | 0x34u);  /* lf.stod.d */
                move_reg(FA, FB); move_reg(FA + 1u, FB + 1u);
            }
            m_srli(FT, FA, 20);
            m_andi(FT, FT, 0x7FF);
            m_addi(FT, FT, -1023);
            m_srai(FT, FT, 1);
            m_addi(FT, FT, 1023);
            m_slli(FT, FT, 20);
            move_reg(FB, FT);
            m_addi(FB + 1u, ZERO, 0);
            li32(FT, 0x3FE00000u);          /* 0.5 */
            li32(FT + 1u, 0);
            for (int k = 0; k < 6; k++) {
                fp3_d(FC, FA, FB, 0x13);    /* x / y */
                fp3_d(FB, FB, FC, 0x10);    /* y + x/y */
                fp3_d(FB, FB, FT, 0x12);    /* * 0.5 */
            }
            if (f32) {
                emit32((0x32u << 26) | (FC << 21) | (FB << 16) | 0x35u);  /* lf.dtos.d */
                fp_st_wire(core, i, FC, true);
            }
            else     { fp_st_wire(core, i, FB, false); }
            break;
        }
        case OP_FFLOOR: {
            /* trunc(x) = itof(ftoi(x)); floor subtracts 1.0 when x is below
             * it.  lf.ftoi.d yields a 64-bit pair, so the correction is a
             * floating-point subtraction, not an integer decrement. */
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            if (f32) { fp_cvt_s(FB, FA, 0x05); fp_cvt_s(FC, FB, 0x04); fp3_s(0, FA, FC, 0x0c); }
            else     { fp_cvt_d(FB, FA, 0x15); fp_cvt_d(FC, FB, 0x14); fp3_d(0, FA, FC, 0x1c); }
            uint32_t skip = branch_placeholder(0x03);  /* l.bnf: x >= trunc(x) */
            if (f32) { li32(FT, 0x3F800000u); fp3_s(FC, FC, FT, 0x01); }
            else     { li32(FT, 0x3FF00000u); li32(FT + 1u, 0); fp3_d(FC, FC, FT, 0x11); }
            patch_j(skip, s_off);
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_FMIN:
        case OP_FMAX: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            uint32_t sub = (n->op == OP_FMIN ? 0x0cu : 0x0au) + (f32 ? 0u : 0x10u);
            if (f32) fp3_s(0, FA, FB, sub); else fp3_d(0, FA, FB, sub);
            m_cmov(FC, FA, FB);
            if (!f32) m_cmov(FC + 1u, FA + 1u, FB + 1u);
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_DSP_FMADD: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FC, n->in2, f32);
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            if (f32) fp3_s(FC, FA, FB, 0x07); else fp3_d(FC, FA, FB, 0x17);
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_DSP_FMSUB: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FC, n->in2, f32);
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            if (f32) { fp3_s(FT, FA, FB, 0x02); fp3_s(FC, FC, FT, 0x01); }
            else     { fp3_d(FT, FA, FB, 0x12); fp3_d(FC, FC, FT, 0x11); }
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_FCMP: {
            bool f32 = node_f32(n);
            uint8_t cc = (uint8_t)n->aux;
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            /* After the optional swap, < and > use sflt and <= / >= use sfle. */
            uint32_t sub = (cc == CC_LT || cc == CC_GT) ? 0x0cu
                         : (cc == CC_LE || cc == CC_GE) ? 0x0du : 0x08u;
            bool swap = (cc == CC_GT || cc == CC_GE);
            if (f32) fp3_s(0, swap ? FB : FA, swap ? FA : FB, sub);
            else     fp3_d(0, swap ? FB : FA, swap ? FA : FB, sub + 0x10u);
            m_addi(FA, ZERO, 1);
            m_cmov(FB, FA, ZERO);
            if (cc == CC_NE) m_xori(FB, FB, 1);
            store_wire(core, i, FB);
            break;
        }
        case OP_ITOF:
        case OP_UTOF: {
            bool f32 = node_f32(n);
            load_wire(core, FA, n->in0);
            if (!f32) {
                /* lf.itof.d converts the 64-bit integer pair (rA:rA+1), high
                 * word first (rB is not an operand).  So put the 32-bit int in
                 * the low word: zero-extended for unsigned, sign-extended for
                 * signed.  The pair already spans the full range, so no 2^31
                 * adjustment is needed. */
                if (n->op == OP_UTOF) m_addi(S8, ZERO, 0);
                else                  m_srai(S8, FA, 31);
                move_reg(S9, FA);
                fp_cvt_d(FC, S8, 0x14);
                fp_st_wire(core, i, FC, false);
                break;
            }
            uint32_t neg = 0, done = 0;
            if (n->op == OP_UTOF) {
                emit32(enc_cmp(11 /* sfges */, FA, ZERO));
                neg = branch_placeholder(0x03);   /* l.bnf: negative path */
                if (f32) fp_cvt_s(FC, FA, 0x04); else fp_cvt_d(FC, FA, 0x14);
                done = branch_placeholder(0x00);  /* l.j done */
                /* x >= 2^31: convert x - 2^31 (now < 2^31, exact) and add
                 * 2^31 back.  Halving and doubling instead would drop the
                 * low bit: a double holds all 32 bits exactly. */
                li32(FB, 0x80000000u);
                m_xor(FA, FA, FB);
                if (f32) fp_cvt_s(FC, FA, 0x04); else fp_cvt_d(FC, FA, 0x14);
                li32(FB, f32 ? 0x4F000000u : 0x41E00000u);
                if (!f32) li32(FB + 1u, 0);
                if (f32) fp3_s(FC, FC, FB, 0x00); else fp3_d(FC, FC, FB, 0x10);
                patch_j(neg, s_off);
                patch_j(done, s_off);
            } else {
                if (f32) fp_cvt_s(FC, FA, 0x04); else fp_cvt_d(FC, FA, 0x14);
            }
            fp_st_wire(core, i, FC, f32);
            break;
        }
        case OP_FTOI:
        case OP_FTOU: {
            bool f32 = node_f32(n);
            fp_ld_wire(core, FA, n->in0, f32);
            if (!f32) {
                /* lf.ftoi.d converts to a 64-bit integer pair (high word in
                 * FC, low word in FC+1); every 32-bit result is its low word,
                 * so the unsigned 2^31 adjustment the 32-bit signed form
                 * needs does not apply. */
                fp_cvt_d(FC, FA, 0x15);
                store_wire(core, i, FC + 1u);
                break;
            }
            if (n->op == OP_FTOU) {
                li32(FB, 0x4F000000u);                /* 2^31 */
                fp3_s(0, FA, FB, 0x0cu);
                uint32_t big = branch_placeholder(0x03);  /* l.bnf: x >= 2^31 */
                fp_cvt_s(FC, FA, 0x05);
                uint32_t done = branch_placeholder(0x00);
                fp3_s(FT, FA, FB, 0x01);
                fp_cvt_s(FC, FT, 0x05);
                li32(FA, 0x80000000u);
                m_add(FC, FC, FA);
                patch_j(big, s_off);
                patch_j(done, s_off);
            } else {
                fp_cvt_s(FC, FA, 0x05);
            }
            store_wire(core, i, FC);
            break;
        }
        case OP_F32_TO_F64:
            fp_ld_wire(core, FA, n->in0, true);
            emit32((0x32u << 26) | (FC << 21) | (FA << 16) | 0x34u);  /* lf.stod.d */
            fp_st_wire(core, i, FC, false);
            break;
        case OP_F64_TO_F32:
            fp_ld_wire(core, FA, n->in0, false);
            emit32((0x32u << 26) | (FC << 21) | (FA << 16) | 0x35u);  /* lf.dtos.d */
            fp_st_wire(core, i, FC, true);
            break;
        case OP_ATOMIC_FENCE:
            emit32(M_MSYNC);
            break;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            or1k_atomic(core, n);
            break;
        case OP_STACK_ADDR:
            add_imm32(S0, FP, (int32_t)n->imm - (int32_t)s_frame_bytes);
            store_wire(core, i, S0);
            break;
        case OP_VA_BASE:
            if (n->aux != VA_STACK)
                cf_die(0, "OpenRISC: only the stack va_list area is supported");
            add_imm32(S0, FP, s_va_base + (int32_t)n->imm);
            store_wire(core, i, S0);
            break;
        case OP_ALLOCA:
            load_wire(core, S0, n->in0);
            m_lwz(S0, S0, 4);        /* low word of the 64-bit size */
            m_addi(S0, S0, 15);
            li32(S1, 0xFFFFFFF0u);
            m_and(S0, S0, S1);
            m_sub(SP, SP, S0);
            move_reg(S0, SP);
            store_wire(core, i, S0);
            break;
        case OP_STR_ADDR:
            emit_addr(OFIX_STR, (uint32_t)n->imm, S0);
            store_wire(core, i, S0);
            break;
        case OP_GLOB_ADDR:
            emit_addr(OFIX_GLOB, (uint32_t)n->imm, S0);
            store_wire(core, i, S0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1) {
                if (!obj_mode()) cf_die(0, "OR1K: external function addresses require object mode");
                emit_addr(OFIX_OBJ_EXTERN, (uint32_t)n->imm, S0);
            } else {
                emit_addr(OFIX_CORE_ADDR, (uint32_t)n->imm, S0);
            }
            store_wire(core, i, S0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { m_lwz(S0, S0, 0); store_wire(core, i, S0); break; }
            if (mk == MEM_F64) {
                /* A double is a word pair: store both words to the pair
                 * home, not just the first one to a register and the second
                 * to a slot nobody reads. */
                m_lwz(S1, S0, 0);
                m_lwz(S2, S0, 4);
                if (reg_home(n->reg)) {
                    move_reg(n->reg, S1);
                    move_reg(n->reg + 1u, S2);
                } else {
                    sw_off(FP, S1, slot_disp(dst));
                    sw_off(FP, S2, slot_disp(dst) + 4);
                }
                break;
            }
            if (mk == MEM_I64) {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                int32_t d = slot_disp(expr_slot(core, i));
                m_lwz(S1, S0, 0);
                sw_off(FP, S1, d);
                m_lwz(S1, S0, 4);
                sw_off(FP, S1, d + 4);
                add_imm32(S0, FP, d);
                store_wire(core, i, S0);
                break;
            }
            switch (mk) {
            case MEM_I8:  m_lbs(S0, S0, 0); break;
            case MEM_U8:  m_lbz(S0, S0, 0); break;
            case MEM_I16: m_lhs(S0, S0, 0); break;
            case MEM_U16: m_lhz(S0, S0, 0); break;
            case MEM_I32:
            case MEM_U32: m_lwz(S0, S0, 0); break;
            default: cf_die(0, "OR1K: unsupported memory load kind %u", mk);
            }
            store_wire(core, i, S0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_F32) { load_wire(core, S1, n->in2); m_sw(S0, S1, 0); break; }
            if (mk == MEM_F64) {
                const Node *vw = &g_cf.nodes[n->in2];
                if (reg_home(vw->reg)) {
                    move_reg(S1, vw->reg);
                    move_reg(S2, vw->reg + 1u);
                } else {
                    uint16_t sl = expr_slot(core, n->in2);
                    lw_off(S1, FP, slot_disp(sl));
                    lw_off(S2, FP, slot_disp(sl) + 4);
                }
                m_sw(S0, S1, 0);
                m_sw(S0, S2, 4);
                break;
            }
            if (mk == MEM_I64) {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object (copy word for word,
                 * which keeps the target's native word order). */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    uint32_t lo = (uint32_t)bits, hi = (uint32_t)(bits >> 32);
                    li32(S1, cf_target_big_endian() ? hi : lo);
                    m_sw(S0, S1, 0);
                    li32(S1, cf_target_big_endian() ? lo : hi);
                    m_sw(S0, S1, 4);
                } else {
                    m_lwz(S2, S1, 4);
                    m_sw(S0, S2, 4);
                    m_lwz(S2, S1, 0);
                    m_sw(S0, S2, 0);
                }
                break;
            }
            load_wire(core, S1, n->in2);
            switch (mk) {
            case MEM_I8:
            case MEM_U8:  m_sb(S0, S1, 0); break;
            case MEM_I16:
            case MEM_U16: m_sh(S0, S1, 0); break;
            case MEM_I32:
            case MEM_U32: m_sw(S0, S1, 0); break;
            default: cf_die(0, "OR1K: unsupported memory store kind %u", mk);
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            load_wire(core, S0, n->in0);
            if (n->in1 != 0xffffu) load_wire(core, S1, n->in1);
            li32(S2, (uint32_t)n->imm);
            {
                uint32_t loop = s_off;
                if (n->in1 != 0xffffu) { m_lbz(S3, S1, 0); m_addi(S1, S1, 1); }
                else                  li32(S3, 0);
                m_sb(S0, S3, 0);
                m_addi(S0, S0, 1);
                m_addi(S2, S2, -1);
                emit32(enc_cmp(1 /* sfne */, S2, ZERO));
                emit32(enc_j(0x04 /* bf */, ((int32_t)loop - (int32_t)s_off) >> 2));
                m_nop();
            }
            break;
        case OP_PEEK8:
        case OP_PEEK32:
            load_wire(core, S0, n->in0);
            if (n->op == OP_PEEK8) m_lbz(S0, S0, 0);
            else                  m_lwz(S0, S0, 0);
            store_wire(core, i, S0);
            break;
        case OP_POKE8:
        case OP_POKE32:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            if (n->op == OP_POKE8) m_sb(S0, S1, 0);
            else                  m_sw(S0, S1, 0);
            break;
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (Or1kArg){
                    n->in0,
                    (uint8_t)(n->imm == 8 ||
                              ((n->flags & FLAG_FLOAT) && !(n->flags & FLAG_F32))),
                    (uint8_t)((n->flags & FLAG_FLOAT) != 0) };
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_args(core);
            add_fixup(OFIX_CORE_CALL, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x01 /* jal */, 0));
            m_nop();
            if (arg_stk > 0u) m_addi(SP, SP, (int32_t)arg_stk);
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_call_result(core, n, i);
            }
            break;
        }
        case OP_CALL_IND: {
            uint32_t arg_stk = flush_args(core);
            load_wire(core, S9, n->in0);
            emit32(0x48000000u | (S9 << 11)); /* l.jalr r9 */
            m_nop();
            if (arg_stk > 0u) m_addi(SP, SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = flush_args(core);
            if (obj_mode()) {
                add_fixup(OFIX_EXTERN_CALL, s_off, (uint32_t)n->imm);
                emit32(enc_j(0x01, 0));
                m_nop();
                if (arg_stk > 0u) m_addi(SP, SP, (int32_t)arg_stk);
                store_call_result(core, n, i);
                break;
            }
            if (strcmp(fn, "putchar") == 0) {
                li32(S6, BM_OR1K_UART);
                uint32_t wait = s_off;
                m_lbz(S7, S6, (int32_t)BM_OR1K_UART_LSR);
                m_andi(S7, S7, 0x20u);
                emit32(enc_cmp(0 /* sfeq */, S7, ZERO));
                emit32(enc_j(0x04 /* bf */, ((int32_t)wait - (int32_t)s_off) >> 2));
                m_nop();
                m_sb(S6, A0, 0);
                m_addi(RV, ZERO, 0);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                emit32(enc_j(0x00, 0)); m_nop(); /* spin */
            } else {
                cf_die(0, "OR1K: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) m_addi(SP, SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_JMP:
            add_fixup(OFIX_JMP, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x00, 0));
            m_nop();
            break;
        case OP_JMP_IND:
            load_wire(core, S9, n->in0);
            emit32(0x44000000u | (S9 << 11)); /* l.jr */
            m_nop();
            break;
        case OP_LABEL_ADDR:
            emit_addr(OFIX_LABEL_ADDR, (uint32_t)n->imm, S0);
            store_wire(core, i, S0);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, S0, n->in0);
            if (min_v != 0) add_imm32(S0, S0, (int32_t)(0 - min_v));
            li32(S1, cnt);
            emit32(enc_cmp(3 /* sfgeu */, S0, S1));
            add_fixup(OFIX_BRANCH, s_off, def);
            emit32(enc_j(0x04, 0)); m_nop();   /* bf -> default */
            uint32_t fix_idx = s_fix_cnt;
            emit_addr(OFIX_TEXT_ADDR, 0, S2);  /* la S2, table */
            m_slli(S0, S0, 2);
            m_add(S2, S2, S0);
            m_lwz(S3, S2, 0);
            emit32(0x44000000u | (S3 << 11)); /* l.jr */
            m_nop();
            uint32_t table = s_off;
            s_fix[fix_idx].target = table;
            s_fix[fix_idx].extra = s_core_start;
            for (uint32_t k = 0; k < cnt; k++) {
                add_fixup(OFIX_SWITCH_ENTRY, s_off, g_cf.switch_labels[entry_off + k]);
                s_fix[s_fix_cnt - 1].extra = s_core_start;
                emit32(0);
            }
            break;
        }
        case OP_BRZ:
            load_wire(core, S0, n->in0);
            emit32(enc_cmp(0 /* sfeq */, S0, ZERO));
            add_fixup(OFIX_BRANCH, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x04, 0)); m_nop();   /* bf */
            break;
        case OP_BRNZ:
            load_wire(core, S0, n->in0);
            emit32(enc_cmp(1 /* sfne */, S0, ZERO));
            add_fixup(OFIX_BRANCH, s_off, (uint32_t)n->imm);
            emit32(enc_j(0x04, 0)); m_nop();   /* bf */
            break;
        case OP_BR_CMP:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            emit_branch_cc((uint8_t)n->aux, S0, S1, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, S0, n->in0);
            li32(S1, (uint32_t)(int32_t)(int16_t)n->next);
            emit_branch_cc((uint8_t)n->aux, S0, S1, (uint32_t)n->imm);
            break;
        case OP_BR_FCMP: {
            bool f32 = node_f32(n);
            uint8_t cc = (uint8_t)n->aux;
            fp_ld_wire(core, FA, n->in0, f32);
            fp_ld_wire(core, FB, n->in1, f32);
            /* After the optional swap, < and > use sflt and <= / >= use sfle. */
            uint32_t sub = (cc == CC_LT || cc == CC_GT) ? 0x0cu
                         : (cc == CC_LE || cc == CC_GE) ? 0x0du : 0x08u;
            bool swap = (cc == CC_GT || cc == CC_GE);
            if (f32) fp3_s(0, swap ? FB : FA, swap ? FA : FB, sub);
            else     fp3_d(0, swap ? FB : FA, swap ? FA : FB, sub + 0x10u);
            add_fixup(OFIX_BRANCH, s_off, (uint32_t)n->imm);
            /* The compare sets the FP flag when the chosen condition holds;
             * != is expressed as equality, so it branches on the clear flag. */
            emit32(enc_j(cc == CC_NE ? 0x03u : 0x04u, 0));  /* l.bnf / l.bf */
            m_nop();
            break;
        }
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->imm == 8 ||
                    ((n->flags & FLAG_FLOAT) && !(n->flags & FLAG_F32))) {
                    load_wide_pair(core, n->in0, (n->flags & FLAG_FLOAT) != 0, RV, RVL);   /* high word, low word */
                } else {
                    load_wire(core, RV, n->in0);
                }
            } else {
                m_addi(RV, ZERO, 0);
            }
            emit_epilogue();
            break;
        case OP_WFI:
            emit32(0x20000001u); /* l.nop (idle); the harness stops QEMU */
            break;
        case OP_POWEROFF:
            emit32(enc_j(0x00, 0)); m_nop();
            break;
        default:
            cf_die(0, "OR1K: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve intra-core branches and jumps. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        Or1kFixup f = s_fix[fi];
        if (f.kind == OFIX_BRANCH) {
            patch_j(f.off, s_lbl[f.target]);
        } else if (f.kind == OFIX_JMP) {
            /* Both operands are offsets within the text blob: the branch
             * offset is relative, so the image base cancels out. */
            if (obj_mode()) patch_j(f.off, s_lbl[f.target] - s_core_start);
            else            patch_j(f.off, s_lbl[f.target]);
        } else if (f.kind == OFIX_LABEL_ADDR) {
            if (obj_mode()) patch_addr(f.off, s_lbl[f.target] - s_core_start);
            else            patch_addr(f.off, BM_OR1K_CODE_BASE + s_lbl[f.target]);
        }
    }
}

void cf_bitstream_emit_or1k(void) {
    s_buf = g_cf.jit_buf;
    s_off = 0;
    s_cap = JIT_BUF_SIZE;
    s_fix_cnt = 0;
    memset(s_lbl, 0, sizeof(s_lbl));
    memset(s_all_lbl, 0, sizeof(s_all_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    g_cf.jit_len = s_off;
    uint32_t str_base  = g_cf.jit_len;
    uint32_t glob_base = (str_base + g_cf.str_used + 7u) & ~7u;   /* match the image: 64-bit globals are 8-byte aligned */

    for (uint32_t fi = 0; fi < s_fix_cnt; fi++) {
        Or1kFixup f = s_fix[fi];
        if (f.kind == OFIX_BRANCH || f.kind == OFIX_JMP ||
            f.kind == OFIX_LABEL_ADDR) continue;
        if (obj_mode()) {
            /* Fill in the REL addends; the linker resolves the symbols. */
            switch (f.kind) {
            case OFIX_STR:
            case OFIX_GLOB:        patch_pair_addend(f.off, f.target); break;
            case OFIX_TEXT_ADDR:   patch_pair_addend(f.off, f.target - f.extra); break;
            case OFIX_CORE_ADDR:   patch_pair_addend(f.off, 0); break;
            case OFIX_SWITCH_ENTRY: wr_be32(f.off, s_all_lbl[f.target] - f.extra); break;
            default: break;
            }
            continue;
        }
        switch (f.kind) {
        case OFIX_CORE_CALL:
            patch_j(f.off, g_cf.cores[f.target].jit_offset);
            break;
        case OFIX_STR:
            patch_addr(f.off, BM_OR1K_CODE_BASE + str_base + f.target);
            break;
        case OFIX_GLOB:
            patch_addr(f.off, BM_OR1K_CODE_BASE + glob_base + f.target);
            break;
        case OFIX_CORE_ADDR:
            patch_addr(f.off, BM_OR1K_CODE_BASE + g_cf.cores[f.target].jit_offset);
            break;
        case OFIX_TEXT_ADDR:
            patch_addr(f.off, BM_OR1K_CODE_BASE + f.target);
            break;
        case OFIX_SWITCH_ENTRY:
            wr_be32(f.off, BM_OR1K_CODE_BASE + s_all_lbl[f.target]);
            break;
        default:
            break;
        }
    }
}

/* ---- Relocation records for the ELF32 OR1K object writer ------------------ */
uint32_t cf_or1k_fixup_count(void) { return s_fix_cnt; }

void cf_or1k_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_or1k_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_all_lbl[label] : 0u;
}
