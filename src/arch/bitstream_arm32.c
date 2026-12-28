/* ============================================================================
 * CFabric — ARM 32-bit (AArch32, ARMv7-A) A32 Bitstream Emitter
 *
 * Calling convention: AAPCS32 (r0-r3 arguments, r0 result, r4-r11 callee
 * saved, sp 8-byte aligned at public interfaces).
 *
 * Frame layout (after `push {r4, lr}; mov r4, sp`):
 *   +8 + 4*k(r4)  : incoming stack argument k (arguments 4 and up)
 *   +4(r4)        : return address
 *    0(r4)        : saved caller r4
 *   -4*(slot+1)(r4) : 32-bit spilled local / expression slot
 *   -frame_bytes .. -4*(slots+1) : OP_ALLOC_STACK / OP_STACK_ADDR local memory
 *
 * This first milestone lowers the integer C subset. FP/SIMD, atomics,
 * inline asm and dynamic stack allocation reject loudly until their
 * milestones land.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "policy.h"
#include "object.h"
#include "arm32_enc.h"

#include <string.h>
#include <stdlib.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint32_t extra;
    uint8_t  kind;
} Arm32Fixup;

enum {
    AFIX_BRANCH = CF_ARM32_FIX_BRANCH,   /* B/Bcc within a core; target is a label id */
    AFIX_CORE_CALL = CF_ARM32_FIX_CORE_CALL, /* BL to a core; target is a core id */
    AFIX_STR = CF_ARM32_FIX_STR,         /* literal holds a delta to the string pool */
    AFIX_GLOB = CF_ARM32_FIX_GLOB,       /* literal holds a delta to the global data arena */
    AFIX_CORE_ADDR = CF_ARM32_FIX_CORE_ADDR, /* literal holds a delta to a core's code */
    AFIX_LABEL_ADDR = CF_ARM32_FIX_LABEL_ADDR, /* literal holds a delta to a code label (per core) */
    AFIX_SWITCH_ENTRY = CF_ARM32_FIX_SWITCH_ENTRY, /* jump-table word: label - extra (table base) */
    /* Object mode: a MOVW/MOVT pair at off/off+4 relocated by the linker. */
    AFIX_OBJ_STR = CF_ARM32_FIX_OBJ_STR,
    AFIX_OBJ_GLOB = CF_ARM32_FIX_OBJ_GLOB,
    AFIX_OBJ_CORE = CF_ARM32_FIX_OBJ_CORE,
    AFIX_OBJ_EXTERN = CF_ARM32_FIX_OBJ_EXTERN,
    AFIX_EXTERN_CALL = CF_ARM32_FIX_EXTERN_CALL,
    AFIX_OBJ_TLS = CF_ARM32_FIX_OBJ_TLS
};

static bool arm_object_mode(void) {
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
}

typedef struct {
    uint16_t wire;
    uint8_t  wide;   /* 64-bit integer: two machine words */
    uint8_t  fp;     /* floating point */
    uint8_t  f32;    /* single precision (fp only) */
} Arm32Arg;

static Arm32Buf  s_b;
static uint32_t  s_lbl[MAX_LABELS];
static uint32_t  s_all_lbl[MAX_LABELS];
static Arm32Fixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static Arm32Arg  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static uint32_t  s_saved_mask;    /* callee-saved registers pushed above r4 */
static int       s_saved_count;
static uint32_t  s_arg_base = 8;  /* first incoming stack argument, from r4 */
static uint32_t  s_va_base;       /* saved r0-r3 block, from r4 (variadic cores) */
static bool      s_va_home;       /* this core saved r0-r3 */
static int       s_vfp_first = 0;  /* callee-saved d-registers pushed */
static int       s_vfp_count = 0;
static uint32_t  s_max_slots;     /* frame slots reserved (CF_PNR_CHECK guard) */
static uint32_t  s_dbg_node;

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "ARM32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Arm32Fixup){off, target, 0, kind};
}

static void add_fixup_extra(uint8_t kind, uint32_t off, uint32_t target, uint32_t extra) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "ARM32 fixup table overflow");
    s_fix[s_fix_cnt++] = (Arm32Fixup){off, target, extra, kind};
}

static int32_t slot_disp(uint16_t slot) {
    /* One 8-byte slot per spilled wire: a double needs a full 8-byte home and
     * integer slots simply waste the upper half (same model as x86-64). */
    return -(int32_t)(slot + 1u) * 8;
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

/* ---- small emission helpers ---------------------------------------------- */

static void emit_mov32(uint8_t rd, uint32_t value) {
    arm32_mov32(&s_b, rd, value);
}

static bool enc_ok(uint32_t v) { uint32_t t; return arm32_enc_imm(v, &t); }

static void emit_add_imm(uint8_t rd, uint8_t rn, int32_t imm) {
    if (imm == 0) {
        if (rd != rn) arm32_mov_reg(&s_b, rd, rn);
        return;
    }
    if (enc_ok((uint32_t)imm)) {
        arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, rn, rd, (uint32_t)imm);
        return;
    }
    if (imm < 0 && enc_ok((uint32_t)(-imm))) {
        arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, false, rn, rd, (uint32_t)(-imm));
        return;
    }
    emit_mov32(ARM_R12, (uint32_t)imm);
    arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, rn, rd, ARM_R12, ARM_SH_LSL, 0);
}

static void load_slot(uint8_t rd, uint16_t slot) {
    if (cf_safe_getenv("CF_PNR_CHECK") && slot >= s_max_slots)
        cf_die(0, "ARM32: load from slot %u but only %u are reserved (node %u op %u)", (unsigned)slot, (unsigned)s_max_slots, (unsigned)s_dbg_node, (unsigned)g_cf.nodes[s_dbg_node].op);
    int32_t d = slot_disp(slot);
    if (d >= -4095 && d <= 4095) {
        arm32_ldr_imm(&s_b, rd, ARM_R4, d);
    } else {
        emit_mov32(ARM_R12, (uint32_t)d);
        arm32_ldr_reg(&s_b, rd, ARM_R4, ARM_R12, 0);
    }
}

static void store_slot(uint16_t slot, uint8_t rd) {
    if (cf_safe_getenv("CF_PNR_CHECK") && slot >= s_max_slots)
        cf_die(0, "ARM32: store to slot %u but only %u are reserved (node %u op %u)", (unsigned)slot, (unsigned)s_max_slots, (unsigned)s_dbg_node, (unsigned)g_cf.nodes[s_dbg_node].op);
    int32_t d = slot_disp(slot);
    if (d >= -4095 && d <= 4095) {
        arm32_str_imm(&s_b, rd, ARM_R4, d);
    } else {
        emit_mov32(ARM_R12, (uint32_t)d);
        arm32_str_reg(&s_b, rd, ARM_R4, ARM_R12, 0);
    }
}

/* A wire (or Flip-Flop) either lives in a callee-saved register chosen by PnR
 * or in a frame slot; these helpers hide the difference. */
static bool reg_home(uint8_t r) { return r < 32u; }

static void load_wire(const IPCore *core, uint8_t rd, uint16_t id) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rd) arm32_mov_reg(&s_b, rd, w->reg); }
    else load_slot(rd, expr_slot(core, id));
}
static void store_wire(const IPCore *core, uint16_t id, uint8_t rs) {
    const Node *w = &g_cf.nodes[id];
    if (reg_home(w->reg)) { if (w->reg != rs) arm32_mov_reg(&s_b, w->reg, rs); }
    else store_slot(expr_slot(core, id), rs);
}
static void load_local(uint8_t rd, const FlopSlot *f) {
    if (reg_home(f->phys)) { if (f->phys != rd) arm32_mov_reg(&s_b, rd, f->phys); }
    else load_slot(rd, f->spill_idx);
}
static void store_local(const FlopSlot *f, uint8_t rs) {
    if (reg_home(f->phys)) { if (f->phys != rs) arm32_mov_reg(&s_b, f->phys, rs); }
    else store_slot(f->spill_idx, rs);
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

/* Materialise a code-relative address into r0 using an inline literal:
 *   A:     ldr r0, [pc, #4]     ; loads the word at A+12
 *   A+4:   add r0, pc, r0      ; pc is A+12 -> r0 = delta + A+12 = target
 *   A+8:   b   A+16
 *   A+12:  .word delta         ; patched: target - (A+12)
 * The delta is independent of where the image is loaded. */
static void emit_pc_addr(uint8_t kind, uint32_t target) {
    if (arm_object_mode()) {
        /* The linker owns section placement: load an absolute address from an
         * inline literal that carries an R_ARM_ABS32 relocation.
         *   A:    ldr r0, [pc, #0]   ; word at A+8
         *   A+4:  b   A+12
         *   A+8:  .word addr
         */
        uint8_t obj_kind;
        switch (kind) {
        case AFIX_STR:  obj_kind = AFIX_OBJ_STR; break;
        case AFIX_GLOB: obj_kind = AFIX_OBJ_GLOB; break;
        default:        obj_kind = AFIX_OBJ_CORE; break;
        }
        arm32_ldr_literal(&s_b, ARM_R0, 0);
        arm32_b(&s_b, 8);
        add_fixup(obj_kind, s_b.off, target);
        arm32_emit(&s_b, 0);
        return;
    }
    arm32_ldr_literal(&s_b, ARM_R0, 4);
    arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_PC, ARM_R0, ARM_R0, ARM_SH_LSL, 0);
    arm32_b(&s_b, 8);
    add_fixup(kind, s_b.off, target);
    arm32_emit(&s_b, 0);
}

/* Conditional branch to an already-known code offset. */
static void bcond_to(uint8_t cc, uint32_t target) {
    int32_t disp = (int32_t)target - ((int32_t)s_b.off + 8);
    uint32_t w = ((uint32_t)cc << 28) | 0x0A000000u |
                 (((uint32_t)disp >> 2) & 0x00FFFFFFu);
    arm32_emit(&s_b, w);
}

static void patch_branch(uint32_t at, uint32_t target) {
    uint32_t disp = target - (at + 8u);
    uint32_t w = 0;
    memcpy(&w, s_b.buf + at, 4);
    w = (w & 0xFF000000u) | ((disp >> 2) & 0x00FFFFFFu);
    memcpy(s_b.buf + at, &w, 4);
}

static uint32_t bcond_placeholder(uint8_t cc) {
    uint32_t at = s_b.off;
    arm32_bcond(&s_b, cc, 0);
    return at;
}

static uint32_t b_placeholder(void) {
    uint32_t at = s_b.off;
    arm32_b(&s_b, 0);
    return at;
}

static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_wire(core, ARM_R0, n->in0);
    if (n->in1 != 0xffffu) {
        load_wire(core, ARM_R1, n->in1);
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc > 0u) {
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R1, ARM_R1,
                         ARM_SH_LSL, sc);
        }
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                     ARM_SH_LSL, 0);
    }
    if (n->imm != 0) emit_add_imm(ARM_R0, ARM_R0, (int32_t)n->imm);
}

/* Leave the return address in lr and restore the caller's frame. */
static void emit_epilogue(void) {
    arm32_mov_reg(&s_b, ARM_SP, ARM_R4);
    if (s_vfp_count) arm32_vpop(&s_b, (uint8_t)s_vfp_first, (uint8_t)s_vfp_count);
    /* A variadic core pushed r0-r3 below the callee-saved registers: pop into
     * lr, drop the save block and return through bx. */
    uint32_t pop_mask = s_saved_mask | (1u << ARM_R4)
                      | (1u << (s_va_home ? ARM_LR : ARM_PC));
    if ((2u + (uint32_t)s_saved_count) & 1u) pop_mask |= (1u << ARM_R12);
    arm32_pop(&s_b, pop_mask);
    if (s_va_home) {
        emit_add_imm(ARM_SP, ARM_SP, 16);
        arm32_bx(&s_b, ARM_LR);
    }
}

/* ---- argument staging (AAPCS32) ------------------------------------------ */

static bool node_f32(const Node *n);
static void vfp_ld_r(uint8_t r, uint16_t slot, bool f32);
static void vfp_st_r(uint16_t slot, uint8_t r, bool f32);
static void vfp_ld_wire(const IPCore *core, uint8_t d, uint16_t id, bool f32);
static void vfp_st_wire(const IPCore *core, uint16_t id, uint8_t d, bool f32);
static void vfp_ld_r_wire(const IPCore *core, uint8_t r, uint16_t id, bool f32);

static uint32_t flush_args(const IPCore *core) {
    uint32_t argc = s_argc;
    uint8_t  to_stack[MAX_CALL_ARGS];
    uint8_t  to_fp[MAX_CALL_ARGS];
    uint8_t  regno[MAX_CALL_ARGS];
    uint32_t stkoff[MAX_CALL_ARGS];
    uint32_t reg = 0, stack_off = 0, fp_sreg = 0;

    /* Place arguments in order.  Core arguments: 64-bit integers take an
     * even-aligned register pair or an 8-byte-aligned stack slot, and once one
     * argument spills, AAPCS32 sends every later core argument to the stack.
     * Floating-point arguments use the independent s0-s15 VFP bank. */
    for (uint32_t k = 0; k < argc; k++) {
        to_stack[k] = 0;
        to_fp[k] = 0;
        regno[k] = 0;
        stkoff[k] = 0;
        if (s_args[k].fp) {
            uint32_t need = s_args[k].f32 ? 1u : 2u;
            if (!s_args[k].f32 && (fp_sreg & 1u)) fp_sreg++;
            if (fp_sreg + need > 16u)
                cf_die(0, "ARM32: floating-point arguments beyond s0-s15 are not supported yet");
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
    if (total > 0u) emit_add_imm(ARM_SP, ARM_SP, -(int32_t)total);

    for (uint32_t k = 0; k < argc; k++) {
        if (!to_stack[k]) continue;
        load_wire(core, ARM_R1, s_args[k].wire);
        if (s_args[k].wide) {
            arm32_ldr_imm(&s_b, ARM_R2, ARM_R1, 4);
            arm32_str_imm(&s_b, ARM_R2, ARM_SP, (int32_t)stkoff[k] + 4);
            arm32_ldr_imm(&s_b, ARM_R2, ARM_R1, 0);
            arm32_str_imm(&s_b, ARM_R2, ARM_SP, (int32_t)stkoff[k]);
        } else {
            arm32_str_imm(&s_b, ARM_R1, ARM_SP, (int32_t)stkoff[k]);
        }
    }
    for (uint32_t k = 0; k < argc; k++) {
        if (to_fp[k]) {
            vfp_ld_r_wire(core, regno[k], s_args[k].wire, s_args[k].f32 != 0);
        } else if (!to_stack[k]) {
            if (s_args[k].wide) {
                load_wire(core, regno[k], s_args[k].wire);
                arm32_ldr_imm(&s_b, (uint8_t)(regno[k] + 1u), regno[k], 4);
                arm32_ldr_imm(&s_b, regno[k], regno[k], 0);
            } else {
                load_wire(core, regno[k], s_args[k].wire);
            }
        }
    }
    s_argc = 0;
    return total;
}

/* Store a call result.  A 64-bit integer result arrives in r0:r1 and is
 * written into the destination object whose address is in `handle`. */
static void store_call_result(const IPCore *core, const Node *n, uint16_t nid) {
    if (n->flags & FLAG_FLOAT) {
        vfp_st_wire(core, nid, 0, node_f32(n));
        return;
    }
    if (n->in2 != 0xffffu && n->in2 != WIRE_NONE) {
        /* 64-bit integer result in r0:r1, written into the destination object.
         * The call wire's own value is that object's address (the handle), so
         * later uses of the call result as a wide value read from dst. */
        load_wire(core, ARM_R2, n->in2);
        arm32_str_imm(&s_b, ARM_R0, ARM_R2, 0);
        arm32_str_imm(&s_b, ARM_R1, ARM_R2, 4);
        store_wire(core, nid, ARM_R2);
        return;
    }
    store_wire(core, nid, ARM_R0);
}

/* r4-relative 32-bit load/store with a scratch fallback for large offsets. */
static void load_at(uint8_t rd, int32_t off) {
    if (off >= -4095 && off <= 4095) {
        arm32_ldr_imm(&s_b, rd, ARM_R4, off);
    } else {
        emit_mov32(ARM_R12, (uint32_t)off);
        arm32_ldr_reg(&s_b, rd, ARM_R4, ARM_R12, 0);
    }
}

static void store_at(uint8_t rd, int32_t off) {
    if (off >= -4095 && off <= 4095) {
        arm32_str_imm(&s_b, rd, ARM_R4, off);
    } else {
        emit_mov32(ARM_R12, (uint32_t)off);
        arm32_str_reg(&s_b, rd, ARM_R4, ARM_R12, 0);
    }
}

/* ---- VFP helpers --------------------------------------------------------- */

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

/* VFP scratch registers: d0-d3 for doubles, s0/s2/s4/s6 (d0-d3 low halves)
 * for singles, so the same d index names both widths. `r` is an s number for
 * singles and a d number for doubles. */
static void vfp_ld_r(uint8_t r, uint16_t slot, bool f32) {
    int32_t disp = slot_disp(slot);
    if (disp >= -1020 && disp <= 1020) {
        arm32_vldr(&s_b, r, ARM_R4, disp, !f32);
    } else {
        emit_mov32(ARM_R12, (uint32_t)disp);
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R4, ARM_R12, ARM_R12,
                     ARM_SH_LSL, 0);
        arm32_vldr(&s_b, r, ARM_R12, 0, !f32);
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
static void vfp_st_r(uint16_t slot, uint8_t r, bool f32) {
    int32_t disp = slot_disp(slot);
    if (disp >= -1020 && disp <= 1020) {
        arm32_vstr(&s_b, r, ARM_R4, disp, !f32);
    } else {
        emit_mov32(ARM_R12, (uint32_t)disp);
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R4, ARM_R12, ARM_R12,
                     ARM_SH_LSL, 0);
        arm32_vstr(&s_b, r, ARM_R12, 0, !f32);
    }
}

/* Wire-aware VFP access.  An FP wire can live in s16..s31: for a single that
 * is the s register itself, for a double the even register of the pair (the
 * allocator reserves its odd partner).  `d` uses vfp_ld's convention: a
 * d-register index, doubled for singles. */
static void vfp_ld_wire(const IPCore *core, uint8_t d, uint16_t id, bool f32) {
    const Node *w = &g_cf.nodes[id];
    /* Single-precision scratch registers are s0, s1, ... - the same numbering
     * the VFP arithmetic encoders use.  Doubling here loaded the second
     * operand into s2 while vadd read s1. */
    uint8_t tgt = d;
    if (REG_IS_FP(w->reg)) {
        uint8_t hs = f32 ? REG_FP_NUM(w->reg) : (uint8_t)(REG_FP_NUM(w->reg) >> 1);
        if (tgt != hs) arm32_vmov_f(&s_b, tgt, hs, !f32);
    } else {
        vfp_ld_r(tgt, expr_slot(core, id), f32);
    }
}
static void vfp_st_wire(const IPCore *core, uint16_t id, uint8_t d, bool f32) {
    const Node *w = &g_cf.nodes[id];
    uint8_t tgt = d;
    if (REG_IS_FP(w->reg)) {
        uint8_t hs = f32 ? REG_FP_NUM(w->reg) : (uint8_t)(REG_FP_NUM(w->reg) >> 1);
        if (tgt != hs) arm32_vmov_f(&s_b, hs, tgt, !f32);
    } else {
        vfp_st_r(expr_slot(core, id), tgt, f32);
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

/* ---- per-core emission ---------------------------------------------------- */

/* One atomic operation using the ARMv7 exclusive monitor.  in0 = address;
 * LD/ST/ADD/RMW use in0/in1, CAS uses in0 = address, in1 = expected-value
 * pointer, in2 = desired.  imm = memory order plus the RMW operation. */
static void arm32_atomic(const IPCore *core, const Node *n) {
    uint16_t nid = (uint16_t)(n - g_cf.nodes);
    uint32_t width = cf_mem_width(MEM_AUX_KIND(n->aux));
    if (width != 1u && width != 2u && width != 4u)
        cf_die(0, "ARM32: only 1-, 2- and 4-byte atomic objects are supported");
    int order = n->imm & ((1u << ATOMIC_ORDER_BITS) - 1u);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    load_wire(core, ARM_R0, n->in0);

    if (n->op == OP_ATOMIC_LD) {
        if (width == 1u) arm32_ldrb_imm(&s_b, ARM_R1, ARM_R0, 0);
        else if (width == 2u) arm32_ldrh_imm(&s_b, ARM_R1, ARM_R0, 0);
        else arm32_ldr_imm(&s_b, ARM_R1, ARM_R0, 0);
        if (acquire) arm32_dmb(&s_b);
        store_wire(core, nid, ARM_R1);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        load_wire(core, ARM_R1, n->in1);
        if (release) arm32_dmb(&s_b);
        if (width == 1u) arm32_strb_imm(&s_b, ARM_R1, ARM_R0, 0);
        else if (width == 2u) arm32_strh_imm(&s_b, ARM_R1, ARM_R0, 0);
        else arm32_str_imm(&s_b, ARM_R1, ARM_R0, 0);
        return;
    }
    if (n->op == OP_ATOMIC_CAS) {
        load_wire(core, ARM_R1, n->in1);   /* expected pointer */
        load_wire(core, ARM_R2, n->in2);   /* desired */
        if (width == 1u) arm32_ldrb_imm(&s_b, ARM_R3, ARM_R1, 0);
        else if (width == 2u) arm32_ldrh_imm(&s_b, ARM_R3, ARM_R1, 0);
        else arm32_ldr_imm(&s_b, ARM_R3, ARM_R1, 0);
        uint32_t retry = s_b.off;
        arm32_ldrex(&s_b, ARM_R12, ARM_R0, width);
        arm32_cmp_reg(&s_b, ARM_R12, ARM_R3);
        uint32_t fail = bcond_placeholder(ARM_CC_NE);
        arm32_strex(&s_b, ARM_R1, ARM_R2, ARM_R0, width);
        arm32_cmp_imm(&s_b, ARM_R1, 0);
        uint32_t again = bcond_placeholder(ARM_CC_NE);
        patch_branch(again, retry);
        arm32_mov_imm(&s_b, ARM_R0, 1);
        uint32_t done = b_placeholder();
        patch_branch(fail, s_b.off);
        arm32_strex(&s_b, ARM_R1, ARM_R12, ARM_R0, width);  /* clear reservation */
        load_wire(core, ARM_R1, n->in1);
        if (width == 1u) arm32_strb_imm(&s_b, ARM_R12, ARM_R1, 0);
        else if (width == 2u) arm32_strh_imm(&s_b, ARM_R12, ARM_R1, 0);
        else arm32_str_imm(&s_b, ARM_R12, ARM_R1, 0);
        arm32_mov_imm(&s_b, ARM_R0, 0);
        patch_branch(done, s_b.off);
        store_wire(core, nid, ARM_R0);
        return;
    }

    /* ADD / RMW: retry loop returning the old value. */
    load_wire(core, ARM_R1, n->in1);
    unsigned rmw = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    uint32_t retry = s_b.off;
    arm32_ldrex(&s_b, ARM_R12, ARM_R0, width);
    switch (rmw) {
    case ATOMIC_RMW_ADD: case ATOMIC_RMW_C11_ADD:
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R12, ARM_R3, ARM_R1, ARM_SH_LSL, 0); break;
    case ATOMIC_RMW_SUB: case ATOMIC_RMW_C11_SUB:
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_R12, ARM_R3, ARM_R1, ARM_SH_LSL, 0); break;
    case ATOMIC_RMW_AND:
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R12, ARM_R3, ARM_R1, ARM_SH_LSL, 0); break;
    case ATOMIC_RMW_OR:
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ORR, false, ARM_R12, ARM_R3, ARM_R1, ARM_SH_LSL, 0); break;
    case ATOMIC_RMW_XOR:
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_EOR, false, ARM_R12, ARM_R3, ARM_R1, ARM_SH_LSL, 0); break;
    case ATOMIC_RMW_EXCHANGE:
        arm32_mov_reg(&s_b, ARM_R3, ARM_R1); break;
    default:
        cf_die(0, "ARM32: unsupported atomic RMW operation %u", rmw);
    }
    arm32_strex(&s_b, ARM_R2, ARM_R3, ARM_R0, width);
    arm32_cmp_imm(&s_b, ARM_R2, 0);
    uint32_t again = bcond_placeholder(ARM_CC_NE);
    patch_branch(again, retry);
    if (order == ATOMIC_SEQ_CST) arm32_dmb(&s_b);
    store_wire(core, nid, ARM_R12);
}

/* ---- trap entry wrapper and context switch ---- */

static uint32_t arm32_cp15_word(int load, uint32_t enc, uint8_t rt) {
    uint32_t opc1 = (enc >> 12) & 7u, crn = (enc >> 8) & 0xFu;
    uint32_t crm = (enc >> 4) & 0xFu, opc2 = enc & 7u;
    return (load ? 0xEE100F10u : 0xEE000F10u) | (opc1 << 21) | (crn << 16) |
           ((uint32_t)rt << 12) | (opc2 << 5) | crm;
}

/* kind 1 = IRQ (return mode 0x12, lr biased by 4), kind 2 = undefined
 * instruction (return mode 0x1B, lr already points past the faulting insn). */
static void emit_arm32_interrupt_wrapper(uint8_t kind) {
    uint32_t exc_cps = kind == 1 ? 0xF1020012u : /* IRQ */
                       kind == 2 ? 0xF102001Bu : /* UND */
                       kind == 3 ? 0xF1020013u : /* SVC */
                                   0xF1020017u;  /* ABT */
    arm32_emit(&s_b, 0xF1020013u); /* cps #0x13 (SVC mode, flags unchanged) */
    arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_SP, ARM_SP, 64);
    for (uint8_t r = 0; r <= 12; r++)
        arm32_str_imm(&s_b, r, ARM_SP, (int32_t)r * 4);
    arm32_str_imm(&s_b, ARM_LR, ARM_SP, 60); /* interrupted SVC LR (live at fn entry) */
    /* Banked LR/SPSR are shared with later IRQs on other tasks: copy them
     * into the frame (r0/r1 are already saved above). */
    arm32_emit(&s_b, exc_cps);
    arm32_mov_reg(&s_b, ARM_R0, ARM_LR);
    arm32_emit(&s_b, 0xE14F0000u | ((uint32_t)ARM_R1 << 12)); /* mrs r1, spsr */
    arm32_emit(&s_b, 0xF1020013u); /* cps #0x13 */
    arm32_str_imm(&s_b, ARM_R0, ARM_SP, 52);
    arm32_str_imm(&s_b, ARM_R1, ARM_SP, 56);
    arm32_mov_reg(&s_b, ARM_R0, ARM_SP); /* arg0 = cf_trap_frame* */
    uint32_t bl_off = s_b.off;
    arm32_bl(&s_b, 0);                    /* patched to body start below */
    /* body returns here: restore its LR/SPSR before returning to SVC */
    arm32_ldr_imm(&s_b, ARM_R0, ARM_SP, 52);
    arm32_ldr_imm(&s_b, ARM_R1, ARM_SP, 56);
    arm32_emit(&s_b, exc_cps);
    arm32_mov_reg(&s_b, ARM_LR, ARM_R0);
    arm32_emit(&s_b, 0xE16FF000u | (uint32_t)ARM_R1); /* msr spsr_cxsf, r1 */
    arm32_emit(&s_b, 0xF1020013u); /* cps #0x13 */
    for (uint8_t r = 0; r <= 12; r++)
        arm32_ldr_imm(&s_b, r, ARM_SP, (int32_t)r * 4);
    arm32_ldr_imm(&s_b, ARM_LR, ARM_SP, 60); /* restore interrupted SVC LR */
    arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_SP, ARM_SP, 64);
    arm32_emit(&s_b, exc_cps);
    if (kind == 1)
        arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, true, ARM_LR, ARM_PC, 4); /* subs pc, lr, #4 */
    else if (kind == 4)
        arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, true, ARM_LR, ARM_PC, 8); /* data abort */
    else
        arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, true, 0, ARM_PC, ARM_LR, ARM_SH_LSL, 0); /* movs pc, lr */
    int32_t delta = (int32_t)s_b.off - (int32_t)(bl_off + 8);
    uint32_t word = 0xEB000000u | (((uint32_t)(delta >> 2)) & 0x00FFFFFFu);
    memcpy(s_b.buf + bl_off, &word, 4);
}

/* Inline context switch: 40-byte frame [0]=resume pc, [4..32]=r4..r11. */
static void arm32_emit_ctx_switch(const IPCore *core, const Node *n) {
    load_wire(core, ARM_R2, n->in0);
    load_wire(core, ARM_R3, n->in1);
    arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_SP, ARM_SP, 40);
    uint32_t res_off = s_b.off;
    arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_PC, ARM_R12, 0);
    arm32_str_imm(&s_b, ARM_R12, ARM_SP, 0);
    for (uint8_t r = 4; r <= 11; r++)
        arm32_str_imm(&s_b, r, ARM_SP, 4 + (int32_t)(r - 4) * 4);
    arm32_str_imm(&s_b, ARM_SP, ARM_R2, 0); /* *old_sp = sp */
    arm32_mov_reg(&s_b, ARM_SP, ARM_R3);
    arm32_ldr_imm(&s_b, ARM_R12, ARM_SP, 0);
    for (uint8_t r = 4; r <= 11; r++)
        arm32_ldr_imm(&s_b, r, ARM_SP, 4 + (int32_t)(r - 4) * 4);
    arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_SP, ARM_SP, 40);
    arm32_bx(&s_b, ARM_R12);
    uint32_t delta = s_b.off - (res_off + 8);
    uint8_t patched[4];
    Arm32Buf tmp = { patched, 0, sizeof(patched), false, false };
    arm32_dp_imm(&tmp, ARM_CC_AL, ARM_OP_ADD, false, ARM_PC, ARM_R12, delta);
    memcpy(s_b.buf + res_off, patched, 4);
}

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
        if (n->reg < 32u) continue;   /* lives in a register: no frame slot */
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_BR_FCMP && n->op != OP_RET &&
            n->op != OP_MEM_ST && n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 3u) & ~3u;
    s_max_slots = max_slots;
    s_frame_bytes = ((max_slots * 8u + local_mem) + 7u) & ~7u;

    /* r4 is the frame pointer; the allocator's pool is r5-r8, r10, r11 (r9 is
     * the platform register and stays untouched).  Pushing them above r4 also
     * shifts the incoming stack arguments up by four bytes each. */
    s_saved_mask = 0;
    s_saved_count = 0;
    for (uint32_t r = 5; r <= 11; r++) {
        if (r == 9 || !(core->used_callee_mask & (1u << r))) continue;
        s_saved_mask |= (1u << r);
        s_saved_count++;
    }
    /* VFP: push the contiguous d-register range covering every allocated
     * s16-s31 home.  The GPR push is padded to an even word count so $r4 (and
     * therefore every 8-byte slot) stays 8-byte aligned. */
    int d_first = 99, d_last = -1;
    for (uint32_t r = 16; r < 32; r++)
        if (core->used_callee_fp_mask & (1u << r)) {
            if ((int)(r / 2u) < d_first) d_first = (int)(r / 2u);
            if ((int)(r / 2u) > d_last)  d_last  = (int)(r / 2u);
        }
    s_vfp_first = d_first;
    s_vfp_count = d_last >= d_first ? d_last - d_first + 1 : 0;
    uint32_t push_mask = s_saved_mask | (1u << ARM_R4) | (1u << ARM_LR);
    uint32_t push_words = 2u + (uint32_t)s_saved_count;
    if (push_words & 1u) { push_mask |= (1u << ARM_R12); push_words++; }
    s_arg_base = 4u * push_words + 8u * (uint32_t)s_vfp_count;
    if (core->is_interrupt) emit_arm32_interrupt_wrapper(core->interrupt_kind);
    /* Variadic: save r0-r3 contiguously with the caller's stack arguments,
     * which is exactly the area AAPCS32 va_list walks. */
    if (s_va_home) {
        s_va_base = s_arg_base;
        s_arg_base += 16u;
        arm32_push(&s_b, 0xFu);
    }
    arm32_push(&s_b, push_mask);
    if (s_vfp_count) arm32_vpush(&s_b, (uint8_t)s_vfp_first, (uint8_t)s_vfp_count);
    arm32_mov_reg(&s_b, ARM_R4, ARM_SP);
    emit_add_imm(ARM_SP, ARM_SP, -(int32_t)s_frame_bytes);

    /* Parameters follow AAPCS32: r0-r3 (64-bit values take an even-aligned
     * pair), then the caller's stack. 64-bit parameters live in a local
     * memory object; their handle is what the frontend uses. */
    {
        uint32_t reg = 0, stack_off = 0, fp_sreg = 0;
        for (uint16_t p = 0; p < core->num_params; p++) {
            CType pty = g_cf.param_types[core->param_offset + p];
            if (ty_is_float(pty) && core->is_variadic) {
                /* AAPCS32 variadic: every argument arrives in the core bank
                 * (the callee saves r0-r3 and va_list only walks those plus
                 * the stack), so a double is an even-aligned register pair or
                 * an 8-byte stack slot and a float one word.  Mirrors
                 * cf_ir_va_start. */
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
                    load_at(ARM_R0, (int32_t)(s_arg_base + stack_off));
                    if (f32) {
                        arm32_vmov_core_to_fp(&s_b, 0, ARM_R0, false);
                    } else {
                        load_at(ARM_R1, (int32_t)(s_arg_base + 4u + stack_off));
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
                    cf_die(0, "ARM32: floating-point parameters beyond s0-s15 are not supported yet");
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
                                  (int32_t)s_frame_bytes;
                    store_at((uint8_t)reg, off);
                    store_at((uint8_t)(reg + 1u), off + 4);
                } else {
                    store_local(&core->slots[p], (uint8_t)reg);
                }
                reg += need;
            } else {
                reg = 4;
                if (wide) {
                    if (stack_off & 4u) stack_off += 4u;
                    int32_t off = g_cf.body_params[core->body_param_offset + p].quad_offset -
                                  (int32_t)s_frame_bytes;
                    load_at(ARM_R0, (int32_t)(s_arg_base + stack_off));
                    load_at(ARM_R1, (int32_t)(s_arg_base + 4u + stack_off));
                    store_at(ARM_R0, off);
                    store_at(ARM_R1, off + 4);
                    stack_off += 8;
                } else {
                    load_at(ARM_R0, (int32_t)(s_arg_base + stack_off));
                    store_local(&core->slots[p], ARM_R0);
                    stack_off += 4;
                }
            }
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (CF_DEBUG) cf_debug_pc(s_b.off, CF_DEBUG->nodes[i]);
        s_dbg_node = i;

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if (n->imm < MAX_LABELS) { s_lbl[n->imm] = s_b.off; s_all_lbl[n->imm] = s_b.off; }
            break;
        case OP_CONST:
            if (n->flags & FLAG_FLOAT) {
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                bool f32 = node_f32(n);
                emit_mov32(ARM_R0, (uint32_t)bits);
                if (f32) {
                    arm32_vmov_core_to_fp(&s_b, 0, ARM_R0, false);
                } else {
                    emit_mov32(ARM_R1, (uint32_t)(bits >> 32));
                    arm32_vmov_core_to_d(&s_b, 0, ARM_R0, ARM_R1);
                }
                vfp_st_wire(core, i, 0, f32);
            } else {
                emit_mov32(ARM_R0, (uint32_t)g_cf.consts[n->imm]);
                store_wire(core, i, ARM_R0);
            }
            break;
        case OP_FFLOP_RD:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                vfp_ld_local(0, &core->slots[n->imm], f32);
                vfp_st_wire(core, i, 0, f32);
            } else {
                load_local(ARM_R0, &core->slots[n->imm]);
                store_wire(core, i, ARM_R0);
            }
            break;
        case OP_FFLOP_WR:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                vfp_ld_wire(core, 0, n->in0, f32);
                vfp_st_local(&core->slots[n->imm], 0, f32);
            } else {
                load_wire(core, ARM_R0, n->in0);
                store_local(&core->slots[n->imm], ARM_R0);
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
                load_wire(core, ARM_R0, n->in0);
                store_wire(core, i, ARM_R0);
            }
            break;
        case OP_SXTB:
            load_wire(core, ARM_R0, n->in0);
            arm32_sxtb(&s_b, ARM_R0, ARM_R0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SXTH:
            load_wire(core, ARM_R0, n->in0);
            arm32_sxth(&s_b, ARM_R0, ARM_R0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_UXTB:
            load_wire(core, ARM_R0, n->in0);
            arm32_uxtb(&s_b, ARM_R0, ARM_R0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_UXTH:
            load_wire(core, ARM_R0, n->in0);
            arm32_uxth(&s_b, ARM_R0, ARM_R0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_ADD:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SUB:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_ADD_IMM:
            load_wire(core, ARM_R0, n->in0);
            emit_add_imm(ARM_R0, ARM_R0, (int32_t)n->imm);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SUB_IMM:
            load_wire(core, ARM_R0, n->in0);
            emit_add_imm(ARM_R0, ARM_R0, -(int32_t)n->imm);
            store_wire(core, i, ARM_R0);
            break;
        case OP_NEG:
            load_wire(core, ARM_R0, n->in0);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_RSB, false, ARM_R0, ARM_R0, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_ABS:
            load_wire(core, ARM_R0, n->in0);
            arm32_cmp_imm(&s_b, ARM_R0, 0);
            arm32_dp_imm(&s_b, ARM_CC_LT, ARM_OP_RSB, false, ARM_R0, ARM_R0, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_BITNOT:
            load_wire(core, ARM_R0, n->in0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MVN, false, 0, ARM_R0, ARM_R0,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_LNOT:
            load_wire(core, ARM_R0, n->in0);
            arm32_cmp_imm(&s_b, ARM_R0, 0);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, 0);
            arm32_dp_imm(&s_b, ARM_CC_EQ, ARM_OP_MOV, false, 0, ARM_R0, 1);
            store_wire(core, i, ARM_R0);
            break;
        case OP_MUL:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_mul(&s_b, ARM_R0, ARM_R0, ARM_R1);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SDIV:
        case OP_UDIV:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            if (n->op == OP_SDIV) arm32_sdiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            else                  arm32_udiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SMOD:
        case OP_UMOD:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_mov_reg(&s_b, ARM_R2, ARM_R0);
            if (n->op == OP_SMOD) arm32_sdiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            else                  arm32_udiv(&s_b, ARM_R0, ARM_R0, ARM_R1);
            arm32_mul(&s_b, ARM_R3, ARM_R0, ARM_R1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_R2, ARM_R0, ARM_R3,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_AND:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_OR:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ORR, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_XOR:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_EOR, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_AND_IMM:
            load_wire(core, ARM_R0, n->in0);
            emit_mov32(ARM_R12, (uint32_t)g_cf.consts[n->imm]);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R0, ARM_R0, ARM_R12,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM: {
            uint8_t st = n->op == OP_SHL_IMM ? ARM_SH_LSL :
                         n->op == OP_LSR_IMM ? ARM_SH_LSR : ARM_SH_ASR;
            load_wire(core, ARM_R0, n->in0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, ARM_R0, st,
                         (uint8_t)n->aux);
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_SHL:
        case OP_LSR:
        case OP_ASR: {
            uint8_t st = n->op == OP_SHL ? ARM_SH_LSL :
                         n->op == OP_LSR ? ARM_SH_LSR : ARM_SH_ASR;
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg_shift(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, ARM_R0,
                               ARM_R1, st);
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_DSP_ADD_SHL:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, (uint8_t)n->aux);
            store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_ADD_ASR:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_ASR, (uint8_t)n->aux);
            store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_MADD:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            load_wire(core, ARM_R2, n->in2);
            arm32_mla(&s_b, ARM_R0, ARM_R0, ARM_R1, ARM_R2);
            store_wire(core, i, ARM_R0);
            break;
        case OP_DSP_MSUB:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            load_wire(core, ARM_R2, n->in2);
            arm32_mul(&s_b, ARM_R0, ARM_R0, ARM_R1);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_RSB, false, ARM_R0, ARM_R0, ARM_R2,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SMULH:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_smull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1);
            store_wire(core, i, ARM_R2);
            break;
        case OP_MULHI32:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_umull(&s_b, ARM_R0, ARM_R2, ARM_R0, ARM_R1);
            store_wire(core, i, ARM_R2);
            break;
        case OP_POPCNT:
            /* SWAR population count over 32 bits. */
            load_wire(core, ARM_R0, n->in0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R1, ARM_R0,
                         ARM_SH_LSR, 1);
            emit_mov32(ARM_R2, 0x55555555u);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R1, ARM_R1, ARM_R2,
                         ARM_SH_LSL, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R1, ARM_R0,
                         ARM_SH_LSR, 2);
            emit_mov32(ARM_R2, 0x33333333u);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R1, ARM_R1, ARM_R2,
                         ARM_SH_LSL, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R0, ARM_R0, ARM_R2,
                         ARM_SH_LSL, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R1, ARM_R0,
                         ARM_SH_LSR, 4);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            emit_mov32(ARM_R2, 0x0F0F0F0Fu);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_AND, false, ARM_R0, ARM_R0, ARM_R2,
                         ARM_SH_LSL, 0);
            emit_mov32(ARM_R2, 0x01010101u);
            arm32_mul(&s_b, ARM_R0, ARM_R0, ARM_R2);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, ARM_R0,
                         ARM_SH_LSR, 24);
            store_wire(core, i, ARM_R0);
            break;
        case OP_CTZ:
            /* IR contract is the 64-bit trailing-zero count: ctz32 for a
             * non-zero 32-bit value, 64 for zero. */
            load_wire(core, ARM_R0, n->in0);
            arm32_rbit(&s_b, ARM_R1, ARM_R0);
            arm32_clz(&s_b, ARM_R0, ARM_R1);
            arm32_cmp_imm(&s_b, ARM_R1, 0);
            arm32_dp_imm(&s_b, ARM_CC_EQ, ARM_OP_MOV, false, 0, ARM_R0, 64);
            store_wire(core, i, ARM_R0);
            break;
        case OP_CLZ:
            /* IR contract is the 64-bit leading-zero count: on a 32-bit word
             * that is clz32 + 32 (64 when the value is zero). */
            load_wire(core, ARM_R0, n->in0);
            arm32_clz(&s_b, ARM_R0, ARM_R0);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, 32);
            store_wire(core, i, ARM_R0);
            break;
        case OP_CMP:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_cmp_reg(&s_b, ARM_R0, ARM_R1);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, 0);
            arm32_dp_imm(&s_b, map_cc(n->aux), ARM_OP_MOV, false, 0, ARM_R0, 1);
            store_wire(core, i, ARM_R0);
            break;
        case OP_CMP_IMM:
            load_wire(core, ARM_R0, n->in0);
            arm32_cmp_imm(&s_b, ARM_R0, (uint32_t)(int32_t)n->imm);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, 0);
            arm32_dp_imm(&s_b, map_cc(n->aux), ARM_OP_MOV, false, 0, ARM_R0, 1);
            store_wire(core, i, ARM_R0);
            break;
        case OP_MUX:
            if (n->flags & FLAG_FLOAT) {
                bool f32 = node_f32(n);
                load_wire(core, ARM_R2, n->in2);
                arm32_cmp_imm(&s_b, ARM_R2, 0);
                vfp_ld_wire(core, 0, n->in1, f32);
                vfp_ld_wire(core, 1, n->in0, f32);
                uint32_t at = bcond_placeholder(ARM_CC_EQ);
                vfp_st_wire(core, i, 1, f32);
                uint32_t at2 = b_placeholder();
                patch_branch(at, s_b.off);
                vfp_st_wire(core, i, 0, f32);
                patch_branch(at2, s_b.off);
                break;
            }
            load_wire(core, ARM_R2, n->in2);
            load_wire(core, ARM_R0, n->in1);
            load_wire(core, ARM_R1, n->in0);
            arm32_cmp_imm(&s_b, ARM_R2, 0);
            arm32_dp_reg(&s_b, ARM_CC_NE, ARM_OP_MOV, false, 0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_MUX_CMP_IMM:
            load_wire(core, ARM_R2, n->in2);
            load_wire(core, ARM_R0, n->in1);
            load_wire(core, ARM_R1, n->in0);
            arm32_cmp_imm(&s_b, ARM_R2, (uint32_t)(int32_t)n->imm);
            arm32_dp_reg(&s_b, map_cc(n->aux), ARM_OP_MOV, false, 0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_MUX_TST1:
            load_wire(core, ARM_R2, n->in2);
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_TST, true, ARM_R2, 0, 1);
            if (n->aux) {
                arm32_dp_imm(&s_b, ARM_CC_NE, ARM_OP_ADD, false, ARM_R1, ARM_R1,
                             (uint32_t)n->aux);
            }
            arm32_dp_reg(&s_b, ARM_CC_NE, ARM_OP_MOV, false, 0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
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
            uint32_t skip = bcond_placeholder(ARM_CC_LE);
            if (f32) {
                emit_mov32(ARM_R0, 0x3F800000u);
                arm32_vmov_core_to_fp(&s_b, 4, ARM_R0, false);       /* s4 = 1.0f */
                arm32_vfp_arith(&s_b, 3, 1, 1, 4, false, true);      /* d1 -= d2 */
            } else {
                emit_mov32(ARM_R0, 0);
                emit_mov32(ARM_R1, 0x3FF00000u);
                arm32_vmov_core_to_d(&s_b, 2, ARM_R0, ARM_R1);       /* d2 = 1.0 */
                arm32_vfp_arith(&s_b, 3, 1, 1, 2, true, true);
            }
            patch_branch(skip, s_b.off);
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
            uint32_t at = bcond_placeholder(n->op == OP_FMIN ? ARM_CC_GE : ARM_CC_LE);
            vfp_st_wire(core, i, 0, f32);
            uint32_t at2 = b_placeholder();
            patch_branch(at, s_b.off);
            vfp_st_wire(core, i, 1, f32);
            patch_branch(at2, s_b.off);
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
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_MOV, false, 0, ARM_R0, 0);
            arm32_dp_imm(&s_b, map_fcc(n->aux), ARM_OP_MOV, false, 0, ARM_R0, 1);
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_BR_FCMP: {
            bool f32 = node_f32(n);
            vfp_ld_wire(core, 0, n->in0, f32);
            vfp_ld_wire(core, 1, n->in1, f32);
            arm32_vcmp(&s_b, 0, 1, !f32);
            arm32_vmrs_apsr(&s_b);
            add_fixup(AFIX_BRANCH, s_b.off, (uint32_t)n->imm);
            arm32_bcond(&s_b, map_fcc(n->aux), 0);
            break;
        }
        case OP_ITOF:
        case OP_UTOF: {
            bool f32 = node_f32(n);
            load_wire(core, ARM_R0, n->in0);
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
            store_wire(core, i, ARM_R0);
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
        case OP_STACK_ADDR:
            emit_add_imm(ARM_R0, ARM_R4, (int32_t)n->imm - (int32_t)s_frame_bytes);
            store_wire(core, i, ARM_R0);
            break;
        case OP_VA_BASE:
            /* The saved r0-r3 block sits contiguously with the caller's
             * stack arguments, so one base covers both. */
            if (n->aux != VA_STACK)
                cf_die(0, "ARM32: only the stack va_list area is supported");
            emit_add_imm(ARM_R0, ARM_R4, (int32_t)(s_va_base + (uint32_t)n->imm));
            store_wire(core, i, ARM_R0);
            break;
        case OP_ALLOCA:
            /* The size is a 64-bit value; on ARM32 that is a handle to an
             * 8-byte object, so read its low word. */
            load_wire(core, ARM_R0, n->in0);
            arm32_ldr_imm(&s_b, ARM_R0, ARM_R0, 0);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, 7);
            arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_BIC, false, ARM_R0, ARM_R0, 7);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_SUB, false, ARM_SP, ARM_SP, ARM_R0,
                         ARM_SH_LSL, 0);
            arm32_mov_reg(&s_b, ARM_R0, ARM_SP);
            store_wire(core, i, ARM_R0);
            break;
        case OP_STR_ADDR:
            emit_pc_addr(AFIX_STR, (uint32_t)n->imm);
            store_wire(core, i, ARM_R0);
            break;
        case OP_GLOB_ADDR:
            emit_pc_addr(AFIX_GLOB, (uint32_t)n->imm);
            store_wire(core, i, ARM_R0);
            break;
        case OP_TLS_ADDR: {
            if (n->aux)
                cf_die(0, "ARM32 hosted TLS: extern thread-local is not supported yet");
            if (g_cf.cli_flags & CLI_SHARED) {
                /* r0 = __tls_get_addr(&tls_index) */
                arm32_ldr_literal(&s_b, ARM_R0, 0);
                arm32_b(&s_b, 8);
                add_fixup(AFIX_OBJ_TLS, s_b.off, (uint32_t)n->imm);
                arm32_emit(&s_b, 0);
                add_fixup(AFIX_EXTERN_CALL, s_b.off, cf_elf32_tls_resolver());
                arm32_bl(&s_b, 0);
                store_wire(core, i, ARM_R0);
                break;
            }
            /* Read the thread pointer, load the module's TP-relative offset
             * from a linker-provided GOT slot (filled by R_ARM_TLS_TPOFF32),
             * and add the two. */
            arm32_emit(&s_b, 0xEE1D0F70u); /* mrc p15, 0, r0, c13, c0, 3 */
            arm32_ldr_literal(&s_b, ARM_R1, 0);
            arm32_b(&s_b, 8);
            add_fixup(AFIX_OBJ_TLS, s_b.off, (uint32_t)n->imm);
            arm32_emit(&s_b, 0);
            arm32_ldr_imm(&s_b, ARM_R1, ARM_R1, 0);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_R0, ARM_R0, ARM_R1,
                         ARM_SH_LSL, 0);
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_CORE_ADDR:
            if (n->aux == 1) {
                if (!arm_object_mode())
                    cf_die(0, "ARM32: external function addresses are not supported");
                arm32_movw(&s_b, ARM_R0, 0);
                add_fixup(AFIX_OBJ_EXTERN, s_b.off - 4u, (uint32_t)n->imm);
                arm32_movt(&s_b, ARM_R0, 0);
            } else {
                emit_pc_addr(AFIX_CORE_ADDR, (uint32_t)n->imm);
            }
            store_wire(core, i, ARM_R0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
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
            case MEM_I8:  arm32_ldrsb_imm(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U8:  arm32_ldrb_imm(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I16: arm32_ldrsh_imm(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_U16: arm32_ldrh_imm(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I32:
            case MEM_U32: arm32_ldr_imm(&s_b, ARM_R0, ARM_R0, 0); break;
            case MEM_I64: {
                /* Materialise the loaded 8-byte object in the destination
                 * slot and return its address as the wide-int handle. */
                uint16_t dslot = (uint16_t)(core->num_extra_flops + n->next);
                arm32_ldr_imm(&s_b, ARM_R1, ARM_R0, 0);
                arm32_ldr_imm(&s_b, ARM_R2, ARM_R0, 4);
                emit_add_imm(ARM_R3, ARM_R4, slot_disp(dslot));
                arm32_str_imm(&s_b, ARM_R1, ARM_R3, 0);
                arm32_str_imm(&s_b, ARM_R2, ARM_R3, 4);
                emit_add_imm(ARM_R0, ARM_R4, slot_disp(dslot));
                break;
            }
            default: cf_die(0, "ARM32: 64-bit memory loads are not supported yet");
            }
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            emit_mem_addr(core, n);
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
            load_wire(core, ARM_R1, n->in2);
            switch (mk) {
            case MEM_I8:
            case MEM_U8:  arm32_strb_imm(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I16:
            case MEM_U16: arm32_strh_imm(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I32:
            case MEM_U32: arm32_str_imm(&s_b, ARM_R1, ARM_R0, 0); break;
            case MEM_I64: {
                /* A constant is still a single 64-bit pool value; anything
                 * else is a handle on an 8-byte object. */
                const Node *vn = &g_cf.nodes[n->in2];
                if (vn->op == OP_CONST) {
                    uint64_t bits = (uint64_t)g_cf.consts[vn->imm];
                    uint32_t lo = (uint32_t)bits, hi = (uint32_t)(bits >> 32);
                    emit_mov32(ARM_R2, cf_target_big_endian() ? hi : lo);
                    emit_mov32(ARM_R3, cf_target_big_endian() ? lo : hi);
                } else {
                    arm32_ldr_imm(&s_b, ARM_R2, ARM_R1, 0);
                    arm32_ldr_imm(&s_b, ARM_R3, ARM_R1, 4);
                }
                arm32_str_imm(&s_b, ARM_R2, ARM_R0, 0);
                arm32_str_imm(&s_b, ARM_R3, ARM_R0, 4);
                break;
            }
            default: cf_die(0, "ARM32: 64-bit memory stores are not supported yet");
            }
            break;
        }
        case OP_MEM_BLOCK:
            if (n->imm == 0) break;
            load_wire(core, ARM_R0, n->in0);
            if (n->in1 != 0xffffu) load_wire(core, ARM_R1, n->in1);
            emit_mov32(ARM_R2, (uint32_t)n->imm);
            {
                uint32_t loop = s_b.off;
                if (n->in1 != 0xffffu) {
                    arm32_emit(&s_b, 0xE4D13001u); /* ldrb r3, [r1], #1 */
                } else {
                    arm32_mov_imm(&s_b, ARM_R3, 0);
                }
                arm32_emit(&s_b, 0xE4C03001u);     /* strb r3, [r0], #1 */
                arm32_dp_imm(&s_b, ARM_CC_AL, ARM_OP_SUB, true, ARM_R2, ARM_R2, 1);
                bcond_to(ARM_CC_NE, loop);
            }
            break;
        case OP_PEEK8:
        case OP_PEEK32: {
            load_wire(core, ARM_R0, n->in0);
            if (n->op == OP_PEEK8) arm32_ldrb_imm(&s_b, ARM_R0, ARM_R0, 0);
            else                   arm32_ldr_imm(&s_b, ARM_R0, ARM_R0, 0);
            store_wire(core, i, ARM_R0);
            break;
        }
        case OP_POKE8:
        case OP_POKE32: {
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            if (n->op == OP_POKE8) arm32_strb_imm(&s_b, ARM_R1, ARM_R0, 0);
            else                   arm32_str_imm(&s_b, ARM_R1, ARM_R0, 0);
            break;
        }
        case OP_ARG: {
            bool fp = (n->flags & FLAG_FLOAT) != 0;
            if (fp && n->next != 0xFFFFu)
                cf_die(0, "ARM32: variadic floating-point arguments are not supported yet");
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = (Arm32Arg){ n->in0,
                                               (uint8_t)(!fp && n->imm == 8),
                                               (uint8_t)fp,
                                               (uint8_t)(fp && (n->flags & FLAG_F32)) };
            break;
        }
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t arg_stk = flush_args(core);
            add_fixup(AFIX_CORE_CALL, s_b.off, (uint32_t)n->imm);
            arm32_bl(&s_b, 0);
            if (arg_stk > 0u) emit_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_call_result(core, n, i);
            }
            break;
        }
        case OP_CALL_IND: {
            load_wire(core, ARM_R12, n->in0);
            uint32_t arg_stk = flush_args(core);
            arm32_blx(&s_b, ARM_R12);
            if (arg_stk > 0u) emit_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_EXTERN_CALL: {
            const char *fn = g_cf.externs[n->imm].name;
            uint32_t arg_stk = flush_args(core);
            if (arm_object_mode()) {
                add_fixup(AFIX_EXTERN_CALL, s_b.off, (uint32_t)n->imm);
                arm32_bl(&s_b, 0);
                if (arg_stk > 0u) emit_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
                store_call_result(core, n, i);
                break;
            }
            if (strcmp(fn, "putchar") == 0) {
                /* PL011 UART on QEMU's ARM virt machine. */
                emit_mov32(ARM_R1, 0x09000000u);
                arm32_strb_imm(&s_b, ARM_R0, ARM_R1, 0);
                arm32_mov_imm(&s_b, ARM_R0, 0);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "abort") == 0 || strcmp(fn, "cpu_poweroff") == 0) {
                /* ARM semihosting SYS_EXIT (requires qemu -semihosting). */
                arm32_mov_imm(&s_b, ARM_R0, 0x18);
                emit_mov32(ARM_R1, 0x20026u);
                arm32_svc(&s_b, 0x123456u);
                arm32_b(&s_b, 0); /* never returns under semihosting */
            } else {
                cf_die(0, "ARM32: extern call '%s' is not available in --bare-metal mode", fn);
            }
            if (arg_stk > 0u) emit_add_imm(ARM_SP, ARM_SP, (int32_t)arg_stk);
            store_call_result(core, n, i);
            break;
        }
        case OP_ATOMIC_FENCE:
            arm32_dmb(&s_b);
            break;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            arm32_atomic(core, n);
            break;
        case OP_JMP:
            add_fixup(AFIX_BRANCH, s_b.off, (uint32_t)n->imm);
            arm32_b(&s_b, 0);
            break;
        case OP_JMP_IND:
            load_wire(core, ARM_R0, n->in0);
            arm32_bx(&s_b, ARM_R0);
            break;
        case OP_LABEL_ADDR:
            emit_pc_addr(AFIX_LABEL_ADDR, (uint32_t)n->imm);
            store_wire(core, i, ARM_R0);
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t entry_off = g_cf.switch_tables[tid].entry_offset;
            load_wire(core, ARM_R0, n->in0);
            if (min_v != 0) emit_add_imm(ARM_R0, ARM_R0, (int32_t)(0 - min_v));
            arm32_cmp_imm(&s_b, ARM_R0, cnt);
            add_fixup(AFIX_BRANCH, s_b.off, def);
            arm32_bcond(&s_b, ARM_CC_CS, 0);          /* bhs default */
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_PC, ARM_R1, ARM_R0,
                         ARM_SH_LSL, 2);              /* add r1, pc, r0, lsl #2 */
            arm32_ldr_imm(&s_b, ARM_R1, ARM_R1, 8);   /* ldr r1, [r1, #8] */
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_ADD, false, ARM_PC, ARM_PC, ARM_R1,
                         ARM_SH_LSL, 0);              /* add pc, pc, r1 */
            arm32_emit(&s_b, 0);                      /* pad */
            for (uint32_t k = 0; k < cnt; k++) {
                add_fixup_extra(AFIX_SWITCH_ENTRY, s_b.off,
                                g_cf.switch_labels[entry_off + k], s_b.off);
                arm32_emit(&s_b, 0);
            }
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            load_wire(core, ARM_R0, n->in0);
            arm32_cmp_imm(&s_b, ARM_R0, 0);
            add_fixup(AFIX_BRANCH, s_b.off, (uint32_t)n->imm);
            arm32_bcond(&s_b, (n->op == OP_BRZ) ? ARM_CC_EQ : ARM_CC_NE, 0);
            break;
        case OP_BR_CMP:
            load_wire(core, ARM_R0, n->in0);
            load_wire(core, ARM_R1, n->in1);
            arm32_cmp_reg(&s_b, ARM_R0, ARM_R1);
            add_fixup(AFIX_BRANCH, s_b.off, (uint32_t)n->imm);
            arm32_bcond(&s_b, map_cc(n->aux), 0);
            break;
        case OP_BR_CMP_IMM:
            load_wire(core, ARM_R0, n->in0);
            arm32_cmp_imm(&s_b, ARM_R0, (uint32_t)(int32_t)(int16_t)n->next);
            add_fixup(AFIX_BRANCH, s_b.off, (uint32_t)n->imm);
            arm32_bcond(&s_b, map_cc(n->aux), 0);
            break;
        case OP_RET:
            if (n->in0 != 0xffffu) {
                if (n->flags & FLAG_FLOAT) {
                    vfp_ld_wire(core, 0, n->in0, node_f32(n));
                } else if (n->imm == 8) {
                    /* 64-bit integer result in r0:r1. */
                    load_wire(core, ARM_R0, n->in0);
                    arm32_ldr_imm(&s_b, ARM_R1, ARM_R0, 4);
                    arm32_ldr_imm(&s_b, ARM_R0, ARM_R0, 0);
                } else {
                    load_wire(core, ARM_R0, n->in0);
                }
            } else {
                arm32_mov_imm(&s_b, ARM_R0, 0);
            }
            emit_epilogue();
            break;
        case OP_IRQ_ENABLE:
            arm32_emit(&s_b, 0xF1080080u); /* cpsie i */
            break;
        case OP_IRQ_DISABLE:
            arm32_emit(&s_b, 0xF10C0080u); /* cpsid i */
            break;
        case OP_CP15_READ:
            arm32_emit(&s_b, arm32_cp15_word(1, (uint32_t)n->imm, ARM_R0));
            store_wire(core, i, ARM_R0);
            break;
        case OP_CP15_WRITE:
            load_wire(core, ARM_R0, n->in0);
            arm32_emit(&s_b, arm32_cp15_word(0, (uint32_t)n->imm, ARM_R0));
            break;
        case OP_MRS_CPSR:
            arm32_emit(&s_b, 0xE10F0000u | ((uint32_t)ARM_R0 << 12));
            store_wire(core, i, ARM_R0);
            break;
        case OP_BREAKPOINT:
            arm32_udf(&s_b);
            break;
        case OP_SYSCALL:
            load_wire(core, ARM_R0, n->in1); /* arg */
            load_wire(core, ARM_R3, n->in0); /* nr */
            arm32_svc(&s_b, 0);
            store_wire(core, i, ARM_R0);
            break;
        case OP_ENTER_USER: {
            load_wire(core, ARM_R0, n->in0); /* entry */
            load_wire(core, ARM_R1, n->in1); /* user sp */
            arm32_emit(&s_b, 0xF102001Fu);   /* cps #0x1F (System: uses user bank) */
            arm32_mov_reg(&s_b, ARM_SP, ARM_R1);
            arm32_mov_imm(&s_b, ARM_LR, 0);
            arm32_emit(&s_b, 0xF1020013u);   /* cps #0x13 (SVC) */
            arm32_mov_reg(&s_b, ARM_R2, ARM_R0);
            arm32_mov_imm(&s_b, ARM_R3, 0x10u); /* user mode CPSR */
            arm32_emit(&s_b, 0xE16FF003u);   /* msr spsr_cxsf, r3 */
            arm32_mov_reg(&s_b, ARM_LR, ARM_R2);
            arm32_dp_reg(&s_b, ARM_CC_AL, ARM_OP_MOV, true, 0, ARM_PC, ARM_LR, ARM_SH_LSL, 0);
            break;
        }
        case OP_CTX_SWITCH:
            arm32_emit_ctx_switch(core, n);
            break;
        case OP_WFI:
            arm32_emit(&s_b, 0xE320F003u); /* wfi */
            break;
        case OP_POWEROFF:
            arm32_mov_imm(&s_b, ARM_R0, 0x18);
            emit_mov32(ARM_R1, 0x20026u);
            arm32_svc(&s_b, 0x123456u);
            arm32_b(&s_b, 0);
            break;
        default:
            cf_die(0, "ARM32: unsupported IR opcode %u", n->op);
        }
    }

    /* Resolve intra-core branches, label addresses and switch tables now that
     * this core's labels are known. */
    for (uint32_t fi = core_fix_start; fi < s_fix_cnt; fi++) {
        uint32_t word = 0;
        Arm32Fixup f = s_fix[fi];
        if (f.kind == AFIX_BRANCH) {
            uint32_t target = s_lbl[f.target];
            int32_t disp = (int32_t)target - ((int32_t)f.off + 8);
            if (disp < -(1 << 25) || disp > (1 << 25))
                cf_die(0, "ARM32: branch displacement out of range (%d)", disp);
            memcpy(&word, s_b.buf + f.off, 4);
            word = (word & 0xFF000000u) | (((uint32_t)disp >> 2) & 0x00FFFFFFu);
            memcpy(s_b.buf + f.off, &word, 4);
        } else if (f.kind == AFIX_LABEL_ADDR) {
            word = s_lbl[f.target] - f.off;
            memcpy(s_b.buf + f.off, &word, 4);
        } else if (f.kind == AFIX_SWITCH_ENTRY) {
            word = s_lbl[f.target] - f.extra;
            memcpy(s_b.buf + f.off, &word, 4);
        }
    }
}

void cf_bitstream_emit_arm32(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_b.measure = false;
    s_fix_cnt = 0;
    memset(s_lbl, 0, sizeof(s_lbl));
    memset(s_all_lbl, 0, sizeof(s_all_lbl));

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    g_cf.jit_len = s_b.off;
    uint32_t str_base  = g_cf.jit_len;
    uint32_t glob_base = (str_base + g_cf.str_used + 7u) & ~7u;   /* match the image: 64-bit globals are 8-byte aligned */

    for (uint32_t fi = 0; fi < s_fix_cnt; fi++) {
        Arm32Fixup f = s_fix[fi];
        uint32_t word = 0;
        if (f.kind == AFIX_BRANCH || f.kind == AFIX_LABEL_ADDR ||
            f.kind == AFIX_SWITCH_ENTRY) continue;
        if (arm_object_mode()) continue; /* the linker owns all remaining relocs */
        if (f.kind == AFIX_CORE_CALL) {
            uint32_t target = g_cf.cores[f.target].jit_offset;
            int32_t disp = (int32_t)target - ((int32_t)f.off + 8);
            if (disp < -(1 << 25) || disp > (1 << 25))
                cf_die(0, "ARM32: core call displacement out of range (%d)", disp);
            memcpy(&word, s_b.buf + f.off, 4);
            word = (word & 0xFF000000u) | (((uint32_t)disp >> 2) & 0x00FFFFFFu);
        } else {
            uint32_t target = 0;
            if (f.kind == AFIX_STR) target = str_base + f.target;
            else if (f.kind == AFIX_GLOB) target = glob_base + f.target;
            else if (f.kind == AFIX_CORE_ADDR) target = g_cf.cores[f.target].jit_offset;
            word = target - f.off;
        }
        memcpy(s_b.buf + f.off, &word, 4);
    }
}

/* ---- Relocation records for the ELF32 ARM object writer -------------------- */
uint32_t cf_arm32_fixup_count(void) { return s_fix_cnt; }

void cf_arm32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) return;
    *off = s_fix[index].off;
    *kind = s_fix[index].kind;
    *target = s_fix[index].target;
}

uint32_t cf_arm32_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_all_lbl[label] : 0u;
}
