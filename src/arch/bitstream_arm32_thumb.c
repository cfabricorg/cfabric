/* ============================================================================
 * CFabric — ARM 32-bit Thumb-2 (T32) Bitstream Emitter (--density)
 *
 * Same netlist-to-slot lowering as bitstream_arm32.c, but every instruction is
 * emitted in Thumb state.  Whole-image Thumb keeps interworking trivial: all
 * cores are Thumb, so direct calls are plain BL and returns are `pop {..,pc}`
 * (the saved LR has bit 0 set).  Function and label addresses are tagged with
 * bit 0 so `bx`/`blx` stay in Thumb state.
 *
 * This milestone supports the integer subset (including 64-bit integers).
 * Floating point is rejected in Thumb mode for now.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "arm32_enc.h"
#include "arm32_thumb_enc.h"

#include <string.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} TFixup;

enum {
    TFIX_B32 = 0,   /* B.W to a label (per core) */
    TFIX_BCOND,     /* B<c>.W to a label (per core); extra = condition */
    TFIX_SWITCH,    /* jump-table word: label - extra (table base), per core */
    TFIX_LABEL,     /* literal delta to a code label, per core */
    TFIX_BL,        /* BL to a core (resolved after all cores) */
    TFIX_ADDR_STR,  /* literal delta to a string-pool offset */
    TFIX_ADDR_GLOB, /* literal delta to a data-arena offset */
    TFIX_ADDR_CORE  /* literal delta to a core's code */
};

typedef struct {
    uint16_t wire;
    uint8_t  wide;
} TArg;

static Arm32Buf  s_b;
static uint32_t  s_push_mask;   /* callee-saved registers saved by this core */
static uint32_t  s_arg_base;    /* first incoming stack argument, from r4 */
static TFixup    s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static uint32_t  s_lbl[MAX_LABELS];
static TArg      s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame;

static void t_fix(uint8_t kind, uint32_t off, uint32_t target, uint32_t extra) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "ARM32 Thumb fixup table overflow");
    s_fix[s_fix_cnt++] = (TFixup){off, target, extra, kind};
}

static int32_t slot_disp(uint16_t slot) { return -(int32_t)(slot + 1u) * 8; }

static uint16_t expr_slot(const IPCore *core, uint16_t id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[id].next);
}

static uint8_t map_cc(uint8_t cc) {
    switch (cc) {
        case CC_EQ: return ARM_CC_EQ;
        case CC_NE: return ARM_CC_NE;
        case CC_LT: return ARM_CC_LT;
        case CC_LE: return ARM_CC_LE;
        case CC_GT: return ARM_CC_GT;
        case CC_GE: return ARM_CC_GE;
        case CC_LO: return ARM_CC_CC;
        case CC_LS: return ARM_CC_LS;
        case CC_HI: return ARM_CC_HI;
        case CC_HS: return ARM_CC_CS;
        default:    return ARM_CC_EQ;
    }
}

/* ---- instruction selection helpers --------------------------------------- */

static void t_mov32(uint8_t rd, uint32_t v) {
    if ((v >> 16) == 0u) {
        thumb_movw(&s_b, rd, (uint16_t)v);
        return;
    }
    thumb_movw(&s_b, rd, (uint16_t)(v & 0xFFFFu));
    thumb_movt(&s_b, rd, (uint16_t)(v >> 16));
}

static void t_add_imm(uint8_t rd, uint8_t rn, int32_t imm) {
    if (imm == 0) {
        if (rd != rn) thumb_mov(&s_b, rd, rn);
        return;
    }
    uint16_t enc;
    if (imm > 0 && thumb_expand_imm((uint32_t)imm, &enc)) {
        thumb_add_imm_w(&s_b, rd, rn, enc);
        return;
    }
    if (imm < 0 && thumb_expand_imm((uint32_t)(-imm), &enc)) {
        thumb_sub_imm_w(&s_b, rd, rn, enc);
        return;
    }
    t_mov32(ARM_R12, (uint32_t)imm);
    thumb_alu_w(&s_b, ARM_OP_ADD, rd, rn, ARM_R12);
}

static void t_load(uint8_t rd, uint16_t slot) {
    int32_t d = slot_disp(slot);
    if (d >= -255 && d <= 4095) {
        thumb_ldr_w_signed(&s_b, rd, ARM_R4, d);
    } else {
        t_add_imm(ARM_R12, ARM_R4, d);
        thumb_ldr_w_signed(&s_b, rd, ARM_R12, 0);
    }
}

static void t_store(uint16_t slot, uint8_t rd) {
    int32_t d = slot_disp(slot);
    if (d >= -255 && d <= 4095) {
        thumb_str_w_signed(&s_b, rd, ARM_R4, d);
    } else {
        t_add_imm(ARM_R12, ARM_R4, d);
        thumb_str_w_signed(&s_b, rd, ARM_R12, 0);
    }
}

/* Wires and Flip-Flops may live in a callee-saved register (r5..r7) chosen by
 * PnR; these helpers hide the difference from the instruction selection. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void t_load_wire(const IPCore *core, uint8_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rd) thumb_mov(&s_b, rd, w->reg); }
    else t_load(rd, expr_slot(core, id));
}
static void t_store_wire(const IPCore *core, uint16_t id, uint8_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) thumb_mov(&s_b, w->reg, rs); }
    else t_store(expr_slot(core, id), rs);
}
static void t_load_local(uint8_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) thumb_mov(&s_b, rd, f->phys); }
    else t_load(rd, f->spill_idx);
}
static void t_store_local(const FlopSlot *f, uint8_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) thumb_mov(&s_b, f->phys, rs); }
    else t_store(f->spill_idx, rs);
}

static void t_alu(uint8_t op, uint8_t rd, uint8_t rn, uint8_t rm) {
    if (rd == rn && rd < 8 && rm < 8) {
        switch (op) {
        case ARM_OP_ADD: thumb_adds_reg(&s_b, rd, rn, rm); return;
        case ARM_OP_SUB: thumb_subs_reg(&s_b, rd, rn, rm); return;
        case ARM_OP_AND: thumb_ands(&s_b, rd, rm); return;
        case ARM_OP_ORR: thumb_orrs(&s_b, rd, rm); return;
        case ARM_OP_EOR: thumb_eors(&s_b, rd, rm); return;
        default: break;
        }
    }
    thumb_alu_w(&s_b, op, rd, rn, rm);
}

static void t_cmp_r0_imm(uint32_t imm) {
    if (imm <= 255u) thumb_cmp_imm(&s_b, ARM_R0, (uint8_t)imm);
    else { t_mov32(ARM_R12, imm); thumb_alu_w(&s_b, ARM_OP_CMP, 0, ARM_R0, ARM_R12); }
}

static void t_cmp_result(uint8_t cc) {
    /* Flags are already set. `mov.w r0,#0` does not touch them, unlike the
     * 16-bit MOVS, so the IT below still tests the original comparison. */
    arm32_emit16(&s_b, 0xF04Fu);
    arm32_emit16(&s_b, 0x0000u);
    thumb_it(&s_b, cc, 8);
    arm32_emit16(&s_b, 0x2001u); /* movs r0, #1 */
}

static uint32_t t_bcond_placeholder(uint8_t cc) {
    uint32_t at = s_b.off;
    thumb_bcond(&s_b, cc, 0);
    return at;
}

static void t_patch_short(uint32_t at, uint32_t target) {
    int32_t d = (int32_t)target - ((int32_t)at + 4);
    uint16_t hw = 0;
    memcpy(&hw, s_b.buf + at, 2);
    hw = (uint16_t)((hw & 0xFF00u) | (((uint32_t)d >> 1) & 0xFFu));
    memcpy(s_b.buf + at, &hw, 2);
}

/* Materialise a code-relative address into r0, position independently:
 *   a+0:  adr r1, lit          (lit = a+12)
 *   a+4:  ldr r0, [r1]
 *   a+6:  adds r0, r0, r1
 *   a+8:  b   next
 *   a+10: nop
 *   a+12: .word delta         (patched: target - lit)
 *   a+16: next
 */
static void t_pc_addr(uint8_t kind, uint32_t target) {
    if (s_b.off & 2u) arm32_emit16(&s_b, 0xBF00u); /* keep the literal 4-aligned */
    thumb_adr(&s_b, ARM_R1, 8);
    thumb_ldr_imm(&s_b, ARM_R0, ARM_R1, 0);
    thumb_adds_reg(&s_b, ARM_R0, ARM_R0, ARM_R1);
    thumb_b(&s_b, 4);
    arm32_emit16(&s_b, 0xBF00u);
    t_fix(kind, s_b.off, target, 0);
    arm32_emit16(&s_b, 0);
    arm32_emit16(&s_b, 0);
}

static void t_mem_addr(const IPCore *core, const Node *n) {
    t_load_wire(core, ARM_R0, n->in0);
    if (n->in1 != 0xffffu) {
        t_load_wire(core, ARM_R1, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) thumb_lsls_imm(&s_b, ARM_R1, ARM_R1, sc);
        t_alu(ARM_OP_ADD, ARM_R0, ARM_R0, ARM_R1);
    }
    if (n->imm != 0) t_add_imm(ARM_R0, ARM_R0, (int32_t)n->imm);
}

static void t_epilogue(void) {
    thumb_mov(&s_b, ARM_SP, ARM_R4);
    thumb_pop(&s_b, (s_push_mask & ~(1u << ARM_LR)) | (1u << ARM_PC));
}

static uint32_t t_flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t to_stack[MAX_CALL_ARGS], regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0;

    for (uint32_t k = 0; k < argc; k++) {
        uint32_t need = s_args[k].wide ? 2u : 1u;
        if (s_args[k].wide && (reg & 1u)) reg++;
        if (reg + need <= 4u) {
            to_stack[k] = 0;
            regno[k] = (uint8_t)reg;
            reg += need;
        } else {
            reg = 4;
            to_stack[k] = 1;
            if (s_args[k].wide && (stack_off & 4u)) stack_off += 4u;
            stkoff[k] = stack_off;
            stack_off += need * 4u;
        }
    }
    uint32_t total = (stack_off + 7u) & ~7u;
    if (total > 0u) t_add_imm(ARM_SP, ARM_SP, -(int32_t)total);
    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        t_load_wire(core, ARM_R1, s_args[k].wire);
        if (s_args[k].wide) {
            thumb_ldr_w_signed(&s_b, ARM_R2, ARM_R1, 4);
            thumb_str_w_signed(&s_b, ARM_R2, ARM_SP, (int32_t)stkoff[k] + 4);
            thumb_ldr_w_signed(&s_b, ARM_R2, ARM_R1, 0);
            thumb_str_w_signed(&s_b, ARM_R2, ARM_SP, (int32_t)stkoff[k]);
        } else {
            thumb_str_w_signed(&s_b, ARM_R1, ARM_SP, (int32_t)stkoff[k]);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_stack[k]) continue;
        if (s_args[k].wide) {
            t_load_wire(core, regno[k], s_args[k].wire);
            thumb_ldr_w_signed(&s_b, (uint8_t)(regno[k] + 1u), regno[k], 4);
            thumb_ldr_w_signed(&s_b, regno[k], regno[k], 0);
        } else {
            t_load_wire(core, regno[k], s_args[k].wire);
        }
    }
    s_argc = 0;
    return total;
}

static void t_store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        t_load_wire(core, ARM_R2, n->in2);
        thumb_str_w_signed(&s_b, ARM_R0, ARM_R2, 0);
        thumb_str_w_signed(&s_b, ARM_R1, ARM_R2, 4);
        t_store_wire(core, nid, ARM_R2);
        return;
    }
    t_store_wire(core, nid, ARM_R0);
}

/* ---- per-core emission ---------------------------------------------------- */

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
            n->op != OP_BR_CMP_IMM && n->op != OP_BR_FCMP && n->op != OP_RET &&
            n->op != OP_MEM_ST && n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 3u) & ~3u;
    s_frame = ((max_slots * 8u + local_mem) + 7u) & ~7u;

    s_push_mask = (1u << ARM_R4) | (1u << ARM_LR);
    for (uint32_t r = 5; r <= 7; r++)
        if (core->used_callee_mask & (1u << r)) s_push_mask |= (1u << r);
    s_arg_base = 4u * (uint32_t)__builtin_popcount(s_push_mask);
    thumb_push(&s_b, s_push_mask);
    thumb_mov(&s_b, ARM_R4, ARM_SP);
    t_add_imm(ARM_SP, ARM_SP, -(int32_t)s_frame);

    {
        uint32_t reg = 0, stack_off = 0;
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (ty_is_float(pty))
                cf_die(0, "ARM32 Thumb: floating-point parameters are not supported yet");
            bool wide = ty_is_wide_int(pty);
            uint32_t need = wide ? 2u : 1u;
            if (wide && (reg & 1u)) reg++;
            if (reg + need <= 4u) {
                if (wide) {
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame;
                    t_add_imm(ARM_R12, ARM_R4, off);
                    thumb_str_w_signed(&s_b, (uint8_t)reg, ARM_R12, 0);
                    thumb_str_w_signed(&s_b, (uint8_t)(reg + 1u), ARM_R12, 4);
                } else {
                    t_store_local(&core->slots[p], (uint8_t)reg);
                }
                reg += need;
            } else {
                reg = 4;
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame;
                    t_add_imm(ARM_R12, ARM_R4, off);
                    t_add_imm(ARM_R0, ARM_R4, (int32_t)(s_arg_base + stack_off));
                    thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R0, 4);
                    thumb_str_w_signed(&s_b, ARM_R1, ARM_R12, 4);
                    thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R0, 0);
                    thumb_str_w_signed(&s_b, ARM_R1, ARM_R12, 0);
                    stack_off += 8;
                } else {
                    t_add_imm(ARM_R0, ARM_R4, (int32_t)(s_arg_base + stack_off));
                    thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0);
                    t_store_local(&core->slots[p], ARM_R0);
                    stack_off += 4;
                }
            }
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT)
                cf_die(0, "ARM32 Thumb: floating point is not supported yet");
            t_mov32(ARM_R0, (uint32_t)g_cf.consts[n->imm]);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT)
                cf_die(0, "ARM32 Thumb: floating point is not supported yet");
            t_load_local(ARM_R0, &core->slots[n->imm]);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT)
                cf_die(0, "ARM32 Thumb: floating point is not supported yet");
            t_load_wire(core, ARM_R0, n->in0);
            t_store_local(&core->slots[n->imm], ARM_R0);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            if (n->flags & FLAG_FLOAT)
                cf_die(0, "ARM32 Thumb: floating point is not supported yet");
            t_load_wire(core, ARM_R0, n->in0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SXTB:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_sxtb(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SXTH:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_sxth(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_UXTB:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_uxtb(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_UXTH:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_uxth(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_ADD: case OP_SUB: case OP_AND: case OP_OR: case OP_XOR: {
            uint8_t aop = n->op == OP_ADD ? ARM_OP_ADD : n->op == OP_SUB ? ARM_OP_SUB :
                          n->op == OP_AND ? ARM_OP_AND : n->op == OP_OR ? ARM_OP_ORR : ARM_OP_EOR;
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            t_alu(aop, ARM_R0, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_ADD_IMM:
            t_load_wire(core, ARM_R0, n->in0);
            t_add_imm(ARM_R0, ARM_R0, (int32_t)n->imm);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SUB_IMM:
            t_load_wire(core, ARM_R0, n->in0);
            t_add_imm(ARM_R0, ARM_R0, -(int32_t)n->imm);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_AND_IMM:
            t_load_wire(core, ARM_R0, n->in0);
            t_mov32(ARM_R12, (uint32_t)g_cf.consts[n->imm]);
            t_alu(ARM_OP_AND, ARM_R0, ARM_R0, ARM_R12);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_NEG:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_negs(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_ABS:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_cmp_imm(&s_b, ARM_R0, 0);
            thumb_it(&s_b, ARM_CC_LT, 8);
            thumb_negs(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_BITNOT:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_mvns(&s_b, ARM_R0, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_LNOT:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_cmp_imm(&s_b, ARM_R0, 0);
            t_cmp_result(ARM_CC_EQ);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_MUL:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_muls(&s_b, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SDIV: case OP_UDIV:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            if (n->op == OP_SDIV) thumb_sdiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            else                  thumb_udiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SMOD: case OP_UMOD:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_mov(&s_b, ARM_R2, ARM_R0);
            if (n->op == OP_SMOD) thumb_sdiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            else                  thumb_udiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            thumb_muls(&s_b, ARM_R0, ARM_R1); /* r0 = q*b */
            t_alu(ARM_OP_SUB, ARM_R0, ARM_R2, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SHL_IMM: case OP_LSR_IMM: case OP_ASR_IMM: {
            uint8_t cnt = (uint8_t)n->aux;
            t_load_wire(core, ARM_R0, n->in0);
            if (cnt == 0) {
                if (n->op == OP_ASR_IMM) thumb_asrs_imm(&s_b, ARM_R0, ARM_R0, 0);
            } else if (n->op == OP_SHL_IMM) thumb_lsls_imm(&s_b, ARM_R0, ARM_R0, cnt);
            else if (n->op == OP_LSR_IMM) thumb_lsrs_imm(&s_b, ARM_R0, ARM_R0, cnt);
            else thumb_asrs_imm(&s_b, ARM_R0, ARM_R0, cnt);
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_SHL: case OP_LSR: case OP_ASR:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            if (n->op == OP_SHL) thumb_lsls(&s_b, ARM_R0, ARM_R1);
            else if (n->op == OP_LSR) thumb_lsrs(&s_b, ARM_R0, ARM_R1);
            else thumb_asrs(&s_b, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_ADD_SHL:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_lsls_imm(&s_b, ARM_R1, ARM_R1, (uint8_t)n->aux);
            t_alu(ARM_OP_ADD, ARM_R0, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_ADD_ASR:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_asrs_imm(&s_b, ARM_R1, ARM_R1, (uint8_t)n->aux);
            t_alu(ARM_OP_ADD, ARM_R0, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_MADD:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            t_load_wire(core, ARM_R2, n->in2);
            thumb_mla(&s_b, ARM_R0, ARM_R0, ARM_R1, ARM_R2);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_MSUB:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            t_load_wire(core, ARM_R2, n->in2);
            thumb_muls(&s_b, ARM_R0, ARM_R1);
            t_alu(ARM_OP_SUB, ARM_R0, ARM_R2, ARM_R0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SMULH:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_smull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R2);
            break;
        case OP_MULHI32:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_umull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R2);
            break;
        case OP_POPCNT:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_lsrs_imm(&s_b, ARM_R1, ARM_R0, 1);
            t_mov32(ARM_R2, 0x55555555u);
            t_alu(ARM_OP_AND, ARM_R1, ARM_R1, ARM_R2);
            t_alu(ARM_OP_SUB, ARM_R0, ARM_R0, ARM_R1);
            thumb_lsrs_imm(&s_b, ARM_R1, ARM_R0, 2);
            t_mov32(ARM_R2, 0x33333333u);
            t_alu(ARM_OP_AND, ARM_R1, ARM_R1, ARM_R2);
            t_alu(ARM_OP_AND, ARM_R0, ARM_R0, ARM_R2);
            t_alu(ARM_OP_ADD, ARM_R0, ARM_R0, ARM_R1);
            thumb_lsrs_imm(&s_b, ARM_R1, ARM_R0, 4);
            t_alu(ARM_OP_ADD, ARM_R0, ARM_R0, ARM_R1);
            t_mov32(ARM_R2, 0x0F0F0F0Fu);
            t_alu(ARM_OP_AND, ARM_R0, ARM_R0, ARM_R2);
            t_mov32(ARM_R2, 0x01010101u);
            thumb_muls(&s_b, ARM_R0, ARM_R2);
            thumb_lsrs_imm(&s_b, ARM_R0, ARM_R0, 24);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_CTZ:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_rbit(&s_b, ARM_R1, ARM_R0);
            thumb_clz(&s_b, ARM_R0, ARM_R1);
            thumb_cmp_imm(&s_b, ARM_R1, 0);
            thumb_it(&s_b, ARM_CC_EQ, 8);
            arm32_emit16(&s_b, 0x2020u); /* movs r0, #64 */
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_CLZ:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_clz(&s_b, ARM_R0, ARM_R0);
            arm32_emit16(&s_b, 0x3020u); /* adds r0, #32 */
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_CMP:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_cmp_reg(&s_b, ARM_R0, ARM_R1);
            t_cmp_result(map_cc(n->aux));
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_CMP_IMM:
            t_load_wire(core, ARM_R0, n->in0);
            t_cmp_r0_imm((uint32_t)(int32_t)n->imm);
            t_cmp_result(map_cc(n->aux));
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_MUX:
            t_load_wire(core, ARM_R2, n->in2);
            t_load_wire(core, ARM_R0, n->in1);
            t_load_wire(core, ARM_R1, n->in0);
            thumb_cmp_imm(&s_b, ARM_R2, 0);
            thumb_it(&s_b, ARM_CC_NE, 8);
            thumb_mov(&s_b, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_MUX_CMP_IMM:
            t_load_wire(core, ARM_R2, n->in2);
            t_load_wire(core, ARM_R0, n->in1);
            t_load_wire(core, ARM_R1, n->in0);
            if (n->imm >= 0 && n->imm <= 255) thumb_cmp_imm(&s_b, ARM_R2, (uint8_t)n->imm);
            else { t_mov32(ARM_R12, (uint32_t)n->imm); thumb_alu_w(&s_b, ARM_OP_CMP, 0, ARM_R2, ARM_R12); }
            thumb_it(&s_b, map_cc(n->aux), 8);
            thumb_mov(&s_b, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_MUX_TST1:
            t_load_wire(core, ARM_R2, n->in2);
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            arm32_emit16(&s_b, 0x2101u); /* movs r1, #1 */
            thumb_ands(&s_b, ARM_R2, ARM_R1);
            thumb_cmp_imm(&s_b, ARM_R2, 0);
            {
                uint32_t skip = t_bcond_placeholder(ARM_CC_EQ);
                if (n->aux) thumb_adds_imm8(&s_b, ARM_R1, (uint8_t)n->aux);
                thumb_mov(&s_b, ARM_R0, ARM_R1);
                t_patch_short(skip, s_b.off);
            }
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_STACK_ADDR:
            t_add_imm(ARM_R0, ARM_R4, (int32_t)n->imm - (int32_t)s_frame);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_STR_ADDR:
            t_pc_addr(TFIX_ADDR_STR, (uint32_t)n->imm);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_GLOB_ADDR:
            t_pc_addr(TFIX_ADDR_GLOB, (uint32_t)n->imm);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1)
                cf_die(0, "ARM32 Thumb: external function addresses are not supported");
            t_pc_addr(TFIX_ADDR_CORE, (uint32_t)n->imm);
            thumb_adds_imm8(&s_b, ARM_R0, 1); /* tag Thumb state */
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            t_mem_addr(core, n);
            switch (mk) {
            case MEM_I8:  thumb_ldrsb_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U8:  thumb_ldrb_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I16: thumb_ldrsh_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U16: thumb_ldrh_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I32:
            case MEM_U32: thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0); break;
            default: cf_die(0, "ARM32 Thumb: 64-bit/floating memory loads are not supported yet");
            }
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            t_mem_addr(core, n);
            t_load_wire(core, ARM_R1, n->in2);
            switch (mk) {
            case MEM_I8: case MEM_U8:  thumb_strb_w(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I16: case MEM_U16: thumb_strh_w(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I32: case MEM_U32: thumb_str_w_signed(&s_b, ARM_R1, ARM_R0, 0); break;
            default: cf_die(0, "ARM32 Thumb: 64-bit/floating memory stores are not supported yet");
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            t_load_wire(core, ARM_R0, n->in0);
            if (n->in1 != 0xffffu) t_load_wire(core, ARM_R1, n->in1);
            t_mov32(ARM_R2, (uint32_t)n->imm);
            {
                uint32_t loop = s_b.off;
                if (n->in1 != 0xffffu) thumb_ldrb_imm(&s_b, ARM_R3, ARM_R1, 0);
                else arm32_emit16(&s_b, 0x2300u); /* movs r3, #0 */
                thumb_strb_imm(&s_b, ARM_R3, ARM_R0, 0);
                thumb_adds_imm8(&s_b, ARM_R0, 1);
                if (n->in1 != 0xffffu) thumb_adds_imm8(&s_b, ARM_R1, 1);
                thumb_subs_imm8(&s_b, ARM_R2, 1);
                {
                    int32_t d = (int32_t)loop - ((int32_t)s_b.off + 4);
                    arm32_emit16(&s_b, (uint16_t)(0xD100u | (((uint32_t)d >> 1) & 0xFFu)));
                }
            }
            break;
        case OP_ALLOCA:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0); /* low word of the size */
            thumb_adds_imm8(&s_b, ARM_R0, 7);
            t_mov32(ARM_R12, ~7u);
            t_alu(ARM_OP_AND, ARM_R0, ARM_R0, ARM_R12);
            thumb_mov(&s_b, ARM_R1, ARM_SP);
            thumb_subs_reg(&s_b, ARM_R1, ARM_R1, ARM_R0);
            thumb_mov(&s_b, ARM_SP, ARM_R1);
            thumb_mov(&s_b, ARM_R0, ARM_R1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_PEEK8:
        case OP_PEEK32:
            t_load_wire(core, ARM_R0, n->in0);
            if (n->op == OP_PEEK8) thumb_ldrb_w(&s_b, ARM_R0, ARM_R0, 0);
            else thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_POKE8:
        case OP_POKE32:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            if (n->op == OP_POKE8) thumb_strb_w(&s_b, ARM_R1, ARM_R0, 0);
            else thumb_str_w_signed(&s_b, ARM_R1, ARM_R0, 0);
            break;
        case OP_ARG:
            if (n->flags & FLAG_FLOAT)
                cf_die(0, "ARM32 Thumb: floating-point arguments are not supported yet");
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (TArg){ n->in0, (uint8_t)(n->imm == 8) };
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = t_flush_args(core);
            t_fix(TFIX_BL, s_b.off, (uint32_t)n->imm, 0);
            thumb_bl(&s_b, 0);
            if (arg_stk > 0u) t_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            if (n->op == OP_CORE_TAIL) t_epilogue();
            else t_store_call_result(core, n, i);
            break;
        }
        case OP_CALL_IND: {
            t_load_wire(core, ARM_R12, n->in0);
            uint32_t arg_stk = t_flush_args(core);
            thumb_blx(&s_b, ARM_R12);
            if (arg_stk > 0u) t_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            t_store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = t_flush_args(core);
            if (strcmp(fn, "putchar") == 0) {
                t_mov32(ARM_R1, 0x09000000u);
                thumb_strb_w(&s_b, ARM_R0, ARM_R1, 0);
                arm32_emit16(&s_b, 0x2000u); /* movs r0, #0 */
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                /* Thumb semihosting uses the SVC 0xAB magic. */
                arm32_emit16(&s_b, 0x2018u); /* movs r0, #0x18 */
                t_mov32(ARM_R1, 0x20026u);
                thumb_svc(&s_b, 0xAB);
                arm32_emit16(&s_b, 0xE7FEu); /* b . */
            } else {
                cf_die(0, "ARM32 Thumb: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) t_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_JMP:
            t_fix(TFIX_B32, s_b.off, (uint32_t)n->imm, 0);
            thumb_b_w(&s_b, 0);
            break;
        case OP_JMP_IND:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_bx(&s_b, ARM_R0);
            break;
        case OP_LABEL_ADDR:
            t_pc_addr(TFIX_LABEL, (uint32_t)n->imm);
            thumb_adds_imm8(&s_b, ARM_R0, 1);
            t_store_wire(core, i, ARM_R0);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            t_load_wire(core, ARM_R0, n->in0);
            if (min_v != 0) t_add_imm(ARM_R0, ARM_R0, (int32_t)(0 - min_v));
            if (cnt <= 255) thumb_cmp_imm(&s_b, ARM_R0, (uint8_t)cnt);
            else { t_mov32(ARM_R12, cnt); thumb_alu_w(&s_b, ARM_OP_CMP, 0, ARM_R0, ARM_R12); }
            t_fix(TFIX_BCOND, s_b.off, def, ARM_CC_CS);
            thumb_bcond_w(&s_b, ARM_CC_CS, 0);
            if (s_b.off & 2u) arm32_emit16(&s_b, 0xBF00u); /* 4-align the table */
            thumb_adr(&s_b, ARM_R2, 16); /* adr(4)+ldr(4)+adds(2)+adds(2)+bx(2)+nop(2) */
            arm32_emit16(&s_b, 0xF852u); /* ldr.w r1, [r2, r0, lsl #2] */
            arm32_emit16(&s_b, (uint16_t)((1u << 12) | (2u << 4) | ARM_R0));
            thumb_adds_reg(&s_b, ARM_R1, ARM_R1, ARM_R2);
            thumb_adds_imm8(&s_b, ARM_R1, 1);
            thumb_bx(&s_b, ARM_R1);
            arm32_emit16(&s_b, 0xBF00u);
            for (uint32_t k = 0; k < cnt; k++) {
                t_fix(TFIX_SWITCH, s_b.off, g_cf.switch_labels[entry_off + k], s_b.off);
                arm32_emit16(&s_b, 0);
                arm32_emit16(&s_b, 0);
            }
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            t_load_wire(core, ARM_R0, n->in0);
            thumb_cmp_imm(&s_b, ARM_R0, 0);
            t_fix(TFIX_BCOND, s_b.off, (uint32_t)n->imm,
                  n->op == OP_BRZ ? ARM_CC_EQ : ARM_CC_NE);
            thumb_bcond_w(&s_b, n->op == OP_BRZ ? ARM_CC_EQ : ARM_CC_NE, 0);
            break;
        case OP_BR_CMP:
            t_load_wire(core, ARM_R0, n->in0);
            t_load_wire(core, ARM_R1, n->in1);
            thumb_cmp_reg(&s_b, ARM_R0, ARM_R1);
            t_fix(TFIX_BCOND, s_b.off, (uint32_t)n->imm, map_cc(n->aux));
            thumb_bcond_w(&s_b, map_cc(n->aux), 0);
            break;
        case OP_BR_CMP_IMM:
            t_load_wire(core, ARM_R0, n->in0);
            t_mov32(ARM_R12, (uint32_t)(int32_t)(int16_t)n->next);
            thumb_alu_w(&s_b, ARM_OP_CMP, 0, ARM_R0, ARM_R12);
            t_fix(TFIX_BCOND, s_b.off, (uint32_t)n->imm, map_cc(n->aux));
            thumb_bcond_w(&s_b, map_cc(n->aux), 0);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->flags & FLAG_FLOAT)
                    cf_die(0, "ARM32 Thumb: floating point is not supported yet");
                if (n->imm == 8) {
                    t_load_wire(core, ARM_R0, n->in0);
                    thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R0, 4);
                    thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0);
                } else {
                    t_load_wire(core, ARM_R0, n->in0);
                }
            } else {
                arm32_emit16(&s_b, 0x2000u); /* movs r0, #0 */
            }
            t_epilogue();
            break;
        case OP_WFI:
            arm32_emit16(&s_b, 0xBF30u); /* wfi */
            break;
        case OP_POWEROFF:
            arm32_emit16(&s_b, 0x2018u);
            t_mov32(ARM_R1, 0x20026u);
            thumb_svc(&s_b, 0xAB);
            arm32_emit16(&s_b, 0xE7FEu);
            break;
        default:
            cf_die(0, "ARM32 Thumb: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve this core's label/table references. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        TFixup f = s_fix[fi];
        uint32_t word = 0;
        Arm32Buf one = {s_b.buf, f.off, s_b.cap, false};
        switch (f.kind) {
        case TFIX_B32:
            thumb_b_w(&one, (int32_t)(s_lbl[f.target] - (f.off + 4u)));
            break;
        case TFIX_BCOND:
            thumb_bcond_w(&one, (uint8_t)f.extra,
                          (int32_t)(s_lbl[f.target] - (f.off + 4u)));
            break;
        case TFIX_SWITCH:
            word = s_lbl[f.target] - f.extra;
            memcpy(s_b.buf + f.off, &word, 4);
            break;
        case TFIX_LABEL:
            word = s_lbl[f.target] - f.off;
            memcpy(s_b.buf + f.off, &word, 4);
            break;
        default:
            break;
        }
    }
}

void cf_bitstream_emit_arm32_thumb(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_b.measure = false;
    s_fix_cnt = 0;
    memset(s_lbl, 0, sizeof(s_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++)
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);

    g_cf.jit_len = s_b.off;
    uint32_t str_base = (g_cf.jit_len + 3u) & ~3u;
    uint32_t glob_base = (str_base + g_cf.str_used + 7u) & ~7u;   /* match the image: 64-bit globals are 8-byte aligned */

    for (uint32_t fi = 0; fi < s_fix_cnt; fi++) {
        TFixup f = s_fix[fi];
        uint32_t word = 0;
        Arm32Buf one = {s_b.buf, f.off, s_b.cap, false};
        if (f.kind == TFIX_BL) {
            thumb_bl(&one, (int32_t)(g_cf.cores[f.target].jit_offset - (f.off + 4u)));
        } else if (f.kind == TFIX_ADDR_STR || f.kind == TFIX_ADDR_GLOB ||
                   f.kind == TFIX_ADDR_CORE) {
            uint32_t target = f.kind == TFIX_ADDR_STR ? str_base + f.target
                             : f.kind == TFIX_ADDR_GLOB ? glob_base + f.target
                             : g_cf.cores[f.target].jit_offset;
            word = target - f.off;
            memcpy(s_b.buf + f.off, &word, 4);
        }
    }
}
