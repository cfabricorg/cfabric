/* ============================================================================
 * CFabric — ARM 32-bit Thumb-2 (T32) Bitstream Emitter (--density)
 *
 * Same netlist-to-slot lowering as bitstream_arm32.c, but every instruction is
 * emitted in Thumb state.  Whole-image Thumb keeps interworking trivial: all
 * cores are Thumb, so direct calls are plain BL and returns are `pop {..,pc}`
 * (the saved LR has bit 0 set).  Function and label addresses are tagged with
 * bit 0 so `bx`/`blx` stay in Thumb state.
 *
 * This milestone supports the full 32-bit subset: integers (including 64-bit),
 * floating point through the VFP, variadic definitions, and 32-bit atomics.
 * The VFP instructions share their encoding with A32, so the A32 encoders are
 * reused; only the halfword order differs (arm32_emit honours Arm32Buf.t32).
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
    uint8_t  fp;    /* passed in the VFP s0-s15 bank */
    uint8_t  f32;   /* single precision (one s register) */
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
static int       s_vfp_first;   /* callee-saved d-registers pushed */
static int       s_vfp_count;
static bool      s_va_home;     /* this core saved r0-r3 for va_list */
static uint32_t  s_va_base;     /* saved r0-r3 block, from r4 */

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

/* ---- VFP helpers --------------------------------------------------------- */

static void t_alu(uint8_t op, uint8_t rd, uint8_t rn, uint8_t rm);
static uint32_t t_bcond_placeholder(uint8_t cc);
static void t_patch_short(uint32_t at, uint32_t target);
static uint32_t t_b_placeholder(void);
static void t_patch_bw(uint32_t at, uint32_t target);
static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

/* VFP scratch registers: d0-d3 for doubles, s0/s2/s4/s6 (d0-d3 low halves)
 * for singles, so the same d index names both widths.  `r` is an s number for
 * singles and a d number for doubles.  The VFP encodings are identical in
 * A32 and T32 state, so the A32 encoders are used verbatim. */
static void vfp_ld_r(uint8_t r, uint16_t slot, bool f32) {
    int32_t disp = slot_disp(slot);
    if (disp >= -1020 && disp <= 1020) {
        arm32_vldr(&s_b, r, ARM_R4, disp, !f32);
    } else {
        t_mov32(ARM_R12, (uint32_t)disp);
        t_alu(ARM_OP_ADD, ARM_R12, ARM_R4, ARM_R12);
        arm32_vldr(&s_b, r, ARM_R12, 0, !f32);
    }
}
static void vfp_st_r(uint16_t slot, uint8_t r, bool f32) {
    int32_t disp = slot_disp(slot);
    if (disp >= -1020 && disp <= 1020) {
        arm32_vstr(&s_b, r, ARM_R4, disp, !f32);
    } else {
        t_mov32(ARM_R12, (uint32_t)disp);
        t_alu(ARM_OP_ADD, ARM_R12, ARM_R4, ARM_R12);
        arm32_vstr(&s_b, r, ARM_R12, 0, !f32);
    }
}
static void vfp_ld_local(uint8_t r, const FlopSlot *f, bool f32) {
    if (REG_IS_FP(f->phys)) {
        uint8_t sreg = REG_FP_NUM(f->phys);
        if (f32) { if (r != sreg) arm32_vmov_f(&s_b, r, sreg, false); }
        else { uint8_t d = (uint8_t)(sreg >> 1); if (r != d) arm32_vmov_f(&s_b, r, d, true); }
    } else vfp_ld_r(r, f->spill_idx, f32);
}
static void vfp_st_local(const FlopSlot *f, uint8_t r, bool f32) {
    if (REG_IS_FP(f->phys)) {
        uint8_t sreg = REG_FP_NUM(f->phys);
        if (f32) { if (r != sreg) arm32_vmov_f(&s_b, sreg, r, false); }
        else { uint8_t d = (uint8_t)(sreg >> 1); if (r != d) arm32_vmov_f(&s_b, d, r, true); }
    } else vfp_st_r(f->spill_idx, r, f32);
}
/* Wire-aware VFP access.  An FP wire can live in s16-s31: for a single that
 * is the s register itself, for a double the even register of the pair. */
static void vfp_ld_wire(const IPCore *core, uint8_t d, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) {
        uint8_t hs = f32 ? REG_FP_NUM(w->reg) : (uint8_t)(REG_FP_NUM(w->reg) >> 1);
        if (d != hs) arm32_vmov_f(&s_b, d, hs, !f32);
    } else {
        vfp_ld_r(d, expr_slot(core, id), f32);
    }
}
static void vfp_st_wire(const IPCore *core, uint16_t id, uint8_t d, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) {
        uint8_t hs = f32 ? REG_FP_NUM(w->reg) : (uint8_t)(REG_FP_NUM(w->reg) >> 1);
        if (d != hs) arm32_vmov_f(&s_b, hs, d, !f32);
    } else {
        vfp_st_r(expr_slot(core, id), d, f32);
    }
}
static void vfp_ld_r_wire(const IPCore *core, uint8_t r, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    if (REG_IS_FP(w->reg)) {
        uint8_t hs = f32 ? REG_FP_NUM(w->reg) : (uint8_t)(REG_FP_NUM(w->reg) >> 1);
        if (r != hs) arm32_vmov_f(&s_b, r, hs, !f32);
    } else {
        vfp_ld_r(r, expr_slot(core, id), f32);
    }
}

static uint8_t map_fcc(uint8_t cc) {
    switch (cc) {
        case CC_EQ: return ARM_CC_EQ;
        case CC_NE: return ARM_CC_NE;
        case CC_LT: return ARM_CC_MI;
        case CC_LE: return ARM_CC_LS;
        case CC_GT: return ARM_CC_GT;
        case CC_GE: return ARM_CC_GE;
        default:    return ARM_CC_EQ;
    }
}

/* ---- atomics (ARMv7 exclusive monitor) ------------------------------------ */

static void t_dmb(void) { arm32_emit16(&s_b, 0xF3BFu); arm32_emit16(&s_b, 0x8F5Bu); }
static void t_ldrex(uint8_t rt, uint8_t rn, uint32_t width) {
    arm32_emit16(&s_b, (uint16_t)((width == 4u ? 0xE850u : 0xE8D0u) | (rn & 0xFu)));
    arm32_emit16(&s_b, (uint16_t)(((uint32_t)rt << 12) |
                                 (width == 1u ? 0xF4Fu : width == 2u ? 0xF5Fu : 0xF00u)));
}
static void t_strex(uint8_t rd, uint8_t rt, uint8_t rn, uint32_t width) {
    arm32_emit16(&s_b, (uint16_t)((width == 4u ? 0xE840u : 0xE8C0u) | (rn & 0xFu)));
    if (width == 4u)
        arm32_emit16(&s_b, (uint16_t)(((uint32_t)rt << 12) | ((uint32_t)rd << 8)));
    else
        /* STREXB/STREXH put the status register in the low nibble. */
        arm32_emit16(&s_b, (uint16_t)(((uint32_t)rt << 12) | 0xF00u |
                                     (width == 1u ? 0x40u : 0x50u) | (rd & 0xFu)));
}

/* One atomic operation using the ARMv7 exclusive monitor.  in0 = address;
 * LD/ST/ADD/RMW use in0/in1, CAS uses in0 = address, in1 = expected-value
 * pointer, in2 = desired.  imm = memory order plus the RMW operation. */
static void thumb_atomic(const IPCore *core, const Node *n) {
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(MEM_AUX_KIND(n->aux));
    if (width != 1u && width != 2u && width != 4u)
        cf_die(0, "ARM32 Thumb: only 1-, 2- and 4-byte atomic objects are supported");
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    t_load_wire(core, ARM_R0, n->in0);

    if (n->op == OP_ATOMIC_LD) {
        if (width == 1u) thumb_ldrb_w(&s_b, ARM_R1, ARM_R0, 0);
        else if (width == 2u) thumb_ldrh_w(&s_b, ARM_R1, ARM_R0, 0);
        else thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R0, 0);
        if (acquire) t_dmb();
        t_store_wire(core, nid, ARM_R1);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        t_load_wire(core, ARM_R1, n->in1);
        if (release) t_dmb();
        if (width == 1u) thumb_strb_w(&s_b, ARM_R1, ARM_R0, 0);
        else if (width == 2u) thumb_strh_w(&s_b, ARM_R1, ARM_R0, 0);
        else thumb_str_w_signed(&s_b, ARM_R1, ARM_R0, 0);
        return;
    }
    if (n->op == OP_ATOMIC_CAS) {
        t_load_wire(core, ARM_R1, n->in1);   /* expected pointer */
        t_load_wire(core, ARM_R2, n->in2);   /* desired */
        if (width == 1u) thumb_ldrb_w(&s_b, ARM_R3, ARM_R1, 0);
        else if (width == 2u) thumb_ldrh_w(&s_b, ARM_R3, ARM_R1, 0);
        else thumb_ldr_w_signed(&s_b, ARM_R3, ARM_R1, 0);
        uint32_t retry = s_b.off;
        t_ldrex(ARM_R12, ARM_R0, width);
        /* r12 is a high register: the 16-bit CMP only reaches r0-r7. */
        t_alu(ARM_OP_CMP, 0, ARM_R12, ARM_R3);
        uint32_t fail = t_bcond_placeholder(ARM_CC_NE);
        t_strex(ARM_R1, ARM_R2, ARM_R0, width);
        thumb_cmp_imm(&s_b, ARM_R1, 0);
        uint32_t again = t_bcond_placeholder(ARM_CC_NE);
        t_patch_short(again, retry);
        arm32_emit16(&s_b, 0x2001u); /* movs r0, #1 */
        uint32_t done = t_b_placeholder();
        t_patch_short(fail, s_b.off);
        t_strex(ARM_R1, ARM_R12, ARM_R0, width);  /* clear reservation */
        t_load_wire(core, ARM_R1, n->in1);
        if (width == 1u) thumb_strb_w(&s_b, ARM_R12, ARM_R1, 0);
        else if (width == 2u) thumb_strh_w(&s_b, ARM_R12, ARM_R1, 0);
        else thumb_str_w_signed(&s_b, ARM_R12, ARM_R1, 0);
        arm32_emit16(&s_b, 0x2000u); /* movs r0, #0 */
        t_patch_bw(done, s_b.off);
        t_store_wire(core, nid, ARM_R0);
        return;
    }

    /* ADD / RMW: retry loop returning the old value. */
    t_load_wire(core, ARM_R1, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_b.off;
    t_ldrex(ARM_R12, ARM_R0, width);
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD:
        t_alu(ARM_OP_ADD, ARM_R3, ARM_R12, ARM_R1); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB:
        t_alu(ARM_OP_SUB, ARM_R3, ARM_R12, ARM_R1); break;
    case ATOMIC_RMW_AND:
        t_alu(ARM_OP_AND, ARM_R3, ARM_R12, ARM_R1); break;
    case ATOMIC_RMW_OR:
        t_alu(ARM_OP_ORR, ARM_R3, ARM_R12, ARM_R1); break;
    case ATOMIC_RMW_XOR:
        t_alu(ARM_OP_EOR, ARM_R3, ARM_R12, ARM_R1); break;
    case ATOMIC_RMW_EXCHANGE:
        thumb_mov(&s_b, ARM_R3, ARM_R1); break;
    default:
        cf_die(0, "ARM32 Thumb: unsupported atomic RMW operation %u", rmw);
    }
    t_strex(ARM_R2, ARM_R3, ARM_R0, width);
    thumb_cmp_imm(&s_b, ARM_R2, 0);
    uint32_t again = t_bcond_placeholder(ARM_CC_NE);
    t_patch_short(again, retry);
    if (order == ATOMIC_SEQ_CST) t_dmb();
    t_store_wire(core, nid, ARM_R12);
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

/* Unconditional wide branch with a patchable displacement. */
static uint32_t t_b_placeholder(void) {
    uint32_t at = s_b.off;
    thumb_b_w(&s_b, 0);
    return at;
}

static void t_patch_bw(uint32_t at, uint32_t target) {
    Arm32Buf one = { s_b.buf, at, s_b.cap, false, s_b.t32 };
    thumb_b_w(&one, (int32_t)(target - (at + 4u)));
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
    if (s_vfp_count) arm32_vpop(&s_b, (uint8_t)s_vfp_first, (uint8_t)s_vfp_count);
    /* A variadic core pushed r0-r3 below the callee-saved registers: pop into
     * lr, drop the save block and return through bx.  The 16-bit POP cannot
     * encode lr, so the wide form is used there. */
    uint32_t pop_mask = (s_push_mask & ~(1u << ARM_LR)) | (1u << (s_va_home ? ARM_LR : ARM_PC));
    if (s_va_home) thumb_pop_w(&s_b, pop_mask);
    else           thumb_pop(&s_b, pop_mask);
    if (s_va_home) {
        t_add_imm(ARM_SP, ARM_SP, 16);
        thumb_bx(&s_b, ARM_LR);
    }
}

static uint32_t t_flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t to_stack[MAX_CALL_ARGS], to_fp[MAX_CALL_ARGS];
    uint8_t regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0, fp_sreg = 0;

    /* Floating-point arguments use the independent s0-s15 VFP bank; core
     * arguments fill r0-r3 and then the stack, in order. */
    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        to_fp[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        if (s_args[k].fp) {
            uint32_t need = s_args[k].f32 ? 1u : 2u;
            if (!s_args[k].f32 && (fp_sreg & 1u)) fp_sreg++;
            if (fp_sreg + need > 16u)
                cf_die(0, "ARM32 Thumb: floating-point arguments beyond s0-s15 are not supported yet");
            to_fp[k] = 1;
            regno[k] = (uint8_t)fp_sreg;
            fp_sreg += need;
            continue;
        }
        uint32_t need = s_args[k].wide ? 2u : 1u;
        if (s_args[k].wide && (reg & 1u)) reg++;
        if (reg + need <= 4u) {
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
        if (to_fp[k]) {
            vfp_ld_r_wire(core, regno[k], s_args[k].wire, s_args[k].f32 != 0);
        } else if (!to_stack[k]) {
            if (s_args[k].wide) {
                t_load_wire(core, regno[k], s_args[k].wire);
                thumb_ldr_w_signed(&s_b, (uint8_t)(regno[k] + 1u), regno[k], 4);
                thumb_ldr_w_signed(&s_b, regno[k], regno[k], 0);
            } else {
                t_load_wire(core, regno[k], s_args[k].wire);
            }
        }
    }
    s_argc = 0;
    return total;
}

static void t_store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if (n->flags & FLAG_FLOAT) {
        vfp_st_wire(core, nid, 0, node_f32(n));
        return;
    }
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
    if (CF_DEBUG) cf_debug_core(core);
    s_argc = 0;
    s_va_home = core->uses_va_start != 0;
    s_va_base = 0;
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
    uint32_t push_words = (uint32_t)__builtin_popcount(s_push_mask);
    int d_first = 99, d_last = -1;
    for (uint32_t r = 16; r < 32; r++)
        if (core->used_callee_fp_mask & (1u << r)) {
            if ((int)(r / 2u) < d_first) d_first = (int)(r / 2u);
            if ((int)(r / 2u) > d_last)  d_last  = (int)(r / 2u);
        }
    s_vfp_first = d_first == 99 ? 0 : d_first;
    s_vfp_count = d_last >= d_first ? d_last - d_first + 1 : 0;
    s_arg_base = 4u * push_words + 8u * (uint32_t)s_vfp_count;
    /* The 16-bit PUSH cannot save r12, so pad the frame instead to keep sp
     * 8-byte aligned at calls when the saved words are odd in number. */
    uint32_t frame_pad = ((push_words + 2u * (uint32_t)s_vfp_count) & 1u) ? 4u : 0u;
    /* Variadic: save r0-r3 contiguously with the caller's stack arguments,
     * which is exactly the area AAPCS32 va_list walks. */
    if (s_va_home) {
        s_va_base = s_arg_base;
        s_arg_base += 16u;
        thumb_push(&s_b, 0xFu);
    }
    thumb_push(&s_b, s_push_mask);
    if (s_vfp_count) arm32_vpush(&s_b, (uint8_t)s_vfp_first, (uint8_t)s_vfp_count);
    thumb_mov(&s_b, ARM_R4, ARM_SP);
    t_add_imm(ARM_SP, ARM_SP, -(int32_t)(s_frame + frame_pad));

    {
        uint32_t reg = 0, stack_off = 0, fp_sreg = 0;
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (ty_is_float(pty) && core->is_variadic) {
                /* AAPCS32 variadic: every argument arrives in the core bank,
                 * so a double is an even-aligned register pair or an 8-byte
                 * stack slot and a float one word. */
                bool f32 = ty_is_f32(pty);
                uint32_t need = f32 ? 1u : 2u;
                if (need == 2u && (reg & 1u)) reg++;
                if (reg + need <= 4u) {
                    if (f32) arm32_vmov_core_to_fp(&s_b, 0, (uint8_t)reg, false);
                    else     arm32_vmov_core_to_d(&s_b, 0, (uint8_t)reg, (uint8_t)(reg + 1u));
                    reg += need;
                } else {
                    reg = 4;
                    if (need == 2u && (stack_off & 4u)) stack_off += 4u;
                    t_add_imm(ARM_R0, ARM_R4, (int32_t)(s_arg_base + stack_off));
                    thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0);
                    if (f32) {
                        arm32_vmov_core_to_fp(&s_b, 0, ARM_R0, false);
                    } else {
                        t_add_imm(ARM_R1, ARM_R4, (int32_t)(s_arg_base + 4u + stack_off));
                        thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R1, 0);
                        arm32_vmov_core_to_d(&s_b, 0, ARM_R0, ARM_R1);
                    }
                    stack_off += need * 4u;
                }
                vfp_st_local(&core->slots[p], 0, f32);
                continue;
            }
            if (ty_is_float(pty)) {
                /* AAPCS32: floating-point parameters use the independent
                 * s0-s15 VFP bank; a double needs an even-aligned pair. */
                bool f32 = ty_is_f32(pty);
                uint32_t need = f32 ? 1u : 2u;
                if (!f32 && (fp_sreg & 1u)) fp_sreg++;
                if (fp_sreg + need > 16u)
                    cf_die(0, "ARM32 Thumb: floating-point parameters beyond s0-s15 are not supported yet");
                vfp_st_local(&core->slots[p], (uint8_t)fp_sreg, f32);
                fp_sreg += need;
                continue;
            }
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
        if (CF_DEBUG) cf_debug_pc(s_b.off, CF_DEBUG->nodes[i]);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                bool f32 = node_f32(n);
                t_mov32(ARM_R0, (uint32_t)bits);
                if (f32) {
                    arm32_vmov_core_to_fp(&s_b, 0, ARM_R0, false);
                } else {
                    t_mov32(ARM_R1, (uint32_t)(bits >> 32));
                    arm32_vmov_core_to_d(&s_b, 0, ARM_R0, ARM_R1);
                }
                vfp_st_wire(core, i, 0, f32);
            } else {
                t_mov32(ARM_R0, (uint32_t)g_cf.consts[n->imm]);
                t_store_wire(core, i, ARM_R0);
            }
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                vfp_ld_local(0, &core->slots[n->imm], f32);
                vfp_st_wire(core, i, 0, f32);
            } else {
                t_load_local(ARM_R0, &core->slots[n->imm]);
                t_store_wire(core, i, ARM_R0);
            }
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                vfp_ld_wire(core, 0, n->in0, f32);
                vfp_st_local(&core->slots[n->imm], 0, f32);
            } else {
                t_load_wire(core, ARM_R0, n->in0);
                t_store_local(&core->slots[n->imm], ARM_R0);
            }
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
            if ((n->flags & FLAG_FLOAT) && n->op == OP_COPY) {
                bool f32 = node_f32(n);
                vfp_ld_wire(core, 0, n->in0, f32);
                vfp_st_wire(core, i, 0, f32);
            } else {
                t_load_wire(core, ARM_R0, n->in0);
                t_store_wire(core, i, ARM_R0);
            }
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
        case OP_FADD:
        case OP_FSUB:
        case OP_FMUL:
        case OP_FDIV: {
            bool f32 = node_f32(n);
            uint8_t opc = n->op == OP_FMUL ? 2u : (n->op == OP_FDIV ? 8u : 3u);
            vfp_ld_wire(core, 0, n->in0, f32);
            vfp_ld_wire(core, 1, n->in1, f32);
            arm32_vfp_arith(&s_b, opc, 0, 0, 1, !f32, n->op == OP_FSUB);
            vfp_st_wire(core, i, 0, f32);
            break;
        }
        case OP_FNEG:
            vfp_ld_wire(core, 0, n->in0, node_f32(n));
            arm32_vneg(&s_b, 0, 0, !node_f32(n));
            vfp_st_wire(core, i, 0, node_f32(n));
            break;
        case OP_FABS:
            vfp_ld_wire(core, 0, n->in0, node_f32(n));
            arm32_vabs(&s_b, 0, 0, !node_f32(n));
            vfp_st_wire(core, i, 0, node_f32(n));
            break;
        case OP_FSQRT:
            vfp_ld_wire(core, 0, n->in0, node_f32(n));
            arm32_vsqrt(&s_b, 0, 0, !node_f32(n));
            vfp_st_wire(core, i, 0, node_f32(n));
            break;
        case OP_FFLOOR: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            arm32_vcvt_fp_int(&s_b, 0, 0, !f32, true, true);   /* s0 = (int)x  */
            arm32_vcvt_fp_int(&s_b, 1, 0, !f32, true, false);  /* d1 = (float)s0 */
            arm32_vcmp(&s_b, 1, 0, !f32);
            arm32_vmrs_apsr(&s_b);
            uint32_t skip = t_bcond_placeholder(ARM_CC_LE);
            if (f32) {
                t_mov32(ARM_R0, 0x3F800000u);
                arm32_vmov_core_to_fp(&s_b, 4, ARM_R0, false);       /* s4 = 1.0f */
                arm32_vfp_arith(&s_b, 3, 1, 1, 4, false, true);      /* d1 -= d2 */
            } else {
                t_mov32(ARM_R0, 0);
                t_mov32(ARM_R1, 0x3FF00000u);
                arm32_vmov_core_to_d(&s_b, 2, ARM_R0, ARM_R1);       /* d2 = 1.0 */
                arm32_vfp_arith(&s_b, 3, 1, 1, 2, true, true);
            }
            t_patch_short(skip, s_b.off);
            vfp_st_wire(core, i, 1, f32);
            break;
        }
        case OP_FMIN:
        case OP_FMAX: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            vfp_ld_wire(core, 1, n->in1, f32);
            arm32_vcmp(&s_b, 0, 1, !f32);
            arm32_vmrs_apsr(&s_b);
            uint32_t at = t_bcond_placeholder(n->op == OP_FMIN ? ARM_CC_GE : ARM_CC_LE);
            vfp_st_wire(core, i, 0, f32);
            uint32_t at2 = t_b_placeholder();
            t_patch_short(at, s_b.off);
            vfp_st_wire(core, i, 1, f32);
            t_patch_bw(at2, s_b.off);
            break;
        }
        case OP_DSP_FMADD:
        case OP_DSP_FMSUB: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in2, f32);
            vfp_ld_wire(core, 1, n->in0, f32);
            vfp_ld_wire(core, 2, n->in1, f32);
            arm32_vfp_arith(&s_b, 2, 1, 1, 2, !f32, false);          /* d1 = a*b */
            arm32_vfp_arith(&s_b, 3, 0, 0, 1, !f32, n->op == OP_DSP_FMSUB);
            vfp_st_wire(core, i, 0, f32);
            break;
        }
        case OP_FCMP: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            vfp_ld_wire(core, 1, n->in1, f32);
            arm32_vcmp(&s_b, 0, 1, !f32);
            arm32_vmrs_apsr(&s_b);
            /* 32-bit MOV keeps the comparison flags; the 16-bit MOVS would
             * overwrite them before the IT block tests the condition. */
            arm32_emit16(&s_b, 0xF04Fu);
            arm32_emit16(&s_b, 0x0000u); /* mov.w r0, #0 */
            thumb_it(&s_b, map_fcc(n->aux), 8);
            arm32_emit16(&s_b, 0x2001u); /* movs r0, #1 */
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_BR_FCMP: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            vfp_ld_wire(core, 1, n->in1, f32);
            arm32_vcmp(&s_b, 0, 1, !f32);
            arm32_vmrs_apsr(&s_b);
            t_fix(TFIX_BCOND, s_b.off, (uint32_t)n->imm, map_fcc(n->aux));
            thumb_bcond_w(&s_b, map_fcc(n->aux), 0);
            break;
        }
        case OP_ITOF:
        case OP_UTOF: {
            bool f32 = node_f32(n);
            t_load_wire(core, ARM_R0, n->in0);
            arm32_vmov_core_to_fp(&s_b, 0, ARM_R0, false);
            arm32_vcvt_fp_int(&s_b, 0, 0, !f32, n->op == OP_ITOF, false);
            vfp_st_wire(core, i, 0, f32);
            break;
        }
        case OP_FTOI:
        case OP_FTOU: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            arm32_vcvt_fp_int(&s_b, 0, 0, !f32, n->op == OP_FTOI, true);
            arm32_vmov_fp_to_core(&s_b, ARM_R0, 0, false);
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_F32_TO_F64:
            vfp_ld_wire(core, 0, n->in0, true);
            arm32_vcvt_f64_f32(&s_b, 0, 0);
            vfp_st_wire(core, i, 0, false);
            break;
        case OP_F64_TO_F32:
            vfp_ld_wire(core, 0, n->in0, false);
            arm32_vcvt_f32_f64(&s_b, 0, 0);
            vfp_st_wire(core, i, 0, true);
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
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                t_load_wire(core, ARM_R2, n->in2);
                thumb_cmp_imm(&s_b, ARM_R2, 0);
                vfp_ld_wire(core, 0, n->in1, f32);
                vfp_ld_wire(core, 1, n->in0, f32);
                uint32_t at = t_bcond_placeholder(ARM_CC_EQ);
                vfp_st_wire(core, i, 1, f32);
                uint32_t at2 = t_b_placeholder();
                t_patch_short(at, s_b.off);
                vfp_st_wire(core, i, 0, f32);
                t_patch_bw(at2, s_b.off);
                break;
            }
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
        case OP_VA_BASE:
            /* The saved r0-r3 block sits contiguously with the caller's
             * stack arguments, so one base covers both. */
            if (n->aux != VA_STACK)
                cf_die(0, "ARM32 Thumb: only the stack va_list area is supported");
            t_add_imm(ARM_R0, ARM_R4, (int32_t)(s_va_base + (uint32_t)n->imm));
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
            if (mk == MEM_F32) {
                arm32_vldr(&s_b, 0, ARM_R0, 0, false);
                vfp_st_wire(core, i, 0, true);
                break;
            }
            if (mk == MEM_F64) {
                arm32_vldr(&s_b, 0, ARM_R0, 0, true);
                vfp_st_wire(core, i, 0, false);
                break;
            }
            switch (mk) {
            case MEM_I8:  thumb_ldrsb_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U8:  thumb_ldrb_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I16: thumb_ldrsh_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U16: thumb_ldrh_w(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I32:
            case MEM_U32: thumb_ldr_w_signed(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I64: {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                uint16_t dslot = expr_slot(core, i);
                thumb_ldr_w_signed(&s_b, ARM_R1, ARM_R0, 0);
                thumb_ldr_w_signed(&s_b, ARM_R2, ARM_R0, 4);
                t_add_imm(ARM_R3, ARM_R4, slot_disp(dslot));
                thumb_str_w_signed(&s_b, ARM_R1, ARM_R3, 0);
                thumb_str_w_signed(&s_b, ARM_R2, ARM_R3, 4);
                t_add_imm(ARM_R0, ARM_R4, slot_disp(dslot));
                break;
            }
            default: cf_die(0, "ARM32 Thumb: unsupported memory load kind %u", mk);
            }
            t_store_wire(core, i, ARM_R0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            t_mem_addr(core, n);
            if (mk == MEM_F32) {
                vfp_ld_wire(core, 0, n->in2, true);
                arm32_vstr(&s_b, 0, ARM_R0, 0, false);
                break;
            }
            if (mk == MEM_F64) {
                vfp_ld_wire(core, 0, n->in2, false);
                arm32_vstr(&s_b, 0, ARM_R0, 0, true);
                break;
            }
            t_load_wire(core, ARM_R1, n->in2);
            switch (mk) {
            case MEM_I8: case MEM_U8:  thumb_strb_w(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I16: case MEM_U16: thumb_strh_w(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I32: case MEM_U32: thumb_str_w_signed(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I64: {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object. */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    uint32_t lo = (uint32_t)bits, hi = (uint32_t)(bits >> 32);
                    t_mov32(ARM_R2, cf_target_big_endian() ? hi : lo);
                    t_mov32(ARM_R3, cf_target_big_endian() ? lo : hi);
                } else {
                    thumb_ldr_w_signed(&s_b, ARM_R2, ARM_R1, 0);
                    thumb_ldr_w_signed(&s_b, ARM_R3, ARM_R1, 4);
                }
                thumb_str_w_signed(&s_b, ARM_R2, ARM_R0, 0);
                thumb_str_w_signed(&s_b, ARM_R3, ARM_R0, 4);
                break;
            }
            default: cf_die(0, "ARM32 Thumb: unsupported memory store kind %u", mk);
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
            if ((n->flags & FLAG_FLOAT) && n->next != 0xFFFFu)
                cf_die(0, "ARM32 Thumb: variadic floating-point arguments are not supported yet");
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (TArg){ n->in0, (uint8_t)(n->imm == 8),
                                           (uint8_t)((n->flags & FLAG_FLOAT) != 0),
                                           (uint8_t)((n->flags & FLAG_F32) != 0) };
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
        case OP_ATOMIC_FENCE:
            t_dmb();
            break;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            thumb_atomic(core, n);
            break;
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
                if (n->flags & FLAG_FLOAT) {
                    vfp_ld_wire(core, 0, n->in0, node_f32(n));
                } else if (n->imm == 8) {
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
        Arm32Buf one = {s_b.buf, f.off, s_b.cap, false, s_b.t32};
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
    s_b.t32 = true;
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
        Arm32Buf one = {s_b.buf, f.off, s_b.cap, false, s_b.t32};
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
