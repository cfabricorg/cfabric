/* ============================================================================
 * CFabric - Hitachi SuperH SH-2 (SH7604) ILP32 Big-Endian Bitstream Emitter
 *
 * Frame layout (R14 = frame base, R15 = stack pointer):
 *   0(R14)           : saved PR
 *   4(R14)           : saved caller's R14
 *   (frame+8+4k)(R14): incoming stack argument k
 *   4*slot(R14)      : 32-bit spilled local / expression slot
 *   max_slots*4 ..   : OP_ALLOC_STACK / OP_STACK_ADDR local memory
 *
 * Arguments are passed on the stack (pushed right to left), the result is
 * returned in R0.  R0-R3 are scratch, R14/R15 are reserved.
 *
 * Runtime helpers (shared at the end of the code buffer, BSR-reached):
 *   rt_udiv32 : R0 = R0 / R1 (unsigned), R1 = remainder
 *   rt_sdiv32 : R0 = R0 / R1 (signed),   R1 = remainder
 * ============================================================================ */
#include "cfabric_ir.h"
#include "sh2_enc.h"

#include <string.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} Sh2Fixup;

enum {
    SFIX_BRA = 0,    /* 12-bit BRA displacement in words at off */
    SFIX_BSR,        /* BSR to a core entry */
    SFIX_RT,         /* BSR to a runtime helper */
    SFIX_STR,        /* 32-bit address of the string pool materialized at off */
    SFIX_GLOB,       /* 32-bit address of the data arena materialized at off */
    SFIX_CORE_ADDR,  /* 32-bit address of a core entry materialized at off */
    SFIX_RT_ADDR     /* 32-bit address of a runtime helper materialized at off */
};

static Sh2Buf   s_b;
static uint32_t s_lbl[MAX_LABELS];
static Sh2Fixup s_fix[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static uint32_t s_args[MAX_CALL_ARGS];
static uint32_t s_argc;
static uint32_t s_frame_bytes;
static uint32_t s_max_slots;
static bool     s_need_udiv;
static bool     s_need_sdiv;
static uint32_t s_rt_udiv_off;
static uint32_t s_rt_sdiv_off;
/* Calls use the compact BSR form while everything fits in its 12-bit
 * displacement.  The first pass measures; if any call is out of range the
 * whole buffer is re-emitted with absolute-address calls. */
static bool     s_far_calls;
static bool     s_range_failed;

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "SH-2 fixup table overflow");
    s_fix[s_fix_cnt++] = (Sh2Fixup){off, target, kind};
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

/* ---- Constant materialization ------------------------------------------ */

/* Loads a 32-bit constant into Rn.  Uses R0 as the accumulator (the SH
 * immediate ALU forms only address R0) and moves the result if needed. */
static void emit_const(uint8_t rn, uint32_t v) {
    if (v == 0u) {
        sh2_mov_imm(&s_b, 0, rn);
        return;
    }
    if (v <= 0x7Fu) {
        sh2_mov_imm(&s_b, (uint8_t)v, rn);
        return;
    }
    int first = 3;
    while (first > 0 && ((v >> (first * 8)) & 0xFFu) == 0u) first--;
    uint8_t b0 = (uint8_t)((v >> (first * 8)) & 0xFFu);
    sh2_mov_imm(&s_b, b0, SH2_R0);
    if (b0 & 0x80u) sh2_extu_b(&s_b, SH2_R0, SH2_R0);
    for (int i = first - 1; i >= 0; i--) {
        sh2_shll8(&s_b, SH2_R0);
        sh2_or_imm(&s_b, (uint8_t)((v >> (i * 8)) & 0xFFu));
    }
    if (rn != SH2_R0) sh2_mov_rr(&s_b, SH2_R0, rn);
}

/* Loads a constant into Rn without touching R0.  Uses R4 as the byte
 * temporary, so Rn must not be R4. */
static void emit_const_ni(uint8_t rn, uint32_t v) {
    if (v <= 0x7Fu) {
        sh2_mov_imm(&s_b, (uint8_t)v, rn);
        return;
    }
    int first = 3;
    while (first > 0 && ((v >> (first * 8)) & 0xFFu) == 0u) first--;
    uint8_t b0 = (uint8_t)((v >> (first * 8)) & 0xFFu);
    sh2_mov_imm(&s_b, b0, rn);
    if (b0 & 0x80u) sh2_extu_b(&s_b, rn, rn);
    for (int i = first - 1; i >= 0; i--) {
        sh2_shll8(&s_b, rn);
        sh2_mov_imm(&s_b, (uint8_t)((v >> (i * 8)) & 0xFFu), SH2_R4);
        sh2_extu_b(&s_b, SH2_R4, SH2_R4);
        sh2_or_rr(&s_b, SH2_R4, rn);
    }
}

/* ---- Frame-relative addressing ----------------------------------------- */

/* Rn = R14 + off (off >= 0).  Clobbers Rn and (for large offsets) R4. */
static void emit_addr_fp(uint8_t rn, int32_t off) {
    if (off <= 127) {
        sh2_mov_rr(&s_b, SH2_FP, rn);
        if (off > 0) sh2_add_imm(&s_b, (uint8_t)off, rn);
    } else {
        emit_const_ni(rn, (uint32_t)off);
        sh2_add_rr(&s_b, SH2_FP, rn);
    }
}

/* Rn = *(uint32*)(R14 + off).  Clobbers R0/R1/R2 as needed, never Rn's own
 * value before it is written. */
static void load_fp(uint8_t rn, int32_t off) {
    if (off >= 0 && off <= 60 && (off & 3) == 0) {
        sh2_movl_load_disp(&s_b, (uint8_t)off, SH2_FP, rn);
        return;
    }
    uint8_t a = SH2_R4;   /* never Rn: callers use R0-R3 */
    emit_addr_fp(a, off);
    sh2_movl_load(&s_b, a, rn);
}

/* *(uint32*)(R14 + off) = rn.  Clobbers R0/R1/R2 as needed. */
static void store_fp(int32_t off, uint8_t rn) {
    if (off >= 0 && off <= 60 && (off & 3) == 0) {
        sh2_movl_store_disp(&s_b, (uint8_t)off, rn, SH2_FP);
        return;
    }
    uint8_t a = SH2_R4;   /* never Rn: callers use R0-R3 */
    emit_addr_fp(a, off);
    sh2_movl_store(&s_b, rn, a);
}

static void load_slot(uint8_t rn, uint16_t slot) {
    load_fp(rn, (int32_t)slot * 4);
}

static void store_slot(uint16_t slot, uint8_t rn) {
    store_fp((int32_t)slot * 4, rn);
}

/* ---- Shifts ------------------------------------------------------------ */

static void emit_shl_imm(uint8_t rn, uint32_t n) {
    n &= 31u;
    while (n >= 16u) { sh2_shll16(&s_b, rn); n -= 16u; }
    while (n >= 8u)  { sh2_shll8(&s_b, rn);  n -= 8u; }
    while (n >= 2u)  { sh2_shll2(&s_b, rn);  n -= 2u; }
    if (n) sh2_shll(&s_b, rn);
}

static void emit_shr_imm(uint8_t rn, uint32_t n) {
    n &= 31u;
    while (n >= 16u) { sh2_shlr16(&s_b, rn); n -= 16u; }
    while (n >= 8u)  { sh2_shlr8(&s_b, rn);  n -= 8u; }
    while (n >= 2u)  { sh2_shlr2(&s_b, rn);  n -= 2u; }
    if (n) sh2_shlr(&s_b, rn);
}

/* Arithmetic right shift by an immediate: SHAD with a negative count.
 * The count is loaded with MOV #imm (sign-extended) so R0 is not clobbered. */
static void emit_sar_imm(uint8_t rn, uint32_t n) {
    n &= 31u;
    if (n == 0u) return;
    sh2_mov_imm(&s_b, (uint8_t)(0x100u - n), SH2_R1);
    sh2_shad(&s_b, SH2_R1, rn);
}

/* ---- Address materialization with a link-time fixup --------------------- */

/* Emits a fixed 18-byte sequence that materializes a 32-bit address into Rn:
 *   mov #b3,r0 ; extu.b r0,r0 ; shll8 ; or #b2,r0 ; shll8 ; or #b1,r0 ;
 *   shll8 ; or #b0,r0 ; mov r0,Rn
 * The four immediate bytes are patched by the fixup. */
static void emit_addr_fixup(uint8_t kind, uint32_t target, uint8_t rn) {
    add_fixup(kind, s_b.off, target);
    sh2_mov_imm(&s_b, 0, SH2_R0);
    sh2_extu_b(&s_b, SH2_R0, SH2_R0);
    sh2_shll8(&s_b, SH2_R0);
    sh2_or_imm(&s_b, 0);
    sh2_shll8(&s_b, SH2_R0);
    sh2_or_imm(&s_b, 0);
    sh2_shll8(&s_b, SH2_R0);
    sh2_or_imm(&s_b, 0);
    if (rn != SH2_R0) sh2_mov_rr(&s_b, SH2_R0, rn);
}

/* ---- Branches ---------------------------------------------------------- */

static void patch_bra(uint32_t bra_off, uint32_t target) {
    int32_t disp = ((int32_t)target - ((int32_t)bra_off + 4)) / 2;
    if (disp < -2048 || disp > 2047)
        cf_die(0, "SH-2 branch displacement out of 12-bit range (%d)", disp);
    s_b.buf[bra_off]     = (uint8_t)(0xA0u | (((uint16_t)disp >> 8) & 0x0Fu));
    s_b.buf[bra_off + 1] = (uint8_t)((uint16_t)disp & 0xFFu);
}

/* Long form: a short bt/bf skips an unconditional BRA with its delay slot. */
static void emit_cond_bra(bool branch_if_t, uint32_t label) {
    if (branch_if_t) sh2_bf(&s_b, 1);
    else             sh2_bt(&s_b, 1);
    add_fixup(SFIX_BRA, s_b.off, label);
    sh2_bra(&s_b, 0);
    sh2_nop(&s_b);
}

static void emit_uncond_bra(uint32_t label) {
    add_fixup(SFIX_BRA, s_b.off, label);
    sh2_bra(&s_b, 0);
    sh2_nop(&s_b);
}

/* Compare R0 with R1 and leave T set as the IR condition code asks. */
static void emit_cmp_cc(uint8_t cc) {
    switch (cc) {
        case CC_EQ: sh2_cmp_eq_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_NE: sh2_cmp_eq_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_GT: sh2_cmp_gt_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_GE: sh2_cmp_ge_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_LT: sh2_cmp_ge_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_LE: sh2_cmp_gt_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_HI: sh2_cmp_hi_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_HS: sh2_cmp_hs_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_LO: sh2_cmp_hs_rr(&s_b, SH2_R1, SH2_R0); break;
        case CC_LS: sh2_cmp_hi_rr(&s_b, SH2_R1, SH2_R0); break;
        default:    sh2_cmp_eq_rr(&s_b, SH2_R1, SH2_R0); break;
    }
}

/* True when taking the branch means "T is set" for this condition. */
static bool cc_branch_on_t(uint8_t cc) {
    switch (cc) {
        case CC_EQ: case CC_GT: case CC_GE: case CC_HI: case CC_HS: return true;
        default: return false; /* NE, LT, LE, LO, LS: branch when T is clear */
    }
}

static void emit_restore_sp(void) {
    if (s_frame_bytes <= 127u) {
        sh2_add_imm(&s_b, (uint8_t)s_frame_bytes, SH2_SP);
    } else {
        emit_const(SH2_R0, s_frame_bytes);
        sh2_add_rr(&s_b, SH2_R0, SH2_SP);
    }
}

/* Return value is expected in R2. */
static void emit_epilogue(void) {
    emit_restore_sp();
    sh2_ldsl_pr_post(&s_b, SH2_SP);
    sh2_movl_load_post(&s_b, SH2_SP, SH2_FP);
    sh2_rts(&s_b);
    sh2_mov_rr(&s_b, SH2_R2, SH2_R0);
}

/* ---- Runtime helpers --------------------------------------------------- */

static void emit_rt_udiv32(void) {
    /* R0 = dividend, R1 = divisor -> R0 = quotient, R1 = remainder.
     * Clobbers R2, R3, R4. */
    s_rt_udiv_off = s_b.off;
    sh2_div0u(&s_b);
    sh2_mov_rr(&s_b, SH2_R0, SH2_R2);   /* R2 = dividend (becomes quotient) */
    sh2_mov_rr(&s_b, SH2_R1, SH2_R3);   /* R3 = divisor */
    sh2_mov_imm(&s_b, 0, SH2_R1);       /* R1 = remainder */
    sh2_mov_imm(&s_b, 32, SH2_R4);      /* loop counter */
    uint32_t loop = s_b.off;
    sh2_rotcl(&s_b, SH2_R2);            /* T = MSB, R2 = R2<<1 | Q */
    sh2_div1(&s_b, SH2_R3, SH2_R1);
    sh2_dt(&s_b, SH2_R4);
    sh2_bf(&s_b, (int8_t)(((int32_t)loop - ((int32_t)s_b.off + 4)) / 2));
    sh2_mov_rr(&s_b, SH2_R2, SH2_R0);
    sh2_rts(&s_b);
    sh2_nop(&s_b);
}

static void emit_rt_sdiv32(void) {
    /* R0 = dividend, R1 = divisor -> R0 = quotient, R1 = remainder. */
    s_rt_sdiv_off = s_b.off;
    sh2_mov_rr(&s_b, SH2_R0, SH2_R5);   /* quotient sign = a ^ b */
    sh2_xor_rr(&s_b, SH2_R1, SH2_R5);
    sh2_mov_rr(&s_b, SH2_R0, SH2_R6);   /* remainder takes the dividend sign */
    sh2_cmp_pz(&s_b, SH2_R0);
    sh2_bt(&s_b, 0);
    sh2_neg(&s_b, SH2_R0, SH2_R0);
    sh2_cmp_pz(&s_b, SH2_R1);
    sh2_bt(&s_b, 0);
    sh2_neg(&s_b, SH2_R1, SH2_R1);
    sh2_div0u(&s_b);
    sh2_mov_rr(&s_b, SH2_R0, SH2_R2);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R3);
    sh2_mov_imm(&s_b, 0, SH2_R1);
    sh2_mov_imm(&s_b, 32, SH2_R4);
    uint32_t loop = s_b.off;
    sh2_rotcl(&s_b, SH2_R2);
    sh2_div1(&s_b, SH2_R3, SH2_R1);
    sh2_dt(&s_b, SH2_R4);
    sh2_bf(&s_b, (int8_t)(((int32_t)loop - ((int32_t)s_b.off + 4)) / 2));
    sh2_mov_rr(&s_b, SH2_R2, SH2_R0);
    sh2_cmp_pz(&s_b, SH2_R5);
    sh2_bt(&s_b, 0);
    sh2_neg(&s_b, SH2_R0, SH2_R0);
    sh2_cmp_pz(&s_b, SH2_R6);
    sh2_bt(&s_b, 0);
    sh2_neg(&s_b, SH2_R1, SH2_R1);
    sh2_rts(&s_b);
    sh2_nop(&s_b);
}

/* ---- Memory addressing ------------------------------------------------- */

/* Effective address of a MEM_LD/MEM_ST node into Rn (Rn is never R0 here).
 * Uses R0, R2 and R3; Rn (the address) is preserved. */
static void emit_mem_addr(const IPCore *core, const Node *n, uint8_t rn) {
    load_slot(SH2_R0, expr_slot(core, n->in0));
    sh2_mov_rr(&s_b, SH2_R0, rn);
    if (n->in1 != 0xffffu) {
        load_slot(SH2_R2, expr_slot(core, n->in1));
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) emit_shl_imm(SH2_R2, sc);
        sh2_add_rr(&s_b, SH2_R2, rn);
    }
    if (n->imm != 0) {
        if (n->imm >= -128 && n->imm <= 127) {
            sh2_add_imm(&s_b, (uint8_t)(int8_t)n->imm, rn);
        } else {
            emit_const(SH2_R3, (uint32_t)n->imm);
            sh2_add_rr(&s_b, SH2_R3, rn);
        }
    }
}

/* Select-style diamond, entered with T already set: when skip_if_t is true
 * the true arm runs if T is set, otherwise if T is clear.  Layout:
 *   bt/bf +1 ; bra L_false ; nop ; <true> ; bra L_end ; nop ; L_false: <false> ; L_end: */
static void emit_select(const IPCore *core, bool skip_if_t, uint16_t true_node,
                        uint16_t false_node, int8_t true_add) {
    if (skip_if_t) sh2_bt(&s_b, 1);
    else           sh2_bf(&s_b, 1);
    uint32_t bra_false = s_b.off;
    sh2_bra(&s_b, 0);
    sh2_nop(&s_b);
    load_slot(SH2_R0, expr_slot(core, true_node));
    if (true_add) sh2_add_imm(&s_b, (uint8_t)true_add, SH2_R0);
    uint32_t bra_end = s_b.off;
    sh2_bra(&s_b, 0);
    sh2_nop(&s_b);
    uint32_t false_off = s_b.off;
    load_slot(SH2_R0, expr_slot(core, false_node));
    uint32_t end_off = s_b.off;
    patch_bra(bra_false, false_off);
    patch_bra(bra_end, end_off);
}

/* ---- Bit counting ------------------------------------------------------ */

/* R1 = population count of R1.  Clobbers R0 (constants) and R2. */
static void emit_popcount_r1(void) {
    emit_const(SH2_R0, 0x55555555u);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2);
    sh2_shlr(&s_b, SH2_R2);
    sh2_and_rr(&s_b, SH2_R0, SH2_R2);
    sh2_sub_rr(&s_b, SH2_R2, SH2_R1);
    emit_const(SH2_R0, 0x33333333u);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2);
    sh2_shlr2(&s_b, SH2_R2);
    sh2_and_rr(&s_b, SH2_R0, SH2_R2);
    sh2_and_rr(&s_b, SH2_R0, SH2_R1);
    sh2_add_rr(&s_b, SH2_R2, SH2_R1);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2);
    sh2_shlr2(&s_b, SH2_R2);
    sh2_shlr2(&s_b, SH2_R2);
    sh2_add_rr(&s_b, SH2_R2, SH2_R1);
    emit_const(SH2_R0, 0x0F0F0F0Fu);
    sh2_and_rr(&s_b, SH2_R0, SH2_R1);
    emit_const(SH2_R0, 0x01010101u);
    sh2_mul_rr(&s_b, SH2_R0, SH2_R1);
    sh2_sts_macl(&s_b, SH2_R1);
    sh2_shlr16(&s_b, SH2_R1);
    sh2_shlr8(&s_b, SH2_R1);
}

/* R1 = bit-smear of R1 (all bits below the top set bit).  Clobbers R2. */
static void emit_smear_r1(void) {
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2); sh2_shlr(&s_b, SH2_R2);  sh2_or_rr(&s_b, SH2_R2, SH2_R1);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2); sh2_shlr2(&s_b, SH2_R2); sh2_or_rr(&s_b, SH2_R2, SH2_R1);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2); sh2_shlr2(&s_b, SH2_R2); sh2_shlr2(&s_b, SH2_R2);
    sh2_or_rr(&s_b, SH2_R2, SH2_R1);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2); sh2_shlr8(&s_b, SH2_R2); sh2_or_rr(&s_b, SH2_R2, SH2_R1);
    sh2_mov_rr(&s_b, SH2_R1, SH2_R2); sh2_shlr16(&s_b, SH2_R2); sh2_or_rr(&s_b, SH2_R2, SH2_R1);
}

/* ---- Core emission ----------------------------------------------------- */

static void emit_core(IPCore *core) {
    core->jit_offset = s_b.off;
    s_argc = 0;
    uint32_t core_fix_start = s_fix_cnt;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slots = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_RET && n->op != OP_MEM_ST &&
            n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 3u) & ~3u;
    s_max_slots = max_slots;
    s_frame_bytes = (uint32_t)max_slots * 4u + local_mem;

    /* Prologue: save FP and PR, allocate the frame, point FP at its base. */
    sh2_movl_store_pre(&s_b, SH2_FP, SH2_SP);
    sh2_stsl_pr_pre(&s_b, SH2_SP);
    if (s_frame_bytes <= 127u) {
        sh2_add_imm(&s_b, (uint8_t)(0u - (uint8_t)s_frame_bytes), SH2_SP);
    } else {
        emit_const(SH2_R0, 0u - s_frame_bytes);
        sh2_add_rr(&s_b, SH2_R0, SH2_SP);
    }
    sh2_mov_rr(&s_b, SH2_SP, SH2_FP);

    uint32_t arg_word = 0;
    for (uint16_t p = 0; p < core->num_params; p++) {
        CType pty = g_cf.param_types[core->param_offset + p];
        int32_t arg_disp = (int32_t)(s_frame_bytes + 8u + 4u * arg_word);
        if (ty_is_wide_int(pty)) {
            /* A 64-bit integer is a two-limb object passed as the address of
             * the limbs; the body reads it from its reserved stack area, so
             * copy both words there. */
            int32_t dst = (int32_t)(s_max_slots * 4u) +
                          (int32_t)g_cf.body_params[core->body_param_offset + p].quad_offset;
            load_fp(SH2_R0, arg_disp);
            sh2_movl_load_disp(&s_b, 0, SH2_R0, SH2_R2);
            store_fp(dst, SH2_R2);
            sh2_movl_load_disp(&s_b, 4, SH2_R0, SH2_R2);
            store_fp(dst + 4, SH2_R2);
            arg_word += 1u;
        } else {
            load_fp(SH2_R0, arg_disp);
            store_slot(core->slots[p].spill_idx, SH2_R0);
            arg_word += 1u;
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            emit_const(SH2_R0, (uint32_t)g_cf.consts[n->imm]);
            store_slot(dst, SH2_R0);
            break;
        case OP_FFLOP_RD:
            load_slot(SH2_R0, core->slots[n->imm].spill_idx);
            store_slot(dst, SH2_R0);
            break;
        case OP_FFLOP_WR:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            store_slot(core->slots[n->imm].spill_idx, SH2_R0);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            store_slot(dst, SH2_R0);
            break;
        case OP_SXTB:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_exts_b(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_SXTH:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_exts_w(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_UXTB:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_extu_b(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_UXTH:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_extu_w(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_ADD:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_SUB:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_sub_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_ADD_IMM:
            if (n->imm >= -128 && n->imm <= 127) {
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_add_imm(&s_b, (uint8_t)(int8_t)n->imm, SH2_R0);
            } else {
                emit_const(SH2_R1, (uint32_t)n->imm);
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            }
            store_slot(dst, SH2_R0);
            break;
        case OP_SUB_IMM:
            if (n->imm >= -127 && n->imm <= 127) {
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_add_imm(&s_b, (uint8_t)(-(int8_t)n->imm), SH2_R0);
            } else {
                emit_const(SH2_R1, (uint32_t)(-(int32_t)n->imm));
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            }
            store_slot(dst, SH2_R0);
            break;
        case OP_NEG:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_neg(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_ABS:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_cmp_pz(&s_b, SH2_R0);
            sh2_bt(&s_b, 0);
            sh2_neg(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_BITNOT:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_not(&s_b, SH2_R0, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_LNOT:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_tst_rr(&s_b, SH2_R0, SH2_R0);
            sh2_movt(&s_b, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_POPCNT:
            load_slot(SH2_R1, expr_slot(core, n->in0));
            emit_popcount_r1();
            sh2_mov_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_CLZ:
            /* IR contract is the 64-bit leading-zero count: 64 - popcount. */
            load_slot(SH2_R1, expr_slot(core, n->in0));
            emit_smear_r1();
            emit_popcount_r1();
            emit_const(SH2_R0, 64u);
            sh2_sub_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_CTZ:
            /* ctz32(x) = popcount(x & -x) - 1, or 64 when x is zero. */
            load_slot(SH2_R1, expr_slot(core, n->in0));
            sh2_mov_rr(&s_b, SH2_R1, SH2_R3);
            sh2_neg(&s_b, SH2_R1, SH2_R1);
            sh2_and_rr(&s_b, SH2_R3, SH2_R1);
            emit_smear_r1();
            emit_popcount_r1();
            sh2_add_imm(&s_b, 0xFF, SH2_R1);   /* -1 */
            sh2_mov_imm(&s_b, 0, SH2_R0);
            sh2_tst_rr(&s_b, SH2_R3, SH2_R3);
            sh2_bf(&s_b, 0);
            sh2_mov_imm(&s_b, 65, SH2_R0);
            sh2_add_rr(&s_b, SH2_R0, SH2_R1);
            sh2_mov_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_MUL:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_mul_rr(&s_b, SH2_R1, SH2_R0);
            sh2_sts_macl(&s_b, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_SMULH:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_dmuls(&s_b, SH2_R1, SH2_R0);
            sh2_sts_mach(&s_b, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_MULHI32:
            /* High 32 bits of the unsigned 32x32 product. */
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_dmulu(&s_b, SH2_R1, SH2_R0);
            sh2_sts_mach(&s_b, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_UDIV:
        case OP_UMOD:
            s_need_udiv = true;
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            if (s_far_calls) {
                emit_addr_fixup(SFIX_RT_ADDR, 0, SH2_R0);
                sh2_jsr(&s_b, SH2_R0);
                sh2_nop(&s_b);
            } else {
                add_fixup(SFIX_RT, s_b.off, 0);
                sh2_bsr(&s_b, 0);
                sh2_nop(&s_b);
            }
            store_slot(dst, (n->op == OP_UDIV) ? SH2_R0 : SH2_R1);
            break;
        case OP_SDIV:
        case OP_SMOD:
            s_need_udiv = true;
            s_need_sdiv = true;
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            if (s_far_calls) {
                emit_addr_fixup(SFIX_RT_ADDR, 1, SH2_R0);
                sh2_jsr(&s_b, SH2_R0);
                sh2_nop(&s_b);
            } else {
                add_fixup(SFIX_RT, s_b.off, 1);
                sh2_bsr(&s_b, 0);
                sh2_nop(&s_b);
            }
            store_slot(dst, (n->op == OP_SDIV) ? SH2_R0 : SH2_R1);
            break;
        case OP_AND:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_and_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_OR:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_or_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_XOR:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_xor_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_AND_IMM: {
            uint32_t v = (uint32_t)g_cf.consts[n->imm];
            if ((v & ~0xFFu) == 0u) {
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_and_imm(&s_b, (uint8_t)v);
            } else {
                emit_const(SH2_R1, v);
                load_slot(SH2_R0, expr_slot(core, n->in0));
                sh2_and_rr(&s_b, SH2_R1, SH2_R0);
            }
            store_slot(dst, SH2_R0);
            break;
        }
        case OP_SHL_IMM:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            emit_shl_imm(SH2_R0, (uint32_t)n->aux);
            store_slot(dst, SH2_R0);
            break;
        case OP_LSR_IMM:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            emit_shr_imm(SH2_R0, (uint32_t)n->aux);
            store_slot(dst, SH2_R0);
            break;
        case OP_ASR_IMM:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            emit_sar_imm(SH2_R0, (uint32_t)n->aux);
            store_slot(dst, SH2_R0);
            break;
        case OP_SHL:
        case OP_LSR:
        case OP_ASR:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_mov_imm(&s_b, 31, SH2_R2);
            sh2_and_rr(&s_b, SH2_R2, SH2_R1);
            if (n->op == OP_SHL) {
                sh2_shld(&s_b, SH2_R1, SH2_R0);
            } else if (n->op == OP_LSR) {
                sh2_neg(&s_b, SH2_R1, SH2_R1);
                sh2_shld(&s_b, SH2_R1, SH2_R0);
            } else {
                sh2_neg(&s_b, SH2_R1, SH2_R1);
                sh2_shad(&s_b, SH2_R1, SH2_R0);
            }
            store_slot(dst, SH2_R0);
            break;
        case OP_DSP_ADD_SHL:
            load_slot(SH2_R0, expr_slot(core, n->in1));
            emit_shl_imm(SH2_R0, (uint32_t)n->aux);
            load_slot(SH2_R1, expr_slot(core, n->in0));
            sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_DSP_ADD_ASR:
            load_slot(SH2_R0, expr_slot(core, n->in1));
            emit_sar_imm(SH2_R0, (uint32_t)n->aux);
            load_slot(SH2_R1, expr_slot(core, n->in0));
            sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_DSP_MADD:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_mul_rr(&s_b, SH2_R1, SH2_R0);
            sh2_sts_macl(&s_b, SH2_R0);
            load_slot(SH2_R1, expr_slot(core, n->in2));
            sh2_add_rr(&s_b, SH2_R1, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_DSP_MSUB:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            sh2_mul_rr(&s_b, SH2_R1, SH2_R0);
            sh2_sts_macl(&s_b, SH2_R0);
            load_slot(SH2_R1, expr_slot(core, n->in2));
            sh2_sub_rr(&s_b, SH2_R0, SH2_R1);
            store_slot(dst, SH2_R1);
            break;
        case OP_CMP:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            emit_cmp_cc(n->aux);
            sh2_movt(&s_b, SH2_R0);
            /* Some conditions are tested through their complement. */
            if (!cc_branch_on_t(n->aux)) sh2_xor_imm(&s_b, 1);
            store_slot(dst, SH2_R0);
            break;
        case OP_CMP_IMM:
            emit_const(SH2_R1, (uint32_t)(int32_t)n->imm);
            load_slot(SH2_R0, expr_slot(core, n->in0));
            emit_cmp_cc(n->aux);
            sh2_movt(&s_b, SH2_R0);
            if (!cc_branch_on_t(n->aux)) sh2_xor_imm(&s_b, 1);
            store_slot(dst, SH2_R0);
            break;
        case OP_MUX:
            load_slot(SH2_R0, expr_slot(core, n->in2));
            sh2_tst_rr(&s_b, SH2_R0, SH2_R0);
            emit_select(core, false, n->in0, n->in1, 0);  /* nonzero -> true arm */
            store_slot(dst, SH2_R0);
            break;
        case OP_MUX_CMP_IMM:
            emit_const(SH2_R1, (uint32_t)(int32_t)n->imm);
            load_slot(SH2_R0, expr_slot(core, n->in2));
            emit_cmp_cc(n->aux);
            emit_select(core, cc_branch_on_t(n->aux), n->in0, n->in1, 0);
            store_slot(dst, SH2_R0);
            break;
        case OP_MUX_TST1:
            load_slot(SH2_R0, expr_slot(core, n->in2));
            sh2_mov_imm(&s_b, 1, SH2_R1);
            sh2_and_rr(&s_b, SH2_R1, SH2_R0);
            sh2_tst_rr(&s_b, SH2_R0, SH2_R0);
            emit_select(core, false, n->in1, n->in0, (int8_t)n->aux);  /* bit set -> in1+aux */
            store_slot(dst, SH2_R0);
            break;
        case OP_STACK_ADDR:
            emit_addr_fp(SH2_R0, (int32_t)(s_max_slots * 4u) + n->imm);
            store_slot(dst, SH2_R0);
            break;
        case OP_ALLOCA:
            /* 64-bit size operand: the low word is at +4 on this big-endian
             * target.  Round to 16 bytes, carve it off the stack. */
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_movl_load_disp(&s_b, 4, SH2_R0, SH2_R0);
            sh2_add_imm(&s_b, 15, SH2_R0);
            sh2_mov_imm(&s_b, 0xF0, SH2_R1);   /* sign-extends to 0xFFFFFFF0 */
            sh2_and_rr(&s_b, SH2_R1, SH2_R0);
            sh2_sub_rr(&s_b, SH2_R0, SH2_SP);
            sh2_mov_rr(&s_b, SH2_SP, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_STR_ADDR:
            emit_addr_fixup(SFIX_STR, (uint32_t)n->imm, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_GLOB_ADDR:
            emit_addr_fixup(SFIX_GLOB, (uint32_t)n->imm, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1)
                cf_die(0, "SH-2: external function addresses are not supported");
            emit_addr_fixup(SFIX_CORE_ADDR, (uint32_t)n->imm, SH2_R0);
            store_slot(dst, SH2_R0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n, SH2_R1);
            if (mk == MEM_I8 || mk == MEM_U8) {
                sh2_movb_load(&s_b, SH2_R1);
                if (mk == MEM_I8) sh2_exts_b(&s_b, SH2_R0, SH2_R0);
                else              sh2_extu_b(&s_b, SH2_R0, SH2_R0);
            } else if (mk == MEM_I16 || mk == MEM_U16) {
                sh2_movw_load(&s_b, SH2_R1);
                if (mk == MEM_I16) sh2_exts_w(&s_b, SH2_R0, SH2_R0);
                else               sh2_extu_w(&s_b, SH2_R0, SH2_R0);
            } else {
                sh2_movl_load(&s_b, SH2_R1, SH2_R0);
            }
            store_slot(dst, SH2_R0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n, SH2_R1);
            load_slot(SH2_R0, expr_slot(core, n->in2));
            if (mk == MEM_I8 || mk == MEM_U8) sh2_movb_store(&s_b, SH2_R1);
            else if (mk == MEM_I16 || mk == MEM_U16) sh2_movw_store(&s_b, SH2_R1);
            else sh2_movl_store(&s_b, SH2_R0, SH2_R1);
            break;
        }
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = expr_slot(core, n->in0);
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                load_slot(SH2_R0, (uint16_t)s_args[k]);
                sh2_movl_store_pre(&s_b, SH2_R0, SH2_SP);
            }
            s_argc = 0;
            if (s_far_calls) {
                emit_addr_fixup(SFIX_CORE_ADDR, (uint32_t)n->imm, SH2_R0);
                sh2_jsr(&s_b, SH2_R0);
                sh2_nop(&s_b);
            } else {
                add_fixup(SFIX_BSR, s_b.off, (uint32_t)n->imm);
                sh2_bsr(&s_b, 0);
                sh2_nop(&s_b);
            }
            if (argc > 0u) {
                if (argc * 4u <= 127u) sh2_add_imm(&s_b, (uint8_t)(argc * 4u), SH2_SP);
                else { emit_const(SH2_R1, argc * 4u); sh2_add_rr(&s_b, SH2_R1, SH2_SP); }
            }
            if (n->op == OP_CORE_TAIL) {
                sh2_mov_rr(&s_b, SH2_R0, SH2_R2);
                emit_epilogue();
            } else {
                store_slot(dst, SH2_R0);
            }
            break;
        }
        case OP_CALL_IND: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                load_slot(SH2_R0, (uint16_t)s_args[k]);
                sh2_movl_store_pre(&s_b, SH2_R0, SH2_SP);
            }
            s_argc = 0;
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_jsr(&s_b, SH2_R0);
            sh2_nop(&s_b);
            if (argc > 0u) {
                if (argc * 4u <= 127u) sh2_add_imm(&s_b, (uint8_t)(argc * 4u), SH2_SP);
                else { emit_const(SH2_R1, argc * 4u); sh2_add_rr(&s_b, SH2_R1, SH2_SP); }
            }
            store_slot(dst, SH2_R0);
            break;
        }
        case OP_EXTERN_CALL: {
            uint32_t argc = s_argc;
            const char *fn = g_cf.externs[n->imm].name;
            if (strcmp(fn, "putchar") == 0 && argc >= 1u) {
                load_slot(SH2_R0, (uint16_t)s_args[0]);
                if (g_cf.sh2_target != 3u) {
                    /* Linux write(1, &c, 1) so probes can print under QEMU. */
                    sh2_mov_rr(&s_b, SH2_R0, SH2_R2);
                    sh2_movb_store_pre(&s_b, SH2_R0, SH2_SP);
                    sh2_mov_imm(&s_b, 4, SH2_R3);    /* SYS_write */
                    sh2_mov_imm(&s_b, 1, SH2_R4);    /* fd = stdout */
                    sh2_mov_rr(&s_b, SH2_SP, SH2_R5);/* buffer */
                    sh2_mov_imm(&s_b, 1, SH2_R6);    /* count */
                    sh2_put16(&s_b, 0xC310);         /* trapa #0x10 */
                    sh2_add_imm(&s_b, 1, SH2_SP);
                    sh2_mov_rr(&s_b, SH2_R2, SH2_R0);/* putchar returns the char */
                }
                /* No debug console on the Saturn: R0 keeps the character. */
            } else {
                sh2_mov_imm(&s_b, 0, SH2_R0);
            }
            s_argc = 0;
            store_slot(dst, SH2_R0);
            break;
        }
        case OP_JMP:
            emit_uncond_bra((uint32_t)n->imm);
            break;
        case OP_BRZ:
        case OP_BRNZ:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            sh2_tst_rr(&s_b, SH2_R0, SH2_R0);
            emit_cond_bra(n->op == OP_BRZ, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            load_slot(SH2_R0, expr_slot(core, n->in0));
            load_slot(SH2_R1, expr_slot(core, n->in1));
            emit_cmp_cc(n->aux);
            emit_cond_bra(cc_branch_on_t(n->aux), (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            emit_const(SH2_R1, (uint32_t)(int32_t)(int16_t)n->next);
            load_slot(SH2_R0, expr_slot(core, n->in0));
            emit_cmp_cc(n->aux);
            emit_cond_bra(cc_branch_on_t(n->aux), (uint32_t)n->imm);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) load_slot(SH2_R2, expr_slot(core, n->in0));
            else sh2_mov_imm(&s_b, 0, SH2_R2);
            sh2_mov_rr(&s_b, SH2_FP, SH2_SP);
            emit_epilogue();
            break;
        default:
            cf_die(0, "SH-2: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve this core's label branches. */
    for (uint32_t i = core_fix_start; i < s_fix_cnt; i++) {
        if (s_fix[i].kind != SFIX_BRA) continue;
        uint32_t target = s_lbl[s_fix[i].target];
        int32_t disp = ((int32_t)target - ((int32_t)s_fix[i].off + 4)) / 2;
        if (disp < -2048 || disp > 2047) {
            if (!s_far_calls) { s_range_failed = true; return; }
            cf_die(0, "SH-2 branch displacement out of 12-bit range (%d)", disp);
        }
        s_b.buf[s_fix[i].off]     = (uint8_t)(0xA0u | (((uint16_t)disp >> 8) & 0x0Fu));
        s_b.buf[s_fix[i].off + 1] = (uint8_t)((uint16_t)disp & 0xFFu);
    }
}

/* Declared before the two-pass driver below. */
static void emit_sh2_program(void);

void cf_bitstream_emit_sh2(void) {
    for (int pass = 0; ; pass++) {
        s_far_calls = pass > 0;
        s_range_failed = false;
        emit_sh2_program();
        if (!s_range_failed) return;
        if (pass > 0) cf_die(0, "SH-2: call displacement out of range even with far calls");
    }
}

static void emit_sh2_program(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_b.measure = false;
    s_fix_cnt = 0;
    s_need_udiv = false;
    s_need_sdiv = false;
    memset(s_lbl, 0, sizeof(s_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    if (s_need_udiv) emit_rt_udiv32();
    if (s_need_sdiv) emit_rt_sdiv32();

    g_cf.jit_len = s_b.off;
    uint32_t str_base  = g_cf.jit_len;
    uint32_t glob_base = (str_base + g_cf.str_used + 3u) & ~3u;

    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        Sh2Fixup f = s_fix[i];
        if (f.kind == SFIX_BRA) continue;
        if (f.kind == SFIX_BSR || f.kind == SFIX_RT) {
            uint32_t target;
            if (f.kind == SFIX_BSR) target = g_cf.cores[f.target].jit_offset;
            else if (f.target == 0u) target = s_rt_udiv_off;
            else target = s_rt_sdiv_off;
            int32_t disp = ((int32_t)target - ((int32_t)f.off + 4)) / 2;
            if (disp < -2048 || disp > 2047) {
                if (!s_far_calls) { s_range_failed = true; continue; }
                cf_die(0, "SH-2 call displacement out of 12-bit range (%d)", disp);
            }
            s_b.buf[f.off]     = (uint8_t)(0xB0u | (((uint16_t)disp >> 8) & 0x0Fu));
            s_b.buf[f.off + 1] = (uint8_t)((uint16_t)disp & 0xFFu);
        } else {
            uint32_t target;
            if (f.kind == SFIX_STR)       target = str_base + f.target;
            else if (f.kind == SFIX_GLOB) target = glob_base + f.target;
            else if (f.kind == SFIX_RT_ADDR)
                target = (f.target == 0u) ? s_rt_udiv_off : s_rt_sdiv_off;
            else                         target = g_cf.cores[f.target].jit_offset;
            uint32_t v = g_cf.sh2_code_base + target;
            s_b.buf[f.off + 1]  = (uint8_t)((v >> 24) & 0xFFu);
            s_b.buf[f.off + 7]  = (uint8_t)((v >> 16) & 0xFFu);
            s_b.buf[f.off + 11] = (uint8_t)((v >> 8) & 0xFFu);
            s_b.buf[f.off + 15] = (uint8_t)(v & 0xFFu);
        }
    }
}
