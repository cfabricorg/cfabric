/* ============================================================================
 * CFabric - WDC 65C816 bitstream emitter (16-bit ILP16 via Direct Page + SW stack)
 *
 * Runs in native mode with 16-bit A and X/Y (m=0, x=0), direct page D=0:
 *   $02-$03  ZP_ACC  16-bit primary accumulator
 *   $04-$05  ZP_OP1  16-bit secondary operand
 *   $06-$07  ZP_OP2  16-bit scratch (mul/div)
 *   $08-$09  ZP_PTR  16-bit indirect pointer for (ZP_PTR),Y
 *   $0A-$0B  ZP_SP   16-bit software stack pointer (grows downward)
 *   $0C-$0D  ZP_FP   16-bit software frame pointer
 *   $0E-$0F  ZP_TMP  16-bit temporary (division signs)
 *
 * Every value is a 16-bit word, so the 6502 byte-pair sequences collapse into
 * single 16-bit loads, stores and adds.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6502_enc.h"
#include "w65816_enc.h"

#include <stdlib.h>
#include <string.h>

#define ZP_ACC 0x02u
#define ZP_OP1 0x04u
#define ZP_OP2 0x06u
#define ZP_PTR 0x08u
#define ZP_SP  0x0Au
#define ZP_FP  0x0Cu
#define ZP_TMP 0x0Eu

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;    /* 0 = local label, 1 = core call, 2 = str_pool addr */
} W65Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  idx;
} W65Arg;

static M6502Buf  s_b;
static uint16_t  s_code_base = 0x8020u;
static uint16_t  s_rt_mul16 = 0;
static uint16_t  s_rt_udiv16 = 0;
static uint16_t  s_rt_sdiv16 = 0;
static uint32_t  s_lbl[MAX_LABELS];
static W65Fixup  s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static W65Fixup  s_core_fix[MAX_FIXUPS];
static uint32_t  s_core_fix_cnt;
static W65Arg    s_args[MAX_CALL_ARGS];
static int       s_argc;
static uint16_t  s_frame_bytes;
static uint16_t  s_local_base; /* offset of local objects within the frame */

static void w65_add_fixup(uint32_t off, uint32_t target, uint8_t kind) {
    if (kind == 1u || kind == 2u) {
        if (s_core_fix_cnt >= MAX_FIXUPS) cf_die(0, "65816: too many core/str fixups");
        s_core_fix[s_core_fix_cnt++] = (W65Fixup){ off, target, kind };
        return;
    }
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "65816: too many fixups");
    s_fix[s_fix_cnt++] = (W65Fixup){ off, target, kind };
}

/* --- 16-bit helpers on the direct-page pseudo registers --------------------- */

static void w65_sub_zp16_imm(uint8_t zp, uint16_t v) {
    m6502_sec(&s_b);
    m6502_lda_zp(&s_b, zp);
    w65_sbc_imm16(&s_b, v);
    m6502_sta_zp(&s_b, zp);
}

static void w65_add_zp16_imm(uint8_t zp, uint16_t v) {
    m6502_clc(&s_b);
    m6502_lda_zp(&s_b, zp);
    w65_adc_imm16(&s_b, v);
    m6502_sta_zp(&s_b, zp);
}

static void w65_copy_zp16(uint8_t dst, uint8_t src) {
    m6502_lda_zp(&s_b, src);
    m6502_sta_zp(&s_b, dst);
}

static void w65_load_imm16(uint8_t zp, uint16_t v) {
    w65_lda_imm16(&s_b, v);
    m6502_sta_zp(&s_b, zp);
}

static void w65_neg_zp16(uint8_t zp) {
    m6502_sec(&s_b);
    w65_lda_imm16(&s_b, 0u);
    m6502_sbc_zp(&s_b, zp);
    m6502_sta_zp(&s_b, zp);
}

static uint8_t w65_slot_off(uint16_t slot) {
    uint32_t off = (uint32_t)slot * 2u;
    if (off > 254u) cf_die(0, "65816: frame offset > 254 bytes");
    return (uint8_t)off;
}

static void w65_load_slot(uint8_t dst_zp, uint16_t slot) {
    w65_ldy_imm16(&s_b, w65_slot_off(slot));
    m6502_lda_indy(&s_b, ZP_FP);
    m6502_sta_zp(&s_b, dst_zp);
}

static void w65_store_slot(uint16_t slot, uint8_t src_zp) {
    w65_ldy_imm16(&s_b, w65_slot_off(slot));
    m6502_lda_zp(&s_b, src_zp);
    m6502_sta_indy(&s_b, ZP_FP);
}

/* --- shared runtime -------------------------------------------------------- */

/* ZP_ACC = ZP_ACC * ZP_OP1 (clobbers ZP_OP2, X) */
static void w65_emit_rt_mul16(void) {
    s_rt_mul16 = (uint16_t)(s_code_base + s_b.off);
    m6502_lda_zp(&s_b, ZP_ACC);
    m6502_sta_zp(&s_b, ZP_OP2);          /* OP2 = multiplier */
    w65_lda_imm16(&s_b, 0u);
    m6502_sta_zp(&s_b, ZP_ACC);          /* ACC = product */
    w65_ldx_imm16(&s_b, 16u);
    uint32_t loop = s_b.off;
    m6502_lsr_zp(&s_b, ZP_OP2);          /* 16-bit shift, carry = bit */
    uint32_t skip = s_b.off;
    m6502_bcc(&s_b, 0);
    m6502_lda_zp(&s_b, ZP_ACC);
    m6502_clc(&s_b);
    m6502_adc_zp(&s_b, ZP_OP1);
    m6502_sta_zp(&s_b, ZP_ACC);
    s_b.buf[skip + 1u] = (uint8_t)(s_b.off - (skip + 2u));
    m6502_asl_zp(&s_b, ZP_OP1);          /* OP1 <<= 1 */
    m6502_dex(&s_b);
    m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
    m6502_rts(&s_b);
}

/* ZP_ACC = ZP_ACC / ZP_OP1 (unsigned), ZP_OP2 = remainder */
static void w65_emit_rt_udiv16(void) {
    s_rt_udiv16 = (uint16_t)(s_code_base + s_b.off);
    w65_lda_imm16(&s_b, 0u);
    m6502_sta_zp(&s_b, ZP_OP2);
    w65_ldx_imm16(&s_b, 16u);
    uint32_t loop = s_b.off;
    m6502_asl_zp(&s_b, ZP_ACC);
    m6502_rol_zp(&s_b, ZP_OP2);
    uint32_t bcs_off = s_b.off;
    m6502_bcs(&s_b, 0);                  /* remainder overflowed: subtract */
    m6502_lda_zp(&s_b, ZP_OP2);
    m6502_cmp_zp(&s_b, ZP_OP1);
    uint32_t bcc_off = s_b.off;
    m6502_bcc(&s_b, 0);                  /* remainder < divisor: skip */
    uint32_t sub = s_b.off;
    s_b.buf[bcs_off + 1u] = (uint8_t)(sub - (bcs_off + 2u));
    s_b.buf[bcc_off + 1u] = (uint8_t)(sub - (bcc_off + 2u));
    m6502_lda_zp(&s_b, ZP_OP2);
    m6502_sec(&s_b);
    m6502_sbc_zp(&s_b, ZP_OP1);
    m6502_sta_zp(&s_b, ZP_OP2);
    m6502_inc_zp(&s_b, ZP_ACC);          /* quotient bit */
    m6502_dex(&s_b);
    m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
    m6502_rts(&s_b);
}

/* Signed ZP_ACC / ZP_OP1 -> ZP_ACC, signed remainder in ZP_OP2 */
static void w65_emit_rt_sdiv16(void) {
    s_rt_sdiv16 = (uint16_t)(s_code_base + s_b.off);
    /* ZP_TMP = quotient sign, ZP_TMP+1 = remainder sign (dividend sign) */
    m6502_lda_zp(&s_b, ZP_ACC);
    m6502_sta_zp(&s_b, ZP_TMP + 1u);
    m6502_eor_zp(&s_b, ZP_OP1);
    m6502_sta_zp(&s_b, ZP_TMP);

    /* if ZP_ACC < 0, negate ZP_ACC */
    m6502_lda_zp(&s_b, ZP_ACC + 1u);
    uint32_t s1 = s_b.off; m6502_bpl(&s_b, 0);
    w65_neg_zp16(ZP_ACC);
    s_b.buf[s1 + 1u] = (uint8_t)(s_b.off - (s1 + 2u));

    /* if ZP_OP1 < 0, negate ZP_OP1 */
    m6502_lda_zp(&s_b, ZP_OP1 + 1u);
    uint32_t s2 = s_b.off; m6502_bpl(&s_b, 0);
    w65_neg_zp16(ZP_OP1);
    s_b.buf[s2 + 1u] = (uint8_t)(s_b.off - (s2 + 2u));

    m6502_jsr(&s_b, s_rt_udiv16);

    /* if ZP_TMP < 0, negate quotient ZP_ACC */
    m6502_lda_zp(&s_b, ZP_TMP + 1u);
    uint32_t s3 = s_b.off; m6502_bpl(&s_b, 0);
    w65_neg_zp16(ZP_ACC);
    s_b.buf[s3 + 1u] = (uint8_t)(s_b.off - (s3 + 2u));

    /* if ZP_TMP+1 < 0, negate remainder ZP_OP2 */
    m6502_lda_zp(&s_b, ZP_TMP);
    uint32_t s4 = s_b.off; m6502_bpl(&s_b, 0);
    w65_neg_zp16(ZP_OP2);
    s_b.buf[s4 + 1u] = (uint8_t)(s_b.off - (s4 + 2u));

    m6502_rts(&s_b);
}

/* Compare ZP_ACC with ZP_OP1: C = (ACC >= OP1), Z = (ACC == OP1).  For signed
 * condition codes both sign bits are flipped first so the unsigned compare
 * yields the signed order. */
static void w65_emit_cmp(uint8_t cc) {
    bool is_signed = (cc == CC_LT || cc == CC_LE || cc == CC_GT || cc == CC_GE);
    if (is_signed) {
        m6502_lda_zp(&s_b, ZP_ACC);
        w65_eor_imm16(&s_b, 0x8000u);
        m6502_sta_zp(&s_b, ZP_TMP);
        m6502_lda_zp(&s_b, ZP_OP1);
        w65_eor_imm16(&s_b, 0x8000u);
        m6502_sta_zp(&s_b, ZP_OP1);
        m6502_lda_zp(&s_b, ZP_TMP);
        m6502_cmp_zp(&s_b, ZP_OP1);
    } else {
        m6502_lda_zp(&s_b, ZP_ACC);
        m6502_cmp_zp(&s_b, ZP_OP1);
    }
}

/* Compare ZP_ACC against an immediate with the same signedness rules. */
static void w65_emit_cmp_imm(uint8_t cc, uint16_t v) {
    bool is_signed = (cc == CC_LT || cc == CC_LE || cc == CC_GT || cc == CC_GE);
    m6502_lda_zp(&s_b, ZP_ACC);
    if (is_signed) {
        w65_eor_imm16(&s_b, 0x8000u);
        v = (uint16_t)(v ^ 0x8000u);
    }
    w65_cmp_imm16(&s_b, v);
}

/* Branch to label if the condition holds (flags from w65_emit_cmp). */
static void w65_emit_branch_cc(uint8_t cc, uint32_t lbl_id) {
    switch (cc) {
    case CC_EQ: m6502_bne(&s_b, 3); break;
    case CC_NE: m6502_beq(&s_b, 3); break;
    case CC_GE: case CC_HS: m6502_bcc(&s_b, 3); break;
    case CC_LT: case CC_LO: m6502_bcs(&s_b, 3); break;
    case CC_GT: case CC_HI: m6502_bcc(&s_b, 5); m6502_beq(&s_b, 3); break;
    case CC_LE: case CC_LS: m6502_bcc(&s_b, 2); m6502_bne(&s_b, 3); break;
    default: break;
    }
    m6502_jmp(&s_b, 0u);
    w65_add_fixup(s_b.off - 2u, lbl_id, 0u);
}

/* Materialise the condition into ZP_ACC as 0/1 (flags from w65_emit_cmp).
 * Layout: <inverse branches> LDA #1; BRA +3; LDA #0 */
static void w65_emit_bool(uint8_t cc) {
    switch (cc) {
    case CC_EQ: m6502_bne(&s_b, 5); break;
    case CC_NE: m6502_beq(&s_b, 5); break;
    case CC_GE: case CC_HS: m6502_bcc(&s_b, 5); break;
    case CC_LT: case CC_LO: m6502_bcs(&s_b, 5); break;
    case CC_GT: case CC_HI: m6502_bcc(&s_b, 7); m6502_beq(&s_b, 5); break;
    /* <= is false only when C=1 and Z=0: skip to true on C=0, else fail on Z=0 */
    case CC_LE: case CC_LS: m6502_bcc(&s_b, 2); m6502_bne(&s_b, 5); break;
    default: break;
    }
    w65_lda_imm16(&s_b, 1u);
    w65_bra(&s_b, 3);
    w65_lda_imm16(&s_b, 0u);
}

/* --- per-core emission ----------------------------------------------------- */

static void w65_emit_core(IPCore *core) {
    core->jit_offset = s_b.off;
    s_fix_cnt = 0;
    s_argc = 0;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slot = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL || n->op == OP_RET || n->op == OP_JMP ||
            n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP ||
            n->op == OP_BR_CMP_IMM || n->op == OP_ARG || n->op == OP_MEM_ST ||
            n->op == OP_FFLOP_WR || n->op == OP_NOP) continue;
        uint16_t slot = (uint16_t)(core->num_extra_flops + n->next);
        if (slot + 1u > max_slot && slot < 120u) max_slot = (uint16_t)(slot + 1u);
    }
    if (max_slot == 0) max_slot = 1u;
    s_local_base = (uint16_t)(max_slot * 2u);
    s_frame_bytes = (uint16_t)(s_local_base + ((core->local_mem_bytes + 1u) & ~1u));

    /* Prologue: push ZP_FP onto the software stack, reserve the frame. */
    w65_sub_zp16_imm(ZP_SP, 2u);
    w65_ldy_imm16(&s_b, 0u);
    m6502_lda_zp(&s_b, ZP_FP);
    m6502_sta_indy(&s_b, ZP_SP);
    w65_sub_zp16_imm(ZP_SP, s_frame_bytes);
    w65_copy_zp16(ZP_FP, ZP_SP);

    /* Copy incoming arguments into the parameter slots. */
    uint16_t num_p = core->num_params;
    for (uint16_t p = 0; p < num_p; p++) {
        uint8_t arg_y = (uint8_t)(s_frame_bytes + 2u + p * 2u);
        w65_ldy_imm16(&s_b, arg_y);
        m6502_lda_indy(&s_b, ZP_FP);
        m6502_sta_zp(&s_b, ZP_ACC);
        w65_store_slot(core->slots[p].spill_idx, ZP_ACC);
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t dst_slot = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;

        case OP_LABEL:
            if (n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;

        case OP_CONST:
            w65_load_imm16(ZP_ACC, (uint16_t)g_cf.consts[n->imm]);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_FFLOP_RD:
            w65_load_slot(ZP_ACC, core->slots[n->imm].spill_idx);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_FFLOP_WR:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_store_slot(core->slots[n->imm].spill_idx, ZP_ACC);
            break;

        case OP_COPY:
        case OP_SXTW:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_UXTB:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_and_imm16(&s_b, 0x00FFu);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SXTH:
        case OP_UXTH:
        case OP_UXTW:
            /* 16-bit target: already at the native width (SXTW is a copy). */
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SXTB:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            w65_and_imm16(&s_b, 0x0080u);
            uint32_t bpos = s_b.off; m6502_beq(&s_b, 0);
            m6502_lda_zp(&s_b, ZP_ACC);
            w65_ora_imm16(&s_b, 0xFF00u);
            uint32_t jpos = s_b.off; w65_bra(&s_b, 0);
            s_b.buf[bpos + 1u] = (uint8_t)(s_b.off - (bpos + 2u));
            m6502_lda_zp(&s_b, ZP_ACC);
            w65_and_imm16(&s_b, 0x00FFu);
            s_b.buf[jpos + 1u] = (uint8_t)(s_b.off - (jpos + 2u));
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ADD_IMM:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_add_zp16_imm(ZP_ACC, (uint16_t)n->imm);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SUB_IMM:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_sub_zp16_imm(ZP_ACC, (uint16_t)n->imm);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ADD:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SUB:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_sec(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_sbc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_NEG:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_neg_zp16(ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_MUL:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_mul16);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_UDIV:
        case OP_UMOD:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_udiv16);
            w65_store_slot(dst_slot, (n->op == OP_UMOD) ? ZP_OP2 : ZP_ACC);
            break;

        case OP_SDIV:
        case OP_SMOD:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_sdiv16);
            w65_store_slot(dst_slot, (n->op == OP_SMOD) ? ZP_OP2 : ZP_ACC);
            break;

        case OP_AND:
        case OP_OR:
        case OP_XOR:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            if (n->op == OP_AND) m6502_and_zp(&s_b, ZP_OP1);
            else if (n->op == OP_OR) m6502_ora_zp(&s_b, ZP_OP1);
            else m6502_eor_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_AND_IMM:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_and_imm16(&s_b, (uint16_t)g_cf.consts[n->imm]);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM: {
            uint8_t sc = (uint8_t)(n->aux & 15u);
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            for (uint8_t s = 0; s < sc; s++) {
                if (n->op == OP_SHL_IMM) {
                    m6502_asl_a(&s_b);
                } else if (n->op == OP_LSR_IMM) {
                    m6502_lsr_a(&s_b);
                } else {
                    w65_cmp_imm16(&s_b, 0x8000u); /* carry = sign */
                    m6502_ror_a(&s_b);
                }
            }
            m6502_sta_zp(&s_b, ZP_ACC); /* the shifts work on A */
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_SHL:
        case OP_LSR:
        case OP_ASR: {
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_lda_zp(&s_b, ZP_OP1);
            w65_and_imm16(&s_b, 15u);
            m6502_tax(&s_b);            /* X = count */
            m6502_lda_zp(&s_b, ZP_ACC);  /* A = value */
            w65_cpx_imm16(&s_b, 0u);
            uint32_t skip = s_b.off;
            m6502_beq(&s_b, 0);
            uint32_t loop = s_b.off;
            if (n->op == OP_SHL) {
                m6502_asl_a(&s_b);
            } else if (n->op == OP_LSR) {
                m6502_lsr_a(&s_b);
            } else {
                w65_cmp_imm16(&s_b, 0x8000u);
                m6502_ror_a(&s_b);
            }
            m6502_dex(&s_b);
            m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
            s_b.buf[skip + 1u] = (uint8_t)(s_b.off - (skip + 2u));
            m6502_sta_zp(&s_b, ZP_ACC); /* the shifts work on A */
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_DSP_ADD_SHL: {
            uint8_t sc = (uint8_t)(n->aux & 15u);
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            for (uint8_t s = 0; s < sc; s++) m6502_asl_zp(&s_b, ZP_OP1);
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_DSP_MADD:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_mul16);
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_CMP:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            w65_emit_cmp(n->aux);
            w65_emit_bool(n->aux);
            m6502_sta_zp(&s_b, ZP_ACC); /* the boolean is in A */
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_MUX: {
            /* in2 ? in0 : in1.  A slot load is 7 bytes, so the branch over
             * the true block (+ BRA) is 9 and the BRA over the false block 7. */
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_beq(&s_b, 9);          /* -> false block */
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_bra(&s_b, 7);
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MUX_CMP_IMM: {
            /* (in2 <aux> imm) ? in0 : in1 */
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            w65_emit_cmp_imm(n->aux, (uint16_t)(int16_t)n->imm);
            /* A slot load is 7 bytes: one inverse branch skips 9 to the false
             * block, two branches skip 11 / 9, and the BRA skips 7. */
            bool two = (n->aux == CC_GT || n->aux == CC_HI || n->aux == CC_LE || n->aux == CC_LS);
            switch (n->aux) {
            case CC_EQ: m6502_bne(&s_b, two ? 11 : 9); break;
            case CC_NE: m6502_beq(&s_b, two ? 11 : 9); break;
            case CC_GE: case CC_HS: m6502_bcc(&s_b, two ? 11 : 9); break;
            case CC_LT: case CC_LO: m6502_bcs(&s_b, two ? 11 : 9); break;
            case CC_GT: case CC_HI: m6502_bcc(&s_b, 11); m6502_beq(&s_b, 9); break;
            case CC_LE: case CC_LS: m6502_bcs(&s_b, 11); m6502_beq(&s_b, 9); break;
            default: break;
            }
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            w65_bra(&s_b, 7);
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MEM_LD: {
            w65_load_slot(ZP_PTR, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != WIRE_NONE) {
                w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                for (uint8_t s = 0; s < sc; s++) m6502_asl_zp(&s_b, ZP_OP1);
                m6502_clc(&s_b);
                m6502_lda_zp(&s_b, ZP_PTR);
                m6502_adc_zp(&s_b, ZP_OP1);
                m6502_sta_zp(&s_b, ZP_PTR);
            }
            if (n->imm != 0) w65_add_zp16_imm(ZP_PTR, (uint16_t)n->imm);
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            w65_ldy_imm16(&s_b, 0u);
            m6502_lda_indy(&s_b, ZP_PTR);
            if (mk == MEM_I8 || mk == MEM_U8) w65_and_imm16(&s_b, 0x00FFu);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MEM_ST: {
            w65_load_slot(ZP_PTR, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != WIRE_NONE) {
                w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                for (uint8_t s = 0; s < sc; s++) m6502_asl_zp(&s_b, ZP_OP1);
                m6502_clc(&s_b);
                m6502_lda_zp(&s_b, ZP_PTR);
                m6502_adc_zp(&s_b, ZP_OP1);
                m6502_sta_zp(&s_b, ZP_PTR);
            }
            if (n->imm != 0) w65_add_zp16_imm(ZP_PTR, (uint16_t)n->imm);
            w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            w65_ldy_imm16(&s_b, 0u);
            if (mk == MEM_I8 || mk == MEM_U8) {
                w65_sep_imm(&s_b, 0x20u);   /* 8-bit A for a single-byte store */
                m6502_lda_zp(&s_b, ZP_OP1);
                m6502_sta_indy(&s_b, ZP_PTR);
                w65_rep_imm(&s_b, 0x20u);
            } else {
                m6502_lda_zp(&s_b, ZP_OP1);
                m6502_sta_indy(&s_b, ZP_PTR);
            }
            break;
        }

        case OP_STACK_ADDR:
            w65_copy_zp16(ZP_ACC, ZP_FP);
            w65_add_zp16_imm(ZP_ACC, (uint16_t)(s_local_base + n->imm));
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ALLOCA:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_sec(&s_b);
            m6502_lda_zp(&s_b, ZP_SP);
            m6502_sbc_zp(&s_b, ZP_ACC);
            m6502_sta_zp(&s_b, ZP_SP);
            w65_copy_zp16(ZP_ACC, ZP_SP);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (W65Arg){ n->in0, (uint8_t)n->imm };
            break;

        case OP_CORE_CALL: {
            int argc = s_argc;
            for (int k = argc - 1; k >= 0; k--) {
                w65_sub_zp16_imm(ZP_SP, 2u);
                w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[k].wire].next));
                w65_ldy_imm16(&s_b, 0u);
                m6502_lda_zp(&s_b, ZP_ACC);
                m6502_sta_indy(&s_b, ZP_SP);
            }
            s_argc = 0;
            m6502_jsr(&s_b, 0u);
            w65_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 1u);
            if (argc > 0) w65_add_zp16_imm(ZP_SP, (uint16_t)(argc * 2));
            if (n->reg != REG_NONE) w65_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_STR_ADDR:
            w65_lda_imm16(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC);
            w65_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 2u);
            w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_BR_CMP:
        case OP_BR_CMP_IMM:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->op == OP_BR_CMP_IMM)
                w65_load_imm16(ZP_OP1, (uint16_t)(int16_t)n->next);
            else
                w65_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            w65_emit_cmp(n->aux);
            w65_emit_branch_cc(n->aux, (uint32_t)n->imm);
            break;

        case OP_EXTERN_CALL:
            /* No console device on the SNES target; extern calls are no-ops. */
            s_argc = 0;
            if (n->reg != REG_NONE) w65_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_JMP:
            m6502_jmp(&s_b, 0u);
            w65_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 0u);
            break;

        case OP_BRZ:
        case OP_BRNZ:
            w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            if (n->op == OP_BRNZ) m6502_beq(&s_b, 3);
            else m6502_bne(&s_b, 3);
            m6502_jmp(&s_b, 0u);
            w65_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 0u);
            break;

        case OP_RET:
            if (n->in0 != WIRE_NONE)
                w65_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            else
                w65_load_imm16(ZP_ACC, 0u);
            w65_copy_zp16(ZP_SP, ZP_FP);
            w65_add_zp16_imm(ZP_SP, s_frame_bytes);
            w65_ldy_imm16(&s_b, 0u);
            m6502_lda_indy(&s_b, ZP_SP);
            m6502_sta_zp(&s_b, ZP_FP);
            w65_add_zp16_imm(ZP_SP, 2u);
            m6502_rts(&s_b);
            break;

        default:
            break;
        }
    }

    /* Fallthrough epilogue */
    w65_copy_zp16(ZP_SP, ZP_FP);
    w65_add_zp16_imm(ZP_SP, s_frame_bytes);
    w65_ldy_imm16(&s_b, 0u);
    m6502_lda_indy(&s_b, ZP_SP);
    m6502_sta_zp(&s_b, ZP_FP);
    w65_add_zp16_imm(ZP_SP, 2u);
    m6502_rts(&s_b);

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t addr = (uint16_t)(s_code_base + s_lbl[s_fix[f].target]);
        s_b.buf[s_fix[f].off]     = (uint8_t)(addr & 0xffu);
        s_b.buf[s_fix[f].off + 1] = (uint8_t)(addr >> 8);
    }
}

void cf_bitstream_emit_65816(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = g_cf.m6502_code_base ? g_cf.m6502_code_base : 0x8020u;
    s_core_fix_cnt = 0;

    w65_emit_rt_mul16();
    w65_emit_rt_udiv16();
    w65_emit_rt_sdiv16();

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) w65_emit_core(&g_cf.cores[c]);
    }

    for (uint32_t f = 0; f < s_core_fix_cnt; f++) {
        if (s_core_fix[f].kind == 1u) {
            uint16_t addr = (uint16_t)(s_code_base + g_cf.cores[s_core_fix[f].target].jit_offset);
            s_b.buf[s_core_fix[f].off]     = (uint8_t)(addr & 0xffu);
            s_b.buf[s_core_fix[f].off + 1] = (uint8_t)(addr >> 8);
        } else if (s_core_fix[f].kind == 2u) {
            /* OP_STR_ADDR: LDA #imm16 -> patch the 16-bit operand */
            uint16_t addr = (uint16_t)(s_code_base + s_b.off + s_core_fix[f].target);
            uint32_t o = s_core_fix[f].off;
            s_b.buf[o]     = (uint8_t)(addr & 0xffu);
            s_b.buf[o + 1] = (uint8_t)(addr >> 8);
        }
    }

    g_cf.jit_len = s_b.off;
}
