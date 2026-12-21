/* ============================================================================
 * CFabric — Zilog Z80 bitstream emitter (Milestone 2: calls, memory, 16-bit ALU)
 *
 * Register & frame model:
 *   IX: frame pointer (locals at IX - 2*(slot+1), args at IX + 4 + 2*idx)
 *   HL: primary 16-bit accumulator / return value
 *   DE: secondary 16-bit operand
 *   BC: scratch / loop counter
 *   SP: hardware stack pointer
 *
 * CP/M .COM begins at 0x0100 with main or a call to the initializer.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "z80_enc.h"

#include <stdlib.h>
#include <string.h>

uint16_t cf_cpm_startup_size(void) {
    return g_cf.init_core_id >= 0 ? 3 : 0;
}

enum { ZFIX_LABEL, ZFIX_CORE, ZFIX_STRING, ZFIX_PUTS };

typedef struct {
    uint32_t off;     /* offset of 16-bit address immediate in g_cf.jit_buf */
    uint32_t target;  /* label id or core id */
    uint8_t  kind;    /* 0 = local label, 1 = core call */
} Z80Fixup;

typedef struct {
    uint16_t wire;
    uint8_t  idx;
} Z80Arg;

static Z80Buf   s_b;
static uint16_t s_code_base;
static uint32_t s_lbl[MAX_LABELS];
static Z80Fixup s_fix[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static Z80Fixup s_core_fix[MAX_FIXUPS];
static uint32_t s_core_fix_cnt;
static Z80Arg   s_args[MAX_CALL_ARGS];
static int      s_argc;
static uint16_t s_frame_bytes;

static void z80_add_fixup(uint32_t off, uint32_t target, uint8_t kind) {
    if (kind != ZFIX_LABEL) {
        if (s_core_fix_cnt >= MAX_FIXUPS) cf_die(0, "Z80: too many core/str fixups");
        s_core_fix[s_core_fix_cnt++] = (Z80Fixup){ off, target, kind };
        return;
    }
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "Z80: too many fixups");
    s_fix[s_fix_cnt++] = (Z80Fixup){ off, target, kind };
}

static void emit_ex_de_hl(void) {
    if (!g_cf.z80_is_gb) {
        z80_ex_de_hl(&s_b);
        return;
    }
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_D); z80_ld_r_r(&s_b, Z80_R_D, Z80_R_H); z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_E); z80_ld_r_r(&s_b, Z80_R_E, Z80_R_L); z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
}

static void emit_sbc_hl_de(void) {
    if (!g_cf.z80_is_gb) {
        z80_sbc_hl_rr(&s_b, Z80_RP_DE);
        return;
    }
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
    z80_sub_r(&s_b, Z80_R_E);
    z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
    z80_sbc_a_r(&s_b, Z80_R_D);
    z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
}

static int8_t z80_slot_disp(uint16_t spill_idx) {
    if (g_cf.z80_is_gb) {
        int32_t disp = 2 * (int32_t)spill_idx;
        if (disp < 0 || disp > 125) cf_die(0, "GB/SM83: stack frame > 128 bytes");
        return (int8_t)disp;
    }
    int32_t disp = -2 * ((int32_t)spill_idx + 1);
    if (disp < -128 || disp > 127) cf_die(0, "Z80: stack frame > 128 bytes");
    return (int8_t)disp;
}

static void z80_load_slot_hl(uint16_t spill_idx) {
    int8_t d = z80_slot_disp(spill_idx);
    if (g_cf.z80_is_gb) {
        sm83_ldh_a_n(&s_b, 0x80u);
        z80_add_a_n(&s_b, (uint8_t)d);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
        sm83_ldh_a_n(&s_b, 0x81u);
        z80_emit8(&s_b, 0xceu); z80_emit8(&s_b, 0x00u); /* ADC A, 0 */
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
        z80_emit8(&s_b, 0x2au); /* LD A, (HL+) */
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_HL_IND);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
        return;
    }
    z80_ld_r_ixd(&s_b, Z80_R_L, d);
    z80_ld_r_ixd(&s_b, Z80_R_H, (int8_t)(d + 1));
}

static void z80_store_hl_slot(uint16_t spill_idx) {
    int8_t d = z80_slot_disp(spill_idx);
    if (g_cf.z80_is_gb) {
        z80_ld_r_r(&s_b, Z80_R_B, Z80_R_H);
        z80_ld_r_r(&s_b, Z80_R_C, Z80_R_L);
        sm83_ldh_a_n(&s_b, 0x80u);
        z80_add_a_n(&s_b, (uint8_t)d);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
        sm83_ldh_a_n(&s_b, 0x81u);
        z80_emit8(&s_b, 0xceu); z80_emit8(&s_b, 0x00u); /* ADC A, 0 */
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_C);
        z80_emit8(&s_b, 0x22u); /* LD (HL+), A */
        z80_ld_r_r(&s_b, Z80_R_HL_IND, Z80_R_B);
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_B);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_C);
        return;
    }
    z80_ld_ixd_r(&s_b, d, Z80_R_L);
    z80_ld_ixd_r(&s_b, (int8_t)(d + 1), Z80_R_H);
}

static void z80_load_slot_de(uint16_t spill_idx) {
    int8_t d = z80_slot_disp(spill_idx);
    if (g_cf.z80_is_gb) {
        z80_push(&s_b, Z80_QQ_HL);
        sm83_ldh_a_n(&s_b, 0x80u);
        z80_add_a_n(&s_b, (uint8_t)d);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
        sm83_ldh_a_n(&s_b, 0x81u);
        z80_emit8(&s_b, 0xceu); z80_emit8(&s_b, 0x00u); /* ADC A, 0 */
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
        z80_emit8(&s_b, 0x2au); /* LD A, (HL+) */
        z80_ld_r_r(&s_b, Z80_R_E, Z80_R_A);
        z80_ld_r_r(&s_b, Z80_R_D, Z80_R_HL_IND);
        z80_pop(&s_b, Z80_QQ_HL);
        return;
    }
    z80_ld_r_ixd(&s_b, Z80_R_E, d);
    z80_ld_r_ixd(&s_b, Z80_R_D, (int8_t)(d + 1));
}

/* Emit inline 16-bit multiply: HL = HL * DE (uses BC) */
static void z80_emit_mul16(void) {
    /* BC = HL; HL = 0; loop 16 times */
    z80_ld_r_r(&s_b, Z80_R_B, Z80_R_H);
    z80_ld_r_r(&s_b, Z80_R_C, Z80_R_L);
    z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
    z80_ld_r_n(&s_b, Z80_R_A, 16u);
    uint32_t loop = s_b.off;
    z80_add_hl_rr(&s_b, Z80_RP_HL);     /* HL <<= 1 */
    z80_sla_r(&s_b, Z80_R_C);           /* BC <<= 1 */
    z80_rl_r(&s_b, Z80_R_B);
    z80_jr_cc(&s_b, Z80_CC_NC, 1);      /* skip ADD HL, DE if carry=0 */
    z80_add_hl_rr(&s_b, Z80_RP_DE);
    z80_dec_r(&s_b, Z80_R_A);
    z80_jr_cc(&s_b, Z80_CC_NZ, (int8_t)(loop - (s_b.off + 2u)));
}

/* Emit inline 16-bit unsigned divide: HL = HL / DE, DE = HL % DE */
static void z80_emit_udiv16(void) {
    /* BC = dividend (HL), HL = remainder (0), A = 16 */
    z80_ld_r_r(&s_b, Z80_R_B, Z80_R_H);
    z80_ld_r_r(&s_b, Z80_R_C, Z80_R_L);
    z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
    z80_ld_r_n(&s_b, Z80_R_A, 16u);
    uint32_t loop = s_b.off;
    z80_sla_r(&s_b, Z80_R_C);
    z80_rl_r(&s_b, Z80_R_B);
    z80_adc_hl_rr(&s_b, Z80_RP_HL);     /* HL = (HL << 1) | carry */
    z80_or_r(&s_b, Z80_R_A);            /* clear carry (A > 0 so A|A=A, C=0) */
    emit_sbc_hl_de();                   /* HL -= DE */
    z80_jr_cc(&s_b, Z80_CC_NC, 3);      /* if HL >= 0, keep and set bit 0 of C */
    z80_add_hl_rr(&s_b, Z80_RP_DE);     /* else restore HL */
    z80_jr(&s_b, 1);
    z80_inc_r(&s_b, Z80_R_C);           /* set bit 0 of quotient */
    z80_dec_r(&s_b, Z80_R_A);
    z80_jr_cc(&s_b, Z80_CC_NZ, (int8_t)(loop - (s_b.off + 2u)));
    /* Move remainder to DE, quotient (BC) to HL */
    emit_ex_de_hl();
    z80_ld_r_r(&s_b, Z80_R_H, Z80_R_B);
    z80_ld_r_r(&s_b, Z80_R_L, Z80_R_C);
}

static void z80_prepare_cmp(uint8_t cc) {
    bool is_signed = (cc == CC_LT || cc == CC_LE || cc == CC_GT || cc == CC_GE);
    if (is_signed) {
        /* Flip sign bits so signed order matches unsigned order. */
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
        z80_xor_n(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_D);
        z80_xor_n(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_D, Z80_R_A);
    }
    z80_or_r(&s_b, Z80_R_A);
    emit_sbc_hl_de();
    if (g_cf.z80_is_gb) {
        /* Preserve C (borrow), set Z = (HL == 0): if C==1 then HL!=0 -> OR 1; SCF */
        z80_jr_cc(&s_b, Z80_CC_C, 4);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
        z80_or_r(&s_b, Z80_R_L);
        z80_jr(&s_b, 3);
        z80_or_n(&s_b, 1u);
        z80_emit8(&s_b, 0x37u); /* SCF */
    }
}

static void emit_epilogue(void) {
    if (g_cf.z80_is_gb) {
        sm83_ldh_a_n(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_E, Z80_R_A);
        sm83_ldh_a_n(&s_b, 0x81u);
        z80_ld_r_r(&s_b, Z80_R_D, Z80_R_A);
        /* SP = FP + frame_bytes */
        z80_ld_r_r(&s_b, Z80_R_B, Z80_R_H);
        z80_ld_r_r(&s_b, Z80_R_C, Z80_R_L);
        emit_ex_de_hl();
        z80_ld_sp_hl(&s_b);
        uint16_t rem = s_frame_bytes;
        while (rem > 0u) {
            uint8_t step = (rem > 120u) ? 120u : (uint8_t)rem;
            sm83_add_sp_d(&s_b, (int8_t)step);
            rem -= step;
        }
        z80_pop(&s_b, Z80_QQ_HL); /* caller FP */
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
        sm83_ldh_n_a(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
        sm83_ldh_n_a(&s_b, 0x81u);
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_B);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_C);
        z80_ret(&s_b);
        return;
    }
    z80_ld_sp_ix(&s_b);
    z80_pop_ix(&s_b);
    z80_ret(&s_b);
}

static void z80_emit_core(IPCore *core) {
    core->jit_offset = s_b.off;
    s_fix_cnt = 0;
    s_argc = 0;
    memset(s_lbl, 0, sizeof(s_lbl));

    s_frame_bytes = (uint16_t)((core->num_extra_flops + 32u) * 2u);
    if (g_cf.z80_is_gb) {
        sm83_ldh_a_n(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
        sm83_ldh_a_n(&s_b, 0x81u);
        z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
        z80_push(&s_b, Z80_QQ_HL);
        uint16_t rem = s_frame_bytes;
        while (rem > 0u) {
            uint8_t step = (rem > 120u) ? 120u : (uint8_t)rem;
            sm83_add_sp_d(&s_b, (int8_t)(-(int)step));
            rem -= step;
        }
        sm83_ld_hl_sp_d(&s_b, 0);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
        sm83_ldh_n_a(&s_b, 0x80u);
        z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
        sm83_ldh_n_a(&s_b, 0x81u);
        for (uint16_t p = 0; p < core->num_params; p++) {
            int32_t off = (int32_t)s_frame_bytes + 4 + 2 * (int32_t)p;
            sm83_ld_hl_sp_d(&s_b, (int8_t)off);
            z80_emit8(&s_b, 0x2au); /* LD A, (HL+) */
            z80_ld_r_r(&s_b, Z80_R_H, Z80_R_HL_IND);
            z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
            z80_store_hl_slot(core->slots[p].spill_idx);
        }
    } else {
        /* Prologue: PUSH IX; LD IX, 0; ADD IX, SP; allocate locals */
        z80_push_ix(&s_b);
        z80_ld_ix_nn(&s_b, 0u);
        z80_add_ix_sp(&s_b);

        if (s_frame_bytes > 0) {
            z80_ld_rr_nn(&s_b, Z80_RP_HL, (uint16_t)(0u - s_frame_bytes));
            z80_add_hl_rr(&s_b, Z80_RP_SP);
            z80_ld_sp_hl(&s_b);
        }

        /* Copy incoming stack args (at IX+4, IX+6, ...) into param slots if any */
        for (uint16_t p = 0; p < core->num_params; p++) {
            int8_t arg_d = (int8_t)(4 + 2 * (int)p);
            z80_ld_r_ixd(&s_b, Z80_R_L, arg_d);
            z80_ld_r_ixd(&s_b, Z80_R_H, (int8_t)(arg_d + 1));
            z80_store_hl_slot(core->slots[p].spill_idx);
        }
    }

    uint8_t last_op = OP_NOP;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_NOP) last_op = n->op;
        uint16_t dst_slot = (uint16_t)(core->num_extra_flops + n->next);
        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if ((uint32_t)n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            z80_ld_rr_nn(&s_b, Z80_RP_HL, (uint16_t)g_cf.consts[n->imm]);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_FFLOP_RD:
            z80_load_slot_hl(core->slots[n->imm].spill_idx);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_FFLOP_WR:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_store_hl_slot(core->slots[n->imm].spill_idx);
            break;
        case OP_UXTB:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_ld_r_n(&s_b, Z80_R_H, 0u);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_SXTH:
        case OP_UXTH:
        case OP_UXTW:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_store_hl_slot(dst_slot);
            break;
        case OP_ADD_IMM:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)n->imm);
            z80_add_hl_rr(&s_b, Z80_RP_DE);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_ADD:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_add_hl_rr(&s_b, Z80_RP_DE);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_SUB_IMM:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)n->imm);
            z80_or_r(&s_b, Z80_R_A);
            emit_sbc_hl_de();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_SUB:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_or_r(&s_b, Z80_R_A);
            emit_sbc_hl_de();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_MUL:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_emit_mul16();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_DSP_MADD:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_emit_mul16();
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            z80_add_hl_rr(&s_b, Z80_RP_DE);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_SDIV:
        case OP_UDIV:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_emit_udiv16();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_SMOD:
        case OP_UMOD:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_emit_udiv16();
            emit_ex_de_hl();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            uint8_t sh = (uint8_t)(n->aux & 0x1fu);
            for (uint8_t s = 0; s < sh; s++) {
                if (n->op == OP_SHL_IMM) {
                    z80_add_hl_rr(&s_b, Z80_RP_HL);
                } else if (n->op == OP_LSR_IMM) {
                    z80_srl_r(&s_b, Z80_R_H);
                    z80_rr_r(&s_b, Z80_R_L);
                } else {
                    z80_sra_r(&s_b, Z80_R_H);
                    z80_rr_r(&s_b, Z80_R_L);
                }
            }
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_SHL:
        case OP_LSR:
        case OP_ASR: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_E);
            z80_and_n(&s_b, 0x0fu);
            z80_jr_cc(&s_b, Z80_CC_Z, (n->op == OP_SHL) ? 5 : 8); /* skip if shift == 0 */
            z80_ld_r_r(&s_b, Z80_R_B, Z80_R_A);
            uint32_t sloop = s_b.off;
            if (n->op == OP_SHL) {
                z80_add_hl_rr(&s_b, Z80_RP_HL);
            } else if (n->op == OP_LSR) {
                z80_srl_r(&s_b, Z80_R_H);
                z80_rr_r(&s_b, Z80_R_L);
            } else {
                z80_sra_r(&s_b, Z80_R_H);
                z80_rr_r(&s_b, Z80_R_L);
            }
            z80_dec_r(&s_b, Z80_R_B);
            z80_jr_cc(&s_b, Z80_CC_NZ, (int8_t)(sloop - (s_b.off + 2u)));
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_DSP_ADD_SHL: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            uint8_t sh = (uint8_t)(n->aux & 0x0fu);
            for (uint8_t s = 0; s < sh; s++) z80_add_hl_rr(&s_b, Z80_RP_HL);
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_add_hl_rr(&s_b, Z80_RP_DE);
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_AND_IMM:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)g_cf.consts[n->imm]);
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L); z80_and_r(&s_b, Z80_R_E); z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H); z80_and_r(&s_b, Z80_R_D); z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_AND:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L); z80_and_r(&s_b, Z80_R_E); z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H); z80_and_r(&s_b, Z80_R_D); z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_OR:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L); z80_or_r(&s_b, Z80_R_E); z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H); z80_or_r(&s_b, Z80_R_D); z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_XOR:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L); z80_xor_r(&s_b, Z80_R_E); z80_ld_r_r(&s_b, Z80_R_L, Z80_R_A);
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H); z80_xor_r(&s_b, Z80_R_D); z80_ld_r_r(&s_b, Z80_R_H, Z80_R_A);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_NEG:
            z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_or_r(&s_b, Z80_R_A);
            emit_sbc_hl_de();
            z80_store_hl_slot(dst_slot);
            break;
        case OP_MUX: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
            z80_or_r(&s_b, Z80_R_L);
            if (g_cf.z80_is_gb) {
                z80_jr_cc(&s_b, Z80_CC_Z, 0);
                uint32_t jz = s_b.off - 1u;
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
                z80_jr(&s_b, 0);
                uint32_t je = s_b.off - 1u;
                s_b.buf[jz] = (uint8_t)(int8_t)(s_b.off - (jz + 1u));
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                s_b.buf[je] = (uint8_t)(int8_t)(s_b.off - (je + 1u));
            } else {
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
                z80_jr_cc(&s_b, Z80_CC_NZ, 6);
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            }
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_MUX_TST1: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            z80_emit8(&s_b, 0xcbu); z80_emit8(&s_b, 0x45u); /* BIT 0, L */
            z80_jr_cc(&s_b, Z80_CC_Z, 0);
            uint32_t jz = s_b.off - 1u;
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            if (n->aux) {
                z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)n->aux);
                z80_add_hl_rr(&s_b, Z80_RP_DE);
            }
            z80_jr(&s_b, 0);
            uint32_t je = s_b.off - 1u;
            s_b.buf[jz] = (uint8_t)(int8_t)(s_b.off - (jz + 1u));
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            s_b.buf[je] = (uint8_t)(int8_t)(s_b.off - (je + 1u));
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_MUX_CMP_IMM: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)(int16_t)n->imm);
            z80_prepare_cmp(n->aux);
            uint8_t u_cc = n->aux;
            if (u_cc == CC_LO) u_cc = CC_LT;
            else if (u_cc == CC_LS) u_cc = CC_LE;
            else if (u_cc == CC_HI) u_cc = CC_GT;
            else if (u_cc == CC_HS) u_cc = CC_GE;
            /* Evaluate condition -> A = 1 if true, 0 if false, then select in0 or in1 */
            z80_ld_r_n(&s_b, Z80_R_A, 1u);
            if (u_cc == CC_EQ)      { z80_jr_cc(&s_b, Z80_CC_Z, 2); }
            else if (u_cc == CC_NE) { z80_jr_cc(&s_b, Z80_CC_NZ, 2); }
            else if (u_cc == CC_GE) { z80_jr_cc(&s_b, Z80_CC_NC, 2); }
            else if (u_cc == CC_LE) { z80_jr_cc(&s_b, Z80_CC_C, 4); z80_jr_cc(&s_b, Z80_CC_Z, 2); }
            else if (u_cc == CC_GT) { z80_jr_cc(&s_b, Z80_CC_C, 2); z80_jr_cc(&s_b, Z80_CC_NZ, 2); z80_xor_r(&s_b, Z80_R_A); }
            else                    { z80_jr_cc(&s_b, Z80_CC_C, 2); }
            if (u_cc != CC_GT) z80_xor_r(&s_b, Z80_R_A);
            z80_or_r(&s_b, Z80_R_A);
            if (g_cf.z80_is_gb) {
                z80_jr_cc(&s_b, Z80_CC_Z, 0);
                uint32_t jz = s_b.off - 1u;
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
                z80_jr(&s_b, 0);
                uint32_t je = s_b.off - 1u;
                s_b.buf[jz] = (uint8_t)(int8_t)(s_b.off - (jz + 1u));
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                s_b.buf[je] = (uint8_t)(int8_t)(s_b.off - (je + 1u));
            } else {
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
                z80_jr_cc(&s_b, Z80_CC_NZ, 6);
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            }
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_CMP: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            z80_prepare_cmp(n->aux);
            uint8_t u_cc = n->aux;
            if (u_cc == CC_LO) u_cc = CC_LT;
            else if (u_cc == CC_LS) u_cc = CC_LE;
            else if (u_cc == CC_HI) u_cc = CC_GT;
            else if (u_cc == CC_HS) u_cc = CC_GE;
            z80_ld_rr_nn(&s_b, Z80_RP_HL, 1u);
            if (u_cc == CC_EQ) {
                z80_jr_cc(&s_b, Z80_CC_Z, 3);
            } else if (u_cc == CC_NE) {
                z80_jr_cc(&s_b, Z80_CC_NZ, 3);
            } else if (u_cc == CC_GE) {
                z80_jr_cc(&s_b, Z80_CC_NC, 3);
            } else if (u_cc == CC_LE) {
                z80_jr_cc(&s_b, Z80_CC_C, 5);
                z80_jr_cc(&s_b, Z80_CC_Z, 3);
            } else if (u_cc == CC_GT) {
                z80_jr_cc(&s_b, Z80_CC_C, 2);
                z80_jr_cc(&s_b, Z80_CC_NZ, 3);
            } else {
                z80_jr_cc(&s_b, Z80_CC_C, 3);
            }
            z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_MEM_LD: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != 0xffffu) {
                z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                if (sc > 0) {
                    emit_ex_de_hl();
                    for (uint8_t s = 0; s < sc; s++) z80_add_hl_rr(&s_b, Z80_RP_HL);
                    emit_ex_de_hl();
                }
                z80_add_hl_rr(&s_b, Z80_RP_DE);
            }
            if (n->imm != 0) {
                z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)n->imm);
                z80_add_hl_rr(&s_b, Z80_RP_DE);
            }
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            if (mk == MEM_I8 || mk == MEM_U8) {
                z80_ld_r_r(&s_b, Z80_R_L, Z80_R_HL_IND);
                z80_ld_r_n(&s_b, Z80_R_H, 0u);
            } else {
                z80_ld_r_r(&s_b, Z80_R_E, Z80_R_HL_IND);
                z80_inc_rr(&s_b, Z80_RP_HL);
                z80_ld_r_r(&s_b, Z80_R_D, Z80_R_HL_IND);
                emit_ex_de_hl();
            }
            z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_MEM_ST: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->in1 != 0xffffu) {
                z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
                uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
                if (sc > 0) {
                    emit_ex_de_hl();
                    for (uint8_t s = 0; s < sc; s++) z80_add_hl_rr(&s_b, Z80_RP_HL);
                    emit_ex_de_hl();
                }
                z80_add_hl_rr(&s_b, Z80_RP_DE);
            }
            if (n->imm != 0) {
                z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)n->imm);
                z80_add_hl_rr(&s_b, Z80_RP_DE);
            }
            z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in2].next));
            uint8_t mk = (uint8_t)(n->aux & 0x0fu);
            z80_ld_r_r(&s_b, Z80_R_HL_IND, Z80_R_E);
            if (mk != MEM_I8 && mk != MEM_U8) {
                z80_inc_rr(&s_b, Z80_RP_HL);
                z80_ld_r_r(&s_b, Z80_R_HL_IND, Z80_R_D);
            }
            break;
        }
        case OP_ARG:
            if (s_argc >= MAX_CALL_ARGS) cf_die(0, "Z80: too many call arguments");
            s_args[s_argc++] = (Z80Arg){ n->in0, n->aux };
            break;
        case OP_CORE_CALL: {
            int argc = s_argc;
            for (int k = argc - 1; k >= 0; k--) {
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[k].wire].next));
                z80_push(&s_b, Z80_QQ_HL);
            }
            s_argc = 0;
            z80_call(&s_b, 0u);
            z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_CORE);
            if (argc > 0) {
                emit_ex_de_hl();
                z80_ld_rr_nn(&s_b, Z80_RP_HL, (uint16_t)(argc * 2));
                z80_add_hl_rr(&s_b, Z80_RP_SP);
                z80_ld_sp_hl(&s_b);
                emit_ex_de_hl();
            }
            if (n->reg != REG_NONE) z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_STR_ADDR:
            z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
            z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_STRING);
            z80_store_hl_slot(dst_slot);
            break;
        case OP_BR_CMP:
        case OP_BR_CMP_IMM: {
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            if (n->op == OP_BR_CMP_IMM) {
                z80_ld_rr_nn(&s_b, Z80_RP_DE, (uint16_t)(int16_t)n->next);
            } else {
                z80_load_slot_de((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in1].next));
            }
            z80_prepare_cmp(n->aux);
            if (n->aux == CC_EQ) {
                z80_jp_cc(&s_b, Z80_CC_Z, 0u);
            } else if (n->aux == CC_NE) {
                z80_jp_cc(&s_b, Z80_CC_NZ, 0u);
            } else if (n->aux == CC_GE) {
                z80_jp_cc(&s_b, Z80_CC_NC, 0u);
            } else if (n->aux == CC_LE) {
                z80_jp_cc(&s_b, Z80_CC_C, 0u);
                z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_LABEL);
                z80_jp_cc(&s_b, Z80_CC_Z, 0u);
            } else if (n->aux == CC_GT) {
                z80_jr_cc(&s_b, Z80_CC_C, 5);
                z80_jr_cc(&s_b, Z80_CC_Z, 3);
                z80_jp(&s_b, 0u);
            } else {
                z80_jp_cc(&s_b, Z80_CC_C, 0u);
            }
            z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_LABEL);
            break;
        }
        case OP_EXTERN_CALL: {
            if (s_argc == 2) {
                /* outp(port, val): LD BC, port; LD A, val; OUT (C), A (0xED 0x79)
                 * The full 16-bit port matters on machines that decode A15..A8
                 * (the CPC Gate Array is selected by A15=0, A14=1 at &7Fxx). */
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[0].wire].next));
                z80_ld_r_r(&s_b, Z80_R_C, Z80_R_L);
                z80_ld_r_r(&s_b, Z80_R_B, Z80_R_H);
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[1].wire].next));
                z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
                z80_emit8(&s_b, 0xedu);
                z80_emit8(&s_b, 0x79u);
            } else {
                if (s_argc > 0) {
                    z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[s_args[0].wire].next));
                }
                if ((cf_target_cpm() || g_cf.z80_machine == CF_Z80_MACHINE_CPC ||
                     g_cf.z80_machine == CF_Z80_MACHINE_MSX1 ||
                     g_cf.z80_machine == CF_Z80_MACHINE_MSX2) &&
                    s_argc == 1 && cf_console_puts(&g_cf.externs[n->imm])) {
                    z80_call(&s_b, 0);
                    z80_add_fixup(s_b.off - 2, 0, ZFIX_PUTS);
                } else if (g_cf.z80_is_gb) {
                    /* Game Boy Serial port: SB ($FF01) = L, SC ($FF02) = 0x81 */
                    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
                    sm83_ldh_n_a(&s_b, 0x01u);
                    z80_ld_r_n(&s_b, Z80_R_A, 0x81u);
                    sm83_ldh_n_a(&s_b, 0x02u);
                } else if (g_cf.z80_machine == CF_Z80_MACHINE_CPC) {
                    /* CPC firmware TXT_OUTPUT in the RAM jumpblock: LD A,L; CALL 0xBB5A */
                    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
                    z80_call(&s_b, 0xBB5Au);
                } else if (!cf_target_cpm() &&
                           (g_cf.z80_machine == CF_Z80_MACHINE_MSX1 ||
                            g_cf.z80_machine == CF_Z80_MACHINE_MSX2)) {
                    /* MSX BIOS CHPUT: LD A,L; CALL 0x00A2 */
                    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_L);
                    z80_call(&s_b, 0x00A2u);
                } else {
                    /* CP/M BDOS putchar: LD E, L; LD C, 2; CALL 0x0005 */
                    z80_ld_r_r(&s_b, Z80_R_E, Z80_R_L);
                    z80_ld_r_n(&s_b, Z80_R_C, 0x02u);
                    z80_call(&s_b, 0x0005u);
                }
            }
            s_argc = 0;
            if (n->reg != REG_NONE) z80_store_hl_slot(dst_slot);
            break;
        }
        case OP_JMP:
            z80_jp(&s_b, 0u);
            z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_LABEL);
            break;
        case OP_BRNZ:
        case OP_BRZ:
            z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            z80_ld_r_r(&s_b, Z80_R_A, Z80_R_H);
            z80_or_r(&s_b, Z80_R_L);
            z80_jp_cc(&s_b, (n->op == OP_BRNZ) ? Z80_CC_NZ : Z80_CC_Z, 0u);
            z80_add_fixup(s_b.off - 2u, (uint32_t)n->imm, ZFIX_LABEL);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                z80_load_slot_hl((uint16_t)(core->num_extra_flops + g_cf.nodes[n->in0].next));
            } else {
                z80_ld_rr_nn(&s_b, Z80_RP_HL, 0u);
            }
            emit_epilogue();
            break;
        default:
            cf_die(0, "Z80: unsupported IR op %u (%s)", (unsigned)n->op, cf_op_name(n->op));
        }
    }

    if (last_op != OP_RET) emit_epilogue();

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t addr = (uint16_t)(s_code_base + s_lbl[s_fix[f].target]);
        s_b.buf[s_fix[f].off]     = (uint8_t)(addr & 0xffu);
        s_b.buf[s_fix[f].off + 1] = (uint8_t)((addr >> 8) & 0xffu);
    }
}

static void cpm_putchar(uint8_t c) {
    z80_ld_r_n(&s_b, Z80_R_E, c);
    z80_ld_r_n(&s_b, Z80_R_C, 2);
    z80_call(&s_b, 5);
}

static void emit_cpc_puts(uint32_t puts_off) {
    /* HL points to an ASCIIZ string. TXT_OUTPUT (&BB5A) takes the byte in A. */
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_HL_IND);
    z80_or_r(&s_b, Z80_R_A);
    z80_jr_cc(&s_b, Z80_CC_Z, 0);
    uint32_t loop = s_b.off;
    z80_inc_rr(&s_b, Z80_RP_HL);
    z80_push(&s_b, Z80_QQ_HL);
    z80_call(&s_b, 0xBB5Au);
    z80_pop(&s_b, Z80_QQ_HL);
    z80_jr(&s_b, (int8_t)(puts_off - s_b.off - 2));
    s_b.buf[loop - 1] = (uint8_t)(s_b.off - loop);
    z80_ld_r_n(&s_b, Z80_R_A, '\r');
    z80_call(&s_b, 0xBB5Au);
    z80_ld_r_n(&s_b, Z80_R_A, '\n');
    z80_call(&s_b, 0xBB5Au);
    z80_ld_rr_nn(&s_b, Z80_RP_HL, 0);
    z80_ret(&s_b);
}

static void emit_msx_puts(uint32_t puts_off) {
    /* HL points to an ASCIIZ string. MSX BIOS CHPUT (&00A2) takes A. */
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_HL_IND);
    z80_or_r(&s_b, Z80_R_A);
    z80_jr_cc(&s_b, Z80_CC_Z, 0);
    uint32_t loop = s_b.off;
    z80_inc_rr(&s_b, Z80_RP_HL);
    z80_push(&s_b, Z80_QQ_HL);
    z80_call(&s_b, 0x00A2u);
    z80_pop(&s_b, Z80_QQ_HL);
    z80_jr(&s_b, (int8_t)(puts_off - s_b.off - 2));
    s_b.buf[loop - 1] = (uint8_t)(s_b.off - loop);
    z80_ld_r_n(&s_b, Z80_R_A, '\r');
    z80_call(&s_b, 0x00A2u);
    z80_ld_r_n(&s_b, Z80_R_A, '\n');
    z80_call(&s_b, 0x00A2u);
    z80_ld_rr_nn(&s_b, Z80_RP_HL, 0);
    z80_ret(&s_b);
}

static void emit_cpm_puts(uint32_t puts_off) {
    /* HL points to an ASCIIZ string. BDOS 2 may clobber HL. */
    z80_ld_r_r(&s_b, Z80_R_A, Z80_R_HL_IND);
    z80_or_r(&s_b, Z80_R_A);
    z80_jr_cc(&s_b, Z80_CC_Z, 0);
    uint32_t newline = s_b.off;
    z80_inc_rr(&s_b, Z80_RP_HL);
    z80_push(&s_b, Z80_QQ_HL);
    z80_ld_r_r(&s_b, Z80_R_E, Z80_R_A);
    z80_ld_r_n(&s_b, Z80_R_C, 2);
    z80_call(&s_b, 5);
    z80_pop(&s_b, Z80_QQ_HL);
    z80_jr(&s_b, (int8_t)(puts_off - s_b.off - 2));
    s_b.buf[newline - 1] = (uint8_t)(s_b.off - newline);
    cpm_putchar('\r');
    cpm_putchar('\n');
    z80_ld_rr_nn(&s_b, Z80_RP_HL, 0);
    z80_ret(&s_b);
}

void cf_bitstream_emit_z80(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = cf_target_cpm() ? 0x100 + cf_cpm_startup_size() : g_cf.z80_code_base;
    s_core_fix_cnt = 0;

    int entry = cf_target_cpm() ? g_cf.main_core_id : -1;
    if (entry >= 0) z80_emit_core(&g_cf.cores[entry]);
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if ((int)c != entry && cf_core_has_body(&g_cf.cores[c])) z80_emit_core(&g_cf.cores[c]);
    }
    uint32_t puts_off = s_b.off;
    for (uint32_t f = 0; f < s_core_fix_cnt; ++f) {
        if (s_core_fix[f].kind != ZFIX_PUTS) continue;
        if (cf_target_cpm()) emit_cpm_puts(puts_off);
        else if (g_cf.z80_machine == CF_Z80_MACHINE_CPC) emit_cpc_puts(puts_off);
        else emit_msx_puts(puts_off);
        break;
    }
    for (uint32_t f = 0; f < s_core_fix_cnt; f++) {
        uint16_t addr;
        if (s_core_fix[f].kind == ZFIX_CORE)
            addr = s_code_base + g_cf.cores[s_core_fix[f].target].jit_offset;
        else if (s_core_fix[f].kind == ZFIX_PUTS)
            addr = s_code_base + puts_off;
        else addr = s_code_base + s_b.off + s_core_fix[f].target;
        s_b.buf[s_core_fix[f].off]     = (uint8_t)(addr & 0xffu);
        s_b.buf[s_core_fix[f].off + 1] = (uint8_t)((addr >> 8) & 0xffu);
    }
    g_cf.jit_len = s_b.off;
}
