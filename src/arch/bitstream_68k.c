/* ============================================================================
 * CFabric — Motorola 68000 (MC68000) ILP32 Big-Endian Bitstream Emitter
 *
 * Frame layout (LINK A6, #-frame_bytes):
 *   +8 + 4*k(A6) : incoming stack argument k
 *   +4(A6)       : return address
 *    0(A6)       : saved caller A6
 *   -4*(slot+1)(A6) : 32-bit spilled local / expression slot
 *   -frame_bytes(A6) .. : OP_ALLOC_STACK / OP_STACK_ADDR local memory
 *
 * Runtime helpers (shared at end of code buffer, PC-relative BSR.W):
 *   rt_mul32 : D0 = D0 * D1 (32x32->32 using MULU.W partial products)
 *   rt_udiv32: D0 = D0 / D1 (unsigned), D1 = remainder
 *   rt_sdiv32: D0 = D0 / D1 (signed),   D1 = remainder
 * ============================================================================ */
#include "cfabric_ir.h"
#include "m68k_enc.h"

#include <string.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} M68kFixup;

enum {
    MFIX_BR16 = 0,   /* 16-bit PC-relative displacement at off (disp = target - off) */
    MFIX_CORE_CALL,  /* BSR.W to core target */
    MFIX_STR,        /* ADDA.L #delta, A0 after LEA 0(PC), A0 */
    MFIX_GLOB,       /* ADDA.L #delta, A0 after LEA 0(PC), A0 */
    MFIX_CORE_ADDR,  /* ADDA.L #delta, A0 after LEA 0(PC), A0 */
    MFIX_RT_MUL,     /* BSR.W to rt_mul32 */
    MFIX_RT_SMULH,   /* BSR.W to rt_smulh */
    MFIX_RT_UDIV,    /* BSR.W to rt_udiv32 */
    MFIX_RT_SDIV     /* BSR.W to rt_sdiv32 */
};

static M68kBuf   s_b;
static uint32_t  s_lbl[MAX_LABELS];
static M68kFixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static uint32_t  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static bool      s_need_mul;
static bool      s_need_smulh;
static bool      s_need_udiv;
static bool      s_need_sdiv;
static uint32_t  s_rt_mul_off;
static uint32_t  s_rt_smulh_off;
static uint32_t  s_rt_udiv_off;
static uint32_t  s_rt_sdiv_off;

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "68000 fixup table overflow");
    s_fix[s_fix_cnt++] = (M68kFixup){off, target, kind};
}

static int16_t slot_disp(uint16_t slot) {
    int32_t d = -(int32_t)(slot + 1u) * 4;
    if (d < -32768) cf_die(0, "68000 frame slot offset out of 16-bit range");
    return (int16_t)d;
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

static void load_slot(uint8_t dn, uint16_t slot) {
    m68k_move_disp_to_d(&s_b, M68K_SZ_L, M68K_FP, slot_disp(slot), dn);
}

static void store_slot(uint16_t slot, uint8_t dn) {
    m68k_move_d_to_disp(&s_b, M68K_SZ_L, dn, M68K_FP, slot_disp(slot));
}

static uint8_t map_cc(uint8_t cc) {
    switch (cc) {
        case CC_EQ:  return M68K_CC_EQ;
        case CC_NE:  return M68K_CC_NE;
        case CC_LT:  return M68K_CC_LT;
        case CC_LE:  return M68K_CC_LE;
        case CC_GT:  return M68K_CC_GT;
        case CC_GE:  return M68K_CC_GE;
        case CC_LO:  return M68K_CC_CS;
        case CC_LS:  return M68K_CC_LS;
        case CC_HI:  return M68K_CC_HI;
        case CC_HS:  return M68K_CC_CC;
        default:     return M68K_CC_EQ;
    }
}

static void emit_shift_imm(uint8_t op, uint8_t dn, uint32_t cnt) {
    cnt &= 31u;
    if (cnt == 0u) return;
    if (cnt <= 8u) {
        if (op == OP_SHL_IMM) m68k_lsl_l_imm(&s_b, (uint8_t)cnt, dn);
        else if (op == OP_LSR_IMM) m68k_lsr_l_imm(&s_b, (uint8_t)cnt, dn);
        else m68k_asr_l_imm(&s_b, (uint8_t)cnt, dn);
    } else {
        m68k_moveq(&s_b, (int8_t)cnt, M68K_D1);
        if (op == OP_SHL_IMM) m68k_lsl_l_rr(&s_b, M68K_D1, dn);
        else if (op == OP_LSR_IMM) m68k_lsr_l_rr(&s_b, M68K_D1, dn);
        else m68k_asr_l_rr(&s_b, M68K_D1, dn);
    }
}

static void emit_pc_addr(uint8_t kind, uint32_t target) {
    /* LEA 0(PC), A0 -> points to the ADDA.L extension word? No:
     * LEA 0(PC) at off computes (off + 2).
     * ADDA.L #delta, A0 follows at off + 4. */
    m68k_lea_pc(&s_b, 0, M68K_A0);
    uint32_t imm_off = s_b.off + 2u;
    m68k_adda_l_imm(&s_b, 0u, M68K_A0);
    add_fixup(kind, imm_off, target);
    m68k_move_a_to_d(&s_b, M68K_A0, M68K_D0);
}

static void emit_mem_addr(const IPCore *core, const Node *n) {
    /* Computes effective address into A0. Uses D0, D1. */
    load_slot(M68K_D0, expr_slot(core, n->in0));
    m68k_movea_l_d(&s_b, M68K_D0, M68K_A0);
    if (n->in1 != 0xffffu) {
        load_slot(M68K_D1, expr_slot(core, n->in1));
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) m68k_lsl_l_imm(&s_b, sc, M68K_D1);
        m68k_adda_l_d(&s_b, M68K_D1, M68K_A0);
    }
    if (n->imm != 0) {
        m68k_adda_l_imm(&s_b, (uint32_t)(int32_t)n->imm, M68K_A0);
    }
}

static void emit_rt_mul32(void) {
    /* D0 = a, D1 = b -> D0 = a * b (32-bit). Preserves D2, D3. */
    s_rt_mul_off = s_b.off;
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D2);
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D3);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D2); /* D2 = a */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D1, M68K_D3); /* D3 = b */
    /* D2 = a_hi * b_lo (shifted << 16) */
    m68k_swap(&s_b, M68K_D2);
    m68k_mulu_w(&s_b, M68K_D1, M68K_D2);
    /* D3 = b_hi * a_lo (shifted << 16) */
    m68k_swap(&s_b, M68K_D3);
    m68k_mulu_w(&s_b, M68K_D0, M68K_D3);
    m68k_add_l_rr(&s_b, M68K_D3, M68K_D2);
    m68k_swap(&s_b, M68K_D2);
    m68k_andi_l(&s_b, 0xFFFF0000u, M68K_D2);
    /* D0 = a_lo * b_lo */
    m68k_mulu_w(&s_b, M68K_D1, M68K_D0);
    m68k_add_l_rr(&s_b, M68K_D2, M68K_D0);
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D3);
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D2);
    m68k_rts(&s_b);
}

static void emit_rt_smulh(void) {
    /* D0 = a, D1 = b -> D0 = ((int64_t)a * (int64_t)b) >> 32. */
    s_rt_smulh_off = s_b.off;
    for (uint8_t r = M68K_D2; r <= M68K_D6; r++) m68k_move_d_pre_sp(&s_b, M68K_SZ_L, r);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D6);
    m68k_eor_l_rr(&s_b, M68K_D1, M68K_D6); /* D6 bit31 = result sign */
    m68k_tst_l(&s_b, M68K_D0);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);
    m68k_neg_l(&s_b, M68K_D0);
    m68k_tst_l(&s_b, M68K_D1);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);
    m68k_neg_l(&s_b, M68K_D1);
    /* D2 = p0 = a_lo * b_lo */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D2);
    m68k_mulu_w(&s_b, M68K_D1, M68K_D2);
    /* D3 = p1 = a_hi * b_lo */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D3);
    m68k_swap(&s_b, M68K_D3);
    m68k_mulu_w(&s_b, M68K_D1, M68K_D3);
    /* D4 = p2 = a_lo * b_hi */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D1, M68K_D4);
    m68k_swap(&s_b, M68K_D4);
    m68k_mulu_w(&s_b, M68K_D0, M68K_D4);
    /* D0 = p3 = a_hi * b_hi */
    m68k_swap(&s_b, M68K_D0);
    m68k_swap(&s_b, M68K_D1);
    m68k_mulu_w(&s_b, M68K_D1, M68K_D0);
    /* D5 = mid = (p0 >> 16) + (p1 & 0xFFFF) + (p2 & 0xFFFF) */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D2, M68K_D5);
    m68k_swap(&s_b, M68K_D5);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D5);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D3, M68K_D1);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D1);
    m68k_add_l_rr(&s_b, M68K_D1, M68K_D5);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D4, M68K_D1);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D1);
    m68k_add_l_rr(&s_b, M68K_D1, M68K_D5);
    /* hi = D0 += (p1 >> 16) + (p2 >> 16) + (mid >> 16) */
    m68k_swap(&s_b, M68K_D3);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D3);
    m68k_add_l_rr(&s_b, M68K_D3, M68K_D0);
    m68k_swap(&s_b, M68K_D4);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D4);
    m68k_add_l_rr(&s_b, M68K_D4, M68K_D0);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D5, M68K_D1);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D1); /* mid & 0xFFFF */
    m68k_swap(&s_b, M68K_D5);
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D5);
    m68k_add_l_rr(&s_b, M68K_D5, M68K_D0);
    /* D2 = (p0 & 0xFFFF) | (mid & 0xFFFF) (zero iff low 32 bits == 0) */
    m68k_andi_l(&s_b, 0xFFFFu, M68K_D2);
    m68k_or_l_rr(&s_b, M68K_D1, M68K_D2);
    /* Apply sign */
    m68k_tst_l(&s_b, M68K_D6);
    uint32_t br_done = s_b.off + 2u;
    m68k_bcc_w(&s_b, M68K_CC_PL, 0);
    m68k_not_l(&s_b, M68K_D0);
    m68k_tst_l(&s_b, M68K_D2);
    m68k_bcc_w(&s_b, M68K_CC_NE, 2);
    m68k_addq_l_d(&s_b, 1, M68K_D0);
    if (!s_b.measure) {
        int16_t d = (int16_t)(s_b.off - br_done - 2u);
        s_b.buf[br_done]     = (uint8_t)((d >> 8) & 0xFFu);
        s_b.buf[br_done + 1] = (uint8_t)(d & 0xFFu);
    }
    for (int r = M68K_D6; r >= M68K_D2; r--) m68k_move_post_sp_d(&s_b, M68K_SZ_L, (uint8_t)r);
    m68k_rts(&s_b);
}

static void emit_rt_udiv32(void) {
    /* Unsigned 32/32: D0 = dividend, D1 = divisor -> D0 = quotient, D1 = remainder. */
    s_rt_udiv_off = s_b.off;
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D2);
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D3);
    m68k_moveq(&s_b, 0, M68K_D2);    /* D2 = remainder */
    m68k_moveq(&s_b, 31, M68K_D3);   /* D3 = loop count (32 iterations: 31..0) */
    uint32_t loop = s_b.off;
    m68k_add_l_rr(&s_b, M68K_D0, M68K_D0); /* D0 <<= 1, MSB -> X/C */
    m68k_roxl_l_1(&s_b, M68K_D2);          /* D2 = (D2 << 1) | X */
    m68k_cmp_l_rr(&s_b, M68K_D1, M68K_D2); /* D2 - D1 */
    uint32_t skip_fix = s_b.off + 2u;
    m68k_bcc_w(&s_b, M68K_CC_CS, 0);       /* if D2 < D1, skip */
    m68k_sub_l_rr(&s_b, M68K_D1, M68K_D2); /* D2 -= D1 */
    m68k_addq_l_d(&s_b, 1, M68K_D0);       /* set quotient bit 0 */
    uint32_t after_sub = s_b.off;
    /* patch skip_fix */
    if (!s_b.measure) {
        int16_t d = (int16_t)(after_sub - skip_fix - 2u);
        s_b.buf[skip_fix]     = (uint8_t)((d >> 8) & 0xFFu);
        s_b.buf[skip_fix + 1] = (uint8_t)(d & 0xFFu);
    }
    m68k_subq_l_d(&s_b, 1, M68K_D3);
    m68k_bcc_w(&s_b, M68K_CC_PL, (int16_t)(loop - (s_b.off + 4u)));
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D2, M68K_D1); /* D1 = remainder */
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D3);
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D2);
    m68k_rts(&s_b);
}

static void emit_rt_sdiv32(void) {
    /* Signed 32/32: D0 = dividend, D1 = divisor -> D0 = quotient, D1 = remainder. */
    s_rt_sdiv_off = s_b.off;
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D2);
    m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D3);
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D2); /* D2 = dividend sign */
    m68k_move_rr(&s_b, M68K_SZ_L, M68K_D0, M68K_D3);
    m68k_eor_l_rr(&s_b, M68K_D1, M68K_D3);           /* D3 = quotient sign */
    m68k_tst_l(&s_b, M68K_D0);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);                 /* skip NEG.L D0 (2B) + 2B */
    m68k_neg_l(&s_b, M68K_D0);
    m68k_tst_l(&s_b, M68K_D1);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);
    m68k_neg_l(&s_b, M68K_D1);
    /* Call rt_udiv32 */
    m68k_bsr_w(&s_b, (int16_t)(s_rt_udiv_off - (s_b.off + 4u)));
    m68k_tst_l(&s_b, M68K_D3);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);
    m68k_neg_l(&s_b, M68K_D0);
    m68k_tst_l(&s_b, M68K_D2);
    m68k_bcc_w(&s_b, M68K_CC_PL, 2);
    m68k_neg_l(&s_b, M68K_D1);
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D3);
    m68k_move_post_sp_d(&s_b, M68K_SZ_L, M68K_D2);
    m68k_rts(&s_b);
}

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
    s_frame_bytes = max_slots * 4u + local_mem;

    if (s_frame_bytes <= 32768u) {
        m68k_link(&s_b, M68K_FP, (int16_t)(-(int32_t)s_frame_bytes));
    } else {
        m68k_link(&s_b, M68K_FP, 0);
        m68k_adda_l_imm(&s_b, (uint32_t)(-(int32_t)s_frame_bytes), M68K_SP);
    }

    for (uint16_t p = 0; p < core->num_params; p++) {
        int16_t arg_disp = (int16_t)(8 + 4 * p);
        m68k_move_disp_to_d(&s_b, M68K_SZ_L, M68K_FP, arg_disp, M68K_D0);
        store_slot(core->slots[p].spill_idx, M68K_D0);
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
            m68k_move_imm32_d(&s_b, (uint32_t)g_cf.consts[n->imm], M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_FFLOP_RD:
            load_slot(M68K_D0, core->slots[n->imm].spill_idx);
            store_slot(dst, M68K_D0);
            break;
        case OP_FFLOP_WR:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            store_slot(core->slots[n->imm].spill_idx, M68K_D0);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            store_slot(dst, M68K_D0);
            break;
        case OP_SXTB:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_ext_w(&s_b, M68K_D0);
            m68k_ext_l(&s_b, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_SXTH:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_ext_l(&s_b, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_UXTB:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_andi_l(&s_b, 0xFFu, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_UXTH:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_andi_l(&s_b, 0xFFFFu, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_ADD:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_add_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_SUB:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_sub_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_ADD_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_addi_l(&s_b, (uint32_t)(int32_t)n->imm, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_SUB_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_subi_l(&s_b, (uint32_t)(int32_t)n->imm, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_NEG:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_neg_l(&s_b, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_ABS:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_tst_l(&s_b, M68K_D0);
            m68k_bcc_w(&s_b, M68K_CC_PL, 2);
            m68k_neg_l(&s_b, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_BITNOT:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_not_l(&s_b, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_LNOT:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_tst_l(&s_b, M68K_D0);
            m68k_scc(&s_b, M68K_CC_EQ, M68K_D0);
            m68k_andi_l(&s_b, 1u, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_MUL:
            s_need_mul = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_MUL, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            store_slot(dst, M68K_D0);
            break;
        case OP_SMULH:
            s_need_smulh = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_SMULH, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            store_slot(dst, M68K_D0);
            break;
        case OP_UDIV:
        case OP_UMOD:
            s_need_udiv = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_UDIV, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            store_slot(dst, (n->op == OP_UDIV) ? M68K_D0 : M68K_D1);
            break;
        case OP_SDIV:
        case OP_SMOD:
            s_need_udiv = true;
            s_need_sdiv = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_SDIV, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            store_slot(dst, (n->op == OP_SDIV) ? M68K_D0 : M68K_D1);
            break;
        case OP_AND:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_and_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_OR:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_or_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_XOR:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_eor_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_AND_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_andi_l(&s_b, (uint32_t)g_cf.consts[n->imm], M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            emit_shift_imm(n->op, M68K_D0, (uint32_t)n->aux);
            store_slot(dst, M68K_D0);
            break;
        case OP_SHL:
        case OP_LSR:
        case OP_ASR:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_andi_l(&s_b, 31u, M68K_D1);
            if (n->op == OP_SHL) m68k_lsl_l_rr(&s_b, M68K_D1, M68K_D0);
            else if (n->op == OP_LSR) m68k_lsr_l_rr(&s_b, M68K_D1, M68K_D0);
            else m68k_asr_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_DSP_ADD_SHL:
            load_slot(M68K_D0, expr_slot(core, n->in1));
            emit_shift_imm(OP_SHL_IMM, M68K_D0, (uint32_t)n->aux);
            load_slot(M68K_D1, expr_slot(core, n->in0));
            m68k_add_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_DSP_ADD_ASR:
            load_slot(M68K_D0, expr_slot(core, n->in1));
            emit_shift_imm(OP_ASR_IMM, M68K_D0, (uint32_t)n->aux);
            load_slot(M68K_D1, expr_slot(core, n->in0));
            m68k_add_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_DSP_MADD:
            s_need_mul = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_MUL, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            load_slot(M68K_D1, expr_slot(core, n->in2));
            m68k_add_l_rr(&s_b, M68K_D1, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_DSP_MSUB:
            s_need_mul = true;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            add_fixup(MFIX_RT_MUL, s_b.off + 2u, 0);
            m68k_bsr_w(&s_b, 0);
            load_slot(M68K_D1, expr_slot(core, n->in2));
            m68k_sub_l_rr(&s_b, M68K_D0, M68K_D1);
            store_slot(dst, M68K_D1);
            break;
        case OP_CMP:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_cmp_l_rr(&s_b, M68K_D1, M68K_D0);
            m68k_scc(&s_b, map_cc(n->aux), M68K_D0);
            m68k_andi_l(&s_b, 1u, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_CMP_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_cmpi_l(&s_b, (uint32_t)(int32_t)n->imm, M68K_D0);
            m68k_scc(&s_b, map_cc(n->aux), M68K_D0);
            m68k_andi_l(&s_b, 1u, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_MUX: {
            load_slot(M68K_D0, expr_slot(core, n->in2));
            m68k_tst_l(&s_b, M68K_D0);
            uint32_t br_false = s_b.off + 2u;
            m68k_bcc_w(&s_b, M68K_CC_EQ, 0);
            load_slot(M68K_D0, expr_slot(core, n->in0));
            uint32_t br_end = s_b.off + 2u;
            m68k_bra_w(&s_b, 0);
            int16_t d1 = (int16_t)(s_b.off - br_false - 2u);
            s_b.buf[br_false]     = (uint8_t)((d1 >> 8) & 0xFFu);
            s_b.buf[br_false + 1] = (uint8_t)(d1 & 0xFFu);
            load_slot(M68K_D0, expr_slot(core, n->in1));
            int16_t d2 = (int16_t)(s_b.off - br_end - 2u);
            s_b.buf[br_end]     = (uint8_t)((d2 >> 8) & 0xFFu);
            s_b.buf[br_end + 1] = (uint8_t)(d2 & 0xFFu);
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_MUX_CMP_IMM: {
            load_slot(M68K_D0, expr_slot(core, n->in2));
            m68k_cmpi_l(&s_b, (uint32_t)(int32_t)n->imm, M68K_D0);
            uint32_t br_true = s_b.off + 2u;
            m68k_bcc_w(&s_b, map_cc(n->aux), 0);
            load_slot(M68K_D0, expr_slot(core, n->in1));
            uint32_t br_end = s_b.off + 2u;
            m68k_bra_w(&s_b, 0);
            int16_t d1 = (int16_t)(s_b.off - br_true - 2u);
            s_b.buf[br_true]     = (uint8_t)((d1 >> 8) & 0xFFu);
            s_b.buf[br_true + 1] = (uint8_t)(d1 & 0xFFu);
            load_slot(M68K_D0, expr_slot(core, n->in0));
            int16_t d2 = (int16_t)(s_b.off - br_end - 2u);
            s_b.buf[br_end]     = (uint8_t)((d2 >> 8) & 0xFFu);
            s_b.buf[br_end + 1] = (uint8_t)(d2 & 0xFFu);
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_MUX_TST1: {
            load_slot(M68K_D0, expr_slot(core, n->in2));
            m68k_andi_l(&s_b, 1u, M68K_D0);
            uint32_t br_zero = s_b.off + 2u;
            m68k_bcc_w(&s_b, M68K_CC_EQ, 0);
            load_slot(M68K_D0, expr_slot(core, n->in1));
            if (n->aux) m68k_addq_l_d(&s_b, n->aux, M68K_D0);
            uint32_t br_end = s_b.off + 2u;
            m68k_bra_w(&s_b, 0);
            int16_t d1 = (int16_t)(s_b.off - br_zero - 2u);
            s_b.buf[br_zero]     = (uint8_t)((d1 >> 8) & 0xFFu);
            s_b.buf[br_zero + 1] = (uint8_t)(d1 & 0xFFu);
            load_slot(M68K_D0, expr_slot(core, n->in0));
            int16_t d2 = (int16_t)(s_b.off - br_end - 2u);
            s_b.buf[br_end]     = (uint8_t)((d2 >> 8) & 0xFFu);
            s_b.buf[br_end + 1] = (uint8_t)(d2 & 0xFFu);
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_STACK_ADDR:
            m68k_lea_disp(&s_b, M68K_FP, (int16_t)(-(int32_t)s_frame_bytes + (int32_t)n->imm), M68K_A0);
            m68k_move_a_to_d(&s_b, M68K_A0, M68K_D0);
            store_slot(dst, M68K_D0);
            break;
        case OP_STR_ADDR:
            emit_pc_addr(MFIX_STR, (uint32_t)n->imm);
            store_slot(dst, M68K_D0);
            break;
        case OP_GLOB_ADDR:
            emit_pc_addr(MFIX_GLOB, (uint32_t)n->imm);
            store_slot(dst, M68K_D0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1)
                cf_die(0, "68000: external function addresses are not supported");
            emit_pc_addr(MFIX_CORE_ADDR, (uint32_t)n->imm);
            store_slot(dst, M68K_D0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            if (mk == MEM_I8 || mk == MEM_U8) {
                m68k_move_ind_to_d(&s_b, M68K_SZ_B, M68K_A0, M68K_D0);
                if (mk == MEM_I8) {
                    m68k_ext_w(&s_b, M68K_D0);
                    m68k_ext_l(&s_b, M68K_D0);
                } else {
                    m68k_andi_l(&s_b, 0xFFu, M68K_D0);
                }
            } else if (mk == MEM_I16 || mk == MEM_U16) {
                m68k_move_ind_to_d(&s_b, M68K_SZ_W, M68K_A0, M68K_D0);
                if (mk == MEM_I16) m68k_ext_l(&s_b, M68K_D0);
                else m68k_andi_l(&s_b, 0xFFFFu, M68K_D0);
            } else {
                m68k_move_ind_to_d(&s_b, M68K_SZ_L, M68K_A0, M68K_D0);
            }
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
            load_slot(M68K_D1, expr_slot(core, n->in2));
            uint8_t sz = (mk == MEM_I8 || mk == MEM_U8) ? M68K_SZ_B :
                         (mk == MEM_I16 || mk == MEM_U16) ? M68K_SZ_W : M68K_SZ_L;
            m68k_move_d_to_ind(&s_b, sz, M68K_D1, M68K_A0);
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
                load_slot(M68K_D0, (uint16_t)s_args[k]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D0);
            }
            s_argc = 0;
            add_fixup(MFIX_CORE_CALL, s_b.off + 2u, (uint32_t)n->imm);
            m68k_bsr_w(&s_b, 0);
            if (argc > 0u) {
                m68k_adda_l_imm(&s_b, argc * 4u, M68K_SP);
            }
            if (n->op == OP_CORE_TAIL) {
                m68k_unlk(&s_b, M68K_FP);
                m68k_rts(&s_b);
            } else {
                store_slot(dst, M68K_D0);
            }
            break;
        }
        case OP_CALL_IND: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                load_slot(M68K_D0, (uint16_t)s_args[k]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D0);
            }
            s_argc = 0;
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_movea_l_d(&s_b, M68K_D0, M68K_A0);
            m68k_jsr_ind(&s_b, M68K_A0);
            if (argc > 0u) {
                m68k_adda_l_imm(&s_b, argc * 4u, M68K_SP);
            }
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_EXTERN_CALL: {
            uint32_t argc = s_argc;
            const char *fn = g_cf.externs[n->imm].name;
            if (strcmp(fn, "putchar") == 0 && argc >= 1u) {
                load_slot(M68K_D0, (uint16_t)s_args[0]);
                if (g_cf.m68k_target == 1u) {
                    /* Atari ST GEMDOS Cconout(ch) */
                    m68k_move_d_pre_sp(&s_b, M68K_SZ_W, M68K_D0);
                    m68k_move_imm16_pre_sp(&s_b, 2u);
                    m68k_trap(&s_b, 1);
                    m68k_addq_l_a(&s_b, 4, M68K_SP);
                } else if (g_cf.m68k_target == 0u) {
                    /* Raw m68k_run.c console port at 0x00FF0000 */
                    m68k_movea_l_imm(&s_b, 0x00FF0000u, M68K_A0);
                    m68k_move_d_to_ind(&s_b, M68K_SZ_B, M68K_D0, M68K_A0);
                }
                /* Genesis has no debug console: D0 keeps the character. */
            } else if (strcmp(fn, "xbios_physbase") == 0) {
                m68k_move_imm16_pre_sp(&s_b, 2u);
                m68k_trap(&s_b, 14);
                m68k_addq_l_a(&s_b, 2, M68K_SP);
            } else if (strcmp(fn, "xbios_setscreen") == 0 && argc >= 3u) {
                load_slot(M68K_D0, (uint16_t)s_args[2]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_W, M68K_D0);
                load_slot(M68K_D0, (uint16_t)s_args[1]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D0);
                load_slot(M68K_D0, (uint16_t)s_args[0]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D0);
                m68k_move_imm16_pre_sp(&s_b, 5u);
                m68k_trap(&s_b, 14);
                m68k_adda_l_imm(&s_b, 12u, M68K_SP);
            } else if (strcmp(fn, "xbios_setpalette") == 0 && argc >= 1u) {
                load_slot(M68K_D0, (uint16_t)s_args[0]);
                m68k_move_d_pre_sp(&s_b, M68K_SZ_L, M68K_D0);
                m68k_move_imm16_pre_sp(&s_b, 6u);
                m68k_trap(&s_b, 14);
                m68k_addq_l_a(&s_b, 6, M68K_SP);
            } else {
                m68k_moveq(&s_b, 0, M68K_D0);
            }
            s_argc = 0;
            store_slot(dst, M68K_D0);
            break;
        }
        case OP_JMP:
            add_fixup(MFIX_BR16, s_b.off + 2u, (uint32_t)n->imm);
            m68k_bra_w(&s_b, 0);
            break;
        case OP_BRZ:
        case OP_BRNZ:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_tst_l(&s_b, M68K_D0);
            add_fixup(MFIX_BR16, s_b.off + 2u, (uint32_t)n->imm);
            m68k_bcc_w(&s_b, (n->op == OP_BRZ) ? M68K_CC_EQ : M68K_CC_NE, 0);
            break;
        case OP_BR_CMP:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            load_slot(M68K_D1, expr_slot(core, n->in1));
            m68k_cmp_l_rr(&s_b, M68K_D1, M68K_D0);
            add_fixup(MFIX_BR16, s_b.off + 2u, (uint32_t)n->imm);
            m68k_bcc_w(&s_b, map_cc(n->aux), 0);
            break;
        case OP_BR_CMP_IMM:
            load_slot(M68K_D0, expr_slot(core, n->in0));
            m68k_cmpi_l(&s_b, (uint32_t)(int32_t)(int16_t)n->next, M68K_D0);
            add_fixup(MFIX_BR16, s_b.off + 2u, (uint32_t)n->imm);
            m68k_bcc_w(&s_b, map_cc(n->aux), 0);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                load_slot(M68K_D0, expr_slot(core, n->in0));
            } else {
                m68k_moveq(&s_b, 0, M68K_D0);
            }
            m68k_unlk(&s_b, M68K_FP);
            m68k_rts(&s_b);
            break;
        default:
            cf_die(0, "68000: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve per-core branch fixups while s_lbl holds this core's labels. */
    for (uint32_t i = core_fix_start; i < s_fix_cnt; i++) {
        if (s_fix[i].kind == MFIX_BR16) {
            uint32_t target = s_lbl[s_fix[i].target];
            /* The displacement is relative to the end of the instruction:
             * the fixup points at the extension word, so PC = off + 2. */
            int32_t disp = (int32_t)target - (int32_t)(s_fix[i].off + 2u);
            if (disp < -32768 || disp > 32767)
                cf_die(0, "68000 branch displacement out of 16-bit range (%d)", disp);
            s_b.buf[s_fix[i].off]     = (uint8_t)(((uint16_t)(int16_t)disp >> 8) & 0xFFu);
            s_b.buf[s_fix[i].off + 1] = (uint8_t)((uint16_t)(int16_t)disp & 0xFFu);
        }
    }
}

void cf_bitstream_emit_68k(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_b.measure = false;
    s_fix_cnt = 0;
    s_need_mul = false;
    s_need_smulh = false;
    s_need_udiv = false;
    s_need_sdiv = false;
    memset(s_lbl, 0, sizeof(s_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    if (s_need_mul)   emit_rt_mul32();
    if (s_need_smulh) emit_rt_smulh();
    if (s_need_udiv)  emit_rt_udiv32();
    if (s_need_sdiv)  emit_rt_sdiv32();

    g_cf.jit_len = s_b.off;
    uint32_t str_base  = (g_cf.jit_len + 1u) & ~1u;
    uint32_t glob_base = (str_base + g_cf.str_used + 3u) & ~3u;

    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        M68kFixup f = s_fix[i];
        if (f.kind == MFIX_BR16) continue;
        if (f.kind == MFIX_CORE_CALL ||
            f.kind == MFIX_RT_MUL || f.kind == MFIX_RT_SMULH ||
            f.kind == MFIX_RT_UDIV || f.kind == MFIX_RT_SDIV) {
            uint32_t target = 0;
            if (f.kind == MFIX_CORE_CALL) target = g_cf.cores[f.target].jit_offset;
            else if (f.kind == MFIX_RT_MUL) target = s_rt_mul_off;
            else if (f.kind == MFIX_RT_SMULH) target = s_rt_smulh_off;
            else if (f.kind == MFIX_RT_UDIV) target = s_rt_udiv_off;
            else target = s_rt_sdiv_off;
            int32_t disp = (int32_t)target - (int32_t)(f.off + 2u);
            if (disp < -32768 || disp > 32767)
                cf_die(0, "68000 branch displacement out of 16-bit range (%d)", disp);
            s_b.buf[f.off]     = (uint8_t)(((uint16_t)(int16_t)disp >> 8) & 0xFFu);
            s_b.buf[f.off + 1] = (uint8_t)((uint16_t)(int16_t)disp & 0xFFu);
        } else {
            uint32_t target = 0;
            if (f.kind == MFIX_STR) target = str_base + f.target;
            else if (f.kind == MFIX_GLOB) target = glob_base + f.target;
            else if (f.kind == MFIX_CORE_ADDR) target = g_cf.cores[f.target].jit_offset;
            uint32_t pc_ref = f.off - 4u; /* LEA 0(PC) at imm_off - 6 -> PC_ref = imm_off - 4 */
            uint32_t delta = target - pc_ref;
            s_b.buf[f.off]     = (uint8_t)((delta >> 24) & 0xFFu);
            s_b.buf[f.off + 1] = (uint8_t)((delta >> 16) & 0xFFu);
            s_b.buf[f.off + 2] = (uint8_t)((delta >> 8) & 0xFFu);
            s_b.buf[f.off + 3] = (uint8_t)(delta & 0xFFu);
        }
    }
}
