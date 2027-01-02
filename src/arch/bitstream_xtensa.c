/* ============================================================================
 * CFabric — Xtensa LX6/LX7 (ESP32 / ESP32-S2 / ESP32-S3) emitter
 *
 * First milestone: the 32-bit integer subset, call0 ABI, bare-metal ESP32
 * image.  Encodings come from src/xtensa_enc.c (validated against
 * xtensa-esp-elf-as).  Floating point, 64-bit integers, varargs, vectors,
 * atomics and the windowed ABI are rejected with a diagnostic until their
 * milestones land; see docs/xtensa-plan.md.
 *
 * Register model (call0):
 *   a0 return address, a1 stack pointer, a2..a7 arguments / emitter scratch,
 *   a8..a11 caller-saved combinational, a12..a15 callee-saved Flip-Flops.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "policy.h"
#include "xtensa_enc.h"
#include "xtensa_layout.h"

#include <stdlib.h>
#include <string.h>

#define XT_RA   0u   /* a0: return address */
#define XT_SP   1u   /* a1: stack pointer */
#define XT_RET  2u   /* a2: argument 0 / return value */
#define XT_T0   3u   /* scratch */
#define XT_T1   4u
#define XT_T2   5u

#define XT_POOL_BYTES 512u
#define XT_POOL_MAX   (XT_POOL_BYTES / 4u)

typedef struct {
    uint32_t off;
    uint8_t  kind;
    uint32_t target;
} XtFixup;

enum {
    XFIX_J = 0,      /* J, imm18 in 4-byte units at bits 8..25 */
    XFIX_CALL0,      /* CALL0, imm18 in bytes at bits 4..21 */
    XFIX_L32R,       /* literal pool index */
    XFIX_BR8,        /* beq/bne/blt/... disp8 at bits 16..23 */
    XFIX_BR12,       /* beqz/bnez disp12 at bits 12..23 */
    XFIX_BR6,        /* beqz.n/bnez.n forward imm6 at bits 12..15, 4..7 */
    XFIX_J_CORE,     /* J to a core's jit_offset */
};

static uint32_t s_off;
static uint32_t s_end = JIT_BUF_SIZE;
static uint32_t s_lbl[MAX_LABELS];
static uint32_t s_measure_lbl[MAX_LABELS];
static bool     s_measure;
static uint32_t s_pool[XT_POOL_MAX];
static uint32_t s_pool_cnt;
static uint32_t s_pool_base;
static XtFixup  s_fix[MAX_FIXUPS];
static uint32_t s_fix_cnt;

/* Frame state for the core being emitted. */
static uint32_t s_frame;
static uint32_t s_ra_off;
static uint32_t s_callee_base;
static uint32_t s_extra_base;
static uint32_t s_spill_base;
static uint32_t s_local_mem_base;
static bool     s_has_calls;
static uint8_t  s_saved_callee[4];
static int      s_saved_count;

typedef struct {
    uint16_t wire;
    uint8_t  idx;
} XtArg;
static XtArg s_args[MAX_CALL_ARGS];
static int   s_argc;

static inline void put24(uint32_t insn) {
    if (s_off + 3u > s_end) cf_die(0, "Xtensa code buffer overflow");
    xt_put24(g_cf.jit_buf, &s_off, insn);
}
static inline void put16(uint32_t insn) {
    if (s_off + 2u > s_end) cf_die(0, "Xtensa code buffer overflow");
    xt_put16(g_cf.jit_buf, &s_off, insn);
}

/* --density: prefer the 16-bit Code Density form when one exists. */
static inline bool dens(void) { return (g_cf.cli_flags & CLI_DENSITY) != 0; }

/* Register move, using the 16-bit MOV.N when density is enabled. */
static inline void put_move(uint32_t rd, uint32_t rs) {
    if (dens()) put16(xt_mov_n(rd, rs));
    else        put24(xt_mov(rd, rs));
}

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "Xtensa fixup table overflow");
    s_fix[s_fix_cnt++] = (XtFixup){off, kind, target};
}

/* Pad to a 4-byte boundary with real nop instructions.  24-bit NOP is 3 bytes,
 * 16-bit NOP.N is 2, so every residual (1/2/3) is reachable. */
static void align4(void) {
    while (s_off & 3u) {
        if ((4u - (s_off & 3u)) == 2u) put16(xt_nop_n());
        else                           put24(xt_nop());
    }
}

/* --- Literal pool --------------------------------------------------------- */
static uint32_t pool_add(uint32_t value) {
    for (uint32_t i = 0; i < s_pool_cnt; i++)
        if (s_pool[i] == value) return i;
    if (s_pool_cnt >= XT_POOL_MAX) cf_die(0, "Xtensa literal pool overflow");
    s_pool[s_pool_cnt] = value;
    return s_pool_cnt++;
}

static void emit_li32(uint32_t rd, uint32_t value) {
    int32_t v = (int32_t)value;
    if (dens() && v >= -32 && v <= 95) {
        put16(xt_movi_n(rd, v));
        return;
    }
    if (v >= -2048 && v <= 2047) {
        put24(xt_movi(rd, v));
        return;
    }
    uint32_t idx = pool_add(value);
    uint32_t off = s_off;
    put24(xt_l32r(rd, 0));
    add_fixup(XFIX_L32R, off, idx);
}

/* rd = rs +/- imm, using ADDI when it fits, else a materialised value. */
static void emit_add_imm(uint32_t rd, uint32_t rs, int32_t imm) {
    if (dens() && (imm == -1 || (imm >= 1 && imm <= 15))) {
        put16(xt_addi_n(rd, rs, imm));
        return;
    }
    if (imm >= -128 && imm <= 127) {
        put24(xt_addi(rd, rs, imm));
        return;
    }
    uint32_t t = (rd == rs) ? XT_T1 : rd;
    emit_li32(t, (uint32_t)imm);
    if (dens()) put16(xt_add_n(rd, rs, t));
    else        put24(xt_add(rd, rs, t));
}
static void emit_sub_imm(uint32_t rd, uint32_t rs, int32_t imm) {
    emit_add_imm(rd, rs, -imm);
}

static void emit_shift_imm(unsigned kind, uint32_t rd, uint32_t rs, unsigned sh) {
    /* kind: 0 = left, 1 = logical right, 2 = arithmetic right.
     * SSAI writes SAR = imm; SLL shifts left by (32 - SAR), while SRL/SRA shift
     * right by SAR.  So a left shift by `sh` needs SSAI(32 - sh); a right shift
     * by `sh` needs SSAI(sh). */
    if (sh == 0) { put_move(rd, rs); return; }
    if (kind == 0) {
        put24(xt_ssai((32u - sh) & 31u));
        put24(xt_sll(rd, rs));
    } else {
        put24(xt_ssai(sh & 31u));
        if (kind == 1) put24(xt_srl(rd, rs));
        else           put24(xt_sra(rd, rs));
    }
}

static uint32_t load_int_op(uint16_t w, uint32_t scratch);
static void store_int_dst(const Node *n, uint32_t r);

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    return (n->reg < 16u) ? n->reg : scratch;
}

static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    if (w == WIRE_NONE) cf_die(0, "Xtensa: missing operand");
    const Node *m = &g_cf.nodes[w];
    if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
        emit_li32(scratch, (uint32_t)g_cf.consts[m->imm]);
        return scratch;
    }
    if (m->reg < 16u) return m->reg;
    if (m->reg == REG_SPILLED) {
        uint32_t off = s_spill_base + (uint32_t)m->next * 4u;
        if (off > 1020u)
            cf_die(0, "Xtensa: spill slot out of L32I range");
        if (dens() && off <= 60u) put16(xt_l32i_n(scratch, XT_SP, off));
        else                      put24(xt_l32i(scratch, XT_SP, off));
        return scratch;
    }
    cf_die(0, "Xtensa: unallocated operand (op=%s reg=%u)", cf_op_name(m->op), m->reg);
    return scratch;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (n->reg < 16u) {
        if (n->reg != r) put_move(n->reg, r);
    } else if (n->reg == REG_SPILLED) {
        uint32_t off = s_spill_base + (uint32_t)n->next * 4u;
        if (off > 1020u) cf_die(0, "Xtensa: spill slot out of S32I range");
        if (dens() && off <= 60u) put16(xt_s32i_n(r, XT_SP, off));
        else                      put24(xt_s32i(r, XT_SP, off));
    }
}

/* --- Branches ------------------------------------------------------------- */
/* Emit a two-register conditional branch.  CC_LE/GT/LS/HI use the opposite
 * mnemonic with swapped operands, because Xtensa has no <=/> branch. */
static void emit_branch_cc(uint8_t cc, uint32_t s, uint32_t t, int disp) {
    switch (cc) {
    case CC_EQ: put24(xt_beq(s, t, disp)); break;
    case CC_NE: put24(xt_bne(s, t, disp)); break;
    case CC_LT: put24(xt_blt(s, t, disp)); break;
    case CC_GE: put24(xt_bge(s, t, disp)); break;
    case CC_LO: put24(xt_bltu(s, t, disp)); break;
    case CC_HS: put24(xt_bgeu(s, t, disp)); break;
    case CC_LE: put24(xt_bge(t, s, disp)); break;
    case CC_GT: put24(xt_blt(t, s, disp)); break;
    case CC_LS: put24(xt_bgeu(t, s, disp)); break;
    case CC_HI: put24(xt_bltu(t, s, disp)); break;
    default: cf_die(0, "Xtensa: bad condition code %u", cc);
    }
}

/* --- Prologue / epilogue -------------------------------------------------- */
static void emit_prologue(IPCore *core) {
    s_has_calls = core->has_calls != 0;
    s_saved_count = 0;
    for (unsigned r = 12; r <= 15; r++)
        if (core->used_callee_mask & (1u << r)) s_saved_callee[s_saved_count++] = (uint8_t)r;

    uint32_t body = (uint32_t)core->num_extra_flops * 4u +
                    (uint32_t)core->num_spills * 4u + core->local_mem_bytes;
    uint32_t raw = body + (uint32_t)s_saved_count * 4u + (s_has_calls ? 4u : 0u);
    s_frame = (raw + 15u) & ~15u;

    s_ra_off      = s_frame ? s_frame - 4u : 0u;
    s_callee_base = s_frame - (s_has_calls ? 4u : 0u) - (uint32_t)s_saved_count * 4u;
    s_extra_base  = 0u;
    s_spill_base  = (uint32_t)core->num_extra_flops * 4u;
    s_local_mem_base = s_spill_base + (uint32_t)core->num_spills * 4u;

    /* Same invariant as the ARM64/RV64 backends: everything the core addresses
     * must fit inside the frame it allocates. */
    if (cf_safe_getenv("CF_PNR_CHECK") != NULL &&
        s_local_mem_base + core->local_mem_bytes > s_frame) {
        cf_die(0, "xtensa core '%s': locals end at %u but the frame is only %u bytes",
               core->name, s_local_mem_base + core->local_mem_bytes, s_frame);
    }

    if (s_frame) {
        emit_sub_imm(XT_SP, XT_SP, (int32_t)s_frame);
        if (s_has_calls) {
            if (dens() && s_ra_off <= 60u) put16(xt_s32i_n(XT_RA, XT_SP, s_ra_off));
            else                           put24(xt_s32i(XT_RA, XT_SP, s_ra_off));
        }
        for (int i = 0; i < s_saved_count; i++) {
            uint32_t off = s_callee_base + (uint32_t)i * 4u;
            if (dens() && off <= 60u) put16(xt_s32i_n(s_saved_callee[i], XT_SP, off));
            else                      put24(xt_s32i(s_saved_callee[i], XT_SP, off));
        }
    }

    /* Unpack incoming a2..a7 into the assigned Flip-Flops.  Stack parameters
     * are not supported by the first milestone. */
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (p >= 6u) cf_die(0, "Xtensa: more than 6 parameters are not implemented yet");
        uint8_t phys = core->slots[p].phys;
        if (phys == REG_SPILLED) {
            uint32_t off = s_extra_base + (uint32_t)core->slots[p].spill_idx * 4u;
            if (dens() && off <= 60u) put16(xt_s32i_n(XT_RET + p, XT_SP, off));
            else                      put24(xt_s32i(XT_RET + p, XT_SP, off));
        } else if (phys != REG_NONE && phys != (uint8_t)(XT_RET + p)) {
            put_move(phys, XT_RET + p);
        }
    }
}

static void emit_epilogue(void) {
    if (s_frame) {
        for (int i = 0; i < s_saved_count; i++) {
            uint32_t off = s_callee_base + (uint32_t)i * 4u;
            if (dens() && off <= 60u) put16(xt_l32i_n(s_saved_callee[i], XT_SP, off));
            else                      put24(xt_l32i(s_saved_callee[i], XT_SP, off));
        }
        if (s_has_calls) {
            if (dens() && s_ra_off <= 60u) put16(xt_l32i_n(XT_RA, XT_SP, s_ra_off));
            else                           put24(xt_l32i(XT_RA, XT_SP, s_ra_off));
        }
        emit_add_imm(XT_SP, XT_SP, (int32_t)s_frame);
    }
    if (dens()) put16(xt_ret_n());
    else        put24(xt_ret());
}

/* --- Memory accesses ------------------------------------------------------ */
static void emit_mem_op(bool is_store, uint8_t kind, uint32_t value, uint32_t base,
                        uint16_t index, uint8_t scale, int32_t off) {
    uint32_t addr = base;
    if (index != WIRE_NONE) {
        /* Shift into XT_T2, never in place: the index is often a live pinned
         * Flip-Flop (the loop counter), and scaling it in place would destroy it. */
        uint32_t idx = load_int_op(index, XT_T2);
        if (scale) {
            put24(xt_ssai((32u - scale) & 31u));
            put24(xt_sll(XT_T2, idx));
            idx = XT_T2;
        }
        if (dens()) put16(xt_add_n(XT_T2, base, idx));
        else        put24(xt_add(XT_T2, base, idx));
        addr = XT_T2;
        off = 0;
    }

    unsigned width = cf_mem_width(kind);
    unsigned lim = 0, sh = 0;
    switch (kind) {
    case MEM_I8: case MEM_U8:  lim = 255; sh = 0; break;
    case MEM_I16: case MEM_U16: lim = 510; sh = 1; break;
    case MEM_I32: case MEM_U32: lim = 1020; sh = 2; break;
    case MEM_I64:
        cf_die(0, "Xtensa: 64-bit integers in memory are not implemented yet");
    case MEM_F32: case MEM_F64:
        cf_die(0, "Xtensa: floating point is not implemented yet");
    default: cf_die(0, "Xtensa: unsupported memory kind %u", kind);
    }
    if (off < 0 || (unsigned)off > lim || (((unsigned)off) & ((1u << sh) - 1u))) {
        emit_add_imm(XT_T2, addr, off);
        addr = XT_T2;
        off = 0;
    }

    switch (kind) {
    case MEM_U8:  put24(is_store ? xt_s8i(value, addr, (unsigned)off)
                                 : xt_l8ui(value, addr, (unsigned)off)); break;
    case MEM_I8:
        if (is_store) put24(xt_s8i(value, addr, (unsigned)off));
        else { put24(xt_l8ui(value, addr, (unsigned)off)); emit_shift_imm(0, value, value, 24);
               emit_shift_imm(2, value, value, 24); }
        break;
    case MEM_U16: put24(is_store ? xt_s16i(value, addr, (unsigned)off)
                                 : xt_l16ui(value, addr, (unsigned)off)); break;
    case MEM_I16: put24(is_store ? xt_s16i(value, addr, (unsigned)off)
                                 : xt_l16si(value, addr, (unsigned)off)); break;
    case MEM_I32: case MEM_U32:
        if (dens() && (unsigned)off <= 60u) {
            put16(is_store ? xt_s32i_n(value, addr, (unsigned)off)
                           : xt_l32i_n(value, addr, (unsigned)off));
        } else {
            put24(is_store ? xt_s32i(value, addr, (unsigned)off)
                           : xt_l32i(value, addr, (unsigned)off));
        }
        break;
    }
    (void)width;
}

/* --- Per-core emission ---------------------------------------------------- */
static void emit_core_code(IPCore *core) {
    emit_prologue(core);
    core->body_offset = s_off;

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint8_t op = n->op;
        if (n->flags & FLAG_FLOAT)
            cf_die(0, "Xtensa: floating point is not implemented yet (op=%s)", cf_op_name(op));

        switch (op) {
        case OP_NOP: break;

        case OP_CONST: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            emit_li32(rd, (uint32_t)g_cf.consts[n->imm]);
            store_int_dst(n, rd);
            break;
        }
        case OP_COPY: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            if (rd != rs) put_move(rd, rs);
            store_int_dst(n, rd);
            break;
        }

        case OP_ADD: case OP_SUB: case OP_AND: case OP_OR: case OP_XOR:
        case OP_MUL: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t a = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            uint32_t b = load_int_op(n->in1, (a == XT_T2 || rd == XT_T2) ? XT_T1 : XT_T2);
            switch (op) {
            case OP_ADD:
                if (dens()) put16(xt_add_n(rd, a, b));
                else put24(xt_add(rd, a, b));
                break;
            case OP_SUB: put24(xt_sub(rd, a, b)); break;
            case OP_AND: put24(xt_and(rd, a, b)); break;
            case OP_OR:  put24(xt_or(rd, a, b));  break;
            case OP_XOR: put24(xt_xor(rd, a, b)); break;
            case OP_MUL: put24(xt_mull(rd, a, b)); break;
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t a = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            uint32_t b = load_int_op(n->in1, (a == XT_T2 || rd == XT_T2) ? XT_T1 : XT_T2);
            if (op == OP_SDIV) put24(xt_quos(rd, a, b));
            else if (op == OP_SMOD) put24(xt_rems(rd, a, b));
            else if (op == OP_UDIV) put24(xt_quou(rd, a, b));
            else put24(xt_remu(rd, a, b));
            store_int_dst(n, rd);
            break;
        }
        case OP_SHL: case OP_ASR: case OP_LSR: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t val = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            uint32_t amt = load_int_op(n->in1, XT_T2);
            if (op == OP_SHL) { put24(xt_ssl(amt)); put24(xt_sll(rd, val)); }
            else if (op == OP_ASR) { put24(xt_ssr(amt)); put24(xt_sra(rd, val)); }
            else { put24(xt_ssr(amt)); put24(xt_srl(rd, val)); }
            store_int_dst(n, rd);
            break;
        }
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            unsigned kind = (op == OP_SHL_IMM) ? 0u : (op == OP_ASR_IMM) ? 2u : 1u;
            emit_shift_imm(kind, rd, rs, n->aux & 31u);
            store_int_dst(n, rd);
            break;
        }
        case OP_ADD_IMM: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            emit_add_imm(rd, rs, n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_SUB_IMM: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            emit_sub_imm(rd, rs, n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_AND_IMM: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            emit_li32(XT_T2, (uint32_t)n->imm);
            put24(xt_and(rd, rs, XT_T2));
            store_int_dst(n, rd);
            break;
        }
        case OP_NEG: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            put24(xt_neg(rd, rs));
            store_int_dst(n, rd);
            break;
        }
        case OP_ABS: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            put24(xt_abs(rd, rs));
            store_int_dst(n, rd);
            break;
        }
        case OP_BITNOT: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            emit_li32(XT_T2, 0xFFFFFFFFu);
            put24(xt_xor(rd, rs, XT_T2));
            store_int_dst(n, rd);
            break;
        }
        case OP_CLZ: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            put24(xt_nsau(rd, rs));
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTB: case OP_SXTH: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            unsigned bits = (op == OP_SXTB) ? 24u : 16u;
            emit_shift_imm(0, rd, rs, bits);
            emit_shift_imm(2, rd, rd, bits);
            store_int_dst(n, rd);
            break;
        }
        case OP_UXTB: case OP_UXTH: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            unsigned bits = (op == OP_UXTB) ? 24u : 16u;
            emit_shift_imm(0, rd, rs, bits);
            emit_shift_imm(1, rd, rd, bits);
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTW: case OP_UXTW: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, rd == XT_T0 ? XT_T1 : XT_T0);
            if (rd != rs) put_move(rd, rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_LNOT: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            uint32_t rs = load_int_op(n->in0, XT_T1);
            emit_li32(rd, 1);
            put24(xt_bnez(rs, dens() ? 1 : 2)); /* nonzero: skip the zero */
            emit_li32(rd, 0);
            store_int_dst(n, rd);
            break;
        }

        case OP_CMP: case OP_CMP_IMM: {
            uint32_t rd = XT_T0;
            uint32_t a = load_int_op(n->in0, XT_T1);
            uint32_t b;
            if (op == OP_CMP_IMM) { emit_li32(XT_T2, (uint32_t)(int32_t)n->next); b = XT_T2; }
            else                  b = load_int_op(n->in1, XT_T2);
            emit_li32(rd, 1);
            emit_branch_cc(n->aux, a, b, dens() ? 1 : 2); /* true: skip the zero */
            emit_li32(rd, 0);
            store_int_dst(n, rd);
            break;
        }

        case OP_FFLOP_RD: {
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            uint32_t rd = dst_int_reg(n, XT_T0);
            if (!(n->flags & FLAG_PINNED)) {
                if (phys != REG_SPILLED && phys != REG_NONE) {
                    if (rd != phys) put_move(rd, phys);
                } else if (phys == REG_SPILLED) {
                    uint32_t off = s_extra_base + (uint32_t)core->slots[slot].spill_idx * 4u;
                    if (dens() && off <= 60u) put16(xt_l32i_n(rd, XT_SP, off));
                    else                      put24(xt_l32i(rd, XT_SP, off));
                }
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            uint32_t rs = load_int_op(n->in0, XT_T0);
            uint8_t phys = core->slots[slot].phys;
            if (phys != REG_SPILLED && phys != REG_NONE) {
                if (rs != phys) put_move(phys, rs);
            } else if (phys == REG_SPILLED) {
                uint32_t off = s_extra_base + (uint32_t)core->slots[slot].spill_idx * 4u;
                if (dens() && off <= 60u) put16(xt_s32i_n(rs, XT_SP, off));
                else                      put24(xt_s32i(rs, XT_SP, off));
            }
            break;
        }

        case OP_STACK_ADDR: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            emit_add_imm(rd, XT_SP, (int32_t)(s_local_mem_base + (uint32_t)n->imm));
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            emit_li32(rd, (uint32_t)(xt_layout().data + (uint64_t)(uint32_t)n->imm));
            store_int_dst(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            uint32_t rd = dst_int_reg(n, XT_T0);
            emit_li32(rd, (uint32_t)(xt_layout().strings + (uint64_t)(uint32_t)n->imm));
            store_int_dst(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            if (n->aux == 1)
                cf_die(0, "Xtensa: external function addresses are not available in bare-metal images");
            uint32_t rd = dst_int_reg(n, XT_T0);
            emit_li32(rd, (uint32_t)(xt_layout().entry + 32u +
                                     (uint64_t)g_cf.cores[n->imm].jit_offset));
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_LD: {
            uint32_t base = load_int_op(n->in0, XT_T0);
            uint32_t rd = dst_int_reg(n, XT_T2);
            emit_mem_op(false, MEM_AUX_KIND(n->aux), rd, base, n->in1,
                        MEM_AUX_SCALE(n->aux), n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_ST: {
            uint32_t base = load_int_op(n->in0, XT_T0);
            uint32_t val = load_int_op(n->in2, XT_T1);
            emit_mem_op(true, MEM_AUX_KIND(n->aux), val, base, n->in1,
                        MEM_AUX_SCALE(n->aux), n->imm);
            break;
        }

        case OP_LABEL:
            align4();
            s_lbl[n->imm] = s_off;
            break;
        case OP_JMP: {
            align4();
            uint32_t off = s_off;
            put24(xt_j(0));
            add_fixup(XFIX_J, off, (uint32_t)n->imm);
            break;
        }
        case OP_BRZ: case OP_BRNZ: {
            uint32_t rs = load_int_op(n->in0, XT_T0);
            if (!s_measure && dens()) {
                /* BEQZ.N/BNEZ.N are forward-only: target = pc + 4 + imm6. */
                /* The final target can sit up to 3 bytes further away than the
                 * measured one: 4-byte label alignment can absorb shrinkage
                 * between the branch and its target.  Keep a 3-byte margin. */
                int32_t rel = (int32_t)s_measure_lbl[n->imm] - (int32_t)(s_off + 4u);
                if (rel >= 0 && rel <= 60) {
                    uint32_t off = s_off;
                    put16(op == OP_BRZ ? xt_beqz_n(rs, 0) : xt_bnez_n(rs, 0));
                    add_fixup(XFIX_BR6, off, (uint32_t)n->imm);
                    break;
                }
            }
            uint32_t off = s_off;
            put24(op == OP_BRZ ? xt_beqz(rs, 0) : xt_bnez(rs, 0));
            add_fixup(XFIX_BR12, off, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP: {
            uint32_t a = load_int_op(n->in0, XT_T0);
            uint32_t b = load_int_op(n->in1, XT_T1);
            uint32_t off = s_off;
            emit_branch_cc(n->aux, a, b, 0);
            add_fixup(XFIX_BR8, off, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP_IMM: {
            uint32_t a = load_int_op(n->in0, XT_T0);
            emit_li32(XT_T1, (uint32_t)(int32_t)n->next);
            uint32_t off = s_off;
            emit_branch_cc(n->aux, a, XT_T1, 0);
            add_fixup(XFIX_BR8, off, (uint32_t)n->imm);
            break;
        }

        case OP_ARG:
            if (s_argc >= MAX_CALL_ARGS) cf_die(0, "Xtensa: too many call arguments");
            s_args[s_argc++] = (XtArg){n->in0, n->aux};
            break;

        case OP_CORE_CALL: {
            /* Stage in descending order so materialised constants in the
             * scratch registers cannot clobber an already-staged argument. */
            for (int k = s_argc - 1; k >= 0; k--) {
                if (s_args[k].idx >= 6)
                    cf_die(0, "Xtensa: more than 6 call arguments are not implemented yet");
                uint32_t dst = XT_RET + s_args[k].idx;
                uint32_t src = load_int_op(s_args[k].wire, XT_T1);
                if (src != dst) put_move(dst, src);
            }
            s_argc = 0;
            align4();
            uint32_t off = s_off;
            put24(xt_call0(0));
            add_fixup(XFIX_CALL0, off, (uint32_t)n->imm);
            if (n->reg != REG_NONE) store_int_dst(n, XT_RET);
            break;
        }
        case OP_CALL_IND: {
            for (int k = s_argc - 1; k >= 0; k--) {
                if (s_args[k].idx >= 6)
                    cf_die(0, "Xtensa: more than 6 call arguments are not implemented yet");
                uint32_t dst = XT_RET + s_args[k].idx;
                uint32_t src = load_int_op(s_args[k].wire, XT_T1);
                if (src != dst) put_move(dst, src);
            }
            s_argc = 0;
            uint32_t fn = load_int_op(n->in0, XT_T2);
            put24(xt_callx0(fn));
            if (n->reg != REG_NONE) store_int_dst(n, XT_RET);
            break;
        }

        case OP_RET:
            if (n->in0 != WIRE_NONE) {
                uint32_t r = load_int_op(n->in0, XT_T0);
                if (r != XT_RET) put_move(XT_RET, r);
            }
            emit_epilogue();
            break;

        case OP_CORE_TAIL:
            align4();
            add_fixup(XFIX_J_CORE, s_off, (uint32_t)n->imm);
            put24(xt_j(0));
            break;

        default:
            cf_die(0, "Xtensa: op %s is not implemented yet", cf_op_name(op));
        }
    }
}

static void emit_one_core_xtensa(IPCore *core) {
    uint32_t pool_base = s_off;
    s_off += XT_POOL_BYTES;
    s_pool_base = pool_base;
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);

    s_pool_cnt = 0;
    s_fix_cnt = 0;
    s_argc = 0;
    s_measure = false;
    if (dens()) {
        /* Layout pass: emit with 24-bit branches so the branch fixups are
         * never needed, then remember where every label landed.  Later passes
         * only shrink instructions, and labels are 4-aligned, so a forward
         * distance measured here is an upper bound for the final code. */
        s_measure = true;
        emit_core_code(core);
        memcpy(s_measure_lbl, s_lbl, sizeof(s_measure_lbl));
        s_off = core->jit_offset;
        s_pool_cnt = 0;
        s_fix_cnt = 0;
        s_argc = 0;
        s_measure = false;
    }
    emit_core_code(core);

    /* Materialise this core's literal pool. */
    for (uint32_t i = 0; i < s_pool_cnt; i++) {
        uint32_t v = s_pool[i];
        uint32_t at = s_pool_base + i * 4u;
        if (at + 4u > s_off) cf_die(0, "Xtensa: literal pool overlaps code");
        g_cf.jit_buf[at + 0] = (uint8_t)(v & 0xFFu);
        g_cf.jit_buf[at + 1] = (uint8_t)((v >> 8) & 0xFFu);
        g_cf.jit_buf[at + 2] = (uint8_t)((v >> 16) & 0xFFu);
        g_cf.jit_buf[at + 3] = (uint8_t)((v >> 24) & 0xFFu);
    }

    /* Patch relative fixups now that this core's labels are known. */
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint32_t off = s_fix[f].off;
        if (s_fix[f].kind == XFIX_BR6) {
            /* 16-bit density branch: rewrite only two bytes. */
            uint32_t w16 = (uint32_t)g_cf.jit_buf[off] |
                           ((uint32_t)g_cf.jit_buf[off + 1] << 8);
            unsigned s = (w16 >> 8) & 0xFu;
            bool nz = (w16 & 0x40u) != 0;
            int32_t rel = (int32_t)s_lbl[s_fix[f].target] - (int32_t)(off + 4u);
            if (rel < 0 || rel > 63)
                cf_die(0, "Xtensa: density branch out of range (%d)", rel);
            uint32_t insn = nz ? xt_bnez_n(s, (unsigned)rel)
                               : xt_beqz_n(s, (unsigned)rel);
            g_cf.jit_buf[off + 0] = (uint8_t)(insn & 0xFFu);
            g_cf.jit_buf[off + 1] = (uint8_t)((insn >> 8) & 0xFFu);
            continue;
        }
        uint32_t word = (uint32_t)g_cf.jit_buf[off] |
                        ((uint32_t)g_cf.jit_buf[off + 1] << 8) |
                        ((uint32_t)g_cf.jit_buf[off + 2] << 16);
        switch (s_fix[f].kind) {
        case XFIX_J: {
            int32_t rel = (int32_t)s_lbl[s_fix[f].target] - (int32_t)(off + 4u);
            if (rel & 3) cf_die(0, "Xtensa: unaligned J target");
            int32_t imm = rel >> 2;
            if (imm < -32768 || imm > 32767) cf_die(0, "Xtensa: J out of range");
            word |= ((uint32_t)imm & 0xFFFFu) << 8;
            break;
        }
        case XFIX_J_CORE: {
            int32_t rel = (int32_t)g_cf.cores[s_fix[f].target].jit_offset - (int32_t)(off + 4u);
            if (rel & 3) cf_die(0, "Xtensa: unaligned tail-call target");
            int32_t imm = rel >> 2;
            if (imm < -32768 || imm > 32767) cf_die(0, "Xtensa: J out of range");
            word |= ((uint32_t)imm & 0xFFFFu) << 8;
            break;
        }
        case XFIX_CALL0: {
            int32_t rel = (int32_t)g_cf.cores[s_fix[f].target].jit_offset - (int32_t)(off + 4u);
            if (rel < -524288 || rel > 524287) cf_die(0, "Xtensa: CALL0 out of range");
            word |= ((uint32_t)rel & 0xFFFFFu) << 4;
            break;
        }
        case XFIX_L32R: {
            int32_t target = (int32_t)(s_pool_base + s_fix[f].target * 4u);
            int32_t base = (int32_t)((off + 3u) & ~3u);
            int32_t rel = target - base;
            if (rel & 3) cf_die(0, "Xtensa: unaligned literal");
            int32_t imm = rel >> 2;
            if (imm < -32768 || imm > 32767) cf_die(0, "Xtensa: L32R out of range");
            word |= ((uint32_t)imm & 0xFFFFu) << 8;
            break;
        }
        case XFIX_BR8: {
            int32_t rel = (int32_t)s_lbl[s_fix[f].target] - (int32_t)(off + 4u);
            if (rel < -128 || rel > 127) cf_die(0, "Xtensa: branch out of range (%d)", rel);
            word |= ((uint32_t)rel & 0xFFu) << 16;
            break;
        }
        case XFIX_BR12: {
            int32_t rel = (int32_t)s_lbl[s_fix[f].target] - (int32_t)(off + 4u);
            if (rel < -2048 || rel > 2047) cf_die(0, "Xtensa: branch out of range (%d)", rel);
            word |= ((uint32_t)rel & 0xFFFu) << 12;
            break;
        }
        default: cf_die(0, "Xtensa: bad fixup %u", s_fix[f].kind);
        }
        g_cf.jit_buf[off + 0] = (uint8_t)(word & 0xFFu);
        g_cf.jit_buf[off + 1] = (uint8_t)((word >> 8) & 0xFFu);
        g_cf.jit_buf[off + 2] = (uint8_t)((word >> 16) & 0xFFu);
    }
}

void cf_bitstream_emit_xtensa(void) {
    cf_fabric_write_enable();
    s_off = 0;
    s_end = cf_jit_capacity();
    memset((void *)s_lbl, 0, sizeof(s_lbl));
    memset((void *)s_measure_lbl, 0, sizeof(s_measure_lbl));
    s_measure = false;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (cf_core_has_body(core)) emit_one_core_xtensa(core);
    }
    g_cf.jit_len = s_off;
}
