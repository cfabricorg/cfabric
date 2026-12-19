/* ============================================================================
 * CFabric - IBM z/Architecture (s390x, big-endian LP64) Bitstream Emitter
 *
 * A spill-all emitter: every wire lives in a frame slot addressed off r11.
 * The instruction encoders live in s390x_enc.c and are diff-tested against
 * llvm-mc; this file owns the frame, the ABI and the literal pool.
 *
 * Linux (SysV s390x ABI) convention:
 *   r2-r6   integer arguments, further arguments at 0(r15) on entry
 *   r2      result, r14 return address, r15 stack pointer, r11 frame pointer
 * Scratch registers are r0-r5 only, so no callee-saved register is touched.
 *
 * z/OS (OS linkage, non-XPLINK) convention for external calls:
 *   r1      parameter list of addresses, high bit set on the last entry
 *   r13     72-byte save area, r15 return code, r14 return address
 * Internal core-to-core calls still use the r2-r6 convention because both
 * sides are generated here.
 *
 * Addresses are materialised through an 8-byte literal pool appended to the
 * text: LARL+LG.  LARL is PC-relative, so the emitter can resolve it once the
 * pool position is known, and the pool slot carries a single relocation in
 * object mode.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "s390x_enc.h"

#include <stdlib.h>
#include <string.h>

/* Registers. */
#define S390X_SP 15u
#define S390X_FP 11u
#define S390X_RA 14u
#define S390X_R0  0u
#define S0 2u
#define S1 3u
#define S2 4u
#define S3 5u

/* Frame layout, positive offsets from the frame pointer:
 *   0                          outgoing stack arguments
 *   s_argbase                  argument staging (one 8-byte slot per argument)
 *   s_outgoing                 saved r14, saved r11
 *   s_home                     r2-r6 home area (40 bytes) for va_list
 *   s_slot_base                wire slots
 *   s_local_base               alloca/local-memory area
 *   s_frame                    incoming stack arguments (the caller's frame)
 */
static uint8_t  *s_buf;
static uint32_t  s_off;
static uint32_t  s_cap;
static uint32_t  s_lbl[MAX_LABELS];
static uint32_t  s_all_lbl[MAX_LABELS];
static CfS390xFixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static S390xArg  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static S390xLarl s_larl[4096];
static uint32_t  s_larl_cnt;
static S390xPool s_pool[4096];
static uint32_t  s_pool_cnt;
static uint32_t  s_frame;
static uint32_t  s_argbase;
static uint32_t  s_listbase;
static uint32_t  s_outgoing;
static uint32_t  s_zos_save;
static uint32_t  s_zos_sp;
static uint32_t  s_home;
static uint32_t  s_local_base;
static uint32_t  s_slot_base;

static bool obj_mode(void) { return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; }
static bool zos_mode(void) { return g_cf.target_os == CF_OS_ZOS; }

/* ------------------------------------------------------------------------- */
/* Buffer helpers                                                            */
/* ------------------------------------------------------------------------- */
static void ensure(uint32_t n) {
    if (s_off + n > s_cap)
        cf_die(0, "s390x: code buffer overflow");
}

static void put(const uint8_t *p, uint32_t n) {
    ensure(n);
    memcpy(s_buf + s_off, p, n);
    s_off += n;
}

static void patch32(uint32_t off, uint32_t v) {
    s_buf[off + 0] = (uint8_t)(v >> 24);
    s_buf[off + 1] = (uint8_t)(v >> 16);
    s_buf[off + 2] = (uint8_t)(v >> 8);
    s_buf[off + 3] = (uint8_t)v;
}

/* ------------------------------------------------------------------------- */
/* Instruction wrappers                                                      */
/* ------------------------------------------------------------------------- */
static void i_rr(uint8_t op, unsigned r1, unsigned r2) {
    uint8_t b[2];
    cf_s390x_enc_rr(b, op, r1, r2);
    put(b, 2);
}
static void i_rre(uint8_t op2, unsigned r1, unsigned r2) {
    uint8_t b[4];
    cf_s390x_enc_rre(b, op2, r1, r2);
    put(b, 4);
}
static void i_rxy(uint8_t op2, unsigned r1, unsigned x2, unsigned b2, int32_t d) {
    uint8_t b[6];
    cf_s390x_enc_rxy(b, op2, r1, x2, b2, d);
    put(b, 6);
}
static void i_rsy(uint8_t op2, unsigned r1, unsigned r3, unsigned b2, int32_t d) {
    uint8_t b[6];
    cf_s390x_enc_rsy(b, op2, r1, r3, b2, d);
    put(b, 6);
}
static void i_ri(uint8_t op2, unsigned r1, int32_t imm) {
    uint8_t b[4];
    cf_s390x_enc_ri(b, op2, r1, imm);
    put(b, 4);
}
static void i_c0(uint8_t op2, unsigned r1, int32_t imm) {
    uint8_t b[6];
    cf_s390x_enc_c0(b, op2, r1, imm);
    put(b, 6);
}
static void i_c2(uint8_t op2, unsigned r1, int32_t imm) {
    uint8_t b[6];
    cf_s390x_enc_c2(b, op2, r1, imm);
    put(b, 6);
}
static void m_lgr(unsigned r1, unsigned r2) { i_rre(0x04, r1, r2); }
static void m_agr(unsigned r1, unsigned r2) { i_rre(0x08, r1, r2); }
static void m_sgr(unsigned r1, unsigned r2) { i_rre(0x09, r1, r2); }
static void m_msgr(unsigned r1, unsigned r2) { i_rre(0x0C, r1, r2); }
static void m_dsgr(unsigned r1, unsigned r2) { i_rre(0x0D, r1, r2); }
static void m_dlgr(unsigned r1, unsigned r2) { i_rre(0x87, r1, r2); }
static void m_mlgr(unsigned r1, unsigned r2) { i_rre(0x86, r1, r2); }
static void m_ngr(unsigned r1, unsigned r2) { i_rre(0x80, r1, r2); }
static void m_ogr(unsigned r1, unsigned r2) { i_rre(0x81, r1, r2); }
static void m_xgr(unsigned r1, unsigned r2) { i_rre(0x82, r1, r2); }
static void m_cgr(unsigned r1, unsigned r2) { i_rre(0x20, r1, r2); }
static void m_clgr(unsigned r1, unsigned r2) { i_rre(0x21, r1, r2); }
static void m_ltgr(unsigned r1, unsigned r2) { i_rre(0x02, r1, r2); }
static void m_lgfr(unsigned r1, unsigned r2) { i_rre(0x14, r1, r2); }
static void m_llgfr(unsigned r1, unsigned r2) { i_rre(0x16, r1, r2); }
static void m_lgbr(unsigned r1, unsigned r2) { i_rre(0x06, r1, r2); }
static void m_llgcr(unsigned r1, unsigned r2) { i_rre(0x84, r1, r2); }
static void m_lghr(unsigned r1, unsigned r2) { i_rre(0x07, r1, r2); }
static void m_llghr(unsigned r1, unsigned r2) { i_rre(0x85, r1, r2); }
static void m_flogr(unsigned r1, unsigned r2) { i_rre(0x83, r1, r2); }

static void m_lghi(unsigned r1, int32_t v) { i_ri(0x09, r1, v); }
static void m_lgfi(unsigned r1, int32_t v) { i_c0(0x01, r1, v); }
static void m_aghi(unsigned r1, int32_t v) { i_ri(0x0B, r1, v); }
static void m_agfi(unsigned r1, int32_t v) { i_c2(0x08, r1, v); }

static void m_lg(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x04, r1, 0, b2, d); }
static void m_stg(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x24, r1, 0, b2, d); }
static void m_ly(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x58, r1, 0, b2, d); }
static void m_sty(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x50, r1, 0, b2, d); }
static void m_lay(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x71, r1, 0, b2, d); }
static void m_llgc(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x90, r1, 0, b2, d); }
static void m_llgh(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x91, r1, 0, b2, d); }
static void m_lgb(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x77, r1, 0, b2, d); }
static void m_lgh(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x15, r1, 0, b2, d); }
static void m_lgf(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x14, r1, 0, b2, d); }
static void m_llgf(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x16, r1, 0, b2, d); }
static void m_stc(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x72, r1, 0, b2, d); }
static void m_sth(unsigned r1, unsigned b2, int32_t d) { i_rxy(0x70, r1, 0, b2, d); }

static void m_sllg(unsigned r1, unsigned r3, int32_t sh) { i_rsy(0x0D, r1, r3, 0, sh); }
static void m_srlg(unsigned r1, unsigned r3, int32_t sh) { i_rsy(0x0C, r1, r3, 0, sh); }
static void m_srag(unsigned r1, unsigned r3, int32_t sh) { i_rsy(0x0A, r1, r3, 0, sh); }
static void m_sllg_reg(unsigned r1, unsigned r3, unsigned rshift) {
    i_rsy(0x0D, r1, r3, rshift, 0);
}
static void m_srlg_reg(unsigned r1, unsigned r3, unsigned rshift) {
    i_rsy(0x0C, r1, r3, rshift, 0);
}
static void m_srag_reg(unsigned r1, unsigned r3, unsigned rshift) {
    i_rsy(0x0A, r1, r3, rshift, 0);
}

static void m_bcr(unsigned mask, unsigned r2) { i_rr(0x07, mask, r2); }
static void m_br(unsigned r2) { m_bcr(15, r2); }
static void m_basr(unsigned r1, unsigned r2) { i_rr(0x0D, r1, r2); }
static void m_svc(unsigned n) { i_rr(0x0A, 0, n); }
static void m_nop(void) { i_rr(0x07, 0, 0); }

static uint32_t m_brcl(uint8_t mask) {
    i_c0(0x04, mask, 0);
    return s_off - 4;
}
static uint32_t m_brasl(unsigned r1) {
    i_c0(0x05, r1, 0);
    return s_off - 4;
}

/* ------------------------------------------------------------------------- */
/* Fixups and literal pool                                                   */
/* ------------------------------------------------------------------------- */
static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "s390x: fixup table overflow");
    s_fix[s_fix_cnt].off = off;
    s_fix[s_fix_cnt].target = target;
    s_fix[s_fix_cnt].kind = kind;
    s_fix_cnt++;
}

static uint32_t pool_add(uint8_t kind, uint32_t target) {
    if (s_pool_cnt >= 4096) cf_die(0, "s390x: literal pool overflow");
    uint32_t idx = s_pool_cnt++;
    s_pool[idx].kind = kind;
    s_pool[idx].target = target;
    s_pool[idx].off = 0;
    return idx;
}

static void larl_pool(unsigned rd, uint32_t pool_idx) {
    if (s_larl_cnt >= 4096) cf_die(0, "s390x: LARL table overflow");
    i_c0(0x00, rd, 0);
    s_larl[s_larl_cnt].off = s_off - 4;
    s_larl[s_larl_cnt].slot = pool_idx;
    s_larl_cnt++;
}

static void addr_pool(unsigned rd, uint8_t kind, uint32_t target) {
    uint32_t idx = pool_add(kind, target);
    larl_pool(rd, idx);
    m_lg(rd, rd, 0);
}

/* ------------------------------------------------------------------------- */
/* Values                                                                    */
/* ------------------------------------------------------------------------- */
static void li64(unsigned rd, int64_t v) {
    if (v >= -32768 && v <= 32767) {
        m_lghi(rd, (int32_t)v);
    } else if (v >= INT32_MIN && v <= INT32_MAX) {
        m_lgfi(rd, (int32_t)v);
    } else {
        i_c0(0x08, rd, (int32_t)((uint64_t)v >> 32));   /* IIHF */
        i_c0(0x09, rd, (int32_t)((uint64_t)v & 0xFFFFFFFFu)); /* IILF */
    }
}

static void add_imm64(unsigned rd, int64_t v) {
    if (v == 0) return;
    if (v >= -32768 && v <= 32767) m_aghi(rd, (int32_t)v);
    else m_agfi(rd, (int32_t)v);
}

static bool s390x_produces_value(uint8_t op) {
    switch (op) {
    case OP_NOP: case OP_FFLOP_WR: case OP_MEM_ST: case OP_MEM_BLOCK:
    case OP_ATOMIC_ST: case OP_VSTORE: case OP_LABEL: case OP_JMP:
    case OP_JMP_IND: case OP_SWITCH_TBL: case OP_BRZ: case OP_BRNZ:
    case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP: case OP_ARG:
    case OP_CORE_TAIL: case OP_RET: case OP_POKE8: case OP_POKE32:
    case OP_POKE64: case OP_OUTB: case OP_OUTW: case OP_WFI:
    case OP_POWEROFF: case OP_ATOMIC_FENCE: case OP_COMPILER_BARRIER:
    case OP_BREAKPOINT: case OP_ASM_FIXED:
        return false;
    default:
        return true;
    }
}

static uint32_t expr_slot(const IPCore *core, uint16_t wire) {
    return core->num_extra_flops + (uint32_t)g_cf.nodes[wire].next;
}

static int32_t slot_disp(uint32_t slot) {
    int32_t d = (int32_t)(s_slot_base + slot * 8u);
    if (d > 524287) cf_die(0, "s390x: stack frame is too large for a 20-bit displacement");
    return d;
}

static void load_slot(unsigned rd, uint32_t slot) { m_lg(rd, S390X_FP, slot_disp(slot)); }
static void store_slot(uint32_t slot, unsigned rs) { m_stg(rs, S390X_FP, slot_disp(slot)); }

static void load_wire(const IPCore *core, unsigned rd, uint16_t wire) {
    if (wire == WIRE_NONE) {
        m_lghi(rd, 0);
        return;
    }
    const Node *n = &g_cf.nodes[wire];
    if (n->reg < 16u) {
        if (n->reg != rd) m_lgr(rd, n->reg);
        return;
    }
    if (n->flags & FLAG_FLOAT)
        cf_die(0, "s390x: floating-point values are not implemented yet");
    load_slot(rd, expr_slot(core, wire));
}

static void store_wire(const IPCore *core, uint16_t wire, unsigned rs) {
    if (wire == WIRE_NONE) return;
    const Node *n = &g_cf.nodes[wire];
    if (n->reg < 16u) {
        if (n->reg != rs) m_lgr(n->reg, rs);
        return;
    }
    store_slot(expr_slot(core, wire), rs);
}

static void load_local(const IPCore *core, unsigned rd, uint16_t slot_index) {
    (void)core;
    const FlopSlot *f = &core->slots[slot_index];
    if (f->phys < 16u) {
        if (f->phys != rd) m_lgr(rd, f->phys);
        return;
    }
    if (f->is_fp)
        cf_die(0, "s390x: floating-point locals are not implemented yet");
    load_slot(rd, f->spill_idx);
}

static void store_local(const IPCore *core, uint16_t slot_index, unsigned rs) {
    const FlopSlot *f = &core->slots[slot_index];
    if (f->phys < 16u) {
        if (f->phys != rs) m_lgr(f->phys, rs);
        return;
    }
    store_slot(f->spill_idx, rs);
}

/* Sign/zero extension from a 64-bit register. */
static void extend_reg(unsigned rd, unsigned rs, unsigned bits, bool sign) {
    if (bits == 8u) {
        if (sign) m_lgbr(rd, rs); else m_llgcr(rd, rs);
    } else if (bits == 16u) {
        if (sign) m_lghr(rd, rs); else m_llghr(rd, rs);
    } else if (bits == 32u) {
        if (sign) m_lgfr(rd, rs); else m_llgfr(rd, rs);
    } else if (rd != rs) {
        m_lgr(rd, rs);
    }
}

/* Condition-code mask for a branch that is taken when CC matches. */
static uint8_t cc_mask(uint8_t cc) {
    switch (cc) {
    /* s390x condition codes: 0 equal, 1 less/low, 2 greater/high, 3 unordered.
     * The branch mask has one bit per CC value (bit 3 = CC 0). */
    case CC_EQ: return 8;   /* equal */
    case CC_NE: return 7;   /* not equal (or unordered) */
    case CC_LT: return 4;   /* low / less */
    case CC_LE: return 12;  /* equal or less */
    case CC_GT: return 2;   /* high / greater */
    case CC_GE: return 10;  /* equal or greater */
    case CC_LO: return 4;
    case CC_LS: return 12;
    case CC_HI: return 2;
    case CC_HS: return 10;
    }
    return 8;
}

static bool cc_unsigned(uint8_t cc) {
    return cc == CC_LO || cc == CC_LS || cc == CC_HI || cc == CC_HS;
}

static void emit_compare(unsigned ra, unsigned rb, uint8_t cc) {
    if (cc_unsigned(cc)) m_clgr(ra, rb);
    else m_cgr(ra, rb);
}

/* ------------------------------------------------------------------------- */
/* Arguments and calls                                                       */
/* ------------------------------------------------------------------------- */
static void flush_args(const IPCore *core) {
    uint32_t argc = s_argc;

    /* Stage every argument in memory first: computing a later argument may
     * clobber the argument registers of an earlier one. */
    for (uint32_t k = 0; k < argc; k++) {
        load_wire(core, S0, s_args[k].wire);
        m_stg(S0, S390X_FP, (int32_t)(s_argbase + 8u * k));
    }

    if (zos_mode()) {
        /* r1 -> list of parameter addresses; the last one has bit 0 set.
         * Non-XPLINK OS linkage passes a fullword int as the address of a
         * 4-byte word, so narrow scalars point at the low half of their
         * big-endian 8-byte staging slot. */
        for (uint32_t k = 0; k < argc; k++) {
            uint32_t at = s_argbase + 8u * k;
            if (s_args[k].size && s_args[k].size <= 4u) at += 4u;
            m_lay(S0, S390X_FP, (int32_t)at);
            m_stg(S0, S390X_FP, (int32_t)(s_listbase + 8u * k));
        }
        if (argc == 0u) {
            m_ly(S0, S390X_FP, (int32_t)s_listbase);
            li64(S390X_R0, (int64_t)0x8000000000000000ull);
            m_ogr(S0, S390X_R0);
            m_stg(S0, S390X_FP, (int32_t)s_listbase);
        } else {
            m_ly(S0, S390X_FP, (int32_t)(s_listbase + 8u * (argc - 1u)));
            li64(S390X_R0, (int64_t)0x8000000000000000ull);
            m_ogr(S0, S390X_R0);
            m_stg(S0, S390X_FP, (int32_t)(s_listbase + 8u * (argc - 1u)));
        }
        m_lay(1, S390X_FP, (int32_t)s_listbase);
        s_argc = 0;
        return;
    }

    /* Linux: five register arguments, the rest at 0(r15). */
    for (uint32_t k = 0; k < 5u && k < argc; k++)
        m_lg(2u + k, S390X_FP, (int32_t)(s_argbase + 8u * k));
    for (uint32_t k = 5u; k < argc; k++) {
        m_lg(S0, S390X_FP, (int32_t)(s_argbase + 8u * k));
        m_stg(S0, S390X_FP, (int32_t)(8u * (k - 5u)));
    }
    s_argc = 0;
}

static void store_call_result(const IPCore *core, uint32_t node_index) {
    store_wire(core, (uint16_t)node_index, S0);
}

/* Linux syscall numbers used by the freestanding image. */
#define CF_S390X_SYS_READ   3
#define CF_S390X_SYS_WRITE  4
#define CF_S390X_SYS_EXIT   1
#define CF_S390X_SYS_EXIT_GROUP 248

static void emit_syscall(unsigned nr) {
    m_lghi(1, (int32_t)nr);
    m_svc(0);
}

/* ------------------------------------------------------------------------- */
/* Function frame                                                            */
/* ------------------------------------------------------------------------- */
static void emit_prologue(const IPCore *core, uint32_t slots, uint32_t max_args) {
    uint32_t local_mem = core->local_mem_bytes;
    uint32_t zos_extra = zos_mode() ? 88u : 0u;
    uint32_t max_stack = (!zos_mode() && max_args > 5u) ? max_args - 5u : 0u;
    s_argbase = 8u * max_stack;
    s_listbase = s_argbase + 8u * max_args;
    s_outgoing = s_listbase + 8u * max_args;
    s_slot_base = s_outgoing + 16u;
    s_local_base = s_slot_base + slots * 8u;
    s_frame = (s_local_base + local_mem + 40u + zos_extra + 15u) & ~15u;

    if (s_frame > 524287)
        cf_die(0, "s390x: stack frame of %u bytes exceeds the 20-bit displacement range",
               s_frame);

    /* The r2-r6 home sits immediately below the incoming stack arguments so a
     * va_list can walk both with one pointer.  The z/OS save area sits below
     * the home block. */
    s_home = s_frame - 40u;
    s_zos_save = s_home - zos_extra;
    s_zos_sp = s_zos_save + 80u;

    if (s_frame) m_aghi(S390X_SP, -(int32_t)s_frame);
    m_stg(S390X_RA, S390X_SP, (int32_t)s_outgoing);
    m_stg(S390X_FP, S390X_SP, (int32_t)(s_outgoing + 8u));
    m_lgr(S390X_FP, S390X_SP);

    /* Contiguous r2-r6 home, followed by the caller's stack arguments. */
    for (unsigned r = 0; r < 5u; r++)
        m_stg(2u + r, S390X_FP, (int32_t)(s_home + 8u * r));

    if (zos_mode()) {
        /* A 72-byte save area for calls into non-XPLINK z/OS code. */
        m_stg(13, S390X_FP, (int32_t)(s_zos_save + 72u));
        m_lay(13, S390X_FP, (int32_t)s_zos_save);
    }

    /* Move the incoming parameters into their local slots.  Parameter slots
     * occupy slots 0..num_params-1; param_offset indexes g_cf.param_types. */
    for (uint32_t p = 0; p < core->num_params; p++) {
        const FlopSlot *f = &core->slots[p];
        if (f->is_fp)
            cf_die(0, "s390x: floating-point parameters are not implemented yet");
        if (p < 5u) m_lg(S0, S390X_FP, (int32_t)(s_home + 8u * p));
        else        m_lg(S0, S390X_FP, (int32_t)(s_frame + 8u * (p - 5u)));
        store_local(core, (uint16_t)p, S0);
    }
}

static void emit_epilogue(void) {
    m_lgr(S390X_SP, S390X_FP);
    if (zos_mode()) m_lg(13, S390X_SP, (int32_t)(s_zos_save + 72u));
    m_lg(S390X_RA, S390X_SP, (int32_t)s_outgoing);
    m_lg(S390X_FP, S390X_SP, (int32_t)(s_outgoing + 8u));
    if (s_frame) m_aghi(S390X_SP, (int32_t)s_frame);
    m_br(S390X_RA);
}

/* ------------------------------------------------------------------------- */
/* Core emission                                                             */
/* ------------------------------------------------------------------------- */
static void emit_arith(const IPCore *core, const Node *n) {
    uint8_t cc = (uint8_t)n->aux;

    switch (n->op) {
    case OP_ADD:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_agr(S0, S1); break;
    case OP_SUB:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_sgr(S0, S1); break;
    case OP_MUL:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_msgr(S0, S1); break;
    case OP_AND:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_ngr(S0, S1); break;
    case OP_OR:     load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_ogr(S0, S1); break;
    case OP_XOR:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_xgr(S0, S1); break;
    case OP_SDIV:
    case OP_SMOD:
        load_wire(core, S0, n->in0);
        load_wire(core, S1, n->in1);
        m_lgr(1, S0);
        m_dsgr(0, S1);                 /* quotient r1, remainder r0 */
        m_lgr(S0, n->op == OP_SDIV ? 1u : 0u);
        break;
    case OP_UDIV:
    case OP_UMOD:
        load_wire(core, S0, n->in0);
        load_wire(core, S1, n->in1);
        m_lgr(1, S0);
        m_lghi(0, 0);
        m_dlgr(0, S1);                 /* quotient r1, remainder r0 */
        m_lgr(S0, n->op == OP_UDIV ? 1u : 0u);
        break;
    case OP_NEG:    load_wire(core, S0, n->in0); m_lghi(S1, 0); m_sgr(S1, S0); m_lgr(S0, S1); break;
    case OP_BITNOT: load_wire(core, S0, n->in0); li64(S1, -1); m_xgr(S0, S1); break;
    case OP_ABS: {
        load_wire(core, S0, n->in0);
        m_ltgr(S0, S0);
        uint32_t skip = m_brcl(10);    /* equal or greater: already non-negative */
        m_lghi(S1, 0);
        m_sgr(S1, S0);
        m_lgr(S0, S1);
        patch32(skip, (uint32_t)((s_off - (skip - 2u)) >> 1));
        break;
    }
    case OP_SHL:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_sllg_reg(S0, S0, S1); break;
    case OP_LSR:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_srlg_reg(S0, S0, S1); break;
    case OP_ASR:    load_wire(core, S0, n->in0); load_wire(core, S1, n->in1); m_srag_reg(S0, S0, S1); break;
    case OP_SHL_IMM: load_wire(core, S0, n->in0); m_sllg(S0, S0, n->aux); break;
    case OP_LSR_IMM: load_wire(core, S0, n->in0); m_srlg(S0, S0, n->aux); break;
    case OP_ASR_IMM: load_wire(core, S0, n->in0); m_srag(S0, S0, n->aux); break;
    case OP_AND_IMM: load_wire(core, S0, n->in0); li64(S1, g_cf.consts[n->imm]); m_ngr(S0, S1); break;
    case OP_ADD_IMM: load_wire(core, S0, n->in0); add_imm64(S0, n->imm); break;
    case OP_SUB_IMM: load_wire(core, S0, n->in0); add_imm64(S0, -(int64_t)n->imm); break;
    case OP_DSP_ADD_SHL:
        load_wire(core, S0, n->in0); load_wire(core, S1, n->in1);
        m_sllg(S1, S1, n->aux);
        m_agr(S0, S1);
        break;
    case OP_DSP_ADD_ASR:
        load_wire(core, S0, n->in0); load_wire(core, S1, n->in1);
        m_srag(S1, S1, n->aux);
        m_agr(S0, S1);
        break;
    case OP_DSP_MADD:
    case OP_DSP_MSUB:
    case OP_DSP_FMADD:
    case OP_DSP_FMSUB:
        load_wire(core, S0, n->in0);
        load_wire(core, S1, n->in1);
        load_wire(core, S2, n->in2);
        m_msgr(S0, S1);
        if (n->op == OP_DSP_MADD || n->op == OP_DSP_FMADD) m_agr(S2, S0);
        else m_sgr(S2, S0);
        m_lgr(S0, S2);
        break;
    case OP_SMULH:
        /* Signed high half: unsigned high minus the two sign corrections. */
        load_wire(core, S0, n->in0);   /* a */
        load_wire(core, S1, n->in1);   /* b */
        m_srag(S2, S1, 63);
        m_ngr(S2, S0);
        m_srag(S3, S0, 63);
        m_ngr(S3, S1);
        m_agr(S3, S2);
        m_mlgr(S0, S0);                /* (r1) * (r2) -> r0:r1? see note */
        m_sgr(S0, S3);
        break;
    case OP_MULHI32:
        load_wire(core, S0, n->in0);
        load_wire(core, S1, n->in1);
        m_llgfr(S0, S0);
        m_llgfr(S1, S1);
        m_lgr(1, S0);
        m_mlgr(0, S1);                 /* 128-bit product in r0:r1 */
        m_sllg(S0, 0, 32);
        m_srlg(S1, 1, 32);
        m_ogr(S0, S1);
        break;
    case OP_POPCNT: {
        /* SWAR population count; keeps the emitter free of optional
         * facilities (POPCNT needs the population-count facility). */
        load_wire(core, S0, n->in0);
        li64(S1, 0x5555555555555555ull);
        m_srlg(S2, S0, 1);
        m_ngr(S2, S1);
        m_sgr(S0, S2);
        li64(S1, 0x3333333333333333ull);
        m_lgr(S2, S0);
        m_ngr(S2, S1);
        m_srlg(S0, S0, 2);
        m_ngr(S0, S1);
        m_agr(S0, S2);
        li64(S1, 0x0F0F0F0F0F0F0F0Full);
        m_lgr(S2, S0);
        m_ngr(S2, S1);
        m_srlg(S0, S0, 4);
        m_ngr(S0, S1);
        m_agr(S0, S2);
        li64(S1, 0x00FF00FF00FF00FFull);
        m_lgr(S2, S0);
        m_srlg(S0, S0, 8);
        m_agr(S0, S2);
        m_ngr(S0, S1);
        li64(S1, 0x0000FFFF0000FFFFull);
        m_lgr(S2, S0);
        m_srlg(S0, S0, 16);
        m_agr(S0, S2);
        m_ngr(S0, S1);
        m_lgr(S2, S0);
        m_srlg(S0, S0, 32);
        m_agr(S0, S2);
        li64(S1, 0xFF);
        m_ngr(S0, S1);
        break;
    }
    case OP_CLZ:
        load_wire(core, S0, n->in0);
        m_flogr(S0, S0);               /* 64 for a zero input */
        break;
    case OP_CTZ: {
        load_wire(core, S0, n->in0);
        m_lgr(S1, S0);
        m_lghi(S2, 0);
        m_sgr(S2, S0);
        m_ngr(S1, S2);                 /* isolate the lowest set bit */
        m_flogr(S1, S1);
        m_lghi(S2, 63);
        m_sgr(S2, S1);                 /* 63 - leftmost = trailing zeros */
        m_ltgr(S0, S0);
        uint32_t nz = m_brcl(7);       /* non-zero: keep the computed count */
        m_lghi(S2, 64);
        patch32(nz, (uint32_t)((s_off - (nz - 2u)) >> 1));
        m_lgr(S0, S2);
        break;
    }
    case OP_CMP:
        load_wire(core, S0, n->in0);
        load_wire(core, S1, n->in1);
        emit_compare(S0, S1, cc);
        m_lghi(S0, 0);
        uint32_t yes = m_brcl(cc_mask(cc));
        uint32_t done = m_brcl(15);
        patch32(yes, (uint32_t)((s_off - (yes - 2u)) >> 1));
        m_lghi(S0, 1);
        patch32(done, (uint32_t)((s_off - (done - 2u)) >> 1));
        break;
    case OP_CMP_IMM:
        load_wire(core, S0, n->in0);
        li64(S1, n->imm);
        emit_compare(S0, S1, cc);
        m_lghi(S0, 0);
        yes = m_brcl(cc_mask(cc));
        done = m_brcl(15);
        patch32(yes, (uint32_t)((s_off - (yes - 2u)) >> 1));
        m_lghi(S0, 1);
        patch32(done, (uint32_t)((s_off - (done - 2u)) >> 1));
        break;
    default:
        cf_die(0, "s390x: unhandled integer opcode %u", n->op);
    }
    store_wire(core, (uint16_t)(uintptr_t)(n - g_cf.nodes), S0);
}

static void emit_mem(const IPCore *core, const Node *n, uint32_t node_index) {
    uint8_t kind = MEM_AUX_KIND(n->aux);
    uint8_t scale = MEM_AUX_SCALE(n->aux);
    load_wire(core, S0, n->in0);
    if (n->in1 != WIRE_NONE && n->op != OP_MEM_BLOCK) {
        load_wire(core, S1, n->in1);
        if (scale) m_sllg(S1, S1, scale);
        m_agr(S0, S1);
    }
    int32_t off = n->imm;

    if (n->op == OP_MEM_ST) {
        load_wire(core, S2, n->in2);
        switch (kind) {
        case MEM_I8:
        case MEM_U8:  m_stc(S2, S0, off); break;
        case MEM_I16:
        case MEM_U16: m_sth(S2, S0, off); break;
        case MEM_I32:
        case MEM_U32: m_sty(S2, S0, off); break;
        case MEM_I64: m_stg(S2, S0, off); break;
        case MEM_F32: cf_die(0, "s390x: 32-bit floating-point memory is not implemented yet");
        default: cf_die(0, "s390x: unsupported store width");
        }
        return;
    }

    switch (kind) {
    case MEM_I8:  m_lgb(S2, S0, off); break;
    case MEM_U8:  m_llgc(S2, S0, off); break;
    case MEM_I16: m_lgh(S2, S0, off); break;
    case MEM_U16: m_llgh(S2, S0, off); break;
    case MEM_I32: m_lgf(S2, S0, off); break;
    case MEM_U32: m_llgf(S2, S0, off); break;
    case MEM_I64: m_lg(S2, S0, off); break;
    case MEM_F32:
    case MEM_F64:
        cf_die(0, "s390x: floating-point memory is not implemented yet");
    default:
        cf_die(0, "s390x: unsupported load width");
    }
    m_lgr(S0, S2);
    store_wire(core, (uint16_t)node_index, S0);
}

static void emit_core(uint32_t core_index) {
    IPCore *core = &g_cf.cores[core_index];
    if (!cf_core_has_body(core)) return;

    core->jit_offset = s_off;
    memset(s_lbl, 0xFF, sizeof s_lbl);
    uint32_t core_fix_start = s_fix_cnt;

    uint32_t max_slot = 0;
    uint32_t max_args = 0, arg_run = 0;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->next != WIRE_NONE && s390x_produces_value(n->op)) {
            uint32_t s = core->num_extra_flops + (uint32_t)n->next;
            if (s > max_slot) max_slot = s;
        }
        if (n->op == OP_ARG) {
            if (++arg_run > max_args) max_args = arg_run;
        } else if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL ||
                   n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) {
            arg_run = 0;
        }
    }
    uint32_t slots = max_slot + 1u;
    if (getenv("CF_S390X_DEBUG")) {
        fprintf(stderr, "[s390x] %s extra=%u spills=%u slots=%u max_args=%u\n",
                core->name, core->num_extra_flops, core->num_spills, slots, max_args);
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            fprintf(stderr, "  w%u op=%u reg=%u next=%u in=(%u,%u,%u)\n",
                    i, n->op, n->reg, n->next, n->in0, n->in1, n->in2);
        }
    }

    emit_prologue(core, slots, max_args);

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            s_lbl[n->imm & (MAX_LABELS - 1)] = s_off;
            s_all_lbl[n->imm & (MAX_LABELS - 1)] = s_off;
            break;
        case OP_CONST:
            li64(S0, g_cf.consts[n->imm]);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_FFLOP_RD:
            load_local(core, S0, (uint16_t)n->imm);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_FFLOP_WR:
            load_wire(core, S0, n->in0);
            store_local(core, (uint16_t)n->imm, S0);
            break;
        case OP_COPY:
            load_wire(core, S0, n->in0);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_SXTB: load_wire(core, S0, n->in0); extend_reg(S0, S0, 8, true); store_wire(core, (uint16_t)i, S0); break;
        case OP_SXTH: load_wire(core, S0, n->in0); extend_reg(S0, S0, 16, true); store_wire(core, (uint16_t)i, S0); break;
        case OP_SXTW: load_wire(core, S0, n->in0); extend_reg(S0, S0, 32, true); store_wire(core, (uint16_t)i, S0); break;
        case OP_UXTB: load_wire(core, S0, n->in0); extend_reg(S0, S0, 8, false); store_wire(core, (uint16_t)i, S0); break;
        case OP_UXTH: load_wire(core, S0, n->in0); extend_reg(S0, S0, 16, false); store_wire(core, (uint16_t)i, S0); break;
        case OP_UXTW: load_wire(core, S0, n->in0); extend_reg(S0, S0, 32, false); store_wire(core, (uint16_t)i, S0); break;
        case OP_LNOT:
            load_wire(core, S0, n->in0);
            m_ltgr(S0, S0);
            m_lghi(S0, 0);
            uint32_t nz = m_brcl(7);
            m_lghi(S0, 1);
            patch32(nz, (uint32_t)((s_off - (nz - 2u)) >> 1));
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_MUX: {
            load_wire(core, S0, n->in2);
            m_ltgr(S0, S0);
            uint32_t else_br = m_brcl(8);   /* zero -> in1 */
            load_wire(core, S0, n->in0);
            uint32_t done = m_brcl(15);
            patch32(else_br, (uint32_t)((s_off - (else_br - 2u)) >> 1));
            load_wire(core, S0, n->in1);
            patch32(done, (uint32_t)((s_off - (done - 2u)) >> 1));
            store_wire(core, (uint16_t)i, S0);
            break;
        }
        case OP_MUX_CMP_IMM: {
            uint8_t cc = (uint8_t)n->aux;
            load_wire(core, S0, n->in2);
            li64(S1, n->imm);
            emit_compare(S0, S1, cc);
            uint32_t else_br = m_brcl((uint8_t)~cc_mask(cc) & 0x0Fu);
            load_wire(core, S0, n->in0);
            uint32_t done = m_brcl(15);
            patch32(else_br, (uint32_t)((s_off - (else_br - 2u)) >> 1));
            load_wire(core, S0, n->in1);
            patch32(done, (uint32_t)((s_off - (done - 2u)) >> 1));
            store_wire(core, (uint16_t)i, S0);
            break;
        }
        case OP_MUX_TST1: {
            load_wire(core, S0, n->in2);
            m_lghi(S1, 1);
            m_ngr(S0, S1);
            m_ltgr(S0, S0);
            uint32_t even = m_brcl(8);         /* bit clear -> in0 */
            load_wire(core, S0, n->in1);
            add_imm64(S0, n->aux);
            uint32_t done = m_brcl(15);
            patch32(even, (uint32_t)((s_off - (even - 2u)) >> 1));
            load_wire(core, S0, n->in0);
            patch32(done, (uint32_t)((s_off - (done - 2u)) >> 1));
            store_wire(core, (uint16_t)i, S0);
            break;
        }
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_SMOD:
        case OP_UDIV: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
        case OP_SHL: case OP_ASR: case OP_LSR: case OP_NEG: case OP_BITNOT:
        case OP_ABS: case OP_CMP: case OP_CMP_IMM: case OP_POPCNT:
        case OP_CLZ: case OP_CTZ: case OP_SHL_IMM: case OP_LSR_IMM:
        case OP_ASR_IMM: case OP_AND_IMM: case OP_ADD_IMM: case OP_SUB_IMM:
        case OP_SMULH: case OP_MULHI32: case OP_DSP_ADD_SHL:
        case OP_DSP_ADD_ASR: case OP_DSP_MADD: case OP_DSP_MSUB: {
            /* emit_arith stores the node result itself. */
            uint16_t save_in[3] = { n->in0, n->in1, n->in2 };
            emit_arith(core, n);
            (void)save_in;
            break;
        }
        case OP_MEM_LD:
        case OP_MEM_ST:
            emit_mem(core, n, i);
            break;
        case OP_MEM_BLOCK: {
            uint32_t cnt = (uint32_t)n->imm;
            if (cnt == 0u) break;
            load_wire(core, S1, n->in0);          /* destination */
            if (n->in1 == WIRE_NONE) {
                li64(S2, cnt);
                uint32_t loop = s_off;
                m_lghi(S0, 0);
                m_stc(S0, S1, 0);
                m_aghi(S1, 1);
                m_aghi(S2, -1);
                uint32_t br = m_brcl(7);
                int32_t delta = (int32_t)loop - (int32_t)(br - 2u);
                patch32(br, (uint32_t)(delta >> 1));
            } else {
                load_wire(core, S3, n->in1);      /* source */
                li64(S2, cnt);
                uint32_t loop = s_off;
                m_llgc(S0, S3, 0);
                m_stc(S0, S1, 0);
                m_aghi(S1, 1);
                m_aghi(S3, 1);
                m_aghi(S2, -1);
                uint32_t br = m_brcl(7);
                int32_t delta = (int32_t)loop - (int32_t)(br - 2u);
                patch32(br, (uint32_t)(delta >> 1));
            }
            break;
        }
        case OP_ATOMIC_FENCE:
        case OP_COMPILER_BARRIER:
            m_bcr(15, 0);   /* serialising no-op */
            break;
        case OP_ATOMIC_LD:
        case OP_ATOMIC_ST:
        case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW:
        case OP_ATOMIC_CAS:
            cf_die(0, "s390x: atomics are not implemented yet");
            break;
        case OP_STACK_ADDR:
            m_lay(S0, S390X_FP, (int32_t)(s_local_base + (uint32_t)n->imm));
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_ALLOCA:
            load_wire(core, S0, n->in0);
            m_aghi(S0, 15);
            m_lghi(S1, -16);
            m_ngr(S0, S1);
            m_sgr(S390X_SP, S0);
            m_lgr(S0, S390X_SP);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_STR_ADDR:
            addr_pool(S0, CF_S390X_FIX_POOL_STR, (uint32_t)n->imm);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_GLOB_ADDR:
            addr_pool(S0, CF_S390X_FIX_POOL_GLOB, (uint32_t)n->imm);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_CORE_ADDR:
            addr_pool(S0, CF_S390X_FIX_POOL_CORE, (uint32_t)n->imm);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_LABEL_ADDR:
            addr_pool(S0, CF_S390X_FIX_POOL_LABEL, (uint32_t)n->imm);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_VA_BASE:
            if (n->aux != VA_STACK)
                cf_die(0, "s390x: only the stack va_list area is supported");
            m_lay(S0, S390X_FP, (int32_t)(s_home + (uint32_t)n->imm));
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_JMP: {
            uint32_t off = m_brcl(15);
            add_fixup(CF_S390X_FIX_BRANCH, off, (uint32_t)n->imm);
            break;
        }
        case OP_BRZ:
            load_wire(core, S0, n->in0);
            m_ltgr(S0, S0);
            {
                uint32_t off = m_brcl(8);
                add_fixup(CF_S390X_FIX_BRANCH, off, (uint32_t)n->imm);
            }
            break;
        case OP_BRNZ:
            load_wire(core, S0, n->in0);
            m_ltgr(S0, S0);
            {
                uint32_t off = m_brcl(7);
                add_fixup(CF_S390X_FIX_BRANCH, off, (uint32_t)n->imm);
            }
            break;
        case OP_BR_CMP:
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            emit_compare(S0, S1, (uint8_t)n->aux);
            {
                uint32_t off = m_brcl(cc_mask((uint8_t)n->aux));
                add_fixup(CF_S390X_FIX_BRANCH, off, (uint32_t)n->imm);
            }
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, S0, n->in0);
            li64(S1, (int16_t)n->next);
            emit_compare(S0, S1, (uint8_t)n->aux);
            {
                uint32_t off = m_brcl(cc_mask((uint8_t)n->aux));
                add_fixup(CF_S390X_FIX_BRANCH, off, (uint32_t)n->imm);
            }
            break;
        case OP_BR_FCMP:
            cf_die(0, "s390x: floating-point compares are not implemented yet");
            break;
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS) {
                s_args[s_argc].wire = n->in0;
                s_args[s_argc].size = (uint8_t)(n->imm >= 1 && n->imm <= 8 ? n->imm : 8);
                s_argc++;
            }
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            flush_args(core);
            uint32_t off = m_brasl(S390X_RA);
            add_fixup(CF_S390X_FIX_CORE_CALL, off, (uint32_t)n->imm);
            if (n->op == OP_CORE_TAIL) emit_epilogue();
            else store_call_result(core, i);
            break;
        }
        case OP_CALL_IND: {
            flush_args(core);
            load_wire(core, 1, n->in0);
            m_basr(S390X_RA, 1);
            store_call_result(core, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            flush_args(core);
            if (obj_mode()) {
                /* z/OS OS linkage uses r15 for the return code and does not
                 * preserve it as a stack pointer; keep our r15 in the frame
                 * across the call. */
                if (zos_mode()) m_stg(S390X_SP, S390X_FP, (int32_t)s_zos_sp);
                uint32_t off = m_brasl(S390X_RA);
                add_fixup(CF_S390X_FIX_EXTERN_CALL, off, (uint32_t)n->imm);
                if (zos_mode()) {
                    m_lgr(S0, 15);   /* OS linkage returns in r15 */
                    m_lg(S390X_SP, S390X_FP, (int32_t)s_zos_sp);
                }
                store_call_result(core, i);
                break;
            }
            if (zos_mode())
                cf_die(0, "s390x/zOS: external call '%s' requires -c and the z/OS "
                          "linker; the image writer has no z/OS C runtime", fn);
            if (strcmp(fn, "putchar") == 0) {
                /* write(1, &byte, 1); the byte lives in the outgoing area. */
                m_lgr(S3, S0);
                m_stc(S3, S390X_FP, 0);
                m_lghi(2, 1);
                m_lgr(3, S390X_FP);
                m_lghi(4, 1);
                emit_syscall(CF_S390X_SYS_WRITE);
                m_lgr(S0, S3);
            } else if (strcmp(fn, "getchar") == 0) {
                m_lghi(2, 0);
                m_lgr(3, S390X_FP);
                m_lghi(4, 1);
                emit_syscall(CF_S390X_SYS_READ);
                m_llgc(S0, S390X_FP, 0);
            } else if (strcmp(fn, "write") == 0) {
                emit_syscall(CF_S390X_SYS_WRITE);
            } else if (strcmp(fn, "read") == 0) {
                emit_syscall(CF_S390X_SYS_READ);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0) {
                if (strcmp(fn, "abort") == 0) m_lghi(2, 134);
                emit_syscall(CF_S390X_SYS_EXIT_GROUP);
                m_nop();
            } else {
                cf_die(0, "s390x: extern call '%s' is not available in image mode; "
                          "build an object with -c and link it with an s390x toolchain", fn);
            }
            store_call_result(core, i);
            break;
        }
        case OP_RET:
            if (n->in0 != WIRE_NONE) load_wire(core, S0, n->in0);
            else m_lghi(S0, 0);
            emit_epilogue();
            break;
        case OP_JMP_IND:
            load_wire(core, 1, n->in0);
            m_br(1);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, S0, n->in0);
            if (min_v != 0) add_imm64(S0, -min_v);
            for (uint32_t k = 0; k < cnt; k++) {
                li64(S1, (int64_t)k);
                m_clgr(S0, S1);
                uint32_t off = m_brcl(8);
                add_fixup(CF_S390X_FIX_BRANCH, off, g_cf.switch_labels[entry + k]);
            }
            {
                uint32_t off = m_brcl(15);
                add_fixup(CF_S390X_FIX_BRANCH, off, def);
            }
            break;
        }
        case OP_PEEK8:
        case OP_PEEK32:
        case OP_PEEK64: {
            load_wire(core, S0, n->in0);
            if (n->op == OP_PEEK8) m_llgc(S0, S0, 0);
            else if (n->op == OP_PEEK32) m_llgf(S0, S0, 0);
            else m_lg(S0, S0, 0);
            store_wire(core, (uint16_t)i, S0);
            break;
        }
        case OP_POKE8:
        case OP_POKE32:
        case OP_POKE64: {
            load_wire(core, S0, n->in0);
            load_wire(core, S1, n->in1);
            if (n->op == OP_POKE8) m_stc(S1, S0, 0);
            else if (n->op == OP_POKE32) m_sty(S1, S0, 0);
            else m_stg(S1, S0, 0);
            break;
        }
        case OP_TIMER_TICKS:
        case OP_TIMER_FREQ:
            m_lghi(S0, 0);
            store_wire(core, (uint16_t)i, S0);
            break;
        case OP_WFI:
            m_nop();
            break;
        case OP_POWEROFF:
            if (!zos_mode()) {
                m_lghi(2, 0);
                emit_syscall(CF_S390X_SYS_EXIT_GROUP);
            }
            m_nop();
            break;
        case OP_BREAKPOINT:
            m_nop();
            break;
        case OP_INB:
        case OP_OUTB:
        case OP_OUTW:
            cf_die(0, "s390x: port I/O is not available on this target");
            break;
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
        case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR:
        case OP_FMIN: case OP_FMAX: case OP_FCMP: case OP_ITOF:
        case OP_UTOF: case OP_FTOI: case OP_FTOU: case OP_F32_TO_F64:
        case OP_F64_TO_F32:
            cf_die(0, "s390x: floating-point opcode %u is not implemented yet", n->op);
            break;
        case OP_VLOAD: case OP_VSTORE: case OP_VSPLAT: case OP_VADD:
        case OP_VSUB: case OP_VMUL: case OP_VFMA: case OP_VBIT:
        case OP_VMIN: case OP_VMAX: case OP_VCMPEQZ: case OP_VHSUM:
        case OP_VPADAL:
            cf_die(0, "s390x: SIMD/vector opcode %u is not implemented yet", n->op);
            break;
        default:
            cf_die(0, "s390x: unsupported IR opcode %u", n->op);
        }
    }

    /* A core without an explicit terminator still needs a return. */
    m_lghi(S0, 0);
    emit_epilogue();

    /* Resolve intra-core branches. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        CfS390xFixup f = s_fix[fi];
        if (f.kind != CF_S390X_FIX_BRANCH) continue;
        if (f.target >= MAX_LABELS || s_lbl[f.target] == 0xFFFFFFFFu)
            cf_die(0, "s390x: branch to an undefined label");
        int64_t delta = (int64_t)s_lbl[f.target] - (int64_t)(f.off - 2u);
        patch32(f.off, (uint32_t)(delta >> 1));
        s_fix[fi].kind = CF_S390X_FIX_RESOLVED;
    }
}

/* ------------------------------------------------------------------------- */
/* Public entry point                                                        */
/* ------------------------------------------------------------------------- */
void cf_bitstream_emit_s390x(void) {
    s_buf = g_cf.jit_buf;
    s_off = 0;
    s_cap = cf_jit_capacity();
    s_fix_cnt = 0;
    s_larl_cnt = 0;
    s_pool_cnt = 0;
    s_argc = 0;
    memset(s_all_lbl, 0xFF, sizeof s_all_lbl);

    for (uint32_t c = 0; c < g_cf.core_count; c++)
        emit_core(c);

    /* Literal pool: eight bytes per address. */
    while (s_off & 7u) put((const uint8_t *)"\0", 1);
    for (uint32_t i = 0; i < s_pool_cnt; i++) {
        uint8_t zeros[8] = {0};
        s_pool[i].off = s_off;
        put(zeros, 8);
    }

    for (uint32_t i = 0; i < s_larl_cnt; i++) {
        uint32_t slot_off = s_pool[s_larl[i].slot].off;
        int64_t delta = (int64_t)slot_off - (int64_t)(s_larl[i].off - 2u);
        patch32(s_larl[i].off, (uint32_t)(delta >> 1));
    }

    for (uint32_t i = 0; i < s_pool_cnt; i++)
        add_fixup(s_pool[i].kind, s_pool[i].off, s_pool[i].target);

    /* In image mode every core lives in this text blob, so calls are patched
     * here.  Object mode keeps them as relocations for the linker. */
    if (!obj_mode()) {
        for (uint32_t i = 0; i < s_fix_cnt; i++) {
            if (s_fix[i].kind != CF_S390X_FIX_CORE_CALL) continue;
            uint32_t target = s_fix[i].target;
            if (target >= g_cf.core_count || !cf_core_has_body(&g_cf.cores[target]))
                cf_die(0, "s390x: call to undefined core %u", target);
            int64_t delta = (int64_t)g_cf.cores[target].jit_offset -
                            (int64_t)(s_fix[i].off - 2u);
            patch32(s_fix[i].off, (uint32_t)(delta >> 1));
            s_fix[i].kind = CF_S390X_FIX_RESOLVED;
        }
    }

    g_cf.jit_len = s_off;
}

uint32_t cf_s390x_fixup_count(void) { return s_fix_cnt; }

void cf_s390x_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind,
                        uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_s390x_label_offset(uint32_t id) {
    if (id >= MAX_LABELS) return 0;
    return s_all_lbl[id];
}
