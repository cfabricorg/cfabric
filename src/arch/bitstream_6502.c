/* ============================================================================
 * CFabric — MOS 6502 bitstream emitter (16-bit ILP16 via Zero Page + SW stack)
 *
 * Zero Page ($02..$0F):
 *   $02-$03  ZP_ACC  16-bit primary accumulator
 *   $04-$05  ZP_OP1  16-bit secondary operand
 *   $06-$07  ZP_OP2  16-bit scratch (mul/div/shift)
 *   $08-$09  ZP_PTR  16-bit indirect pointer for (ZP_PTR),Y
 *   $0A-$0B  ZP_SP   16-bit software stack pointer (grows downward)
 *   $0C-$0D  ZP_FP   16-bit software frame pointer
 *   $0E-$0F  ZP_TMP  16-bit temporary (signs / cmp)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m6502_enc.h"

#include <stdlib.h>
#include <string.h>

/* Zero page base.  Commodore/Apple/BBC leave $02-$0F free, but the Atari OS
 * owns $00-$7F, so the Atari 800 target moves the whole register file to
 * $80-$8D (the range cc65's Atari runtime uses). */
static uint8_t s_zp_base = 0x02u;

#define ZP_ACC (s_zp_base + 0u)
#define ZP_OP1 (s_zp_base + 2u)
#define ZP_OP2 (s_zp_base + 4u)
#define ZP_PTR (s_zp_base + 6u)
#define ZP_SP  (s_zp_base + 8u)
#define ZP_FP  (s_zp_base + 10u)
#define ZP_TMP (s_zp_base + 12u)
/* One spare byte past the register file, used as the CIO character buffer. */
#define ZP_CHR (s_zp_base + 14u)

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;    /* 0 = local label, 1 = core call, 2 = str_pool addr */
} M6502Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  idx;
} M6502Arg;

static M6502Buf   s_b;
static uint16_t   s_code_base = 0x0810u;
static uint16_t   s_rt_mul16 = 0;
static uint16_t   s_rt_udiv16 = 0;
static uint16_t   s_rt_sdiv16 = 0;
static uint32_t   s_lbl[MAX_LABELS];
static M6502Fixup s_fix[MAX_FIXUPS];
static uint32_t   s_fix_cnt;
static M6502Fixup s_core_fix[MAX_FIXUPS];
static uint32_t   s_core_fix_cnt;
static M6502Arg   s_args[MAX_CALL_ARGS];
static int        s_argc;
static uint16_t   s_frame_bytes;
static uint16_t   s_local_base; /* offset of local objects within the frame */

static void m6502_add_fixup(uint32_t off, uint32_t target, uint8_t kind) {
    if (kind == 1u || kind == 2u) {
        if (s_core_fix_cnt >= MAX_FIXUPS) cf_die(0, "6502: too many core/str fixups");
        s_core_fix[s_core_fix_cnt++] = (M6502Fixup){ off, target, kind };
        return;
    }
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "6502: too many fixups");
    s_fix[s_fix_cnt++] = (M6502Fixup){ off, target, kind };
}

static void m6502_sub_zp16_imm(uint8_t zp, uint16_t v) {
    m6502_sec(&s_b);
    m6502_lda_zp(&s_b, zp);
    m6502_sbc_imm(&s_b, (uint8_t)(v & 0xffu));
    m6502_sta_zp(&s_b, zp);
    m6502_lda_zp(&s_b, zp + 1u);
    m6502_sbc_imm(&s_b, (uint8_t)(v >> 8));
    m6502_sta_zp(&s_b, zp + 1u);
}

static void m6502_add_zp16_imm(uint8_t zp, uint16_t v) {
    m6502_clc(&s_b);
    m6502_lda_zp(&s_b, zp);
    m6502_adc_imm(&s_b, (uint8_t)(v & 0xffu));
    m6502_sta_zp(&s_b, zp);
    m6502_lda_zp(&s_b, zp + 1u);
    m6502_adc_imm(&s_b, (uint8_t)(v >> 8));
    m6502_sta_zp(&s_b, zp + 1u);
}

static void m6502_copy_zp16(uint8_t dst, uint8_t src) {
    m6502_lda_zp(&s_b, src);
    m6502_sta_zp(&s_b, dst);
    m6502_lda_zp(&s_b, src + 1u);
    m6502_sta_zp(&s_b, dst + 1u);
}

static void m6502_load_imm16(uint8_t zp, uint16_t v) {
    m6502_lda_imm(&s_b, (uint8_t)(v & 0xffu));
    m6502_sta_zp(&s_b, zp);
    m6502_lda_imm(&s_b, (uint8_t)(v >> 8));
    m6502_sta_zp(&s_b, zp + 1u);
}

static uint8_t m6502_slot_off(uint16_t slot) {
    uint32_t off = (uint32_t)slot * 2u;
    if (off > 254u) cf_die(0, "6502: frame offset > 254 bytes");
    return (uint8_t)off;
}

static void m6502_load_slot(uint8_t dst_zp, uint16_t slot) {
    uint8_t y = m6502_slot_off(slot);
    m6502_ldy_imm(&s_b, y);
    m6502_lda_indy(&s_b, ZP_FP);
    m6502_sta_zp(&s_b, dst_zp);
    m6502_iny(&s_b);
    m6502_lda_indy(&s_b, ZP_FP);
    m6502_sta_zp(&s_b, dst_zp + 1u);
}

static void m6502_store_slot(uint16_t slot, uint8_t src_zp) {
    uint8_t y = m6502_slot_off(slot);
    m6502_ldy_imm(&s_b, y);
    m6502_lda_zp(&s_b, src_zp);
    m6502_sta_indy(&s_b, ZP_FP);
    m6502_iny(&s_b);
    m6502_lda_zp(&s_b, src_zp + 1u);
    m6502_sta_indy(&s_b, ZP_FP);
}

static void m6502_neg_zp16(uint8_t zp) {
    m6502_sec(&s_b);
    m6502_lda_imm(&s_b, 0u);
    m6502_sbc_zp(&s_b, zp);
    m6502_sta_zp(&s_b, zp);
    m6502_lda_imm(&s_b, 0u);
    m6502_sbc_zp(&s_b, zp + 1u);
    m6502_sta_zp(&s_b, zp + 1u);
}

/* Shared runtime: ZP_ACC = ZP_ACC * ZP_OP1 (uses ZP_OP2, X) */
static void m6502_emit_rt_mul16(void) {
    s_rt_mul16 = (uint16_t)(s_code_base + s_b.off);
    m6502_load_imm16(ZP_OP2, 0u);
    m6502_ldx_imm(&s_b, 16u);
    uint32_t loop = s_b.off;
    m6502_lsr_zp(&s_b, ZP_ACC + 1u);
    m6502_ror_zp(&s_b, ZP_ACC);
    uint32_t skip = s_b.off;
    m6502_bcc(&s_b, 0);
    m6502_clc(&s_b);
    m6502_lda_zp(&s_b, ZP_OP2);
    m6502_adc_zp(&s_b, ZP_OP1);
    m6502_sta_zp(&s_b, ZP_OP2);
    m6502_lda_zp(&s_b, ZP_OP2 + 1u);
    m6502_adc_zp(&s_b, ZP_OP1 + 1u);
    m6502_sta_zp(&s_b, ZP_OP2 + 1u);
    s_b.buf[skip + 1u] = (uint8_t)(s_b.off - (skip + 2u));
    m6502_asl_zp(&s_b, ZP_OP1);
    m6502_rol_zp(&s_b, ZP_OP1 + 1u);
    m6502_dex(&s_b);
    m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
    m6502_copy_zp16(ZP_ACC, ZP_OP2);
    m6502_rts(&s_b);
}

/* Shared runtime: ZP_ACC = ZP_ACC / ZP_OP1 (unsigned), ZP_OP2 = remainder */
static void m6502_emit_rt_udiv16(void) {
    s_rt_udiv16 = (uint16_t)(s_code_base + s_b.off);
    m6502_load_imm16(ZP_OP2, 0u);
    m6502_ldx_imm(&s_b, 16u);
    uint32_t loop = s_b.off;
    m6502_asl_zp(&s_b, ZP_ACC);
    m6502_rol_zp(&s_b, ZP_ACC + 1u);
    m6502_rol_zp(&s_b, ZP_OP2);
    m6502_rol_zp(&s_b, ZP_OP2 + 1u);
    m6502_sec(&s_b);
    m6502_lda_zp(&s_b, ZP_OP2);
    m6502_sbc_zp(&s_b, ZP_OP1);
    m6502_tay(&s_b);
    m6502_lda_zp(&s_b, ZP_OP2 + 1u);
    m6502_sbc_zp(&s_b, ZP_OP1 + 1u);
    m6502_bcc(&s_b, 6);               /* if rem < divisor, skip */
    m6502_sta_zp(&s_b, ZP_OP2 + 1u);
    m6502_sty_zp(&s_b, ZP_OP2);
    m6502_inc_zp(&s_b, ZP_ACC);
    m6502_dex(&s_b);
    m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
    m6502_rts(&s_b);
}

/* Shared runtime: signed ZP_ACC / ZP_OP1 -> ZP_ACC, signed rem in ZP_OP2 */
static void m6502_emit_rt_sdiv16(void) {
    s_rt_sdiv16 = (uint16_t)(s_code_base + s_b.off);
    /* ZP_TMP = ZP_ACC_hi ^ ZP_OP1_hi (quotient sign), ZP_TMP+1 = ZP_ACC_hi (rem sign) */
    m6502_lda_zp(&s_b, ZP_ACC + 1u);
    m6502_sta_zp(&s_b, ZP_TMP + 1u);
    m6502_eor_zp(&s_b, ZP_OP1 + 1u);
    m6502_sta_zp(&s_b, ZP_TMP);

    /* if ZP_ACC < 0, negate ZP_ACC */
    m6502_lda_zp(&s_b, ZP_ACC + 1u);
    uint32_t s1 = s_b.off; m6502_bpl(&s_b, 0);
    m6502_neg_zp16(ZP_ACC);
    s_b.buf[s1 + 1u] = (uint8_t)(s_b.off - (s1 + 2u));

    /* if ZP_OP1 < 0, negate ZP_OP1 */
    m6502_lda_zp(&s_b, ZP_OP1 + 1u);
    uint32_t s2 = s_b.off; m6502_bpl(&s_b, 0);
    m6502_neg_zp16(ZP_OP1);
    s_b.buf[s2 + 1u] = (uint8_t)(s_b.off - (s2 + 2u));

    m6502_jsr(&s_b, s_rt_udiv16);

    /* if ZP_TMP < 0, negate quotient ZP_ACC */
    m6502_lda_zp(&s_b, ZP_TMP);
    uint32_t s3 = s_b.off; m6502_bpl(&s_b, 0);
    m6502_neg_zp16(ZP_ACC);
    s_b.buf[s3 + 1u] = (uint8_t)(s_b.off - (s3 + 2u));

    /* if ZP_TMP+1 < 0, negate remainder ZP_OP2 */
    m6502_lda_zp(&s_b, ZP_TMP + 1u);
    uint32_t s4 = s_b.off; m6502_bpl(&s_b, 0);
    m6502_neg_zp16(ZP_OP2);
    s_b.buf[s4 + 1u] = (uint8_t)(s_b.off - (s4 + 2u));

    m6502_rts(&s_b);
}

/* Compare ZP_ACC with ZP_OP1.
 * Leaves Carry=1 if ACC >= OP1, Carry=0 if ACC < OP1, and ZP_TMP=0 if ACC == OP1. */
static void m6502_emit_cmp(uint8_t cc) {
    bool is_signed = (cc == CC_LT || cc == CC_LE || cc == CC_GT || cc == CC_GE);
    if (is_signed) {
        m6502_lda_zp(&s_b, ZP_ACC + 1u);
        m6502_eor_imm(&s_b, 0x80u);
        m6502_sta_zp(&s_b, ZP_TMP);
        m6502_lda_zp(&s_b, ZP_OP1 + 1u);
        m6502_eor_imm(&s_b, 0x80u);
        m6502_sta_zp(&s_b, ZP_TMP + 1u);
        /* Compare (ZP_TMP, ZP_ACC_lo) vs (ZP_TMP+1, ZP_OP1_lo) */
        m6502_sec(&s_b);
        m6502_lda_zp(&s_b, ZP_ACC);
        m6502_sbc_zp(&s_b, ZP_OP1);
        m6502_sta_zp(&s_b, ZP_OP2);
        m6502_lda_zp(&s_b, ZP_TMP);
        m6502_sbc_zp(&s_b, ZP_TMP + 1u);
    } else {
        m6502_sec(&s_b);
        m6502_lda_zp(&s_b, ZP_ACC);
        m6502_sbc_zp(&s_b, ZP_OP1);
        m6502_sta_zp(&s_b, ZP_OP2);
        m6502_lda_zp(&s_b, ZP_ACC + 1u);
        m6502_sbc_zp(&s_b, ZP_OP1 + 1u);
    }
    /* A has high diff, ZP_OP2 has low diff. Carry = (ACC >= OP1).
     * Compute ZP_OP2 = A | ZP_OP2 so Z flag indicates equality. */
    m6502_ora_zp(&s_b, ZP_OP2);
    m6502_sta_zp(&s_b, ZP_OP2);
}

static void m6502_emit_branch_cc(uint8_t cc, uint32_t lbl_id) {
    /* On entry: C = (ACC >= OP1), Z = (ACC == OP1) */
    switch (cc) {
    case CC_EQ:
        m6502_bne(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    case CC_NE:
        m6502_beq(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    case CC_GE:
    case CC_HS:
        m6502_bcc(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    case CC_LT:
    case CC_LO:
        m6502_bcs(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    case CC_GT:
    case CC_HI:
        m6502_bcc(&s_b, 5);
        m6502_beq(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    case CC_LE:
    case CC_LS:
        m6502_bcc(&s_b, 2);
        m6502_bne(&s_b, 3);
        m6502_jmp(&s_b, 0u);
        m6502_add_fixup(s_b.off - 2u, lbl_id, 0u);
        break;
    default:
        break;
    }
}

static void m6502_emit_core(IPCore *core) {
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
    /* Spill slots first, then the local objects (arrays & structs) that
     * OP_STACK_ADDR points at. */
    s_local_base = (uint16_t)(max_slot * 2u);
    s_frame_bytes = (uint16_t)(s_local_base + ((core->local_mem_bytes + 1u) & ~1u));

    /* Prologue: push ZP_FP onto software stack, sub frame_bytes, ZP_FP = ZP_SP */
    m6502_sub_zp16_imm(ZP_SP, 2u);
    m6502_ldy_imm(&s_b, 0u);
    m6502_lda_zp(&s_b, ZP_FP);
    m6502_sta_indy(&s_b, ZP_SP);
    m6502_iny(&s_b);
    m6502_lda_zp(&s_b, ZP_FP + 1u);
    m6502_sta_indy(&s_b, ZP_SP);
    m6502_sub_zp16_imm(ZP_SP, s_frame_bytes);
    m6502_copy_zp16(ZP_FP, ZP_SP);

    /* Copy incoming arguments from (ZP_FP) + frame_bytes + 2 + 2*idx into param flops */
    uint16_t num_p = core->num_params;
    for (uint16_t p = 0; p < num_p; p++) {
        uint8_t arg_y = (uint8_t)(s_frame_bytes + 2u + p * 2u);
        m6502_ldy_imm(&s_b, arg_y);
        m6502_lda_indy(&s_b, ZP_FP);
        m6502_sta_zp(&s_b, ZP_ACC);
        m6502_iny(&s_b);
        m6502_lda_indy(&s_b, ZP_FP);
        m6502_sta_zp(&s_b, ZP_ACC + 1u);
        m6502_store_slot(core->slots[p].spill_idx, ZP_ACC);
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

        case OP_CONST: {
            uint16_t v = (uint16_t)g_cf.consts[n->imm];
            m6502_load_imm16(ZP_ACC, v);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_FFLOP_RD:
            m6502_load_slot(ZP_ACC, core->slots[n->imm].spill_idx);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_FFLOP_WR:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_store_slot(core->slots[n->imm].spill_idx, ZP_ACC);
            break;

        case OP_COPY:
        case OP_SXTW:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_UXTB:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_imm(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SXTH:
        case OP_UXTH:
        case OP_UXTW:
            /* 16-bit target: already at the native width (SXTW is a copy). */
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SXTB: {
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_and_imm(&s_b, 0x80u);
            uint32_t bpos = s_b.off; m6502_beq(&s_b, 0);
            m6502_lda_imm(&s_b, 0xFFu);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            uint32_t jpos = s_b.off; m6502_jmp(&s_b, 0u);
            s_b.buf[bpos + 1u] = (uint8_t)(s_b.off - (bpos + 2u));
            m6502_lda_imm(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            uint16_t end_addr = (uint16_t)(s_code_base + s_b.off);
            s_b.buf[jpos + 1u] = (uint8_t)(end_addr & 0xffu);
            s_b.buf[jpos + 2u] = (uint8_t)(end_addr >> 8);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_ADD_IMM:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_add_zp16_imm(ZP_ACC, (uint16_t)n->imm);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SUB_IMM:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_sub_zp16_imm(ZP_ACC, (uint16_t)n->imm);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ADD:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_lda_zp(&s_b, ZP_ACC + 1u);
            m6502_adc_zp(&s_b, ZP_OP1 + 1u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_SUB:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_sec(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_sbc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_lda_zp(&s_b, ZP_ACC + 1u);
            m6502_sbc_zp(&s_b, ZP_OP1 + 1u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_NEG:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_neg_zp16(ZP_ACC);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_MUL:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_mul16);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_UDIV:
        case OP_UMOD:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_udiv16);
            m6502_store_slot(dst_slot, (n->op == OP_UMOD) ? ZP_OP2 : ZP_ACC);
            break;

        case OP_SDIV:
        case OP_SMOD:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_sdiv16);
            m6502_store_slot(dst_slot, (n->op == OP_SMOD) ? ZP_OP2 : ZP_ACC);
            break;

        case OP_AND:
        case OP_OR:
        case OP_XOR:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            for (uint8_t b = 0; b < 2u; b++) {
                m6502_lda_zp(&s_b, ZP_ACC + b);
                if (n->op == OP_AND) m6502_and_zp(&s_b, ZP_OP1 + b);
                else if (n->op == OP_OR) m6502_ora_zp(&s_b, ZP_OP1 + b);
                else m6502_eor_zp(&s_b, ZP_OP1 + b);
                m6502_sta_zp(&s_b, ZP_ACC + b);
            }
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_AND_IMM: {
            uint16_t mask = (uint16_t)g_cf.consts[n->imm];
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_and_imm(&s_b, (uint8_t)(mask & 0xffu));
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_lda_zp(&s_b, ZP_ACC + 1u);
            m6502_and_imm(&s_b, (uint8_t)(mask >> 8));
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM: {
            uint8_t sc = (uint8_t)(n->aux & 15u);
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            for (uint8_t s = 0; s < sc; s++) {
                if (n->op == OP_SHL_IMM) {
                    m6502_asl_zp(&s_b, ZP_ACC);
                    m6502_rol_zp(&s_b, ZP_ACC + 1u);
                } else if (n->op == OP_LSR_IMM) {
                    m6502_lsr_zp(&s_b, ZP_ACC + 1u);
                    m6502_ror_zp(&s_b, ZP_ACC);
                } else {
                    m6502_lda_zp(&s_b, ZP_ACC + 1u);
                    m6502_asl_a(&s_b);
                    m6502_ror_zp(&s_b, ZP_ACC + 1u);
                    m6502_ror_zp(&s_b, ZP_ACC);
                }
            }
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_SHL:
        case OP_LSR:
        case OP_ASR: {
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_lda_zp(&s_b, ZP_OP1);
            m6502_and_imm(&s_b, 15u);
            m6502_tax(&s_b);
            uint32_t skip = s_b.off;
            m6502_beq(&s_b, 0);
            uint32_t loop = s_b.off;
            if (n->op == OP_SHL) {
                m6502_asl_zp(&s_b, ZP_ACC);
                m6502_rol_zp(&s_b, ZP_ACC + 1u);
            } else if (n->op == OP_LSR) {
                m6502_lsr_zp(&s_b, ZP_ACC + 1u);
                m6502_ror_zp(&s_b, ZP_ACC);
            } else {
                m6502_lda_zp(&s_b, ZP_ACC + 1u);
                m6502_asl_a(&s_b);
                m6502_ror_zp(&s_b, ZP_ACC + 1u);
                m6502_ror_zp(&s_b, ZP_ACC);
            }
            m6502_dex(&s_b);
            m6502_bne(&s_b, (int8_t)(loop - (s_b.off + 2u)));
            s_b.buf[skip + 1u] = (uint8_t)(s_b.off - (skip + 2u));
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_DSP_ADD_SHL: {
            uint8_t sc = (uint8_t)(n->aux & 15u);
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            for (uint8_t s = 0; s < sc; s++) {
                m6502_asl_zp(&s_b, ZP_OP1);
                m6502_rol_zp(&s_b, ZP_OP1 + 1u);
            }
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_lda_zp(&s_b, ZP_ACC + 1u);
            m6502_adc_zp(&s_b, ZP_OP1 + 1u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_DSP_MADD:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_jsr(&s_b, s_rt_mul16);
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            m6502_clc(&s_b);
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_adc_zp(&s_b, ZP_OP1);
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_lda_zp(&s_b, ZP_ACC + 1u);
            m6502_adc_zp(&s_b, ZP_OP1 + 1u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_CMP: {
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_ldx_imm(&s_b, 0u);
            m6502_emit_cmp(n->aux);
            switch (n->aux) {
            case CC_EQ: m6502_bne(&s_b, 1); m6502_inx(&s_b); break;
            case CC_NE: m6502_beq(&s_b, 1); m6502_inx(&s_b); break;
            case CC_GE: case CC_HS: m6502_bcc(&s_b, 1); m6502_inx(&s_b); break;
            case CC_LT: case CC_LO: m6502_bcs(&s_b, 1); m6502_inx(&s_b); break;
            case CC_GT: case CC_HI: m6502_bcc(&s_b, 3); m6502_beq(&s_b, 1); m6502_inx(&s_b); break;
            case CC_LE: case CC_LS: m6502_bcc(&s_b, 2); m6502_bne(&s_b, 1); m6502_inx(&s_b); break;
            default: break;
            }
            m6502_stx_zp(&s_b, ZP_ACC);
            m6502_lda_imm(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MUX: {
            /* in2 ? in0 : in1 */
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_ora_zp(&s_b, ZP_ACC + 1u);
            uint32_t b_false = s_b.off; m6502_beq(&s_b, 0);
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            uint32_t j_end = s_b.off; m6502_jmp(&s_b, 0u);
            s_b.buf[b_false + 1u] = (uint8_t)(s_b.off - (b_false + 2u));
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            uint16_t end_addr = (uint16_t)(s_code_base + s_b.off);
            s_b.buf[j_end + 1u] = (uint8_t)(end_addr & 0xffu);
            s_b.buf[j_end + 2u] = (uint8_t)(end_addr >> 8);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MUX_CMP_IMM: {
            /* (in2 <aux> imm) ? in0 : in1 */
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            m6502_load_imm16(ZP_OP1, (uint16_t)(int16_t)n->imm);
            m6502_ldx_imm(&s_b, 0u);
            m6502_emit_cmp(n->aux);
            switch (n->aux) {
            case CC_EQ: m6502_bne(&s_b, 1); m6502_inx(&s_b); break;
            case CC_NE: m6502_beq(&s_b, 1); m6502_inx(&s_b); break;
            case CC_GE: case CC_HS: m6502_bcc(&s_b, 1); m6502_inx(&s_b); break;
            case CC_LT: case CC_LO: m6502_bcs(&s_b, 1); m6502_inx(&s_b); break;
            case CC_GT: case CC_HI: m6502_bcc(&s_b, 3); m6502_beq(&s_b, 1); m6502_inx(&s_b); break;
            case CC_LE: case CC_LS: m6502_bcc(&s_b, 2); m6502_bne(&s_b, 1); m6502_inx(&s_b); break;
            default: break;
            }
            m6502_txa(&s_b);
            uint32_t b_false = s_b.off; m6502_beq(&s_b, 0);
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            uint32_t j_end = s_b.off; m6502_jmp(&s_b, 0u);
            s_b.buf[b_false + 1u] = (uint8_t)(s_b.off - (b_false + 2u));
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            uint16_t end_addr = (uint16_t)(s_code_base + s_b.off);
            s_b.buf[j_end + 1u] = (uint8_t)(end_addr & 0xffu);
            s_b.buf[j_end + 2u] = (uint8_t)(end_addr >> 8);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MEM_LD: {
            m6502_load_slot(ZP_PTR, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != WIRE_NONE) {
                m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                for (uint8_t s = 0; s < sc; s++) {
                    m6502_asl_zp(&s_b, ZP_OP1);
                    m6502_rol_zp(&s_b, ZP_OP1 + 1u);
                }
                m6502_clc(&s_b);
                m6502_lda_zp(&s_b, ZP_PTR);
                m6502_adc_zp(&s_b, ZP_OP1);
                m6502_sta_zp(&s_b, ZP_PTR);
                m6502_lda_zp(&s_b, ZP_PTR + 1u);
                m6502_adc_zp(&s_b, ZP_OP1 + 1u);
                m6502_sta_zp(&s_b, ZP_PTR + 1u);
            }
            if (n->imm != 0) m6502_add_zp16_imm(ZP_PTR, (uint16_t)n->imm);
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            m6502_ldy_imm(&s_b, 0u);
            m6502_lda_indy(&s_b, ZP_PTR);
            m6502_sta_zp(&s_b, ZP_ACC);
            if (mk == MEM_I8 || mk == MEM_U8) {
                m6502_lda_imm(&s_b, 0u);
                m6502_sta_zp(&s_b, ZP_ACC + 1u);
            } else {
                m6502_iny(&s_b);
                m6502_lda_indy(&s_b, ZP_PTR);
                m6502_sta_zp(&s_b, ZP_ACC + 1u);
            }
            m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_MEM_ST: {
            m6502_load_slot(ZP_PTR, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != WIRE_NONE) {
                m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                for (uint8_t s = 0; s < sc; s++) {
                    m6502_asl_zp(&s_b, ZP_OP1);
                    m6502_rol_zp(&s_b, ZP_OP1 + 1u);
                }
                m6502_clc(&s_b);
                m6502_lda_zp(&s_b, ZP_PTR);
                m6502_adc_zp(&s_b, ZP_OP1);
                m6502_sta_zp(&s_b, ZP_PTR);
                m6502_lda_zp(&s_b, ZP_PTR + 1u);
                m6502_adc_zp(&s_b, ZP_OP1 + 1u);
                m6502_sta_zp(&s_b, ZP_PTR + 1u);
            }
            if (n->imm != 0) m6502_add_zp16_imm(ZP_PTR, (uint16_t)n->imm);
            m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            m6502_ldy_imm(&s_b, 0u);
            m6502_lda_zp(&s_b, ZP_OP1);
            m6502_sta_indy(&s_b, ZP_PTR);
            if (mk != MEM_I8 && mk != MEM_U8) {
                m6502_iny(&s_b);
                m6502_lda_zp(&s_b, ZP_OP1 + 1u);
                m6502_sta_indy(&s_b, ZP_PTR);
            }
            break;
        }

        case OP_STACK_ADDR:
            m6502_copy_zp16(ZP_ACC, ZP_FP);
            m6502_add_zp16_imm(ZP_ACC, (uint16_t)(s_local_base + n->imm));
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ALLOCA:
            /* Carve the object out of the software stack: SP -= size, result = SP.
             * The epilogue restores SP from the frame pointer, so it is freed on
             * return. */
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_sec(&s_b);
            m6502_lda_zp(&s_b, ZP_SP);
            m6502_sbc_zp(&s_b, ZP_ACC);
            m6502_sta_zp(&s_b, ZP_SP);
            m6502_lda_zp(&s_b, ZP_SP + 1u);
            m6502_sbc_zp(&s_b, ZP_ACC + 1u);
            m6502_sta_zp(&s_b, ZP_SP + 1u);
            m6502_copy_zp16(ZP_ACC, ZP_SP);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (M6502Arg){ n->in0, (uint8_t)n->imm };
            break;

        case OP_CORE_CALL: {
            int argc = s_argc;
            for (int k = argc - 1; k >= 0; k--) {
                m6502_sub_zp16_imm(ZP_SP, 2u);
                m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[k].wire].next));
                m6502_ldy_imm(&s_b, 0u);
                m6502_lda_zp(&s_b, ZP_ACC);
                m6502_sta_indy(&s_b, ZP_SP);
                m6502_iny(&s_b);
                m6502_lda_zp(&s_b, ZP_ACC + 1u);
                m6502_sta_indy(&s_b, ZP_SP);
            }
            s_argc = 0;
            m6502_jsr(&s_b, 0u);
            m6502_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 1u);
            if (argc > 0) m6502_add_zp16_imm(ZP_SP, (uint16_t)(argc * 2));
            if (n->reg != REG_NONE) m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_STR_ADDR:
            m6502_lda_imm(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC);
            m6502_add_fixup(s_b.off - 4u, (uint32_t)n->imm, 2u);
            m6502_lda_imm(&s_b, 0u);
            m6502_sta_zp(&s_b, ZP_ACC + 1u);
            m6502_store_slot(dst_slot, ZP_ACC);
            break;

        case OP_BR_CMP:
        case OP_BR_CMP_IMM:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->op == OP_BR_CMP_IMM)
                m6502_load_imm16(ZP_OP1, (uint16_t)(int16_t)n->next);
            else
                m6502_load_slot(ZP_OP1, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            m6502_emit_cmp(n->aux);
            m6502_emit_branch_cc(n->aux, (uint32_t)n->imm);
            break;

        case OP_EXTERN_CALL: {
            if (s_argc >= 1) {
                m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[0].wire].next));
                m6502_lda_zp(&s_b, ZP_ACC);
                if (g_cf.m6502_target == 2u) {
                    /* Apple II COUT ($FDED) requires bit 7 set */
                    m6502_ora_imm(&s_b, 0x80u);
                    m6502_jsr(&s_b, 0xFDEDu);
                } else if (g_cf.m6502_target == 3u) {
                    /* Apple I Wozmon ECHO ($FFEF) requires bit 7 set */
                    m6502_ora_imm(&s_b, 0x80u);
                    m6502_jsr(&s_b, 0xFFEFu);
                } else if (g_cf.m6502_target == 4u) {
                    /* BBC Micro MOS OSWRCH */
                    m6502_jsr(&s_b, 0xFFEEu);
                } else if (g_cf.m6502_target == 5u) {
                    /* Atari 800: CIO putchar through IOCB 0 (E: editor) */
                    m6502_sta_zp(&s_b, ZP_CHR);
                    m6502_ldx_imm(&s_b, 0u);                       /* IOCB 0 */
                    m6502_lda_imm(&s_b, 0x0Bu);                    /* PUTCHR */
                    m6502_sta_abs(&s_b, 0x0342u);                  /* ICCOM */
                    m6502_lda_imm(&s_b, ZP_CHR);
                    m6502_sta_abs(&s_b, 0x0344u);                  /* ICBAL */
                    m6502_lda_imm(&s_b, 0u);
                    m6502_sta_abs(&s_b, 0x0345u);                  /* ICBAH */
                    m6502_lda_imm(&s_b, 1u);
                    m6502_sta_abs(&s_b, 0x0348u);                  /* ICBLL */
                    m6502_lda_imm(&s_b, 0u);
                    m6502_sta_abs(&s_b, 0x0349u);                  /* ICBLH */
                    m6502_jsr(&s_b, 0xE456u);                      /* CIOV */
                } else if (g_cf.m6502_target == 6u) {
                    /* NES: no console device; putchar is a no-op.  Programs
                     * write the PPU directly. */
                } else {
                    /* C64 KERNAL CHROUT ($FFD2) / Raw test runner */
                    m6502_jsr(&s_b, 0xFFD2u);
                }
            }
            s_argc = 0;
            if (n->reg != REG_NONE) m6502_store_slot(dst_slot, ZP_ACC);
            break;
        }

        case OP_JMP:
            m6502_jmp(&s_b, 0u);
            m6502_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 0u);
            break;

        case OP_BRZ:
        case OP_BRNZ:
            m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            m6502_lda_zp(&s_b, ZP_ACC);
            m6502_ora_zp(&s_b, ZP_ACC + 1u);
            if (n->op == OP_BRNZ) m6502_beq(&s_b, 3);
            else m6502_bne(&s_b, 3);
            m6502_jmp(&s_b, 0u);
            m6502_add_fixup(s_b.off - 2u, (uint32_t)n->imm, 0u);
            break;

        case OP_RET:
            if (n->in0 != WIRE_NONE)
                m6502_load_slot(ZP_ACC, (uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            else
                m6502_load_imm16(ZP_ACC, 0u);
            m6502_copy_zp16(ZP_SP, ZP_FP);
            m6502_add_zp16_imm(ZP_SP, s_frame_bytes);
            m6502_ldy_imm(&s_b, 0u);
            m6502_lda_indy(&s_b, ZP_SP);
            m6502_sta_zp(&s_b, ZP_FP);
            m6502_iny(&s_b);
            m6502_lda_indy(&s_b, ZP_SP);
            m6502_sta_zp(&s_b, ZP_FP + 1u);
            m6502_add_zp16_imm(ZP_SP, 2u);
            m6502_rts(&s_b);
            break;

        default:
            break;
        }
    }

    /* Fallthrough epilogue */
    m6502_copy_zp16(ZP_SP, ZP_FP);
    m6502_add_zp16_imm(ZP_SP, s_frame_bytes);
    m6502_ldy_imm(&s_b, 0u);
    m6502_lda_indy(&s_b, ZP_SP);
    m6502_sta_zp(&s_b, ZP_FP);
    m6502_iny(&s_b);
    m6502_lda_indy(&s_b, ZP_SP);
    m6502_sta_zp(&s_b, ZP_FP + 1u);
    m6502_add_zp16_imm(ZP_SP, 2u);
    m6502_rts(&s_b);

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t addr = (uint16_t)(s_code_base + s_lbl[s_fix[f].target]);
        s_b.buf[s_fix[f].off]     = (uint8_t)(addr & 0xffu);
        s_b.buf[s_fix[f].off + 1] = (uint8_t)(addr >> 8);
    }
}

void cf_bitstream_emit_6502(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = g_cf.m6502_code_base ? g_cf.m6502_code_base : 0x0810u;
    /* The Atari OS reserves zero page $00-$7F for itself. */
    s_zp_base = (g_cf.m6502_target == 5u) ? 0x80u : 0x02u;
    s_core_fix_cnt = 0;

    m6502_emit_rt_mul16();
    m6502_emit_rt_udiv16();
    m6502_emit_rt_sdiv16();

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) m6502_emit_core(&g_cf.cores[c]);
    }

    for (uint32_t f = 0; f < s_core_fix_cnt; f++) {
        if (s_core_fix[f].kind == 1u) {
            uint16_t addr = (uint16_t)(s_code_base + g_cf.cores[s_core_fix[f].target].jit_offset);
            s_b.buf[s_core_fix[f].off]     = (uint8_t)(addr & 0xffu);
            s_b.buf[s_core_fix[f].off + 1] = (uint8_t)(addr >> 8);
        } else if (s_core_fix[f].kind == 2u) {
            /* OP_STR_ADDR: LDA #lo; STA ZP_ACC; LDA #hi; STA ZP_ACC+1 */
            uint16_t addr = (uint16_t)(s_code_base + s_b.off + s_core_fix[f].target);
            uint32_t o = s_core_fix[f].off;
            s_b.buf[o + 1u] = (uint8_t)(addr & 0xffu);
            s_b.buf[o + 5u] = (uint8_t)(addr >> 8);
        }
    }

    g_cf.jit_len = s_b.off;
}
