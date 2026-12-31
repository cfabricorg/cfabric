/* ============================================================================
 * CFabric — 3-Pass FPGA Logic Synthesis Optimizer (Zero Malloc)
 * Passes per IP Core:
 *   1. Copy Bypass, Constant Prop, Strength Reduction, Immediate ALU,
 *      Fused Compare-Branch / Compare-MUX, Base+Offset Memory Folding
 *   2. Integer & Floating-Point DSP Slice Fusion (MADD, MSUB, ADD_SHL, FMADD, FMSUB)
 *   3. Backwards Liveness Dead-Wire Pruning (DCE)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "core_queue.h"
#include "policy.h"

#include <math.h>
#include "memory_effects.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Pass 0: Validate Outlined Parallel Regions (--parallel)
 *
 * A wrongly parallelized loop is a silent data race, so every `__cf_par_*`
 * core is proven safe before any optimization runs. Anything unproven aborts
 * compilation with a diagnostic: the user asked for parallelism, and a race is
 * never an acceptable answer.
 *   - no store may address global/string-pool memory (frame and captured
 *     pointer targets are fine),
 *   - no call to a core that is not pure,
 *   - no call to an extern outside the pure-math/libc whitelist,
 *   - no MMIO / port I/O.
 * ============================================================================ */
/* Spatial unroll duplicates a body into one FSM state. That is only sound when
 * every lane is independent and touches no shared resource: no memory port (one
 * address per cycle), no call (no second FSM wired in), no I/O. The frontend
 * filters on tokens; this is the netlist-level backstop (macros, pointers). */
static void cf_opt_validate_unrolled(void) {
    if (g_cf.par_threads <= 1) return;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->par_unrolled < 2) continue;
        uint32_t lo = core->par_unroll_start > core->start_node
                        ? core->par_unroll_start : core->start_node;
        uint32_t hi = core->par_unroll_end > lo ? core->par_unroll_end : core->end_node;
        for (uint32_t i = lo; i < hi; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint8_t op = n->op;
            bool bad = (op == OP_MEM_LD || op == OP_MEM_ST || op == OP_VLOAD || op == OP_DOT_F32 || cf_op_is_opaque(op) ||
                        op == OP_VSTORE || op == OP_CORE_CALL || op == OP_CORE_TAIL ||
                        op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_ARG || op == OP_ALLOCA ||
                        op == OP_PEEK8 || op == OP_PEEK32 || op == OP_PEEK64 ||
                        op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 ||
                        op == OP_INB || op == OP_OUTB || op == OP_OUTW);
            if (bad) {
                cf_die(0, "--parallel: cannot spatially unroll loop in '%s': the body "
                          "reaches memory, a call or I/O, which the RTL has only one "
                          "port for (remove --parallel or the unroll factor)",
                       core->name);
            }
        }
    }
}

static void cf_opt_validate_parallel(void) {
    if (g_cf.par_threads <= 0) return;

    bool any = false;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined && strncmp(g_cf.cores[c].name, "__cf_par_", 9) == 0) {
            any = true;
            break;
        }
    }
    if (!any) return;

    /* Fixpoint: core purity = no shared store, pure externs, pure callees. */
    static bool pure[MAX_CORES];
    for (uint32_t c = 0; c < g_cf.core_count; c++) pure[c] = true;
    for (bool changed = true; changed; ) {
        changed = false;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            if (!pure[c] || !g_cf.cores[c].is_defined) continue;
            IPCore *core = &g_cf.cores[c];
            for (uint32_t i = core->start_node; i < core->end_node; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                bool bad = cf_op_is_opaque(n->op) || cf_mem_is_volatile(n);
                if ((cf_memory_access(n).effects & CF_MEM_WRITE) && cf_par_addr_shared(n->in0, 0)) {
                    bad = true;
                } else if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) {
                    /* passing a global to a callee: it may write through it */
                    bad = true;
                } else if (n->op == OP_EXTERN_CALL) {
                    if (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
                        !cf_par_extern_pure(g_cf.externs[n->imm].name)) bad = true;
                } else if (n->op == OP_INB || n->op == OP_PEEK8 ||
                           n->op == OP_PEEK32 || n->op == OP_PEEK64) {
                    /* reads of device memory are not proven side-effect free */
                    continue;
                } else if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                           n->imm >= 0 && (uint32_t)n->imm < g_cf.core_count &&
                           !pure[n->imm]) {
                    bad = true;
                }
                if (bad) { pure[c] = false; changed = true; break; }
            }
        }
    }

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || strncmp(core->name, "__cf_par_", 9) != 0) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (cf_op_is_opaque(n->op))
                cf_die(0, "--parallel: loop '%s' contains inline assembly", core->name);
            if (cf_mem_is_volatile(n))
                cf_die(0, "--parallel: loop '%s' accesses volatile memory", core->name);
            if ((cf_memory_access(n).effects & CF_MEM_WRITE) && cf_par_addr_shared(n->in0, 0)) {
                cf_die(0, "--parallel: loop '%s' stores to global memory; it cannot be "
                          "parallelized safely (use a per-iteration index into a buffer "
                          "or remove --parallel)", core->name);
            }
            if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) {
                cf_die(0, "--parallel: loop '%s' passes global memory to a function; "
                          "the callee may write through it, so the iterations are not "
                          "independent (remove --parallel)", core->name);
            }
            if (n->op == OP_EXTERN_CALL &&
                (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
                 !cf_par_extern_pure(g_cf.externs[n->imm].name))) {
                cf_die(0, "--parallel: loop '%s' calls impure extern '%s'; it cannot be "
                          "parallelized safely (remove --parallel)", core->name,
                       (n->imm >= 0 && (uint32_t)n->imm < g_cf.extern_count)
                           ? g_cf.externs[n->imm].name : "?");
            }
            if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                n->imm >= 0 && (uint32_t)n->imm < g_cf.core_count && !pure[n->imm]) {
                cf_die(0, "--parallel: loop '%s' calls '%s', which writes shared state; "
                          "it cannot be parallelized safely (remove --parallel)",
                       core->name, g_cf.cores[n->imm].name);
            }
            if (n->op == OP_INB || n->op == OP_OUTB || n->op == OP_OUTW) {
                cf_die(0, "--parallel: loop '%s' performs port I/O; it cannot be "
                          "parallelized (remove --parallel)", core->name);
            }
        }
    }
}

static uint16_t resolve_copy(uint16_t w) {
    /* A COPY cycle can be formed by CSE substitution across a loop back
     * edge (a dominating write inside the loop substituted for a read at
     * the loop head).  Bound the chase by the node count and bail out to
     * WIRE_NONE instead of spinning forever. */
    uint32_t steps = 0;
    while (w != WIRE_NONE && g_cf.nodes[w].op == OP_COPY) {
        if (++steps > g_cf.node_count) return WIRE_NONE;
        w = g_cf.nodes[w].in0;
    }
    return w;
}

static int is_pow2(int64_t v) {
    if (v <= 0 || (v & (v - 1)) != 0) return -1;
    int k = 0;
    uint64_t u = (uint64_t)v;
    while ((u & 1u) == 0) { u >>= 1; k++; }
    return k;
}

static uint8_t invert_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return CC_NE;
    case CC_NE: return CC_EQ;
    case CC_LT: return CC_GE;
    case CC_GE: return CC_LT;
    case CC_LE: return CC_GT;
    case CC_GT: return CC_LE;
    case CC_LO: return CC_HS;
    case CC_HS: return CC_LO;
    case CC_LS: return CC_HI;
    case CC_HI: return CC_LS;
    case CC_NGT: return CC_GT;
    case CC_NGE: return CC_GE;
    case CC_NLT: return CC_LT;
    case CC_NLE: return CC_LE;
    default:    return CC_NE;
    }
}

/* Return whether OP_FCMP(fcmp_cc) fused with BRZ/BRNZ can be represented as
 * OP_BR_FCMP on the current target, writing the resulting condition to *out_cc.
 * Inverting an ordered FP comparison must also match NaNs (CC_N*), which is
 * only lowered on backends that implement those condition codes. */
static bool can_fuse_br_fcmp(uint8_t br_op, uint8_t fcmp_cc, uint8_t *out_cc) {
    if (br_op == OP_BRNZ) {
        *out_cc = fcmp_cc;
        return true;
    }
    if (fcmp_cc == CC_EQ) { *out_cc = CC_NE; return true; }
    if (fcmp_cc == CC_NE) { *out_cc = CC_EQ; return true; }
    if (fcmp_cc == CC_NGT || fcmp_cc == CC_NGE ||
        fcmp_cc == CC_NLT || fcmp_cc == CC_NLE) {
        *out_cc = invert_cc(fcmp_cc);
        return true;
    }
    if (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) {
        switch (fcmp_cc) {
        case CC_LT: *out_cc = CC_NLT; return true;
        case CC_LE: *out_cc = CC_NLE; return true;
        case CC_GT: *out_cc = CC_NGT; return true;
        case CC_GE: *out_cc = CC_NGE; return true;
        default:    return false;
        }
    }
    return false;
}

static int eval_cmp(uint8_t cc, int64_t a, int64_t b) {
    switch (cc) {
    case CC_EQ: return a == b;
    case CC_NE: return a != b;
    case CC_LT: return a < b;
    case CC_LE: return a <= b;
    case CC_GT: return a > b;
    case CC_GE: return a >= b;
    case CC_LO: return (uint64_t)a < (uint64_t)b;
    case CC_LS: return (uint64_t)a <= (uint64_t)b;
    case CC_HI: return (uint64_t)a > (uint64_t)b;
    case CC_HS: return (uint64_t)a >= (uint64_t)b;
    default:    return 0;
    }
}

static bool is_int_const(uint16_t w, int64_t *out) {
    if (w == WIRE_NONE) return false;
    Node *n = &g_cf.nodes[w];
    if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
        *out = g_cf.consts[n->imm];
        return true;
    }
    return false;
}

/* Bits forced on by a constant OR survive regardless of the payload.
 * This also handles low tag bits after a runtime helper is inlined. */
static uint64_t opt_forced_bits(uint16_t w) {
    if (w == WIRE_NONE) return 0;
    const Node *n = &g_cf.nodes[w];
    int64_t bits;
    if (n->op == OP_OR && (is_int_const(n->in1, &bits) || is_int_const(n->in0, &bits)))
        return (uint64_t)bits;
    return 0;
}

/* (a ^ b) == 0 is a == b, and testing a comparison against zero repeats or
 * inverts it. */
static bool fold_zero_test(Node *n, uint32_t bb_start) {
    if (n->in0 == WIRE_NONE || n->in0 < bb_start) return false;
    bool equal = n->op == OP_LNOT || n->aux == CC_EQ;
    if (!equal && n->aux != CC_NE) return false;
    const Node *source = &g_cf.nodes[n->in0];
    if (source->flags & FLAG_FLOAT) return false;
    if (source->op == OP_XOR && source->in0 != WIRE_NONE && source->in1 != WIRE_NONE) {
        n->op  = OP_CMP;
        n->aux = equal ? CC_EQ : CC_NE;
        n->in0 = source->in0;
        n->in1 = source->in1;
        n->imm = 0;
        return true;
    }
    if (source->op != OP_CMP && source->op != OP_CMP_IMM) return false;
    n->op  = source->op;
    n->aux = equal ? invert_cc(source->aux) : source->aux;
    n->in0 = source->in0;
    n->in1 = source->in1;
    n->imm = source->imm;
    return true;
}

static bool is_fp_const_val(uint16_t w, double *out) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_CONST && (n->flags & FLAG_FLOAT)) {
        if (n->flags & FLAG_F32) {
            uint32_t bits = (uint32_t)g_cf.consts[n->imm];
            float f = 0.0f;
            memcpy(&f, &bits, 4);
            *out = (double)f;
        } else {
            double d = 0.0;
            memcpy(&d, &g_cf.consts[n->imm], 8);
            *out = d;
        }
        return true;
    }
    return false;
}

static bool fp_bits_is_nan_f32(uint32_t bits) {
    uint32_t exp = bits & 0x7F800000u;
    return exp == 0x7F800000u && (bits & 0x007FFFFFu) != 0;
}

static bool fp_bits_is_nan_f64(uint64_t bits) {
    uint64_t exp = bits & 0x7FF0000000000000ULL;
    return exp == 0x7FF0000000000000ULL && (bits & 0x000FFFFFFFFFFFFFULL) != 0;
}

/* Fold an f32 binary op in float precision. Returns false for NaN inputs
 * (payload/quieting is host-libm dependent, so leave it to the backend). */
static bool fold_f32_binop(uint8_t op, uint32_t ab, uint32_t bb, uint32_t *out) {
    if (fp_bits_is_nan_f32(ab) || fp_bits_is_nan_f32(bb)) return false;
    float a = 0.0f, b = 0.0f;
    memcpy(&a, &ab, 4);
    memcpy(&b, &bb, 4);
    float r = 0.0f;
    switch (op) {
    case OP_FADD: r = a + b; break;
    case OP_FSUB: r = a - b; break;
    case OP_FMUL: r = a * b; break;
    case OP_FDIV: r = a / b; break;
    case OP_FMIN:
        r = a < b ? a : b;
        if (a == 0.0f && b == 0.0f) {
            /* fmin(-0,+0) == -0: OR the sign bits. */
            uint32_t as = 0, bs = 0;
            memcpy(&as, &a, 4);
            memcpy(&bs, &b, 4);
            uint32_t rs = as | bs;
            memcpy(&r, &rs, 4);
        }
        break;
    case OP_FMAX:
        r = a > b ? a : b;
        if (a == 0.0f && b == 0.0f) {
            /* fmax(-0,+0) == +0: AND the sign bits. */
            uint32_t as = 0, bs = 0;
            memcpy(&as, &a, 4);
            memcpy(&bs, &b, 4);
            uint32_t rs = as & bs;
            memcpy(&r, &rs, 4);
        }
        break;
    default: return false;
    }
    memcpy(out, &r, 4);
    return true;
}

/* Fold an f64 binary op in double precision. Same NaN guard as f32. */
static bool fold_f64_binop(uint8_t op, uint64_t ab, uint64_t bb, uint64_t *out) {
    if (fp_bits_is_nan_f64(ab) || fp_bits_is_nan_f64(bb)) return false;
    double a = 0.0, b = 0.0;
    memcpy(&a, &ab, 8);
    memcpy(&b, &bb, 8);
    double r = 0.0;
    switch (op) {
    case OP_FADD: r = a + b; break;
    case OP_FSUB: r = a - b; break;
    case OP_FMUL: r = a * b; break;
    case OP_FDIV: r = a / b; break;
    case OP_FMIN:
        r = a < b ? a : b;
        if (a == 0.0 && b == 0.0) {
            uint64_t as = 0, bs = 0;
            memcpy(&as, &a, 8);
            memcpy(&bs, &b, 8);
            uint64_t rs = as | bs;
            memcpy(&r, &rs, 8);
        }
        break;
    case OP_FMAX:
        r = a > b ? a : b;
        if (a == 0.0 && b == 0.0) {
            uint64_t as = 0, bs = 0;
            memcpy(&as, &a, 8);
            memcpy(&bs, &b, 8);
            uint64_t rs = as & bs;
            memcpy(&r, &rs, 8);
        }
        break;
    default: return false;
    }
    memcpy(out, &r, 8);
    return true;
}

/* Build a folded FP constant preserving the node's f32/f64 domain. */
static void fold_to_fp_const(Node *n, uint64_t bits, bool is_f32) {
    n->op    = OP_CONST;
    n->flags = FLAG_PURE | FLAG_FLOAT | (is_f32 ? FLAG_F32 : 0);
    n->in0   = WIRE_NONE;
    n->in1   = WIRE_NONE;
    n->in2   = WIRE_NONE;
    n->imm   = (int32_t)cf_add_const((int64_t)bits);
    g_cf.stat_const_fold++;
}

static bool is_barrier_op(uint8_t op) {
    return op == OP_LABEL || op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP ||
           op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
           op == OP_CALL_IND || op == OP_RET || op == OP_ALLOCA ||
           op == OP_TLS_ADDR || op == OP_MEM_BLOCK || op == OP_X87 ||
           cf_op_is_atomic(op) || cf_op_is_opaque(op);
}

static bool is_vn_eligible(const Node *n) {
    switch (n->op) {
    case OP_FFLOP_RD:
    case OP_GLOB_ADDR: case OP_STACK_ADDR: case OP_STR_ADDR: case OP_VA_BASE: case OP_LABEL_ADDR:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
    case OP_POPCNT: case OP_CTZ: case OP_CLZ:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: case OP_AND_IMM:
    case OP_SXTB: case OP_SXTH: case OP_SXTW: case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG: case OP_FABS:
    case OP_FSQRT: case OP_FFLOOR: case OP_FMIN: case OP_FMAX:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU: case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: case OP_DSP_MADD: case OP_DSP_MSUB:
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        return true;
    case OP_CONST:
        if (n->flags & FLAG_FLOAT) return true; /* deduplicate FP literals in same BB */
        return g_cf.consts[n->imm] < -65536LL || g_cf.consts[n->imm] > 65535LL;
    default:
        return false;
    }
}

static inline bool opt_addsub_imm_ok(int64_t v) {
    /* x86-64 add/sub encode any sign-extended imm32 (not the Verilog target,
     * which keeps the host arch but has its own immediate rules). */
    if (g_cf.target_arch == ARCH_X64 && !(g_cf.cli_flags & CLI_VERILOG) &&
        v >= 0 && v <= INT32_MAX) return true;
    if (v >= 0 && v <= 4095) return true;
    return g_cf.target_arch == ARCH_ARM64 && v >= 0 && v <= 0xfff000LL && (v & 0xfffLL) == 0;
}

static bool is_comm_op(uint8_t op) {
    return op == OP_ADD || op == OP_MUL || op == OP_AND || op == OP_OR || op == OP_XOR ||
           op == OP_FADD || op == OP_FMUL;
}

static CF_SCRATCH(uint32_t, s_opt_lbl_pos, MAX_LABELS);
static CF_SCRATCH(uint32_t, s_opt_lbl_uses, MAX_LABELS);

/* Branch table for LICM's single-entry check: s_min_branch_pos[p] holds the
 * earliest branch position that targets node p (UINT32_MAX = none). A loop
 * [t..i] is single-entry exactly when every p in [t..i] satisfies
 * min_branch_pos[p] >= t -- one scan of the loop body instead of one scan of
 * the whole core per loop. */
static CF_SCRATCH(uint32_t, s_min_branch_pos, MAX_NODES);
static CF_SCRATCH(uint8_t, s_val_width, MAX_NODES);

enum {
    VW_U8  = 1 << 0,
    VW_I8  = 1 << 1,
    VW_U16 = 1 << 2,
    VW_I16 = 1 << 3,
    VW_U32 = 1 << 4,
    VW_I32 = 1 << 5,
    VW_ALL = 0x3F
};

static uint8_t vw_from_const(int64_t c) {
    uint8_t w = 0;
    if (c >= 0 && c <= 255)                 w |= VW_U8;
    if (c >= -128 && c <= 127)              w |= VW_I8;
    if (c >= 0 && c <= 65535)               w |= VW_U16;
    if (c >= -32768 && c <= 32767)          w |= VW_I16;
    if (c >= 0 && c <= 0xFFFFFFFFLL)        w |= VW_U32;
    if (c >= -2147483648LL && c <= 2147483647LL) w |= VW_I32;
    return w;
}

static uint8_t vw_from_mask(uint64_t m) {
    if (m <= 0x7FULL)       return VW_ALL;
    if (m <= 0xFFULL)       return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    if (m <= 0x7FFFULL)     return VW_U16 | VW_I16 | VW_U32 | VW_I32;
    if (m <= 0xFFFFULL)     return VW_U16 | VW_U32 | VW_I32;
    if (m <= 0x7FFFFFFFULL) return VW_U32 | VW_I32;
    if (m <= 0xFFFFFFFFULL) return VW_U32;
    return 0;
}

static uint8_t vw_from_mem_kind(uint8_t mk) {
    switch (mk) {
    case MEM_U8:  return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    case MEM_I8:  return VW_I8 | VW_I16 | VW_I32;
    case MEM_U16: return VW_U16 | VW_U32 | VW_I32;
    case MEM_I16: return VW_I16 | VW_I32;
    case MEM_U32: return VW_U32;
    case MEM_I32: return VW_I32;
    default:      return 0;
    }
}

static bool vw_is_ext(uint8_t op) {
    return op == OP_SXTB || op == OP_SXTH || op == OP_SXTW ||
           op == OP_UXTB || op == OP_UXTH || op == OP_UXTW;
}

static uint8_t opt_eval_width(uint32_t idx, const uint8_t *slot_width) {
    const Node *n = &g_cf.nodes[idx];
    if (n->flags & (FLAG_DEAD | FLAG_FLOAT)) return 0;
    switch (n->op) {
    case OP_COPY:
        return (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
    case OP_CONST:
        return vw_from_const(g_cf.consts[n->imm]);
    case OP_MEM_LD:
        return vw_from_mem_kind(MEM_AUX_KIND(n->aux));
    case OP_UXTB: return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    case OP_SXTB: return VW_I8 | VW_I16 | VW_I32;
    case OP_UXTH: return VW_U16 | VW_U32 | VW_I32;
    case OP_SXTH: return VW_I16 | VW_I32;
    case OP_UXTW: return VW_U32;
    case OP_SXTW: return VW_I32;
    case OP_AND_IMM:
        return vw_from_mask((uint64_t)g_cf.consts[n->imm]);
    case OP_AND: {
        uint8_t w0 = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        uint8_t w1 = (n->in1 != WIRE_NONE) ? s_val_width[n->in1] : 0;
        uint8_t u = (w0 | w1) & (VW_U8 | VW_U16 | VW_U32);
        uint8_t r = u;
        if (u & VW_U8)  r |= VW_U16 | VW_I16 | VW_U32 | VW_I32;
        if (u & VW_U16) r |= VW_U32 | VW_I32;
        return r;
    }
    case OP_OR: case OP_XOR: case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1: {
        uint8_t w0 = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        uint8_t w1 = (n->in1 != WIRE_NONE) ? s_val_width[n->in1] : 0;
        return w0 & w1;
    }
    case OP_NEG: {
        uint8_t w = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        if (w & (VW_I8 | VW_U8))   return VW_I16 | VW_I32;
        if (w & (VW_I16 | VW_U16)) return VW_I32;
        return 0;
    }
    case OP_ABS: {
        uint8_t w = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        if (w & (VW_I8 | VW_U8 | VW_I16 | VW_U16)) return VW_I32;
        return 0;
    }
    case OP_ADD: case OP_SUB: {
        uint8_t w0 = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        uint8_t w1 = (n->in1 != WIRE_NONE) ? s_val_width[n->in1] : 0;
        uint8_t narrow = VW_I8 | VW_U8 | VW_I16 | VW_U16;
        if ((w0 & narrow) && (w1 & narrow)) return VW_I32;
        return 0;
    }
    case OP_ASR_IMM: {
        uint8_t w = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        if (w & VW_I8)  return VW_I8 | VW_I16 | VW_I32;
        if (w & VW_I16) return VW_I16 | VW_I32;
        if (w & VW_I32) return VW_I32;
        return 0;
    }
    case OP_LSR_IMM: {
        uint8_t k = n->aux & 63u;
        if (k >= 56) return vw_from_mask(0xFFULL);
        if (k >= 48) return vw_from_mask(0xFFFFULL);
        if (k >= 33) return vw_from_mask(0x7FFFFFFFULL);
        if (k >= 32) return vw_from_mask(0xFFFFFFFFULL);
        return 0;
    }
    case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
    case OP_POPCNT: case OP_CTZ: case OP_CLZ:
        return VW_ALL;
    case OP_FFLOP_RD:
        return (n->imm >= 0 && n->imm < MAX_LOCALS) ? slot_width[n->imm] : 0;
    default:
        return 0;
    }
}

static bool s_globals_hoisted = false;

static void cf_layout_static_bss(void) {
    static uint8_t s_glob_has_init[MAX_GLOBALS];
    g_cf.static_bss_size = 0;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        g_cf.globals[i].in_static_bss  = 0;
        g_cf.globals[i].static_bss_off = 0;
    }
    if (!((g_cf.cli_flags & CLI_HOSTED_OBJ) && g_cf.target_arch == ARCH_ARM64 &&
          !cf_arm64_object_pipeline_active()) || g_cf.global_count == 0) {
        return;
    }
    memset(s_glob_has_init, 0, g_cf.global_count);
    uint32_t init_count = 0;
    const GlobalInit *inits = cf_global_initializers(&init_count);
    for (uint32_t i = 0; i < init_count; i++) {
        int32_t gid = cf_global_at_offset(inits[i].data_off);
        if (gid >= 0) s_glob_has_init[gid] = 1;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        GlobalVar *var = &g_cf.globals[i];
        if (var->replacement || !var->is_static || var->thread_local || var->section ||
            var->has_init || s_glob_has_init[i] ||
            var->byte_size == 0 || var->byte_size > 256u) {
            continue;
        }
        uint32_t align = var->alignment ? (uint32_t)var->alignment : cf_type_align(var->type);
        if (align < 1u) align = 1u;
        if (align > 16u) continue;
        uint32_t off = (g_cf.static_bss_size + align - 1u) & ~(align - 1u);
        var->static_bss_off = off;
        var->in_static_bss  = 1;
        g_cf.static_bss_size = off + var->byte_size;
    }
}

static void cf_compute_global_addr_taken(void) {
    if (cf_arm64_object_pipeline_active() || !cf_object_batch_is_whole_tu()) {
        for (uint32_t i = 0; i < g_cf.global_count; i++) g_cf.globals[i].addr_taken = 1;
        return;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) g_cf.globals[i].addr_taken = 0;
    uint32_t init_count = 0;
    const GlobalInit *inits = cf_global_initializers(&init_count);
    for (uint32_t i = 0; i < init_count; i++) {
        if (inits[i].sym_kind == INIT_GLOBAL) {
            uint32_t def = cf_global_definition(inits[i].sym_id);
            if (def < g_cf.global_count) g_cf.globals[def].addr_taken = 1;
        }
    }
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core)) continue;
        uint32_t start = core->start_node, end = core->end_node;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint16_t ops[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                uint16_t w = ops[k];
                if (w == WIRE_NONE || w < start || w >= end) continue;
                const Node *wn = &g_cf.nodes[w];
                if ((wn->flags & FLAG_DEAD) || wn->op != OP_GLOB_ADDR) continue;
                bool direct_mem = (n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                                  k == 0 && w != n->in1 && w != n->in2;
                if (!direct_mem) {
                    int32_t gid = cf_global_at_offset((uint32_t)wn->imm);
                    if (gid >= 0) g_cf.globals[gid].addr_taken = 1;
                }
            }
        }
    }
}

/* True when two memory base wires denote the same address.  The synthesizer
 * re-materialises a stack base per access instead of threading one wire, so
 * two OP_STACK_ADDR nodes with the same frame offset are the same slot even
 * though their wire ids differ; without this, load-CSE and store-to-load
 * forwarding miss every access after the first re-materialisation. */
static bool mem_base_same(uint16_t a, uint16_t b) {
    if (a == b) return true;
    if (a == WIRE_NONE || b == WIRE_NONE) return false;
    const Node *na = &g_cf.nodes[a], *nb = &g_cf.nodes[b];
    return na->op == OP_STACK_ADDR && nb->op == OP_STACK_ADDR && na->imm == nb->imm;
}

/* Exact non-aliasing check for two memory accesses */
static bool mem_bases_disjoint(uint16_t b1, uint16_t idx1, int32_t off1, uint8_t aux1,
                               uint16_t b2, uint16_t idx2, int32_t off2, uint8_t aux2) {
    if (b1 == WIRE_NONE || b2 == WIRE_NONE) return false;
    const Node *n1 = &g_cf.nodes[b1], *n2 = &g_cf.nodes[b2];
    if (n1->op == OP_STACK_ADDR && n2->op == OP_GLOB_ADDR) return true;
    if (n1->op == OP_GLOB_ADDR  && n2->op == OP_STACK_ADDR) return true;
    uint32_t w1 = cf_mem_width(MEM_AUX_KIND(aux1));
    uint32_t w2 = cf_mem_width(MEM_AUX_KIND(aux2));
    if (n1->op == OP_STACK_ADDR && n2->op == OP_STACK_ADDR &&
        idx1 == WIRE_NONE && idx2 == WIRE_NONE) {
        int64_t a1 = (int64_t)n1->imm + (int64_t)off1;
        int64_t a2 = (int64_t)n2->imm + (int64_t)off2;
        if (a1 + (int64_t)w1 <= a2 || a2 + (int64_t)w2 <= a1) return true;
    }
    if (n1->op == OP_GLOB_ADDR && n2->op == OP_GLOB_ADDR) {
        int32_t g1 = cf_global_at_offset((uint32_t)n1->imm);
        int32_t g2 = cf_global_at_offset((uint32_t)n2->imm);
        if (g1 >= 0 && g2 >= 0) {
            if (g1 != g2) return true;
            if (idx1 == WIRE_NONE && idx2 == WIRE_NONE) {
                int64_t a1 = (int64_t)(uint32_t)n1->imm + (int64_t)off1;
                int64_t a2 = (int64_t)(uint32_t)n2->imm + (int64_t)off2;
                if (a1 + (int64_t)w1 <= a2 || a2 + (int64_t)w2 <= a1) return true;
            }
        }
    }
    if (!s_globals_hoisted && cf_object_batch_is_whole_tu() && !cf_arm64_object_pipeline_active()) {
        if (n1->op == OP_GLOB_ADDR && n2->op != OP_GLOB_ADDR) {
            int32_t g1 = cf_global_at_offset((uint32_t)n1->imm);
            if (g1 >= 0 && g_cf.globals[g1].is_static && !g_cf.globals[g1].addr_taken)
                return true;
        }
        if (n2->op == OP_GLOB_ADDR && n1->op != OP_GLOB_ADDR) {
            int32_t g2 = cf_global_at_offset((uint32_t)n2->imm);
            if (g2 >= 0 && g_cf.globals[g2].is_static && !g_cf.globals[g2].addr_taken)
                return true;
        }
    }
    return false;
}

/* Single-predecessor forward-branch snapshot for Cross-BB Dominating Load-CSE */
#define DOM_SNAP_MAX 8
typedef struct {
    int32_t  lbl_id;
    uint32_t br_pos;
    int      lc_cnt;
    uint16_t lc_wire[16], lc_base[16], lc_idx[16];
    int32_t  lc_imm[16];
    uint8_t  lc_aux[16];
    int      vn_cnt;
    uint16_t vn_wire[48];
} DomSnap;

static CF_SCRATCH(uint32_t, s_flop_epoch, MAX_LOCALS);

static void pass_const_and_sr(uint32_t start, uint32_t end, uint8_t num_params, uint16_t num_locals) {
    uint32_t bb_start = start;
    uint16_t nloc = num_locals < MAX_LOCALS ? num_locals : MAX_LOCALS;

    /* Pre-count label uses & positions for Cross-BB Dominating Load-CSE */
    bool has_label = false;
    bool has_fflop_wr = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        s_val_width[i] = 0;
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            s_opt_lbl_uses[n->imm] = n->aux ? 2 : 0;
            has_label = true;
        } else if (n->op == OP_FFLOP_WR) {
            has_fflop_wr = true;
        }
    }
    if (has_label) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
                n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
                s_opt_lbl_uses[n->imm]++;
            } else if (n->op == OP_SWITCH_TBL) {
                uint32_t tid = (uint32_t)n->imm;
                s_opt_lbl_uses[g_cf.switch_tables[tid].default_lbl]++;
                uint32_t off = g_cf.switch_tables[tid].entry_offset;
                uint32_t cnt = g_cf.switch_tables[tid].count;
                for (uint32_t k = 0; k < cnt; k++) s_opt_lbl_uses[g_cf.switch_labels[off + k]]++;
            }
        }
    }

    /* Infer guaranteed value widths of non-parameter Flip-Flop slots from all writers */
    uint8_t slot_width[MAX_LOCALS];
    uint8_t slot_saw_wr[MAX_LOCALS];
    if (nloc > 0) {
        memset(slot_saw_wr, 0, nloc);
        for (uint16_t s = 0; s < nloc; s++) {
            slot_width[s] = (s >= num_params) ? VW_ALL : 0;
        }
    }
    if (has_fflop_wr && nloc > num_params) {
        for (int pass = 0; pass < 2; pass++) {
            uint8_t prev_slot_width[MAX_LOCALS];
            bool saw_rd_wr = false;
            if (pass > 0) {
                memcpy(prev_slot_width, slot_width, nloc);
                for (uint16_t s = num_params; s < nloc; s++) {
                    slot_width[s] = slot_saw_wr[s] ? VW_ALL : 0;
                }
            }
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_WR) continue;
                int32_t s = n->imm;
                if (s < (int32_t)num_params || s >= (int32_t)nloc) continue;
                slot_saw_wr[s] = 1;
                uint16_t w = resolve_copy(n->in0);
                uint8_t ww = 0;
                if (w != WIRE_NONE) {
                    const Node *wn = &g_cf.nodes[w];
                    if (!(wn->flags & FLAG_FLOAT)) {
                        if (wn->op == OP_FFLOP_RD && wn->imm >= 0 && wn->imm < (int32_t)nloc) {
                            saw_rd_wr = true;
                            ww = (pass == 0) ? VW_ALL : prev_slot_width[wn->imm];
                        } else {
                            ww = opt_eval_width(w, slot_width);
                            if (ww == 0) {
                                /* Before main pass, s_val_width is empty; derive from node op directly */
                                switch (wn->op) {
                                case OP_CONST:   ww = vw_from_const(g_cf.consts[wn->imm]); break;
                                case OP_MEM_LD:  ww = vw_from_mem_kind(MEM_AUX_KIND(wn->aux)); break;
                                case OP_UXTB:    ww = VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32; break;
                                case OP_SXTB:    ww = VW_I8 | VW_I16 | VW_I32; break;
                                case OP_UXTH:    ww = VW_U16 | VW_U32 | VW_I32; break;
                                case OP_SXTH:    ww = VW_I16 | VW_I32; break;
                                case OP_UXTW:    ww = VW_U32; break;
                                case OP_SXTW:    ww = VW_I32; break;
                                case OP_AND_IMM: ww = vw_from_mask((uint64_t)g_cf.consts[wn->imm]); break;
                                case OP_LSR_IMM: ww = opt_eval_width(w, slot_width); break;
                                case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
                                case OP_POPCNT: case OP_CTZ: case OP_CLZ:
                                    ww = VW_ALL; break;
                                case OP_AND: {
                                    int64_t mc = 0;
                                    if (is_int_const(wn->in1, &mc)) ww = vw_from_mask((uint64_t)mc);
                                    else if (is_int_const(wn->in0, &mc)) ww = vw_from_mask((uint64_t)mc);
                                    break;
                                }
                                default: break;
                                }
                            }
                        }
                    }
                }
                slot_width[s] &= ww;
            }
            if (pass == 0 && !saw_rd_wr) break;
        }
    }
    for (uint16_t s = num_params; s < nloc; s++) {
        if (!slot_saw_wr[s]) slot_width[s] = 0;
    }

    /* Per-BB + Dominated-Fallthrough Local Value Numbering (Pure CSE) table */
    uint16_t vn_wire[48];
    int      vn_cnt = 0;

    /* Per-BB + Cross-BB Dominating Load-CSE & Store-to-Load Forwarding cache */
    uint16_t lc_wire[16];
    uint16_t lc_base[16], lc_idx[16];
    int32_t  lc_imm[16];
    uint8_t  lc_aux[16];
    int      lc_cnt = 0;

    DomSnap  snaps[DOM_SNAP_MAX];
    int      n_snaps = 0;
    bool     prev_uncond_term = false;
    uint32_t last_call_pos = 0;
    uint16_t flop_const[MAX_LOCALS];
    uint16_t flop_val[MAX_LOCALS];   /* value last written to a slot in this BB */
    uint32_t flop_val_pos[MAX_LOCALS]; /* node index of that write */
    /* Epoch tag instead of clearing all 512 slots at every label: a slot whose
     * epoch does not match cur_epoch is empty.  The old per-label 512-entry
     * clear was O(labels * MAX_LOCALS) and dominated this pass on programs
     * with many basic blocks. */
    uint32_t *flop_epoch = s_flop_epoch;
    uint32_t cur_epoch = 1;
    if (nloc > 0) memset(flop_epoch, 0, nloc * sizeof(*flop_epoch));

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        /* Bypass OP_COPY on all inputs */
        n->in0 = resolve_copy(n->in0);
        n->in1 = resolve_copy(n->in1);
        n->in2 = resolve_copy(n->in2);

        uint8_t op = n->op;

        if (op == OP_LABEL) {
            cur_epoch++;
            bb_start = i + 1;
            if (s_opt_lbl_uses[n->imm] == 0) {
                /* Unused label (e.g. dead continue): fallthrough domination preserved! */
                if (prev_uncond_term) { lc_cnt = 0; vn_cnt = 0; }
            } else if (prev_uncond_term && s_opt_lbl_uses[n->imm] == 1) {
                /* Single-predecessor forward label after RET/JMP: restore dominating snapshot if call-free! */
                lc_cnt = 0; vn_cnt = 0;
                for (int s = 0; s < n_snaps; s++) {
                    if (snaps[s].lbl_id == n->imm && last_call_pos < snaps[s].br_pos) {
                        lc_cnt = snaps[s].lc_cnt;
                        memcpy(lc_wire, snaps[s].lc_wire, sizeof(lc_wire));
                        memcpy(lc_base, snaps[s].lc_base, sizeof(lc_base));
                        memcpy(lc_idx,  snaps[s].lc_idx,  sizeof(lc_idx));
                        memcpy(lc_imm,  snaps[s].lc_imm,  sizeof(lc_imm));
                        memcpy(lc_aux,  snaps[s].lc_aux,  sizeof(lc_aux));
                        vn_cnt = snaps[s].vn_cnt;
                        memcpy(vn_wire, snaps[s].vn_wire, sizeof(vn_wire));
                        break;
                    }
                }
            } else {
                lc_cnt = 0;
                vn_cnt = 0;
            }
            prev_uncond_term = false;
            continue;
        }

        if (op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
            op == OP_CALL_IND || op == OP_SYSCALL) {
            last_call_pos = i;
            lc_cnt = 0;
            vn_cnt = 0;
            bb_start = i + 1;
            prev_uncond_term = (op == OP_CORE_TAIL);
            continue;
        }
        if (op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_RET) {
            cur_epoch++;
            if (op == OP_JMP && s_opt_lbl_uses[n->imm] == 1 && (lc_cnt > 0 || vn_cnt > 0) && n_snaps < DOM_SNAP_MAX) {
                DomSnap *ds = &snaps[n_snaps++];
                ds->lbl_id = n->imm; ds->br_pos = i;
                ds->lc_cnt = lc_cnt;
                memcpy(ds->lc_wire, lc_wire, sizeof(lc_wire));
                memcpy(ds->lc_base, lc_base, sizeof(lc_base));
                memcpy(ds->lc_idx,  lc_idx,  sizeof(lc_idx));
                memcpy(ds->lc_imm,  lc_imm,  sizeof(lc_imm));
                memcpy(ds->lc_aux,  lc_aux,  sizeof(lc_aux));
                ds->vn_cnt = vn_cnt;
                memcpy(ds->vn_wire, vn_wire, sizeof(vn_wire));
            }
            lc_cnt = 0;
            vn_cnt = 0;
            bb_start = i + 1;
            prev_uncond_term = true;
            continue;
        }
        prev_uncond_term = false;

        if (op == OP_COMPILER_BARRIER) {
            /* A memory clobber invalidates cached loads and forwarded stores. */
            lc_cnt = 0;
            for (int s = 0; s < n_snaps; s++) snaps[s].lc_cnt = 0;
        } else if (op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 || op == OP_VSTORE ||
                   cf_op_is_atomic(op) || op == OP_TLS_ADDR || op == OP_MEM_BLOCK) {
            lc_cnt = 0;
        } else if (op == OP_MEM_ST) {
            /* Only evict load-cache entries that might alias this store! */
            int out_lc = 0;
            for (int c = 0; c < lc_cnt; c++) {
                if (mem_bases_disjoint(n->in0, n->in1, n->imm, n->aux,
                                       lc_base[c], lc_idx[c], lc_imm[c], lc_aux[c])) {
                    if (out_lc != c) {
                        lc_wire[out_lc] = lc_wire[c]; lc_base[out_lc] = lc_base[c];
                        lc_idx[out_lc]  = lc_idx[c];  lc_imm[out_lc]  = lc_imm[c];
                        lc_aux[out_lc]  = lc_aux[c];
                    }
                    out_lc++;
                }
            }
            lc_cnt = out_lc;
            /* Store-to-Load Forwarding: record exact-width store value in load cache */
            uint16_t b_w = n->in0;
            uint16_t i_w = n->in1;
            uint16_t v_w = n->in2;
            uint8_t  mk  = MEM_AUX_KIND(n->aux);
            uint8_t  vw  = (v_w != WIRE_NONE && !(g_cf.nodes[v_w].flags & FLAG_FLOAT)) ? s_val_width[v_w] : 0;
            bool exact_w = (mk == MEM_I64 || mk == MEM_F64 || mk == MEM_F32) ||
                           (mk == MEM_I32 && (vw & VW_I32)) ||
                           (mk == MEM_U32 && (vw & VW_U32)) ||
                           (mk == MEM_U16 && (vw & VW_U16)) ||
                           (mk == MEM_I16 && (vw & VW_I16)) ||
                           (mk == MEM_U8  && (vw & VW_U8))  ||
                           (mk == MEM_I8  && (vw & VW_I8));
            if (b_w != WIRE_NONE && v_w != WIRE_NONE && lc_cnt < 16 && exact_w) {
                lc_wire[lc_cnt] = v_w;
                lc_base[lc_cnt] = b_w;
                lc_idx[lc_cnt]  = i_w;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
            /* Demanded-bits sink bypass: strip trailing extensions wider/equal to store width */
            if (v_w != WIRE_NONE && v_w >= bb_start) {
                if (mk == MEM_I8 || mk == MEM_U8) {
                    while (n->in2 >= bb_start && vw_is_ext(g_cf.nodes[n->in2].op) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                } else if (mk == MEM_I16 || mk == MEM_U16) {
                    while (n->in2 >= bb_start &&
                           (g_cf.nodes[n->in2].op == OP_SXTH || g_cf.nodes[n->in2].op == OP_UXTH ||
                            g_cf.nodes[n->in2].op == OP_SXTW || g_cf.nodes[n->in2].op == OP_UXTW) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                } else if (mk == MEM_I32 || mk == MEM_U32) {
                    while (n->in2 >= bb_start &&
                           (g_cf.nodes[n->in2].op == OP_SXTW || g_cf.nodes[n->in2].op == OP_UXTW) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                }
            }
        }
        if (op == OP_FFLOP_WR) {
            int32_t ws = n->imm;
            if (ws >= 0 && ws < MAX_LOCALS) {
                /* Track both int and FP constants so FFLOP_RD of a
                 * constant-written slot folds (enables binary-FP folds). */
                const Node *wn = (n->in0 != WIRE_NONE) ? &g_cf.nodes[n->in0] : NULL;
                flop_epoch[ws] = cur_epoch;
                flop_const[ws] = (wn && wn->op == OP_CONST) ? n->in0 : WIRE_NONE;
                flop_val[ws]   = n->in0;
                flop_val_pos[ws] = i;
            }
            /* Evict cached FFLOP_RD(ws) from VN so subsequent reads get a fresh wire ID */
            for (int v = 0; v < vn_cnt; ) {
                const Node *vn = &g_cf.nodes[vn_wire[v]];
                if (vn->op == OP_FFLOP_RD && vn->imm == ws) {
                    /* Order-preserving removal: vn_wire must stay ascending by
                     * node index so the CSE scan can stop at the window edge. */
                    memmove(vn_wire + v, vn_wire + v + 1,
                            (size_t)(vn_cnt - v - 1) * sizeof(vn_wire[0]));
                    vn_cnt--;
                } else {
                    v++;
                }
            }
        }
        if (op == OP_FFLOP_RD &&
            n->imm >= 0 && n->imm < MAX_LOCALS &&
            flop_epoch[n->imm] == cur_epoch && flop_const[n->imm] != WIRE_NONE) {
            const Node *cn = &g_cf.nodes[flop_const[n->imm]];
            /* flop_const only holds OP_CONST wires (int or FP). */
            n->op    = OP_CONST;
            n->in0   = n->in1 = n->in2 = WIRE_NONE;
            n->imm   = cn->imm;
            n->flags = FLAG_PURE | (cn->flags & (FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG));
            g_cf.stat_const_fold++;
            continue;
        }
        int64_t c0 = 0, c1 = 0;
        bool k0 = is_int_const(n->in0, &c0);
        bool k1 = is_int_const(n->in1, &c1);

        /* A set low bit proves nonzero even on narrow targets, but
         * supplies no ordering information. */
        if (!k0 && (op == OP_BRZ || op == OP_BRNZ || op == OP_LNOT ||
                    ((n->aux == CC_EQ || n->aux == CC_NE) &&
                     (((op == OP_CMP || op == OP_BR_CMP) && k1 && !c1) ||
                      (op == OP_CMP_IMM && !n->imm) || (op == OP_BR_CMP_IMM && !n->next)))) &&
            (opt_forced_bits(n->in0) & UINT16_MAX)) {
            if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP || op == OP_BR_CMP_IMM) {
                bool taken = op == OP_BRNZ || (op != OP_BRZ && n->aux == CC_NE);
                n->op = taken ? OP_JMP : OP_NOP;
                n->in0 = n->in1 = WIRE_NONE;
                g_cf.stat_const_fold++;
                continue;
            }
            n->op = OP_CONST;
            n->imm = (int32_t)cf_add_const(op != OP_LNOT && n->aux == CC_NE);
            n->flags = FLAG_PURE | FLAG_BOOL | FLAG_NONNEG;
            n->in0 = n->in1 = WIRE_NONE;
            n->aux = 0;
            g_cf.stat_const_fold++;
            goto node_done;
        }

        /* --- Constant Folding (Binary FP: FADD/FSUB/FMUL/FDIV/FMIN/FMAX) --- */
        /* Both inputs must be FP consts in the SAME f32/f64 domain. NaN inputs
         * are left to the backend (host payload/quieting may differ).
         * inf/+-0 fold per IEEE-754 RTN, matching all backends (no fenv.h). */
        if ((op == OP_FADD || op == OP_FSUB || op == OP_FMUL || op == OP_FDIV ||
             op == OP_FMIN || op == OP_FMAX) &&
            n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            const Node *a1 = &g_cf.nodes[n->in1];
            if (a0->op == OP_CONST && a1->op == OP_CONST &&
                (a0->flags & FLAG_FLOAT) && (a1->flags & FLAG_FLOAT) &&
                ((a0->flags ^ a1->flags) & FLAG_F32) == 0 &&
                ((n->flags ^ a0->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                if (is_f32) {
                    uint32_t rb = 0;
                    if (fold_f32_binop(op, (uint32_t)g_cf.consts[a0->imm],
                                       (uint32_t)g_cf.consts[a1->imm], &rb)) {
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else {
                    uint64_t rb = 0;
                    if (fold_f64_binop(op, (uint64_t)g_cf.consts[a0->imm],
                                       (uint64_t)g_cf.consts[a1->imm], &rb)) {
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Exact IEEE-754 Power-of-Two FP Division -> Multiplication --- */
        /* Dividing by +/-2^k (mantissa == 0, normal reciprocal) is bit-exact
         * as multiplying by +/-2^-k, turning a 10-14 cycle fdiv into a 3-cycle fmul. */
        if (op == OP_FDIV && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE &&
            n->in1 >= start && n->in1 < i) {
            Node *a1 = &g_cf.nodes[n->in1];
            if (a1->op == OP_CONST && (a1->flags & FLAG_FLOAT) &&
                ((n->flags ^ a1->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                uint64_t recip_bits = 0;
                bool is_pow2 = false;
                if (is_f32) {
                    uint32_t b = (uint32_t)g_cf.consts[a1->imm];
                    uint32_t exp = (b >> 23) & 0xFFu;
                    if ((b & 0x7FFFFFu) == 0 && exp >= 2u && exp <= 253u) {
                        recip_bits = (uint64_t)((b & 0x80000000u) | ((254u - exp) << 23));
                        is_pow2 = true;
                    }
                } else {
                    uint64_t b = (uint64_t)g_cf.consts[a1->imm];
                    uint64_t exp = (b >> 52) & 0x7FFu;
                    if ((b & 0x000FFFFFFFFFFFFFULL) == 0 && exp >= 2u && exp <= 2045u) {
                        recip_bits = (b & (1ULL << 63)) | ((2046ULL - exp) << 52);
                        is_pow2 = true;
                    }
                }
                if (is_pow2) {
                    /* Safe to rewrite a1 in place if n is its sole user in this core */
                    bool sole = true;
                    for (uint32_t u = n->in1 + 1; u < end; u++) {
                        if (u == i) continue;
                        const Node *un = &g_cf.nodes[u];
                        if (un->flags & FLAG_DEAD) continue;
                        if (un->in0 == n->in1 || un->in1 == n->in1 || un->in2 == n->in1) {
                            sole = false; break;
                        }
                    }
                    if (sole) {
                        a1->imm = (int32_t)cf_add_const((int64_t)recip_bits);
                        n->op   = OP_FMUL;
                        op      = OP_FMUL;
                    }
                }
            }
        }

        /* --- Constant Folding (FP conversions: F32/F64, ITOF/UTOF) --- */
        /* FTOI/FTOU handled separately below (range-checked). */
        if ((op == OP_F32_TO_F64 || op == OP_F64_TO_F32 ||
             op == OP_ITOF || op == OP_UTOF) && n->in0 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            if (a0->op == OP_CONST) {
                if (op == OP_F32_TO_F64 && (a0->flags & (FLAG_FLOAT | FLAG_F32)) ==
                        (FLAG_FLOAT | FLAG_F32)) {
                    uint32_t bits = (uint32_t)g_cf.consts[a0->imm];
                    if (!fp_bits_is_nan_f32(bits)) {
                        float f = 0.0f;
                        memcpy(&f, &bits, 4);
                        double d = (double)f;
                        uint64_t rb = 0;
                        memcpy(&rb, &d, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                } else if (op == OP_F64_TO_F32 && (a0->flags & FLAG_FLOAT) &&
                           !(a0->flags & FLAG_F32)) {
                    uint64_t bits = (uint64_t)g_cf.consts[a0->imm];
                    if (!fp_bits_is_nan_f64(bits)) {
                        double d = 0.0;
                        memcpy(&d, &bits, 8);
                        float f = (float)d;
                        uint32_t rb = 0;
                        memcpy(&rb, &f, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else if ((op == OP_ITOF || op == OP_UTOF) &&
                           !(a0->flags & FLAG_FLOAT)) {
                    bool is_f32 = (n->flags & FLAG_F32) != 0;
                    if (is_f32) {
                        float f = (op == OP_ITOF)
                            ? (float)g_cf.consts[a0->imm]
                            : (float)(uint64_t)g_cf.consts[a0->imm];
                        uint32_t rb = 0;
                        memcpy(&rb, &f, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    } else {
                        double d = (op == OP_ITOF)
                            ? (double)g_cf.consts[a0->imm]
                            : (double)(uint64_t)g_cf.consts[a0->imm];
                        uint64_t rb = 0;
                        memcpy(&rb, &d, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Constant Folding (FTOI/FTOU on finite in-range constants) --- */
        /* C UB on out-of-range/NaN/inf; each backend's fcvt traps/wraps
         * differently, so only fold provably in-range values. */
        if ((op == OP_FTOI || op == OP_FTOU) && n->in0 != WIRE_NONE) {
            double v = 0.0;
            if (is_fp_const_val(n->in0, &v) && v == v &&
                !isinf(v)) {
                double t = v < 0.0 ? -floor(-v) : floor(v);
                int64_t r = 0;
                bool ok = false;
                if (op == OP_FTOI && t >= -9223372036854775808.0 &&
                    t < 9223372036854775808.0) {
                    r = (int64_t)t;
                    ok = true;
                } else if (op == OP_FTOU && t >= 0.0 &&
                           t < 18446744073709551616.0) {
                    uint64_t u = (uint64_t)t;
                    memcpy(&r, &u, 8);
                    ok = true;
                }
                if (ok) {
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                }
            }
        }

        /* --- Constant Folding (FCMP on non-NaN FP constants) --- */
        if (op == OP_FCMP && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            const Node *a1 = &g_cf.nodes[n->in1];
            if (a0->op == OP_CONST && a1->op == OP_CONST &&
                (a0->flags & FLAG_FLOAT) && (a1->flags & FLAG_FLOAT) &&
                ((a0->flags ^ a1->flags) & FLAG_F32) == 0 &&
                n->aux <= CC_GE) {
                double d0 = 0.0, d1 = 0.0;
                if (is_fp_const_val(n->in0, &d0) && is_fp_const_val(n->in1, &d1) &&
                    d0 == d0 && d1 == d1) {
                    int64_t r = 0;
                    switch (n->aux) {
                    case CC_EQ: r = (d0 == d1); break;
                    case CC_NE: r = (d0 != d1); break;
                    case CC_LT: r = (d0 <  d1); break;
                    case CC_LE: r = (d0 <= d1); break;
                    case CC_GT: r = (d0 >  d1); break;
                    case CC_GE: r = (d0 >= d1); break;
                    default: break;
                    }
                    /* NaN inputs: ordered compares are false, NE is true.
                     * Matches backend fcmp semantics (ARM64/X64/RV64/wasm). */
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | FLAG_BOOL | (r ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->in1   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                } else if (((a0->flags & FLAG_F32)
                                ? fp_bits_is_nan_f32((uint32_t)g_cf.consts[a0->imm])
                                : fp_bits_is_nan_f64((uint64_t)g_cf.consts[a0->imm])) ||
                           ((a1->flags & FLAG_F32)
                                ? fp_bits_is_nan_f32((uint32_t)g_cf.consts[a1->imm])
                                : fp_bits_is_nan_f64((uint64_t)g_cf.consts[a1->imm]))) {
                    int64_t r = (n->aux == CC_NE) ? 1 : 0;
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | FLAG_BOOL | (r ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->in1   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                }
            }
        }

        /* --- Constant Folding (FSQRT/FFLOOR on constants) --- */
        /* FMIN/FMAX on two constants are handled by the binary-FP fold above. */
        if ((op == OP_FSQRT || op == OP_FFLOOR) && n->in0 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            if (a0->op == OP_CONST && (a0->flags & FLAG_FLOAT) &&
                ((n->flags ^ a0->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                if (is_f32) {
                    uint32_t ab = (uint32_t)g_cf.consts[a0->imm];
                    float a = 0.0f;
                    memcpy(&a, &ab, 4);
                    if (op == OP_FSQRT && !(a < 0.0f) && a == a) {
                        float r = (float)sqrt((double)a);
                        uint32_t rb = 0;
                        memcpy(&rb, &r, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    } else if (op == OP_FFLOOR && a == a &&
                               !isinf(a)) {
                        float r = floorf(a);
                        uint32_t rb = 0;
                        memcpy(&rb, &r, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else {
                    uint64_t ab = (uint64_t)g_cf.consts[a0->imm];
                    double a = 0.0;
                    memcpy(&a, &ab, 8);
                    if (op == OP_FSQRT && !(a < 0.0) && a == a) {
                        double r = sqrt(a);
                        uint64_t rb = 0;
                        memcpy(&rb, &r, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    } else if (op == OP_FFLOOR && a == a &&
                               !isinf(a)) {
                        double r = floor(a);
                        uint64_t rb = 0;
                        memcpy(&rb, &r, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Constant Folding (Unary FP FNEG / FABS) --- */
        if ((op == OP_FNEG || op == OP_FABS) && n->in0 != WIRE_NONE &&
            g_cf.nodes[n->in0].op == OP_CONST && (g_cf.nodes[n->in0].flags & FLAG_FLOAT)) {
            uint64_t bits = (uint64_t)g_cf.consts[g_cf.nodes[n->in0].imm];
            uint64_t sbit = (n->flags & FLAG_F32) ? 0x80000000ULL : 0x8000000000000000ULL;
            bits = (op == OP_FNEG) ? (bits ^ sbit) : (bits & ~sbit);
            n->op  = OP_CONST;
            n->in0 = WIRE_NONE;
            n->imm = (int32_t)cf_add_const((int64_t)bits);
            g_cf.stat_const_fold++;
            /* fall through so FP literal enters VN */
            op = OP_CONST;
        }

        /* Inlining and propagation can expose constants after binary
         * operations have already been reduced to immediate forms. */
        if (k0 && (op == OP_NEG || op == OP_BITNOT || op == OP_LNOT || op == OP_ABS ||
                   op == OP_SXTB || op == OP_SXTH || op == OP_SXTW ||
                   op == OP_UXTB || op == OP_UXTH || op == OP_UXTW ||
                   op == OP_SHL_IMM || op == OP_LSR_IMM || op == OP_ASR_IMM ||
                   op == OP_AND_IMM || op == OP_ADD_IMM || op == OP_SUB_IMM)) {
            int64_t r = 0;
            switch (op) {
            case OP_SHL_IMM: r = (int64_t)((uint64_t)c0 << (n->aux & 63)); break;
            case OP_LSR_IMM: r = (int64_t)((uint64_t)c0 >> (n->aux & 63)); break;
            case OP_ASR_IMM: r = c0 >> (n->aux & 63); break;
            case OP_AND_IMM: r = c0 & g_cf.consts[n->imm]; break;
            case OP_ADD_IMM: r = (int64_t)((uint64_t)c0 + (uint64_t)n->imm); break;
            case OP_SUB_IMM: r = (int64_t)((uint64_t)c0 - (uint64_t)n->imm); break;
            case OP_NEG:    r = (int64_t)(UINT64_C(0) - (uint64_t)c0); break;
            case OP_BITNOT: r = ~c0; break;
            case OP_LNOT:   r = (c0 == 0) ? 1 : 0; break;
            case OP_ABS:    r = (c0 < 0) ? (int64_t)(UINT64_C(0) - (uint64_t)c0) : c0; break;
            case OP_SXTB:   r = (int64_t)(int8_t)c0; break;
            case OP_SXTH:   r = (int64_t)(int16_t)c0; break;
            case OP_SXTW:   r = (int64_t)(int32_t)c0; break;
            case OP_UXTB:   r = (int64_t)(uint8_t)c0; break;
            case OP_UXTH:   r = (int64_t)(uint16_t)c0; break;
            case OP_UXTW:   r = (int64_t)(uint32_t)c0; break;
            }
            n->op    = OP_CONST;
            n->aux   = 0;
            n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
            n->in0   = WIRE_NONE;
            n->imm   = (int32_t)cf_add_const(r);
            g_cf.stat_const_fold++;
            goto node_done;
        }

        /* Width-extension elimination via known value range & narrowing-over-wider bypass */
        if (vw_is_ext(op) && n->in0 != WIRE_NONE) {
            if (op == OP_UXTB || op == OP_SXTB) {
                while (n->in0 >= bb_start) {
                    uint8_t iop = g_cf.nodes[n->in0].op;
                    if ((iop == OP_UXTH || iop == OP_SXTH || iop == OP_UXTW || iop == OP_SXTW) &&
                        g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                        n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                    } else break;
                }
            } else if (op == OP_UXTH || op == OP_SXTH) {
                while (n->in0 >= bb_start) {
                    uint8_t iop = g_cf.nodes[n->in0].op;
                    if ((iop == OP_UXTW || iop == OP_SXTW) && g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                        n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                    } else break;
                }
            }
            uint8_t iw = s_val_width[n->in0];
            bool red = g_cf.nodes[n->in0].op == op ||
                       (op == OP_UXTB && (iw & VW_U8))  || (op == OP_SXTB && (iw & VW_I8))  ||
                       (op == OP_UXTH && (iw & VW_U16)) || (op == OP_SXTH && (iw & VW_I16)) ||
                       (op == OP_UXTW && (iw & VW_U32)) || (op == OP_SXTW && (iw & VW_I32));
            if (red) {
                n->op = OP_COPY;
                g_cf.stat_const_fold++;
                goto node_done;
            }
        }

        /* --- Constant Folding (Binary Int & CMP) --- */
        if (k0 && k1 && op >= OP_ADD && op <= OP_CMP && op != OP_NEG &&
            op != OP_BITNOT && op != OP_LNOT && op != OP_ABS) {
            int64_t r = 0;
            bool ok = true;
            switch (op) {
            case OP_ADD:  r = c0 + c1; break;
            case OP_SUB:  r = c0 - c1; break;
            case OP_MUL:  r = c0 * c1; break;
            case OP_SDIV: if (c1 == 0 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 / c1; break;
            case OP_SMOD: if (c1 == 0 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 % c1; break;
            case OP_UDIV: if (c1 == 0) ok = false; else r = (int64_t)((uint64_t)c0 / (uint64_t)c1); break;
            case OP_UMOD: if (c1 == 0) ok = false; else r = (int64_t)((uint64_t)c0 % (uint64_t)c1); break;
            case OP_AND:  r = c0 & c1; break;
            case OP_OR:   r = c0 | c1; break;
            case OP_XOR:  r = c0 ^ c1; break;
            case OP_SHL:  r = (int64_t)((uint64_t)c0 << (c1 & 63)); break;
            case OP_ASR:  r = c0 >> (c1 & 63); break;
            case OP_LSR:  r = (int64_t)((uint64_t)c0 >> (c1 & 63)); break;
            case OP_CMP:
                switch (n->aux) {
                case CC_EQ: r = (c0 == c1); break;
                case CC_NE: r = (c0 != c1); break;
                case CC_LT: r = (c0 <  c1); break;
                case CC_LE: r = (c0 <= c1); break;
                case CC_GT: r = (c0 >  c1); break;
                case CC_GE: r = (c0 >= c1); break;
                case CC_LO: r = ((uint64_t)c0 <  (uint64_t)c1); break;
                case CC_LS: r = ((uint64_t)c0 <= (uint64_t)c1); break;
                case CC_HI: r = ((uint64_t)c0 >  (uint64_t)c1); break;
                case CC_HS: r = ((uint64_t)c0 >= (uint64_t)c1); break;
                }
                break;
            default: ok = false; break;
            }
            if (ok) {
                n->op    = OP_CONST;
                n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                n->in0   = WIRE_NONE;
                n->in1   = WIRE_NONE;
                n->imm   = (int32_t)cf_add_const(r);
                g_cf.stat_const_fold++;
                goto node_done;
            }
        }

        /* --- Algebraic Identities & Strength Reduction --- */
        if (op == OP_ADD) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k0 && c0 == 0) { n->op = OP_COPY; n->in0 = n->in1; n->in1 = WIRE_NONE; goto node_done; }
            /* Canonicalize constant to right operand */
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            /* Keep the constant wire for pass_tail_accum_loop until recursion is lowered. */
            if (k1 && g_cf.nodes[n->in0].op == OP_CORE_CALL &&
                g_cf.cores[g_cf.nodes[n->in0].imm].start_node == start) goto vn_check;
            if (k1 && opt_addsub_imm_ok(c1)) {
                n->op  = OP_ADD_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && c1 != INT64_MIN && opt_addsub_imm_ok(-c1)) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)(-c1);
                goto vn_check;
            }
        } else if (op == OP_SUB) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k1 && opt_addsub_imm_ok(c1)) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && c1 != INT64_MIN && opt_addsub_imm_ok(-c1)) {
                n->op  = OP_ADD_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)(-c1);
                goto vn_check;
            }
        } else if (op == OP_MUL) {
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            if (k1) {
                if (c1 == 0) {
                    n->op = OP_CONST; n->in0 = n->in1 = WIRE_NONE;
                    n->imm = (int32_t)cf_add_const(0); n->flags = FLAG_PURE | FLAG_NONNEG;
                    g_cf.stat_const_fold++; goto node_done;
                }
                if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
                int p2 = is_pow2(c1);
                if (p2 > 0) {
                    n->op = OP_SHL_IMM; n->aux = (uint8_t)p2; n->in1 = WIRE_NONE; goto vn_check;
                }
                /* Odd small multipliers *3, *5, *9 -> 1-cycle shifted-add / LEA! */
                if (c1 == 3 || c1 == 5 || c1 == 9) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in1 = n->in0;
                    n->aux = (c1 == 3) ? 1 : (c1 == 5 ? 2 : 3);
                    g_cf.stat_dsp_fusions++;
                    goto vn_check;
                }
            }
        } else if (op == OP_UDIV && k1) {
            if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            int p2 = is_pow2(c1);
            if (p2 > 0) { n->op = OP_LSR_IMM; n->aux = (uint8_t)p2; n->in1 = WIRE_NONE; goto vn_check; }
        } else if (op == OP_UMOD && k1) {
            int p2 = is_pow2(c1);
            if (p2 >= 0) {
                n->op = OP_AND_IMM; n->in1 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(c1 - 1);
                n->flags |= FLAG_NONNEG;
                op = OP_AND_IMM;
                goto and_imm_fold;
            }
        } else if (op == OP_SHL && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_SHL_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_ASR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_ASR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_LSR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_LSR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_AND || op == OP_OR || op == OP_XOR) {
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            /* Identities: x&0==0, x&~0==x, x|0==x, x|-1==-1, x^0==x.  The
             * x&0 case arises from config macros expanding to 0 (e.g.
             * IOMAP_F_BUFFER_HEAD without CONFIG_BUFFER_HEAD) guarding
             * calls to symbols that are not linked in that configuration. */
            if (k1 && c1 == 0 && op == OP_AND) {
                n->op = OP_CONST; n->in0 = n->in1 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(0); n->flags = FLAG_PURE | FLAG_NONNEG;
                g_cf.stat_const_fold++; goto node_done;
            }
            if (k1 && c1 == 0 && op != OP_AND) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k1 && c1 == -1 && op == OP_AND) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k1 && c1 == -1 && op == OP_OR) {
                n->op = OP_CONST; n->in0 = n->in1 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(-1); n->flags = FLAG_PURE;
                g_cf.stat_const_fold++; goto node_done;
            }
            if (op != OP_AND) goto vn_check;
            /* A mask fully covered by forced bits folds on every target. */
            if (k1 && (((opt_forced_bits(n->in0) & (uint64_t)c1) == (uint64_t)c1) ||
                       (c1 < INT64_MAX && is_pow2(c1 + 1) >= 1) ||
                       (g_cf.target_arch == ARCH_ARM64 &&
                        cf_arm64_encode_logical_imm((uint64_t)c1, true, NULL, NULL, NULL)))) {
                n->op = OP_AND_IMM; n->in1 = WIRE_NONE; n->imm = (int32_t)cf_add_const(c1);
                if (c1 >= 0) n->flags |= FLAG_NONNEG;
                op = OP_AND_IMM;
            }
        } else if (((op == OP_CMP && k1 && c1 == 0) || (op == OP_CMP_IMM && n->imm == 0) ||
                    (op == OP_LNOT && !(n->flags & FLAG_FLOAT))) &&
                   fold_zero_test(n, bb_start)) {
            op = n->op;
            goto node_done;
        } else if (op == OP_CMP && k1 &&
                   ((g_cf.target_arch == ARCH_X64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                     c1 >= INT32_MIN && c1 <= INT32_MAX) ||
                    (c1 >= 0 && (c1 <= 4095 || ((c1 & 4095) == 0 && c1 <= 61440))))) {
            n->op  = OP_CMP_IMM;
            n->in1 = WIRE_NONE;
            n->imm = (int32_t)c1;
            goto node_done;
        }

    and_imm_fold:
        if (op == OP_AND_IMM && n->in0 != WIRE_NONE) {
            uint64_t mask = (uint64_t)g_cf.consts[n->imm];
            if ((opt_forced_bits(n->in0) & mask) == mask) {
                n->op = OP_CONST; /* imm already indexes the mask constant */
                n->in0 = WIRE_NONE;
                n->flags = FLAG_PURE | ((int64_t)mask >= 0 ? FLAG_NONNEG : 0);
                g_cf.stat_const_fold++;
                goto node_done;
            }
            if (mask == 0) {
                n->op = OP_CONST; n->in0 = n->in1 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(0); n->flags = FLAG_PURE | FLAG_NONNEG;
                g_cf.stat_const_fold++; goto node_done;
            }
            while (n->in0 >= bb_start) {
                uint8_t iop = g_cf.nodes[n->in0].op;
                bool ok = (mask <= 0xFFULL && vw_is_ext(iop)) ||
                          (mask <= 0xFFFFULL && (iop == OP_SXTH || iop == OP_UXTH || iop == OP_SXTW || iop == OP_UXTW)) ||
                          (mask <= 0xFFFFFFFFULL && (iop == OP_SXTW || iop == OP_UXTW));
                if (ok && g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                    n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                } else break;
            }
            uint8_t iw = s_val_width[n->in0];
            if ((mask == 0xFFULL && (iw & VW_U8)) ||
                (mask == 0xFFFFULL && (iw & VW_U16)) ||
                (mask == 0xFFFFFFFFULL && (iw & VW_U32))) {
                n->op = OP_COPY;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            goto vn_check;
        }

        /* --- Constant Branch Folding & Immediate BR_CMP Strength Reduction --- */
        if ((op == OP_BRZ || op == OP_BRNZ) && k0) {
            bool taken = (op == OP_BRZ) ? (c0 == 0) : (c0 != 0);
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }
        if (op == OP_BR_CMP && k0 && k1) {
            bool taken = eval_cmp(n->aux, c0, c1) != 0;
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = n->in1 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }
        if (op == OP_BR_CMP && k0 && !k1 && c0 == 0 && (n->aux == CC_EQ || n->aux == CC_NE)) {
            n->op  = (n->aux == CC_EQ) ? OP_BRZ : OP_BRNZ;
            n->aux = 0;
            n->in0 = n->in1;
            n->in1 = WIRE_NONE;
            op = n->op;
        }
        if (op == OP_BR_CMP && k1 && c1 >= 0 && c1 <= 32767) {
            n->op   = OP_BR_CMP_IMM;
            n->in1  = WIRE_NONE;
            n->next = (uint16_t)c1;
            op = n->op;
        }
        if (op == OP_BR_CMP_IMM && k0) {
            bool taken = eval_cmp(n->aux, c0, (int64_t)(uint16_t)n->next) != 0;
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }

        /* --- Fused Compare-and-Branch (BRZ / BRNZ of CMP / CMP_IMM / FCMP in same BB) --- */
        if ((op == OP_BRZ || op == OP_BRNZ) && n->in0 != WIRE_NONE) {
            uint16_t cw = n->in0;
            bool invert = false;
            /* Look through a slot written earlier in this BB: `t = cmp; ... if (t)`
             * is the shape a boolean function's inlined return value takes. */
            const Node *rd = &g_cf.nodes[cw];
            /* Only a write from *before* this read may be forwarded: the read
             * happened earlier in linear order and observed the old slot. */
            if (rd->op == OP_FFLOP_RD && rd->imm >= 0 && rd->imm < MAX_LOCALS &&
                flop_epoch[rd->imm] == cur_epoch &&
                flop_val[rd->imm] != WIRE_NONE && flop_val_pos[rd->imm] < cw)
                cw = flop_val[rd->imm];
            /* Strip boolean normalisation: (x != 0) is x, (x == 0) inverts.
             * Also look through the &1 applied to a comparison result: only
             * nodes known to produce 0/1 are stripped so a real bit test such
             * as `if (x & 1)` keeps its meaning. */
            for (;;) {
                const Node *bn = &g_cf.nodes[cw];
                if (bn->op == OP_AND_IMM && bn->in0 != WIRE_NONE &&
                    (uint64_t)g_cf.consts[bn->imm] == 1) {
                    uint8_t iop = g_cf.nodes[bn->in0].op;
                    if (iop == OP_FCMP || iop == OP_CMP || iop == OP_CMP_IMM ||
                        iop == OP_LNOT) {
                        cw = bn->in0;
                        continue;
                    }
                }
                if (bn->op != OP_CMP_IMM || bn->imm != 0 ||
                    (bn->aux != CC_NE && bn->aux != CC_EQ)) break;
                if (bn->aux == CC_EQ) invert = !invert;
                cw = bn->in0;
            }
            if (cw >= bb_start && cw != n->in0) {
                n->in0 = cw;
                if (invert) n->op = (n->op == OP_BRZ) ? OP_BRNZ : OP_BRZ;
            }
            op = n->op;
            Node *cn = &g_cf.nodes[n->in0];
            if (n->in0 >= bb_start) {
                if (cn->op == OP_CMP) {
                    n->op  = OP_BR_CMP;
                    n->aux = (op == OP_BRZ) ? invert_cc(cn->aux) : cn->aux;
                    n->in0 = cn->in0;
                    n->in1 = cn->in1;
                    op = n->op;
                } else if (cn->op == OP_CMP_IMM && cn->imm >= 0 && cn->imm <= 32767) {
                    n->op   = OP_BR_CMP_IMM;
                    n->aux  = (op == OP_BRZ) ? invert_cc(cn->aux) : cn->aux;
                    n->in0  = cn->in0;
                    n->in1  = WIRE_NONE;
                    n->next = (uint16_t)cn->imm;
                    op = n->op;
                } else if (cn->op == OP_FCMP) {
                    uint8_t fcc = 0;
                    if (can_fuse_br_fcmp(op, cn->aux, &fcc)) {
                        /* Inverting an ordered comparison must also match NaNs. */
                        n->op    = OP_BR_FCMP;
                        n->aux   = fcc;
                        n->flags = (cn->flags & FLAG_F32);
                        n->in0   = cn->in0;
                        n->in1   = cn->in1;
                        op = n->op;
                    }
                }
            }
        }
        /* Canonicalize (x == 0) / (x != 0) branch-compare-imm into OP_BRZ / OP_BRNZ (cbz / tbz) */
        if (op == OP_BR_CMP_IMM && n->next == 0 && (n->aux == CC_EQ || n->aux == CC_NE)) {
            n->op  = (n->aux == CC_EQ) ? OP_BRZ : OP_BRNZ;
            n->aux = 0;
            n->in1 = WIRE_NONE;
            op = n->op;
        }
        /* Snapshot dominated (lc, vn) for single-pred forward targets & reset bb_start (fallthrough keeps lc/vn!) */
        if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP) {
            if (s_opt_lbl_uses[n->imm] == 1 && (lc_cnt > 0 || vn_cnt > 0) && n_snaps < DOM_SNAP_MAX) {
                DomSnap *ds = &snaps[n_snaps++];
                ds->lbl_id = n->imm; ds->br_pos = i;
                ds->lc_cnt = lc_cnt;
                memcpy(ds->lc_wire, lc_wire, sizeof(lc_wire));
                memcpy(ds->lc_base, lc_base, sizeof(lc_base));
                memcpy(ds->lc_idx,  lc_idx,  sizeof(lc_idx));
                memcpy(ds->lc_imm,  lc_imm,  sizeof(lc_imm));
                memcpy(ds->lc_aux,  lc_aux,  sizeof(lc_aux));
                ds->vn_cnt = vn_cnt;
                memcpy(ds->vn_wire, vn_wire, sizeof(vn_wire));
            }
            bb_start = i + 1;
            continue;
        }

        /* --- Fused Compare-MUX --- */
        if (op == OP_MUX && n->in2 != WIRE_NONE && n->in2 >= bb_start) {
            int64_t sc = 0;
            if (is_int_const(n->in2, &sc)) {
                n->op  = OP_COPY;
                n->in0 = (sc != 0) ? n->in0 : n->in1;
                n->in1 = n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            Node *cn = &g_cf.nodes[n->in2];
            /* Do not fold ordered ternary selects into hardware FMIN/FMAX:
             * hardware min/max disagree on NaN and signed-zero ties. */
            if (cn->op == OP_CMP_IMM && !(n->flags & FLAG_FLOAT) && cn->imm >= 0 && cn->imm <= 4095) {
                /* Special bit-0 test MUX fusion: ((x & 1) == 0) ? a : b  (or != 0) */
                if (cn->imm == 0 && (cn->aux == CC_EQ || cn->aux == CC_NE) &&
                    cn->in0 != WIRE_NONE && cn->in0 >= bb_start &&
                    g_cf.nodes[cn->in0].op == OP_AND_IMM &&
                    g_cf.consts[g_cf.nodes[cn->in0].imm] == 1) {
                    uint16_t even_w = (cn->aux == CC_EQ) ? n->in0 : n->in1;
                    uint16_t odd_w  = (cn->aux == CC_EQ) ? n->in1 : n->in0;
                    uint8_t  inc    = 0;
                    if (odd_w >= bb_start && g_cf.nodes[odd_w].op == OP_ADD_IMM &&
                        g_cf.nodes[odd_w].imm == 1) {
                        odd_w = g_cf.nodes[odd_w].in0;
                        inc   = 1; /* ARM64 csinc rd, even_w, odd_w, eq! */
                    }
                    n->op  = OP_MUX_TST1;
                    n->aux = inc;
                    n->in0 = even_w;
                    n->in1 = odd_w;
                    n->in2 = g_cf.nodes[cn->in0].in0;
                    goto node_done;
                }
                n->op  = OP_MUX_CMP_IMM;
                n->aux = cn->aux;
                n->in2 = cn->in0;
                n->imm = cn->imm;
                goto node_done;
            }
        }

        /* --- Constant Index & Base + Immediate Offset Folding on OP_MEM_LD / OP_MEM_ST --- */
        if ((op == OP_MEM_LD || op == OP_MEM_ST) && n->in1 != WIRE_NONE) {
            int64_t ic = 0;
            if (is_int_const(n->in1, &ic)) {
                int64_t total = (int64_t)n->imm + (ic << MEM_AUX_SCALE(n->aux));
                if (total >= 0 && total <= 4095) {
                    n->in1 = WIRE_NONE;
                    n->imm = (int32_t)total;
                    n->aux = MEM_AUX(MEM_AUX_KIND(n->aux), 0);
                    g_cf.stat_const_fold++;
                }
            }
        }
        if ((op == OP_MEM_LD || op == OP_MEM_ST) && n->in1 == WIRE_NONE &&
            n->in0 != WIRE_NONE && n->in0 >= bb_start) {
            Node *bn = &g_cf.nodes[n->in0];
            if (bn->op == OP_ADD_IMM && n->imm + bn->imm >= 0 && n->imm + bn->imm <= 4095) {
                n->in0 = bn->in0;
                n->imm += bn->imm;
            }
        }

        /* Same-BB Redundant Load Elimination (Load-CSE on folded & VN-canonicalized wires) */
        if (n->op == OP_MEM_LD && n->in0 != WIRE_NONE) {
            int hit = -1;
            uint8_t hit_ext = 0;
            for (int c = 0; c < lc_cnt; c++) {
                if (!mem_base_same(lc_base[c], n->in0) || lc_idx[c] != n->in1 ||
                    lc_imm[c] != n->imm) continue;
                if (lc_aux[c] == n->aux) { hit = c; break; }
                /* Sub-width forward: a narrower integer load that starts at the
                 * same address reads the low bytes of the wider stored value
                 * (little-endian targets).  Re-extend so the load keeps its own
                 * signedness instead of inheriting the store's. */
                uint8_t lk = MEM_AUX_KIND(n->aux), sk = MEM_AUX_KIND(lc_aux[c]);
                if (lk > MEM_I64 || sk > MEM_I64) continue; /* integer accesses only */
                if (cf_mem_width(lk) > cf_mem_width(sk)) continue;
                /* A narrow load starts at the low bytes only on little-endian
                 * targets; on a big-endian one they are at the far end. */
                if (cf_mem_width(lk) < cf_mem_width(sk) && cf_target_big_endian()) continue;
                switch (lk) {
                case MEM_I8:  hit_ext = OP_SXTB; break;
                case MEM_U8:  hit_ext = OP_UXTB; break;
                case MEM_I16: hit_ext = OP_SXTH; break;
                case MEM_U16: hit_ext = OP_UXTH; break;
                case MEM_I32: hit_ext = OP_SXTW; break;
                case MEM_U32: hit_ext = OP_UXTW; break;
                default: continue;
                }
                hit = c; break;
            }
            if (hit >= 0) {
                if (hit_ext) {
                    n->op    = hit_ext;
                    n->flags = FLAG_PURE | ((hit_ext == OP_UXTB || hit_ext == OP_UXTH ||
                                            hit_ext == OP_UXTW) ? FLAG_NONNEG : 0);
                    n->aux   = 0;
                    n->imm   = 0;
                } else {
                    n->op  = OP_COPY;
                }
                n->in0 = lc_wire[hit];
                n->in1 = WIRE_NONE;
                n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            if (lc_cnt < 16) {
                lc_wire[lc_cnt] = (uint16_t)i;
                lc_base[lc_cnt] = n->in0;
                lc_idx[lc_cnt]  = n->in1;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
            goto node_done;
        }

    vn_check:
        /* --- Per-BB Local Value Numbering (Pure Expression CSE) --- */
        op = n->op;
        if (is_vn_eligible(n)) {
            uint32_t max_dist = (op == OP_CONST || op == OP_GLOB_ADDR || op == OP_STACK_ADDR ||
                                 op == OP_VA_BASE) ? 18u : 36u;
            uint8_t fmask = n->flags & (FLAG_FLOAT | FLAG_F32);
            int hit = -1;
            for (int v = vn_cnt - 1; v >= 0; v--) {
                uint16_t ew = vn_wire[v];
                /* vn_wire is only ever appended in increasing node order (and
                 * snapshots copy such a prefix), so the oldest entries are at
                 * the front: once one is out of range, all earlier are too. */
                if (i - ew > max_dist) break;
                const Node *en = &g_cf.nodes[ew];
                if (en->op != op || en->aux != n->aux ||
                    (en->flags & (FLAG_FLOAT | FLAG_F32)) != fmask) continue;
                if (op == OP_CONST) {
                    if (g_cf.consts[en->imm] == g_cf.consts[n->imm]) { hit = v; break; }
                    continue;
                }
                if (op == OP_AND_IMM) {
                    if (en->in0 == n->in0 && g_cf.consts[en->imm] == g_cf.consts[n->imm]) { hit = v; break; }
                    continue;
                }
                if (en->imm != n->imm || en->in2 != n->in2) continue;
                if ((en->in0 == n->in0 && en->in1 == n->in1) ||
                    (is_comm_op(op) && en->in0 == n->in1 && en->in1 == n->in0)) {
                    hit = v;
                    break;
                }
            }
            if (hit >= 0) {
                n->op  = OP_COPY;
                n->in0 = vn_wire[hit];
                n->in1 = WIRE_NONE;
                n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            if (vn_cnt < 48) {
                vn_wire[vn_cnt++] = (uint16_t)i;
            } else {
                memmove(vn_wire, vn_wire + 1, 47 * sizeof(uint16_t));
                vn_wire[47] = (uint16_t)i;
            }
        }
    node_done:
        s_val_width[i] = opt_eval_width(i, slot_width);
    }
}

static CF_SCRATCH(uint16_t, s_dsp_uses, MAX_NODES);

static void pass_dsp_fusion(const IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    for (uint32_t i = start; i < end; i++) s_dsp_uses[i] = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end) s_dsp_uses[n->in0]++;
        if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end) s_dsp_uses[n->in1]++;
        if (n->in2 != WIRE_NONE && n->in2 >= start && n->in2 < end) s_dsp_uses[n->in2]++;
    }

    uint32_t bb_start = start;

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (is_barrier_op(n->op)) { bb_start = i + 1; continue; }

        if (n->op == OP_ADD) {
            /* Algebraic reassociation (3-address ARM64): (a - b) + c -> (a + c) - b
             * (starts a + c as soon as a is ready, hiding b's latency; on 2-addr x86-64,
             * keeping OP_ADD last preserves 1-insn 3-address LEA into the destination reg!) */
            if (g_cf.target_arch == ARCH_ARM64 &&
                i >= bb_start + 2 && n->in0 == i - 2 && n->in1 == i - 1 &&
                g_cf.nodes[i - 2].op == OP_SUB && s_dsp_uses[i - 2] == 1 &&
                g_cf.nodes[i - 1].op == OP_FFLOP_RD && s_dsp_uses[i - 1] == 1 &&
                !(n->flags & FLAG_FLOAT)) {
                uint16_t a = g_cf.nodes[i - 2].in0;
                uint16_t b = g_cf.nodes[i - 2].in1;
                Node rd_c = g_cf.nodes[i - 1];
                g_cf.nodes[i - 2] = rd_c;
                g_cf.nodes[i - 1].op    = OP_ADD;
                g_cf.nodes[i - 1].flags = FLAG_PURE;
                g_cf.nodes[i - 1].in0   = a;
                g_cf.nodes[i - 1].in1   = (uint16_t)(i - 2);
                g_cf.nodes[i - 1].in2   = WIRE_NONE;
                g_cf.nodes[i - 1].imm   = 0;
                n->op  = OP_SUB;
                n->in0 = (uint16_t)(i - 1);
                n->in1 = b;
                continue;
            }
            /* MADD: a*b + c or c + a*b (only when MUL is single-use) */
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_MUL && s_dsp_uses[n->in0] == 1) {
                Node *m = &g_cf.nodes[n->in0];
                n->op  = OP_DSP_MADD;
                n->in2 = n->in1;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_MUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_MADD;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            /* Shifted-ADD / LEA: a + (b << k) (only when SHL_IMM is single-use) */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_SHL_IMM && s_dsp_uses[n->in1] == 1) {
                Node *s = &g_cf.nodes[n->in1];
                if (s->aux >= 1 && s->aux <= 3) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_SHL_IMM && s_dsp_uses[n->in0] == 1) {
                Node *s = &g_cf.nodes[n->in0];
                if (s->aux >= 1 && s->aux <= 3) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in0 = n->in1;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
            /* Shifted-ADD with arithmetic right shift: a + (b >>s k) -> 1-insn ARM64 ADD ..., ASR #k
             * ONLY when OP_ASR_IMM has single use (so DCE actually deletes the ASR instruction
             * instead of replacing a 1-cycle plain ADD with a 2-cycle shifted ADD)! */
            if (g_cf.target_arch == ARCH_ARM64) {
                if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_ASR_IMM && s_dsp_uses[n->in1] == 1) {
                    Node *s = &g_cf.nodes[n->in1];
                    n->op  = OP_DSP_ADD_ASR;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
                if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_ASR_IMM && s_dsp_uses[n->in0] == 1) {
                    Node *s = &g_cf.nodes[n->in0];
                    n->op  = OP_DSP_ADD_ASR;
                    n->in0 = n->in1;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
        } else if (n->op == OP_SUB) {
            /* MSUB: c - a*b */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_MUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_MSUB;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        } else if (!core->no_fp_contract && n->op == OP_FADD) {
            /* FMADD: a*b + c */
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_FMUL && s_dsp_uses[n->in0] == 1) {
                Node *m = &g_cf.nodes[n->in0];
                n->op  = OP_DSP_FMADD;
                n->in2 = n->in1;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_FMUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_FMADD;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        } else if (!core->no_fp_contract && n->op == OP_FSUB) {
            /* FMSUB: c - a*b */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_FMUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_FMSUB;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        }
    }
}

static bool is_side_effect_root(uint8_t op) {
    if (cf_op_is_atomic(op)) return true;
    /* Inline assembly emits raw bytes (OP_ASM_BYTES) and physical-register
     * staging (OP_X86_ASM_STAGE/STORE) with no data-flow consumers: the
     * ordering is positional.  Without this they are pruned as unused and the
     * asm statement silently disappears. */
    if (cf_op_is_opaque(op)) return true;
    switch (op) {
    case OP_MEM_ST:
    case OP_MEM_BLOCK:
    case OP_VSTORE:
    case OP_X87:
    case OP_LABEL:
    case OP_JMP:
    case OP_JMP_IND:
    case OP_SWITCH_TBL:
    case OP_BRZ:
    case OP_BRNZ:
    case OP_BR_CMP:
    case OP_BR_CMP_IMM:
    case OP_BR_FCMP:
    case OP_ARG:
    case OP_CORE_CALL:
    case OP_CORE_TAIL:
    case OP_EXTERN_CALL:
    case OP_CALL_IND:
    case OP_RET:
    case OP_PEEK8: case OP_PEEK32: case OP_PEEK64:
    case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_INB:   case OP_OUTB:   case OP_OUTW:
    case OP_TIMER_TICKS: case OP_TIMER_FREQ:
    case OP_REG_READ: case OP_REG_WRITE: case OP_ASM_SECTION_DATA:
    case OP_WFI: case OP_POWEROFF:
    case OP_TLS_ADDR: case OP_COMPILER_BARRIER: case OP_BREAKPOINT: case OP_ASM_FIXED:
        return true;
    default:
        return false;
    }
}


/* Late IA-32 branch canonicalization: after the main optimizer has exposed
 * conditions through FFLOP reads/extensions, fold single-use predicate chains
 * `BRZ/BRNZ(LNOT/COPY/SXTW/UXTW(CMP/CMP_IMM))` directly into BR_CMP /
 * BR_CMP_IMM and drop the dead predicate nodes.  This removes the setcc+
 * movzx+test sequence that would otherwise materialize every C comparison. */
static void x86_kill_node(uint32_t i) {
    Node *n = &g_cf.nodes[i];
    n->op = OP_NOP;
    n->flags = (uint8_t)(n->flags | FLAG_DEAD);
    n->in0 = n->in1 = n->in2 = WIRE_NONE;
}

static bool pass_fuse_branches_x86(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return false;
    uint32_t *uses = calloc(end ? end : 1, sizeof(*uses));
    uint32_t *first_user = calloc(end ? end : 1, sizeof(*first_user));
    if (!uses || !first_user) {
        free(uses); free(first_user);
        return false;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ws[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ws[k];
            if (w == WIRE_NONE || w >= end) continue;
            if (uses[w]++ == 0) first_user[w] = i;
        }
    }
    bool changed = false;
    for (uint32_t j = start; j < end; j++) {
        Node *br = &g_cf.nodes[j];
        if (br->flags & FLAG_DEAD) continue;
        if (br->op != OP_BRZ && br->op != OP_BRNZ) continue;
        uint16_t w = br->in0;
        if (w == WIRE_NONE) continue;
        bool invert = (br->op == OP_BRZ);
        uint32_t chain[16];
        int nchain = 0;
        uint32_t expected = j;
        bool have_cmp = false;
        uint32_t cmp_idx = 0;
        while (w >= start && w < end && uses[w] == 1 && first_user[w] == expected) {
            Node *m = &g_cf.nodes[w];
            if (m->flags & FLAG_DEAD) break;
            if (m->op == OP_LNOT && !(m->flags & FLAG_FLOAT)) {
                if (nchain >= 16 || m->in0 == WIRE_NONE) break;
                chain[nchain++] = w;
                expected = w;
                w = m->in0;
                invert = !invert;
                continue;
            }
            if ((m->op == OP_COPY ||
                 (g_cf.target_arch == ARCH_X86 &&
                  (m->op == OP_SXTW || m->op == OP_UXTW))) &&
                m->in0 != WIRE_NONE) {
                if (nchain >= 16) break;
                chain[nchain++] = w;
                expected = w;
                w = m->in0;
                continue;
            }
            if ((m->op == OP_CMP || m->op == OP_CMP_IMM) &&
                !(m->flags & FLAG_FLOAT) && m->in0 != WIRE_NONE) {
                if (m->op == OP_CMP && m->in1 == WIRE_NONE) break;
                if (m->op == OP_CMP_IMM && (m->imm < 0 || m->imm > 32767)) break;
                have_cmp = true;
                cmp_idx = w;
            }
            break;
        }
        if (!have_cmp && nchain == 0) continue;
        if (nchain > 0 || have_cmp) {
            if (have_cmp) {
                Node *cn = &g_cf.nodes[cmp_idx];
                uint8_t cc = invert ? invert_cc(cn->aux) : cn->aux;
                if (cn->op == OP_CMP) {
                    br->op = OP_BR_CMP;
                    br->in0 = cn->in0;
                    br->in1 = cn->in1;
                    br->in2 = WIRE_NONE;
                    br->aux = cc;
                } else {
                    br->op = OP_BR_CMP_IMM;
                    br->in0 = cn->in0;
                    br->in1 = WIRE_NONE;
                    br->in2 = WIRE_NONE;
                    br->aux = cc;
                    br->next = (uint16_t)cn->imm;
                }
                x86_kill_node(cmp_idx);
                changed = true;
            } else if (w != WIRE_NONE) {
                br->op = invert ? OP_BRZ : OP_BRNZ;
                br->in0 = w;
                changed = true;
            } else {
                continue;
            }
            for (int k = 0; k < nchain; k++) x86_kill_node(chain[k]);
        }
    }
    free(uses); free(first_user);
    return changed;
}


/* Single-write flop-slot forwarding: if an integer local slot is written
 * exactly once, its write block dominates every read block, and reads are
 * ordered after the write, replace reads with the written value wire and
 * delete the store/loads. */
static bool pass_forward_single_write_flops_x86(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return false;
    bool has_asm = false;
    uint32_t write_count[MAX_LOCALS];
    uint32_t write_node[MAX_LOCALS];
    memset(write_count, 0, sizeof(write_count));
    memset(write_node, 0, sizeof(write_node));
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (cf_op_is_opaque(n->op) || n->op == OP_ASM_SECTION_DATA) { has_asm = true; break; }
        if (n->op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS &&
            !(n->flags & FLAG_FLOAT)) { write_count[n->imm]++; write_node[n->imm] = i; }
    }
    if (has_asm) return false;
    uint32_t nnodes = end - start;
    uint32_t *leaders = malloc((nnodes + 1) * sizeof(*leaders));
    uint32_t *node_bb = malloc(nnodes * sizeof(*node_bb));
    uint32_t *lbl_pos = malloc(MAX_LABELS * sizeof(*lbl_pos));
    if (!leaders || !node_bb || !lbl_pos) { free(leaders); free(node_bb); free(lbl_pos); return false; }
    uint32_t nb = 0;
    for (uint32_t i = 0; i < MAX_LABELS; i++) lbl_pos[i] = UINT32_MAX;
    bool cfg_bad = false, is_leader = true;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) { node_bb[i - start] = nb ? nb - 1 : 0; continue; }
        if (n->op == OP_LABEL) {
            if ((uint32_t)n->imm < MAX_LABELS) lbl_pos[n->imm] = nb;
            is_leader = true;
        }
        if (is_leader) {
            if (nb >= 2048) { cfg_bad = true; break; }
            leaders[nb++] = i; is_leader = false;
        }
        node_bb[i - start] = nb - 1;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_JMP_IND ||
            n->op == OP_SWITCH_TBL || n->op == OP_RET || n->op == OP_CORE_TAIL ||
            n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP ||
            n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) is_leader = true;
    }
    if (cfg_bad || nb == 0) { free(leaders); free(node_bb); free(lbl_pos); return false; }
    uint32_t *succ = malloc((nb * 2u + 4u) * sizeof(*succ));
    uint32_t *nsucc = calloc(nb, sizeof(*nsucc));
    uint32_t *npred = calloc(nb, sizeof(*npred));
    uint32_t *pred_off = calloc(nb + 1u, sizeof(*pred_off));
    uint32_t *pred = malloc((nb * 2u + 4u) * sizeof(*pred));
    if (!succ || !nsucc || !npred || !pred_off || !pred) {
        free(leaders); free(node_bb); free(lbl_pos); free(succ); free(nsucc);
        free(npred); free(pred_off); free(pred); return false;
    }
    for (uint32_t b = 0; b < nb && !cfg_bad; b++) {
        uint32_t be = (b + 1 < nb) ? leaders[b + 1] : end;
        uint32_t last = be;
        while (last > leaders[b]) { last--; if (!(g_cf.nodes[last].flags & FLAG_DEAD)) break; }
        if (last < leaders[b]) { if (b + 1 < nb) succ[b*2u + nsucc[b]++] = b + 1; continue; }
        const Node *ln = &g_cf.nodes[last];
        uint8_t op = ln->op;
        if (op == OP_RET || op == OP_CORE_TAIL) {
        } else if (op == OP_JMP) {
            if ((uint32_t)ln->imm >= MAX_LABELS || lbl_pos[ln->imm] == UINT32_MAX) cfg_bad = true;
            else succ[b*2u + nsucc[b]++] = lbl_pos[ln->imm];
        } else if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
                   op == OP_BR_CMP_IMM || op == OP_BR_FCMP) {
            if ((uint32_t)ln->imm >= MAX_LABELS || lbl_pos[ln->imm] == UINT32_MAX) cfg_bad = true;
            else succ[b*2u + nsucc[b]++] = lbl_pos[ln->imm];
            if (b + 1 < nb) succ[b*2u + nsucc[b]++] = b + 1; else cfg_bad = true;
        } else if (op == OP_JMP_IND || op == OP_SWITCH_TBL) cfg_bad = true;
        else if (b + 1 < nb) succ[b*2u + nsucc[b]++] = b + 1;
        if (nsucc[b] > 2) cfg_bad = true;
    }
    if (!cfg_bad) {
        for (uint32_t b = 0; b < nb; b++)
            for (uint32_t k = 0; k < nsucc[b]; k++)
                npred[succ[b*2u + k]]++;
        for (uint32_t b = 0; b < nb; b++) pred_off[b + 1] = pred_off[b] + npred[b];
        for (uint32_t b = 0; b < nb; b++) npred[b] = pred_off[b];
        for (uint32_t b = 0; b < nb; b++)
            for (uint32_t k = 0; k < nsucc[b]; k++) {
                uint32_t t = succ[b*2u + k];
                pred[npred[t]++] = b;
            }
        for (uint32_t b = 0; b < nb; b++) npred[b] = pred_off[b + 1] - pred_off[b];
    }
    uint32_t words = (nb + 63u) / 64u;
    uint64_t *dom = NULL, *tmp = NULL;
    uint16_t *map = NULL;
    if (!cfg_bad) {
        dom = malloc((size_t)nb * words * sizeof(*dom));
        tmp = malloc((size_t)words * sizeof(*tmp));
        map = malloc((nnodes ? nnodes : 1) * sizeof(*map));
        if (!dom || !tmp || !map) cfg_bad = true;
    }
    if (cfg_bad) {
        free(leaders); free(node_bb); free(lbl_pos); free(succ); free(nsucc); free(pred); free(npred); free(pred_off);
        free(dom); free(tmp); free(map); return false;
    }
    for (uint32_t b = 0; b < nb; b++)
        for (uint32_t w = 0; w < words; w++)
            dom[(size_t)b * words + w] = (b == 0) ? ((w == 0) ? 1u : 0u) : ~0ULL;
    bool changed = true;
    int iter = 0;
    while (changed && iter++ < 256) {
        changed = false;
        for (uint32_t b = 1; b < nb; b++) {
            for (uint32_t w = 0; w < words; w++) tmp[w] = ~0ULL;
            if (npred[b] == 0) for (uint32_t w = 0; w < words; w++) tmp[w] = 0;
            for (uint32_t p = pred_off[b]; p < pred_off[b + 1]; p++) {
                uint32_t pb = pred[p];
                for (uint32_t w = 0; w < words; w++) tmp[w] &= dom[(size_t)pb * words + w];
            }
            tmp[b >> 6] |= 1ULL << (b & 63);
            for (uint32_t w = 0; w < words; w++) {
                uint64_t old = dom[(size_t)b * words + w];
                if (old != tmp[w]) { dom[(size_t)b * words + w] = tmp[w]; changed = true; }
            }
        }
    }
    for (uint32_t i = 0; i < nnodes; i++) map[i] = WIRE_NONE;
    bool any = false;
    for (int slot = 0; slot < MAX_LOCALS; slot++) {
        if (write_count[slot] != 1 || (uint32_t)slot >= core->num_locals) continue;
        if (core->slots[slot].is_fp || core->slots[slot].is_vec) continue;
        uint32_t wn = write_node[slot];
        const Node *wr = &g_cf.nodes[wn];
        if (wr->in0 == WIRE_NONE || wr->in0 >= wn) continue;
        uint32_t wb = node_bb[wn - start];
        bool ok = true;
        for (uint32_t i = start; i < end && ok; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_RD || n->imm != slot) continue;
            uint32_t rb = node_bb[i - start];
            if (rb == wb) { if (i < wn) ok = false; }
            else if (!(dom[(size_t)rb * words + (wb >> 6)] & (1ULL << (wb & 63)))) ok = false;
        }
        if (!ok) continue;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_RD || n->imm != slot) continue;
            map[i - start] = wr->in0; any = true;
        }
        x86_kill_node(wn);
    }
    if (any) {
        for (uint32_t i = 0; i < nnodes; i++) {
            uint16_t v = map[i];
            if (v == WIRE_NONE) continue;
            for (int d = 0; d < 32 && v >= start && v < end && map[v - start] != WIRE_NONE; d++) {
                uint16_t nv = map[v - start]; if (nv == v) break; v = nv;
            }
            map[i] = v;
        }
        for (uint32_t i = start; i < end; i++) {
            Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint16_t *ws[3] = { &n->in0, &n->in1, &n->in2 };
            for (int k = 0; k < 3; k++) {
                uint16_t w = *ws[k];
                if (w >= start && w < end && map[w - start] != WIRE_NONE) *ws[k] = map[w - start];
            }
        }
        for (uint32_t i = 0; i < nnodes; i++)
            if (map[i] != WIRE_NONE) x86_kill_node(start + i);
    }
    free(map); free(leaders); free(node_bb); free(lbl_pos);
    free(succ); free(nsucc); free(pred); free(npred); free(pred_off); free(dom); free(tmp);
    return any;
}


/* On IA-32, SXTW/UXTW are identity on the 32-bit IR value (the emitter only
 * copies them).  Remove them by forwarding their input to all consumers. */
static bool pass_forward_passthrough_x86(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    bool any = false;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || (n->op != OP_SXTW && n->op != OP_UXTW)) continue;
        uint16_t src = n->in0;
        if (src == WIRE_NONE || src == i) continue;
        for (uint32_t k = start; k < end; k++) {
            Node *m = &g_cf.nodes[k];
            if (m->flags & FLAG_DEAD) continue;
            if (m->in0 == i) m->in0 = src;
            if (m->in1 == i) m->in1 = src;
            if (m->in2 == i) m->in2 = src;
        }
        x86_kill_node(i);
        any = true;
    }
    return any;
}

/* Worklist state for pass_dce().  The old implementation recomputed the whole
 * core (two full scans) once per fixed-point round: a loop back-edge can carry
 * a value from a later node to an earlier one, so a single backward sweep is
 * not enough, and the number of rounds is unbounded.  The worklist computes
 * the identical least fixed point in O(nodes + edges): when a node becomes
 * live its inputs are pushed, and when a Flip-Flop slot becomes live every
 * OP_FFLOP_WR writing it is pushed.  `wr_next` links the writes of one slot,
 * built in the same pass that clears the flags. */
static uint32_t s_dce_wr_head[MAX_LOCALS];
static CF_SCRATCH(uint32_t, s_dce_wr_next, MAX_NODES);
static CF_SCRATCH(uint32_t, s_dce_stack, MAX_NODES);

/* Pure constant folding for cores whose memory accesses must not be
 * reordered (volatile/checked): folds arithmetic/compare/logic on
 * constant inputs and simplifies branches on constants, touching no
 * memory node.  Without this, compile-time-dead arms guarded by
 * constant conditions (switch(sizeof x), if (!types_compatible_p(...)))
 * survive into the object as calls to trap symbols the linker cannot
 * resolve (__bad_size_call_parameter and friends), because the full
 * const-and-SR pass is skipped for these cores.  Follow with the CFG
 * peephole (unreachable-arm pruning) and DCE at the call site. */
static bool fold_const_value(uint16_t w, int64_t *out) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[resolve_copy(w)];
    if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
        *out = g_cf.consts[n->imm];
        return true;
    }
    return false;
}

static bool fold_eval_cc(uint8_t cc, int64_t c0, int64_t c1) {
    switch (cc) {
    case CC_EQ: return c0 == c1;
    case CC_NE: return c0 != c1;
    case CC_LT: return c0 <  c1;
    case CC_LE: return c0 <= c1;
    case CC_GT: return c0 >  c1;
    case CC_GE: return c0 >= c1;
    case CC_LO: return (uint64_t)c0 <  (uint64_t)c1;
    case CC_LS: return (uint64_t)c0 <= (uint64_t)c1;
    case CC_HI: return (uint64_t)c0 >  (uint64_t)c1;
    case CC_HS: return (uint64_t)c0 >= (uint64_t)c1;
    default:    return false;
    }
}

/* Flip-Flop constant propagation over the core CFG: an FFLOP_RD whose
 * slot holds the same integer constant on every predecessor path is
 * rewritten to that constant.  Meet over predecessors (undef is the
 * identity, differing constants meet to NAC); bails without rewriting
 * anything if the analysis does not converge promptly or an indirect
 * jump makes successors unknowable.  This proves e.g. a bool local
 * assigned from a constant-folded IS_ENABLED test constant, folding
 * the `if (local)` branch that guards supposedly-dead code. */
typedef struct { uint8_t st; int64_t v; } FlopVal;   /* st: 0 undef, 1 const, 2 NAC */

/* A wire captures the slot at the read, even if several later writes
 * reuse its value. Only consult the current state for reads in this
 * block since the most recent write to that slot. */
typedef struct { uint16_t slot; uint32_t since; } FlopConstSlot;
static CF_SCRATCH(FlopConstSlot, s_flop_slots, MAX_LOCALS);
/* Epoch-tagged since/slot_wire: per-transfer resets used to clear all
 * nslots entries; now only slots written in the current transfer have
 * a matching epoch, readers fall back to the transfer's block start
 * (since) / WIRE_NONE (slot_wire) for stale entries. */
static uint32_t s_since_epoch[4096];
static uint32_t s_slotwire_epoch[4096];
static uint32_t s_transfer_epoch;
static uint32_t s_transfer_bs;
static inline uint32_t flop_effective_since(const FlopConstSlot *slots, int idx) {
    return s_since_epoch[idx] == s_transfer_epoch ? slots[idx].since : s_transfer_bs;
}
static inline void flop_transfer_begin(uint32_t bs) {
    if (++s_transfer_epoch >= UINT32_MAX) {
        memset(s_since_epoch, 0, sizeof(s_since_epoch));
        memset(s_slotwire_epoch, 0, sizeof(s_slotwire_epoch));
        s_transfer_epoch = 1;
    }
    s_transfer_bs = bs;
}
/* Direct slot -> slot-index map for the core being propagated (linear
 * flop_slot_index scans dominated large cores).  NULL when inactive. */
static int32_t *s_flop_slot_map;
static uint32_t s_flop_slot_map_n;

static int flop_slot_index(const FlopConstSlot *slots, uint32_t nslots, int32_t slot) {
    if (s_flop_slot_map && slot >= 0 && (uint32_t)slot < s_flop_slot_map_n)
        return s_flop_slot_map[slot];
    for (uint32_t i = 0; i < nslots; i++)
        if (slots[i].slot == (uint16_t)slot) return (int)i;
    return -1;
}

/* Definition-point snapshots of FFLOP_RD values, recorded by the
 * transfer/rewrite walks in fold_flop_consts as they pass each read.
 * A read wire's value is the slot state at the read, not the state at a
 * later consuming write in the same block (the slot may be rewritten in
 * between: `x = *p; p = 0; y = x` must see the old x).  While these are
 * active, flop_wire_value/cond_of_wire resolve FFLOP_RD leaves through
 * the snapshot and treat unrecorded reads conservatively (NAC/unknown). */
static FlopVal *s_rd_snap;
static uint8_t *s_rd_snap_ok;
static uint8_t *s_rd_snap_cond;
/* Worklist mode: a snapshot is only consulted during the block transfer
 * that recorded it (epoch match).  Cross-block snapshot reuse from the
 * old sweep order is dropped in the fixpoint (the rewrite pass below
 * re-records in block order with epoch mode off, keeping its precision);
 * slot IN/OUT states still carry values between blocks. */
static uint32_t *s_rd_snap_epoch;
static uint32_t s_rd_epoch_cur;
static bool s_rd_epoch_on;
/* (slot map globals are declared above flop_slot_index) */

static FlopVal flop_wire_value_depth(uint16_t w, const FlopVal *state,
                                     const FlopConstSlot *slots, uint32_t nslots, int depth) {
    FlopVal r = {2, 0};
    if (w == WIRE_NONE || depth > 8) return r;
    uint16_t rw = resolve_copy(w);
    const Node *n = &g_cf.nodes[rw];
    if (n->flags & FLAG_FLOAT) return r;
    if (n->op == OP_CONST) {
        r.st = 1;
        r.v = g_cf.consts[n->imm];
        return r;
    }
    if (n->op == OP_FFLOP_RD && n->imm >= 0) {
        if (s_rd_snap) {
            /* Value at the read's definition point, recorded by the walk;
             * an unrecorded read is treated as NAC, never re-evaluated
             * against a later slot state.  In worklist epoch mode only
             * snapshots from the current block transfer count. */
            return (s_rd_snap_ok[rw] &&
                    (!s_rd_epoch_on || s_rd_snap_epoch[rw] == s_rd_epoch_cur))
                   ? s_rd_snap[rw] : r;
        }
        int idx = flop_slot_index(slots, nslots, n->imm);
        if (idx >= 0 && rw >= flop_effective_since(slots, idx)) return state[idx];
        return r;
    }
    /* Only pure operations propagate values through their inputs; anything
     * else (loads, calls, stores, asm) is immediately NAC — never undef,
     * which the meet would treat as identity and could fabricate. */
    switch (n->op) {
    case OP_UXTB: case OP_UXTH: case OP_UXTW: case OP_SXTB: case OP_SXTH:
    case OP_SXTW: case OP_LNOT: case OP_BITNOT: case OP_NEG: case OP_ABS:
    case OP_CMP_IMM: case OP_CMP:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_LSR: case OP_ASR: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD:
        break;
    default:
        return r;
    }
    FlopVal a = flop_wire_value_depth(n->in0, state, slots, nslots, depth + 1);
    if (a.st != 1) return a.st == 0 ? a : r;
    switch (n->op) {
    case OP_UXTB: r.st = 1; r.v = a.v & 0xFF; break;
    case OP_UXTH: r.st = 1; r.v = a.v & 0xFFFF; break;
    case OP_UXTW: r.st = 1; r.v = a.v & 0xFFFFFFFFLL; break;
    case OP_SXTB: r.st = 1; r.v = (int64_t)(int8_t)a.v; break;
    case OP_SXTH: r.st = 1; r.v = (int64_t)(int16_t)a.v; break;
    case OP_SXTW: r.st = 1; r.v = (int64_t)(int32_t)a.v; break;
    case OP_LNOT: r.st = 1; r.v = (a.v == 0); break;
    case OP_BITNOT: r.st = 1; r.v = ~a.v; break;
    case OP_NEG: r.st = 1; r.v = (int64_t)(0 - (uint64_t)a.v); break;
    case OP_ABS: r.st = 1; r.v = a.v < 0 ? -a.v : a.v; break;
    case OP_CMP_IMM:
        r.st = 1;
        r.v = fold_eval_cc(n->aux, a.v, n->imm);
        break;
    case OP_CMP: {
        FlopVal b = flop_wire_value_depth(n->in1, state, slots, nslots, depth + 1);
        if (b.st != 1) return b.st == 0 ? b : r;
        r.st = 1;
        r.v = fold_eval_cc(n->aux, a.v, b.v);
        break;
    }
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_LSR: case OP_ASR: case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
        FlopVal b = flop_wire_value_depth(n->in1, state, slots, nslots, depth + 1);
        if (b.st != 1) return b.st == 0 ? b : r;
        int64_t x = a.v, y = b.v;
        switch (n->op) {
        case OP_ADD: r.v = x + y; break;
        case OP_SUB: r.v = x - y; break;
        case OP_MUL: r.v = x * y; break;
        case OP_AND: r.v = x & y; break;
        case OP_OR:  r.v = x | y; break;
        case OP_XOR: r.v = x ^ y; break;
        case OP_SHL: r.v = (int64_t)((uint64_t)x << (y & 63)); break;
        case OP_LSR: r.v = (int64_t)((uint64_t)x >> (y & 63)); break;
        case OP_ASR: r.v = x >> (y & 63); break;
        case OP_SDIV: if (!y || (x == INT64_MIN && y == -1)) return r; r.v = x / y; break;
        case OP_SMOD: if (!y || (x == INT64_MIN && y == -1)) return r; r.v = x % y; break;
        case OP_UDIV: if (!y) return r; r.v = (int64_t)((uint64_t)x / (uint64_t)y); break;
        default:      if (!y) return r; r.v = (int64_t)((uint64_t)x % (uint64_t)y); break;
        }
        r.st = 1;
        break;
    }
    default:
        break;
    }
    return r;
}

static FlopVal flop_wire_value(uint16_t w, const FlopVal *state,
                               const FlopConstSlot *slots, uint32_t nslots) {
    return flop_wire_value_depth(w, state, slots, nslots, 0);
}

/* Relational condition knowledge (zero=1 / nonzero=2 / unknown=0) per
     * flop slot [0,nslots) and per collected branch wire [nslots,..).
     * Branch edges refine it: a taken BRZ proves its input zero on that
     * edge, fallthrough proves it nonzero (and vice versa for BRNZ). */
static uint8_t cond_of_wire(uint16_t w, const uint8_t *cond,
                            const FlopConstSlot *slots, uint32_t nslots,
                            const int32_t *bc_idx, uint32_t start, uint32_t end,
                            int depth) {
    if (w == WIRE_NONE || depth > 8) return 0;
    w = resolve_copy(w);
    if (w < start || w >= end) return 0;
    const Node *n = &g_cf.nodes[w];
    if (n->flags & FLAG_FLOAT) return 0;
    if (n->op == OP_FFLOP_RD && n->imm >= 0) {
        if (s_rd_snap_ok && s_rd_snap_ok[w] &&
            (!s_rd_epoch_on || s_rd_snap_epoch[w] == s_rd_epoch_cur))
            return s_rd_snap_cond[w];
        if (s_rd_snap) return 0;
        int idx = flop_slot_index(slots, nslots, n->imm);
        if (idx < 0 || w < flop_effective_since(slots, idx)) return 0;
        uint8_t c = cond[idx];
        return c == 3 ? 0 : c;
    }
    /* Structural recursion first: a keyed LNOT/CMP wire's stored key is
     * only ever as good as its input's, so compute through it instead of
     * letting the key shortcut block the descent to the slot read. */
    if (n->op == OP_LNOT) {
        uint8_t c = cond_of_wire(n->in0, cond, slots, nslots, bc_idx, start, end, depth + 1);
        return c == 1 ? 2 : c == 2 ? 1 : 0;
    }
    if ((n->op == OP_CMP_IMM || n->op == OP_CMP) && (n->aux == CC_EQ || n->aux == CC_NE)) {
        int64_t rhs = 0;
        if (n->op == OP_CMP_IMM ? n->imm == 0 : fold_const_value(n->in1, &rhs) && rhs == 0) {
            uint8_t c = cond_of_wire(n->in0, cond, slots, nslots, bc_idx, start, end, depth + 1);
            return n->aux == CC_EQ && c ? 3 - c : c;
        }
    }
    if (bc_idx && bc_idx[w - start] >= 0) {
        uint8_t c = cond[nslots + (uint32_t)bc_idx[w - start]];
        return c == 3 ? 0 : c;
    }
    return 0;
}

/* When non-NULL, cond_set_edge records every key it modifies into this
 * bitset (sparse cond meets in fold_flop_consts). */
static uint64_t *s_cond_touch_words;
static void cond_touch_mark(uint32_t key) {
    if (s_cond_touch_words) s_cond_touch_words[key >> 6] |= UINT64_C(1) << (key & 63);
}

static void cond_set_edge(uint16_t w, uint8_t *cond,
                          const FlopConstSlot *slots, uint32_t nslots,
                          const int32_t *bc_idx, uint32_t start, uint32_t end,
                          bool want_zero, int depth, const uint16_t *slot_wire) {
    if (w == WIRE_NONE || depth > 8) return;
    w = resolve_copy(w);
    if (w < start || w >= end) return;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_FFLOP_RD && n->imm >= 0) {
        int idx = flop_slot_index(slots, nslots, n->imm);
        if (idx >= 0 && w >= flop_effective_since(slots, idx)) {
            cond[idx] = want_zero ? 1 : 2;
            cond_touch_mark(idx);
            /* The knowledge also describes the wire currently held in
             * the slot (same SSA value), which later blocks may read
             * through a different slot. */
            uint16_t sw = (slot_wire && s_slotwire_epoch[idx] == s_transfer_epoch)
                          ? slot_wire[idx] : WIRE_NONE;
            if (sw != WIRE_NONE && sw >= start && sw < end &&
                bc_idx && bc_idx[sw - start] >= 0) {
                cond[nslots + (uint32_t)bc_idx[sw - start]] = want_zero ? 1 : 2;
                cond_touch_mark(nslots + (uint32_t)bc_idx[sw - start]);
            }
        }
        return;
    }
    if (bc_idx && bc_idx[w - start] >= 0) {
        cond[nslots + (uint32_t)bc_idx[w - start]] = want_zero ? 1 : 2;
        cond_touch_mark(nslots + (uint32_t)bc_idx[w - start]);
        /* fall through: structural ops also refine their inputs */
    }
    if (n->op == OP_LNOT) {
        cond_set_edge(n->in0, cond, slots, nslots, bc_idx, start, end, !want_zero, depth + 1, slot_wire);
        return;
    }
    if (n->op == OP_CMP_IMM && n->imm == 0 && (n->aux == CC_EQ || n->aux == CC_NE)) {
        cond_set_edge(n->in0, cond, slots, nslots, bc_idx, start, end, want_zero ^ (n->aux == CC_EQ), depth + 1, slot_wire);
        return;
    }
    if (n->op == OP_CMP && (n->aux == CC_EQ || n->aux == CC_NE)) {
        int64_t c1 = 0;
        if (fold_const_value(n->in1, &c1) && c1 == 0)
            cond_set_edge(n->in0, cond, slots, nslots, bc_idx, start, end, want_zero ^ (n->aux == CC_EQ), depth + 1, slot_wire);
    }
}


/* Stack-derived address check for IR wires (ADD/COPY chains). */
static bool ir_addr_is_stack(uint16_t w, uint32_t start, uint32_t end, int depth) {
    if (w == WIRE_NONE || depth > 4) return false;
    w = resolve_copy(w);
    if (w < start || w >= end) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_STACK_ADDR) return true;
    if (n->op == OP_ADD) return ir_addr_is_stack(n->in0, start, end, depth + 1);
    return false;
}

/* Does this node potentially write memory a pure call could read? */
static bool ir_node_may_write_mem(const Node *n, uint32_t start, uint32_t end) {
    switch (n->op) {
    case OP_MEM_ST:
        return !ir_addr_is_stack(n->in0, start, end, 0);
    case OP_VSTORE: case OP_EXTERN_CALL: case OP_CALL_IND:
    case OP_COMPILER_BARRIER: case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_ASM_BYTES: case OP_ASM_SECTION_DATA: case OP_X86_ASM_STAGE:
    case OP_X86_ASM_STORE:
        return true;
    case OP_CORE_CALL: case OP_CORE_TAIL:
        /* A preemptible (weak) callee may be overridden at link time, so
         * its in-image body does not prove the call effect-free. */
        return !(n->imm >= 0 && (uint32_t)n->imm < g_cf.core_count &&
                 g_cf.cores[n->imm].is_defined && g_cf.cores[n->imm].is_pure &&
                 !cf_preemptible_function(&g_cf.cores[n->imm]));
    default:
        return cf_op_is_atomic(n->op);
    }
}


static void *flop_buf_get(void **buf, size_t *cap, size_t need, bool zero) {
    if (need == 0) need = 1;
    if (need > *cap) {
        size_t ncap = *cap ? *cap : 256u;
        while (ncap < need) ncap *= 2u;
        void *np = realloc(*buf, ncap);
        if (!np) cf_die(0, "out of memory in flop const propagation");
        *buf = np;
        *cap = ncap;
    }
    if (zero) memset(*buf, 0, need);
    return *buf;
}

static void fold_flop_consts(IPCore *core) {
    /* Duff-style case labels (case/default inside a loop or if arm) make
     * meet-over-predecessors fragile in the presence of the folds this
     * propagation enables downstream; leave such cores to CAS alone. */
    if (core->duff_label) return;
    int64_t flop_t0 = cf_safe_getenv("CF_FLOP_TRACE") ? cf_now_ns() : 0;
    uint32_t start = core->start_node, end = core->end_node;
    if (end - start < 2) return;
    uint32_t total_slots = core->num_locals;
    /* Collect integer flop slots touched by this core. */
    uint32_t nslots = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_FFLOP_RD && n->op != OP_FFLOP_WR) continue;
        if (n->imm < 0 || (uint32_t)n->imm >= total_slots) continue;
        if (core->slots[n->imm].is_fp) continue;
        if (flop_slot_index(s_flop_slots, nslots, n->imm) < 0) {
            if (nslots >= MAX_LOCALS) return;
            s_flop_slots[nslots++].slot = (uint16_t)n->imm;
        }
    }
    if (!nslots) return;
    /* Direct slot -> index map (complete for collected slots). */
    static int32_t *s_flop_slot_map_buf = NULL;
    static uint32_t s_flop_slot_map_cap = 0;
    uint32_t need_map = total_slots ? total_slots : 1;
    if (need_map > s_flop_slot_map_cap) {
        uint32_t new_cap = s_flop_slot_map_cap ? s_flop_slot_map_cap : 64u;
        while (new_cap < need_map) new_cap *= 2u;
        int32_t *nb = realloc(s_flop_slot_map_buf, new_cap * sizeof(*nb));
        if (nb) { s_flop_slot_map_buf = nb; s_flop_slot_map_cap = new_cap; }
    }
    s_flop_slot_map = (need_map <= s_flop_slot_map_cap) ? s_flop_slot_map_buf : NULL;
    if (!s_flop_slot_map) { s_flop_slot_map_n = 0; }
    else {
        for (uint32_t k = 0; k < total_slots; k++) s_flop_slot_map[k] = -1;
        for (uint32_t k = 0; k < nslots; k++)
            s_flop_slot_map[s_flop_slots[k].slot] = (int32_t)k;
        s_flop_slot_map_n = total_slots;
    }
    uint32_t nnodes = end - start;
    uint8_t *is_leader = calloc(nnodes, 1);
    uint32_t *bb_of = malloc(nnodes * sizeof(*bb_of));
    uint32_t *leaders = malloc((nnodes + 1) * sizeof(*leaders));
    if (!is_leader || !bb_of || !leaders) cf_die(0, "out of memory in flop const propagation");
    is_leader[0] = 1;
    bool has_asm_sec = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_ASM_SECTION_DATA) has_asm_sec = true;
        if (n->op == OP_LABEL && (uint32_t)n->imm < MAX_LABELS) {
            is_leader[i - start] = 1;
            s_opt_lbl_pos[n->imm] = i;
        }
        if (n->op == OP_JMP_IND) {
            free(is_leader); free(bb_of); free(leaders);
            s_flop_slot_map = NULL; s_flop_slot_map_n = 0;
            return;
        }
        if ((n->op == OP_JMP || n->op == OP_RET || n->op == OP_CORE_TAIL ||
             n->op == OP_BRZ || n->op == OP_BRNZ || n->op == OP_BR_CMP ||
             n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP || n->op == OP_SWITCH_TBL) &&
            i + 1 < end)
            is_leader[i + 1 - start] = 1;
    }
    uint32_t nbb = 0;
    for (uint32_t i = 0; i < nnodes; i++)
        if (is_leader[i]) { leaders[nbb] = start + i; bb_of[i] = nbb++; }
        else bb_of[i] = bb_of[i - 1];
    if (nbb > 8192 || nslots > 4096 ||
        (uint64_t)nbb * (uint64_t)nslots > UINT64_C(8000000)) {
        free(is_leader); free(bb_of); free(leaders);
        s_flop_slot_map = NULL; s_flop_slot_map_n = 0;
        return;
    }
    /* Successor lists per block. */
    uint32_t *succ_off = calloc(nbb + 1, sizeof(*succ_off));
    if (!succ_off) cf_die(0, "out of memory in flop const propagation");
    for (uint32_t b = 0; b < nbb; b++) {
        uint32_t bs = leaders[b], be = (b + 1 < nbb) ? leaders[b + 1] : end;
        const Node *last = &g_cf.nodes[be - 1];
        uint32_t cnt = 0;
        uint8_t op = last->flags & FLAG_DEAD ? OP_NOP : last->op;
        if (op == OP_RET || op == OP_CORE_TAIL) cnt = 0;
        else if (op == OP_JMP) cnt = 1;
        else if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
                 op == OP_BR_CMP_IMM || op == OP_BR_FCMP)
            cnt = (b + 1 < nbb) ? 2 : 1;
        else if (op == OP_SWITCH_TBL && (uint32_t)last->imm < MAX_SWITCH_TABLES)
            cnt = 1 + g_cf.switch_tables[last->imm].count;
        else
            cnt = (b + 1 < nbb) ? 1 : 0;
        /* Asm-goto label targets are successors of any block containing
         * the asm chunk (the emitted asm branches to them, but no IR
         * branch node does); omitting the edge makes meets unsound. */
        if (has_asm_sec) {
            for (uint32_t i = bs; i < be; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op != OP_ASM_SECTION_DATA) continue;
                if (n->imm < 0 || (uint32_t)n->imm >= g_cf.asmsec_chunk_count) continue;
                const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[n->imm];
                for (uint32_t ri = 0; ri < ch->nreloc; ri++) {
                    const CfAsmSecReloc *r = &g_cf.asmsec_relocs[ch->reloc_start + ri];
                    if (r->sym_kind != CF_ASMSEC_SYM_IRLABEL || r->sym_id >= MAX_LABELS) continue;
                    uint32_t pos = s_opt_lbl_pos[r->sym_id];
                    if (pos >= start && pos < end) cnt++;
                }
            }
        }
        succ_off[b + 1] = succ_off[b] + cnt;
    }
    bool succ_complete = true;
    uint32_t *succ = malloc((succ_off[nbb] ? succ_off[nbb] : 1) * sizeof(*succ));
    FlopVal *in_state = calloc((size_t)nbb * nslots, sizeof(*in_state));
    FlopVal *out_state = calloc((size_t)nbb * nslots, sizeof(*out_state));
    FlopVal *work = malloc(nslots * sizeof(*work));
    if (!succ || !in_state || !out_state || !work)
        cf_die(0, "out of memory in flop const propagation");
    memset(succ, 0xFF, (succ_off[nbb] ? succ_off[nbb] : 1) * sizeof(*succ));
    /* An incoming argument is a real value even on paths that never
     * assign it. Undef would let a conditional write win at the join. */
    for (uint32_t k = 0; k < nslots; k++)
        if (s_flop_slots[k].slot < core->num_params) in_state[k].st = 2;
    /* Seed entry state from constant-parameter records: parameters are
     * allocated flop slots 0..num_params-1 in order at core entry.
     * Even static GPU kernels have external callers with runtime arguments. */
    if (!cf_target_gpu()) {
        int32_t cid = (int32_t)(core - g_cf.cores);
        for (uint32_t i = 0; i < g_cf.param_const_count; i++) {
            const CfParamConst *e = &g_cf.param_consts[i];
            if (e->core_id != cid || e->state != 1) continue;
            int idx = flop_slot_index(s_flop_slots, nslots, e->param_idx);
            if (idx >= 0) {
                in_state[idx].st = 1;
                in_state[idx].v = e->val;
            }
        }
    }
    for (uint32_t b = 0; b < nbb; b++) {
        uint32_t bs = leaders[b], be = (b + 1 < nbb) ? leaders[b + 1] : end;
        const Node *last = &g_cf.nodes[be - 1];
        uint8_t op = last->flags & FLAG_DEAD ? OP_NOP : last->op;
        uint32_t *dst = succ + succ_off[b];
        uint32_t nt = 0;
        if (op == OP_SWITCH_TBL && (uint32_t)last->imm < MAX_SWITCH_TABLES) {
            uint32_t tid = (uint32_t)last->imm;
            uint32_t tgts[258];
            uint32_t ng = 0;
            tgts[ng++] = g_cf.switch_tables[tid].default_lbl;
            for (uint32_t k = 0; k < g_cf.switch_tables[tid].count && ng < 258; k++)
                tgts[ng++] = g_cf.switch_labels[g_cf.switch_tables[tid].entry_offset + k];
            for (uint32_t k = 0; k < ng; k++)
                if (tgts[k] < MAX_LABELS) {
                    uint32_t pos = s_opt_lbl_pos[tgts[k]];
                    if (pos >= start && pos < end) dst[nt++] = bb_of[pos - start];
                    else succ_complete = false;
                } else succ_complete = false;
        } else if (op == OP_JMP || op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP ||
                   op == OP_BR_CMP_IMM || op == OP_BR_FCMP) {
            if ((uint32_t)last->imm < MAX_LABELS) {
                uint32_t pos = s_opt_lbl_pos[last->imm];
                if (pos >= start && pos < end) dst[nt++] = bb_of[pos - start];
                else succ_complete = false;
            } else succ_complete = false;
            if (op != OP_JMP && b + 1 < nbb) dst[nt++] = b + 1;
        } else if (op != OP_RET && op != OP_CORE_TAIL && b + 1 < nbb) {
            dst[nt++] = b + 1;
        }
        for (uint32_t i = bs; i < be; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_ASM_SECTION_DATA) continue;
            if (n->imm < 0 || (uint32_t)n->imm >= g_cf.asmsec_chunk_count) continue;
            const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[n->imm];
            for (uint32_t ri = 0; ri < ch->nreloc; ri++) {
                const CfAsmSecReloc *r = &g_cf.asmsec_relocs[ch->reloc_start + ri];
                if (r->sym_kind != CF_ASMSEC_SYM_IRLABEL || r->sym_id >= MAX_LABELS) continue;
                uint32_t pos = s_opt_lbl_pos[r->sym_id];
                if (pos >= start && pos < end) dst[nt++] = bb_of[pos - start];
            }
        }
        (void)nt;
    }
    /* Validate successor completeness: every fallthrough edge from a
     * non-terminator block end must be present, and every live branch
     * target must appear in its block's successor list.  Missing edges
     * make meets unsound (a predecessor's value would be dropped). */
    for (uint32_t b = 1; b < nbb && succ_complete; b++) {
        uint32_t pbe = leaders[b];
        const Node *ll = &g_cf.nodes[pbe - 1];
        uint8_t lop = ll->flags & FLAG_DEAD ? OP_NOP : ll->op;
        if (lop == OP_JMP || lop == OP_RET || lop == OP_CORE_TAIL || lop == OP_SWITCH_TBL) continue;
        bool found = false;
        for (uint32_t s2 = succ_off[b - 1]; s2 < succ_off[b]; s2++)
            if (succ[s2] == b) found = true;
        if (!found) succ_complete = false;
    }
    for (uint32_t i = start; i < end && succ_complete; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
            if ((uint32_t)n->imm >= MAX_LABELS) { succ_complete = false; break; }
            uint32_t pos = s_opt_lbl_pos[n->imm];
            if (pos < start || pos >= end) { succ_complete = false; break; }
            uint32_t tb = bb_of[pos - start];
            uint32_t pb = bb_of[i - start];
            bool found = false;
            for (uint32_t s2 = succ_off[pb]; s2 < succ_off[pb + 1]; s2++)
                if (succ[s2] == tb) found = true;
            if (!found) succ_complete = false;
        }
    }
    /* Relational condition keys: flop slots plus branch wires (and the
     * wires defining branch-input slots). */
    uint32_t ncond = nslots;
    int32_t *bc_idx = NULL;
    uint8_t *cond_in = NULL, *cond_out = NULL, *cond_work = NULL, *cond_adj = NULL;
    uint16_t *slot_wire = NULL; /* per-slot current value wire, transfer walk */
    int32_t *pure_call_keys = NULL; /* bc indices of pure-call equivalence keys */
    uint32_t n_pure_call_keys = 0;
    uint8_t *is_pure_key = NULL; /* per-bc-index: pure-call equivalence key */
    bool cond_on = false;
    {
        bc_idx = malloc(nnodes * sizeof(*bc_idx));
        slot_wire = malloc(nslots * sizeof(*slot_wire));
        if (!bc_idx || !slot_wire) cf_die(0, "out of memory in flop const propagation");
        for (uint32_t i = 0; i < nnodes; i++) bc_idx[i] = -1;
        /* Two passes: collect branch-fed slots first, then add their
         * write wires in one scan (was a full-core rescan per slot).
         * Key allocation order differs from the old per-branch scans;
         * the key set is the same. */
        {
            uint8_t *need_slot = calloc(total_slots ? total_slots : 1, 1);
            if (!need_slot) cf_die(0, "out of memory in flop const propagation");
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || (n->op != OP_BRZ && n->op != OP_BRNZ)) continue;
                uint16_t w = resolve_copy(n->in0);
                if (w < start || w >= end) continue;
                if (bc_idx[w - start] < 0 && ncond < nslots + 8192)
                    bc_idx[w - start] = (int32_t)(ncond++ - nslots);
                if (g_cf.nodes[w].op == OP_FFLOP_RD && g_cf.nodes[w].imm >= 0 &&
                    (uint32_t)g_cf.nodes[w].imm < total_slots)
                    need_slot[g_cf.nodes[w].imm] = 1;
            }
            for (uint32_t j = start; j < end; j++) {
                const Node *wn = &g_cf.nodes[j];
                if (wn->op != OP_FFLOP_WR || wn->imm < 0 ||
                    (uint32_t)wn->imm >= total_slots || !need_slot[wn->imm]) continue;
                uint16_t w2 = resolve_copy(wn->in0);
                if (w2 >= start && w2 < end && bc_idx[w2 - start] < 0 && ncond < nslots + 8192)
                    bc_idx[w2 - start] = (int32_t)(ncond++ - nslots);
            }
            free(need_slot);
        }
        /* Pure-call equivalence: branch-fed calls to the same pure core
         * with identical argument wires share one condition key, so an
         * edge-proven fact about the first call folds the second call's
         * branch (GCC's pure-call CSE, lowered into condition tracking).
         * Keys are reset at any potentially-writing node in the walks. */
        {
            typedef struct { int32_t core; uint8_t nargs; uint16_t args[8]; int32_t bc; uint8_t ext_op; } PureEq;
            PureEq *eqs = NULL;
            size_t neq = 0, eqcap = 0;
            pure_call_keys = malloc((nnodes + 1) * sizeof(*pure_call_keys));
            if (!pure_call_keys) cf_die(0, "out of memory in flop const propagation");
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || (n->op != OP_BRZ && n->op != OP_BRNZ)) continue;
                uint16_t w = resolve_copy(n->in0);
                uint16_t keyw = w;
                int key_op = -1;
                for (int d = 0; d < 8 && w >= start && w < end; d++) {
                    const Node *wn = &g_cf.nodes[w];
                    if (wn->flags & FLAG_FLOAT) break;
                    if (wn->op == OP_LNOT) { w = resolve_copy(wn->in0); continue; }
                    if (wn->op == OP_CMP_IMM && wn->imm == 0 && (wn->aux == CC_EQ || wn->aux == CC_NE)) { w = resolve_copy(wn->in0); continue; }
                    if (wn->op == OP_CMP && (wn->aux == CC_EQ || wn->aux == CC_NE)) {
                        int64_t c1 = 0;
                        if (fold_const_value(wn->in1, &c1) && c1 == 0) { w = resolve_copy(wn->in0); continue; }
                    }
                    /* Extensions are deterministic functions of the call
                     * result: key the outermost extension wire instead of
                     * the call wire, so zero-ness knowledge transfers
                     * between identical calls without claiming the raw
                     * call wire itself has that zero-ness. */
                    if (wn->op == OP_UXTB || wn->op == OP_UXTH || wn->op == OP_UXTW ||
                        wn->op == OP_SXTB || wn->op == OP_SXTH || wn->op == OP_SXTW) {
                        if (key_op < 0) { keyw = w; key_op = wn->op; }
                        w = resolve_copy(wn->in0);
                        continue;
                    }
                    break;
                }
                if (key_op < 0) keyw = w;
                if (w < start || w >= end) continue;
                const Node *cn = &g_cf.nodes[w];
                if (cn->op != OP_CORE_CALL) continue;
                int32_t cid = cn->imm;
                if (cid < 0 || (uint32_t)cid >= g_cf.core_count) continue;
                if (!g_cf.cores[cid].is_defined || !g_cf.cores[cid].is_pure ||
                    cf_preemptible_function(&g_cf.cores[cid])) continue;
                uint16_t cargs[8];
                uint32_t na = 0;
                bool over = false;
                for (uint32_t j = w; j > start; ) {
                    const Node *pn = &g_cf.nodes[j - 1];
                    if (pn->op != OP_ARG || (pn->flags & FLAG_DEAD)) break;
                    if (na >= 8) { over = true; break; }
                    cargs[na++] = pn->in0 != WIRE_NONE ? resolve_copy(pn->in0) : WIRE_NONE;
                    j--;
                }
                if (over) continue;
                /* args were collected in reverse; reverse to call order */
                for (uint32_t a2 = 0, b2 = na ? na - 1 : 0; a2 < b2; a2++, b2--) {
                    uint16_t t = cargs[a2]; cargs[a2] = cargs[b2]; cargs[b2] = t;
                }
                int32_t ebc = -1;
                for (size_t e = 0; e < neq; e++) {
                    if (eqs[e].core == cid && eqs[e].nargs == na && eqs[e].ext_op == (uint8_t)(key_op < 0 ? 0 : key_op) &&
                        !memcmp(eqs[e].args, cargs, na * sizeof(*cargs))) { ebc = eqs[e].bc; break; }
                }
                if (ebc < 0) {
                    if (ncond >= nslots + 8192) continue;
                    if (neq == eqcap) {
                        eqcap = eqcap ? eqcap * 2 : 16;
                        eqs = realloc(eqs, eqcap * sizeof(*eqs));
                        if (!eqs) cf_die(0, "out of memory in flop const propagation");
                    }
                    ebc = (int32_t)(ncond - nslots);
                    eqs[neq].core = cid;
                    eqs[neq].nargs = (uint8_t)na;
                    memcpy(eqs[neq].args, cargs, na * sizeof(*cargs));
                    eqs[neq].bc = ebc;
                    eqs[neq].ext_op = (uint8_t)(key_op < 0 ? 0 : key_op);
                    neq++;
                    ncond++;
                    pure_call_keys[n_pure_call_keys++] = ebc;
                }
                bc_idx[keyw - start] = ebc;
            }
            free(eqs);
        }
        if (n_pure_call_keys) {
            is_pure_key = calloc(ncond > nslots ? ncond - nslots : 1, 1);
            if (!is_pure_key) cf_die(0, "out of memory in flop const propagation");
            for (uint32_t pk = 0; pk < n_pure_call_keys; pk++)
                is_pure_key[pure_call_keys[pk]] = 1;
        }
        if (ncond > nslots && (uint64_t)nbb * ncond <= UINT64_C(100000)) {
            cond_on = true;
            cond_in = malloc((size_t)nbb * ncond);
            cond_out = malloc((size_t)nbb * ncond);
            cond_work = malloc(ncond);
            cond_adj = malloc(ncond);
            if (!cond_in || !cond_out || !cond_work || !cond_adj)
                cf_die(0, "out of memory in flop const propagation");
            memset(cond_in, 3, (size_t)nbb * ncond);
            memset(cond_in, 0, ncond); /* Entry has no known branch outcomes. */
            memset(cond_out, 0, (size_t)nbb * ncond);
        }
    }
    /* Reachable blocks from the entry; unreachable predecessors must not
     * pollute meets (their writes never execute). */
    uint8_t *bb_reach = calloc(nbb, 1);
    if (!bb_reach) cf_die(0, "out of memory in flop const propagation");
    {
        uint32_t *stack = malloc(nbb * sizeof(*stack));
        if (!stack) cf_die(0, "out of memory in flop const propagation");
        uint32_t sp2 = 0;
        stack[sp2++] = 0;
        bb_reach[0] = 1;
        while (sp2) {
            uint32_t b = stack[--sp2];
            for (uint32_t s2 = succ_off[b]; s2 < succ_off[b + 1]; s2++)
                if (succ[s2] != UINT32_MAX && !bb_reach[succ[s2]]) {
                    bb_reach[succ[s2]] = 1;
                    stack[sp2++] = succ[s2];
                }
        }
        free(stack);
    }
    /* Definition-point snapshots for FFLOP_RD wires (see s_rd_snap).
     * Reuse static high-water-mark buffers and clear only [start, end)
     * instead of calloc/memset/free over [0, end) per core. */
    static void *s_snap_buf = NULL, *s_snap_ok_buf = NULL, *s_snap_c_buf = NULL, *s_snap_ep_buf = NULL;
    static size_t s_snap_cap = 0, s_snap_ok_cap = 0, s_snap_c_cap = 0, s_snap_ep_cap = 0;
    s_rd_snap = flop_buf_get(&s_snap_buf, &s_snap_cap, (size_t)end * sizeof(*s_rd_snap), false);
    s_rd_snap_ok = flop_buf_get(&s_snap_ok_buf, &s_snap_ok_cap, (size_t)end, false);
    s_rd_snap_cond = flop_buf_get(&s_snap_c_buf, &s_snap_c_cap, (size_t)end, false);
    s_rd_snap_epoch = flop_buf_get(&s_snap_ep_buf, &s_snap_ep_cap, (size_t)end * sizeof(*s_rd_snap_epoch), false);
    memset(s_rd_snap_ok + start, 0, nnodes);
    memset(s_rd_snap_cond + start, 0, nnodes);
    memset(s_rd_snap_epoch + start, 0, nnodes * sizeof(*s_rd_snap_epoch));
    /* Dead-write precomputation: a FFLOP_WR overwritten later in the
     * same block before any read is dead.  One backward scan per block
     * with stamped slot marks replaces the per-write forward rescan in
     * every transfer. */
    uint8_t *wr_dead = calloc(nnodes, 1);
    int32_t *wr_mark = calloc(nslots, sizeof(*wr_mark));
    if (!wr_dead || !wr_mark) cf_die(0, "out of memory in flop const propagation");
    {
        uint32_t wr_cur = 0;
        for (uint32_t b = 0; b < nbb; b++) {
            uint32_t bs = leaders[b], be = (b + 1 < nbb) ? leaders[b + 1] : end;
            wr_cur++;
            for (uint32_t i = be; i-- > bs;) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
                if (n->op == OP_FFLOP_RD && n->imm >= 0) {
                    int idx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (idx >= 0) wr_mark[idx] = -(int32_t)wr_cur;
                } else if (n->op == OP_FFLOP_WR && n->imm >= 0) {
                    int idx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (idx >= 0) {
                        if (wr_mark[idx] == (int32_t)wr_cur) wr_dead[i - start] = 1;
                        wr_mark[idx] = (int32_t)wr_cur;
                    }
                }
            }
        }
    }
    free(wr_mark);
    /* Fixpoint (worklist): propagate OUT states into successor IN
     * states (meet).  A block is re-transferred only when its IN state
     * changed since its last transfer.  Each IN element descends the
     * lattice at most twice (undef->const->NAC, top->value->unknown),
     * so pops are bounded by nbb*(2*(nslots+ncond)+2)+16; exceeding the
     * cap means non-monotonicity and we bail without rewriting. */
    bool converged = true;
    uint32_t *wl_queue = malloc((size_t)nbb * sizeof(*wl_queue));
    uint8_t *wl_inq = calloc(nbb, 1);
    if (!wl_queue || !wl_inq) cf_die(0, "out of memory in flop const propagation");
    uint32_t wl_head = 0, wl_tail = 0;
    for (uint32_t b = 0; b < nbb; b++)
        if (bb_reach[b]) {
            wl_inq[b] = 1;
            wl_queue[wl_tail++ % nbb] = b;
        }
    /* Sparse meets: per-block bitsets of IN slots/keys changed since
     * the block's last transfer, plus sets touched by the current
     * transfer.  Only those can have a different OUT than last time.
     * Entry block seeds are the initial changed set (cond: full row,
     * since entry cond_in is all-zero against top in successors). */
    uint32_t words_f = (nslots + 63) / 64, words_c = (ncond + 63) / 64;
    uint64_t *in_chg_f = calloc((size_t)nbb * words_f, sizeof(uint64_t));
    uint64_t *in_chg_c = cond_on ? calloc((size_t)nbb * words_c, sizeof(uint64_t)) : NULL;
    uint64_t *touch_f = calloc(words_f, sizeof(uint64_t));
    uint64_t *touch_c = cond_on ? calloc(words_c, sizeof(uint64_t)) : NULL;
    uint64_t *eff_f = malloc(words_f * sizeof(uint64_t));
    uint64_t *eff_c = cond_on ? malloc(words_c * sizeof(uint64_t)) : NULL;
    uint64_t *edge_touch = cond_on ? malloc(words_c * sizeof(uint64_t)) : NULL;
    if (!in_chg_f || !touch_f || !eff_f ||
        (cond_on && (!in_chg_c || !touch_c || !eff_c || !edge_touch)))
        cf_die(0, "out of memory in flop const propagation");
    if (bb_reach[0]) {
        for (uint32_t k = 0; k < nslots; k++)
            if (in_state[k].st != 0)
                in_chg_f[k >> 6] |= UINT64_C(1) << (k & 63);
        if (cond_on) memset(in_chg_c, 0xFF, words_c * sizeof(uint64_t));
    }
    uint64_t wl_cap = (uint64_t)nbb * (2 * ((uint64_t)nslots + (cond_on ? ncond : 0)) + 2) + 16;
    uint64_t wl_pops = 0;
    s_rd_epoch_on = true;
    s_rd_epoch_cur = 0;
    while (wl_head != wl_tail) {
        uint32_t b = wl_queue[wl_head++ % nbb];
        wl_inq[b] = 0;
        if (++wl_pops > wl_cap) { converged = false; break; }
        s_rd_epoch_cur++;
        {
            uint32_t bs = leaders[b], be = (b + 1 < nbb) ? leaders[b + 1] : end;
            /* Lazy copy-on-write: out/cout alias the IN rows until the
             * first write in this block materializes the copy.  Reads
             * before that see identical values through either pointer;
             * blocks without writes (the majority in large cores) skip
             * the per-transfer memcpy entirely. */
            FlopVal *in_row = in_state + (size_t)b * nslots;
            FlopVal *out_row = out_state + (size_t)b * nslots;
            FlopVal *out = in_row;
            bool out_copied = false;
            uint8_t *cond_in_row = cond_on ? cond_in + (size_t)b * ncond : NULL;
            uint8_t *cout_row = cond_on ? cond_out + (size_t)b * ncond : NULL;
            uint8_t *cout = cond_in_row;
            bool cout_copied = false;
            flop_transfer_begin(bs);
            memset(touch_f, 0, words_f * sizeof(uint64_t));
            if (cond_on) {
                memset(touch_c, 0, words_c * sizeof(uint64_t));
                s_cond_touch_words = touch_c;
            }
            const Node *bn2 = NULL;
            uint32_t taken_bb = UINT32_MAX;
            for (uint32_t i = bs; i < be; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_FFLOP_RD && n->imm >= 0) {
                    int ridx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (ridx >= 0) {
                        s_rd_snap[i] = out[ridx];
                        s_rd_snap_ok[i] = 1;
                        s_rd_snap_epoch[i] = s_rd_epoch_cur;
                        if (cond_on) s_rd_snap_cond[i] = cout[ridx] == 3 ? 0 : cout[ridx];
                    }
                }
                /* A tracked wire's condition is only valid between its
                 * definition and the branch that reads it in execution
                 * order.  Reset at every redefinition (loads, ALU ops);
                 * FFLOP_RD wires take the slot's condition instead. */
                if (cond_on && n_pure_call_keys && ir_node_may_write_mem(n, start, end))
                    for (uint32_t pk = 0; pk < n_pure_call_keys; pk++) {
                        if (!cout_copied) {
                            memcpy(cout_row, cond_in_row, ncond);
                            cout = cout_row;
                            cout_copied = true;
                        }
                        cout[nslots + (uint32_t)pure_call_keys[pk]] = 0;
                        cond_touch_mark(nslots + (uint32_t)pure_call_keys[pk]);
                    }
                if (cond_on && n->op != OP_FFLOP_RD && bc_idx[i - start] >= 0 &&
                    !(is_pure_key && bc_idx[i - start] < (int32_t)(ncond - nslots) &&
                      is_pure_key[bc_idx[i - start]])) {
                    if (!cout_copied) {
                        memcpy(cout_row, cond_in_row, ncond);
                        cout = cout_row;
                        cout_copied = true;
                    }
                    cout[nslots + (uint32_t)bc_idx[i - start]] = 0;
                    cond_touch_mark(nslots + (uint32_t)bc_idx[i - start]);
                }
                if (n->op != OP_FFLOP_WR || n->imm < 0) continue;
                if (wr_dead[i - start]) continue;
                int idx = flop_slot_index(s_flop_slots, nslots, n->imm);
                if (idx >= 0) {
                    /* A write of a not-yet-known value is NAC, not undef:
                     * undef is only the lattice top at block entry. */
                    FlopVal nv = flop_wire_value(n->in0, out, s_flop_slots, nslots);
                    if (nv.st == 0) nv.st = 2;
                    if (!out_copied) {
                        memcpy(out_row, in_row, nslots * sizeof(*out_row));
                        out = out_row;
                        out_copied = true;
                    }
                    out[idx] = nv;
                    touch_f[idx >> 6] |= UINT64_C(1) << (idx & 63);
                    slot_wire[idx] = n->in0 != WIRE_NONE ? resolve_copy(n->in0) : WIRE_NONE;
                    s_slotwire_epoch[idx] = s_transfer_epoch;
                    if (cond_on) {
                        uint8_t nc = cond_of_wire(n->in0, cout, s_flop_slots, nslots, bc_idx, start, end, 0);
                        if (!cout_copied) {
                            memcpy(cout_row, cond_in_row, ncond);
                            cout = cout_row;
                            cout_copied = true;
                        }
                        cout[idx] = nc;
                        cond_touch_mark((uint32_t)idx);
                    }
                    s_flop_slots[idx].since = i + 1;
                    s_since_epoch[idx] = s_transfer_epoch;
                }
            }
            if (cond_on) {
                for (uint32_t i = be; i-- > bs;) {
                    const Node *cand = &g_cf.nodes[i];
                    if ((cand->flags & FLAG_DEAD) || cand->op == OP_NOP) continue;
                    bn2 = cand;
                    break;
                }
                if (bn2 && (bn2->op == OP_BRZ || bn2->op == OP_BRNZ) &&
                    (uint32_t)bn2->imm < MAX_LABELS) {
                    uint32_t pos = s_opt_lbl_pos[bn2->imm];
                    if (pos >= start && pos < end) taken_bb = bb_of[pos - start];
                }
            }
            /* Effective changed set: IN changes since last transfer plus
             * slots/keys touched by this one.  Consume the IN row now so
             * self-loop meets below can set fresh bits. */
            s_cond_touch_words = NULL;
            for (uint32_t wi = 0; wi < words_f; wi++) {
                eff_f[wi] = in_chg_f[(size_t)b * words_f + wi] | touch_f[wi];
                in_chg_f[(size_t)b * words_f + wi] = 0;
            }
            if (cond_on)
                for (uint32_t wi = 0; wi < words_c; wi++) {
                    eff_c[wi] = in_chg_c[(size_t)b * words_c + wi] | touch_c[wi];
                    in_chg_c[(size_t)b * words_c + wi] = 0;
                }
            for (uint32_t s2 = succ_off[b]; s2 < succ_off[b + 1]; s2++) {
                if (succ[s2] == UINT32_MAX) continue;
                FlopVal *sin = in_state + (size_t)succ[s2] * nslots;
                for (uint32_t wi = 0; wi < words_f; wi++) {
                    uint64_t word = eff_f[wi];
                    while (word) {
                        uint32_t k = wi * 64 + (uint32_t)__builtin_ctzll(word);
                        word &= word - 1;
                        if (k >= nslots) continue;
                        FlopVal meet;
                        if (sin[k].st == 0) meet = out[k];
                        else if (out[k].st == 0) meet = sin[k];
                        else if (sin[k].st == 2 || out[k].st == 2) { meet.st = 2; meet.v = 0; }
                        else if (sin[k].v == out[k].v) meet = out[k];
                        else { meet.st = 2; meet.v = 0; }
                        if (meet.st != sin[k].st || (meet.st == 1 && meet.v != sin[k].v)) {
                            sin[k] = meet;
                            in_chg_f[(size_t)succ[s2] * words_f + (k >> 6)] |= UINT64_C(1) << (k & 63);
                            if (!wl_inq[succ[s2]]) {
                                wl_inq[succ[s2]] = 1;
                                wl_queue[wl_tail++ % nbb] = succ[s2];
                            }
                        }
                    }
                }
                if (cond_on) {
                    memcpy(cond_adj, cout, ncond);
                    memset(edge_touch, 0, words_c * sizeof(uint64_t));
                    s_cond_touch_words = edge_touch;
                    if (bn2 && taken_bb != UINT32_MAX && taken_bb != b + 1) {
                        if (succ[s2] == taken_bb)
                            cond_set_edge(bn2->in0, cond_adj, s_flop_slots, nslots, bc_idx, start, end, bn2->op == OP_BRZ, 0, slot_wire);
                        else if (succ[s2] == b + 1)
                            cond_set_edge(bn2->in0, cond_adj, s_flop_slots, nslots, bc_idx, start, end, bn2->op == OP_BRNZ, 0, slot_wire);
                    }
                    s_cond_touch_words = NULL;
                    uint8_t *cin = cond_in + (size_t)succ[s2] * ncond;
                    for (uint32_t wi = 0; wi < words_c; wi++) {
                        uint64_t word = eff_c[wi] | edge_touch[wi];
                        while (word) {
                            uint32_t k = wi * 64 + (uint32_t)__builtin_ctzll(word);
                            word &= word - 1;
                            if (k >= ncond) continue;
                            uint8_t adj = cond_adj[k];
                            uint8_t cur = cin[k];
                            uint8_t meet = cur == 3 ? adj : adj == 3 ? cur : (cur == adj ? cur : 0);
                            if (meet != cur) {
                                cin[k] = meet;
                                in_chg_c[(size_t)succ[s2] * words_c + (k >> 6)] |= UINT64_C(1) << (k & 63);
                                if (!wl_inq[succ[s2]]) {
                                    wl_inq[succ[s2]] = 1;
                                    wl_queue[wl_tail++ % nbb] = succ[s2];
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    s_rd_epoch_on = false;
    if (converged && succ_complete) {
        memset(s_rd_snap_ok + start, 0, nnodes);
        for (uint32_t b = 0; b < nbb; b++) {
            if (!bb_reach[b]) continue;
            uint32_t bs = leaders[b], be = (b + 1 < nbb) ? leaders[b + 1] : end;
            memcpy(work, in_state + (size_t)b * nslots, nslots * sizeof(*work));
            flop_transfer_begin(bs);
            if (cond_on) {
                memcpy(cond_work, cond_in + (size_t)b * ncond, ncond);
                for (uint32_t k = 0; k < ncond; k++)
                    if (cond_work[k] == 3) cond_work[k] = 0;
            }
            for (uint32_t i = bs; i < be; i++) {
                Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_FFLOP_RD && n->imm >= 0) {
                    int ridx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (ridx >= 0) {
                        s_rd_snap[i] = work[ridx];
                        s_rd_snap_ok[i] = 1;
                        if (cond_on) s_rd_snap_cond[i] = cond_work[ridx] == 3 ? 0 : cond_work[ridx];
                    }
                }
                if (cond_on && n_pure_call_keys && ir_node_may_write_mem(n, start, end))
                    for (uint32_t pk = 0; pk < n_pure_call_keys; pk++)
                        cond_work[nslots + (uint32_t)pure_call_keys[pk]] = 0;
                if (cond_on && n->op != OP_FFLOP_RD && bc_idx[i - start] >= 0 &&
                    !(is_pure_key && bc_idx[i - start] < (int32_t)(ncond - nslots) &&
                      is_pure_key[bc_idx[i - start]]))
                    cond_work[nslots + (uint32_t)bc_idx[i - start]] = 0;
                if (cond_on && (n->op == OP_BRZ || n->op == OP_BRNZ)) {
                    uint8_t c = cond_of_wire(n->in0, cond_work, s_flop_slots, nslots, bc_idx, start, end, 0);
                    if (c == 1 || c == 2) {
                        bool taken = (n->op == OP_BRZ) ? (c == 1) : (c == 2);
                        if (taken) {
                            n->op = OP_JMP;
                            n->in0 = n->in1 = n->in2 = WIRE_NONE;
                        } else {
                            n->op = OP_NOP;
                            n->flags |= FLAG_DEAD;
                            n->in0 = n->in1 = n->in2 = WIRE_NONE;
                        }
                        g_cf.stat_const_fold++;
                        continue;
                    }
                }
                if (n->op == OP_FFLOP_RD && n->imm >= 0) {
                    int idx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (idx >= 0 && work[idx].st == 1) {
                        n->op = OP_CONST;
                        n->flags = FLAG_PURE | (work[idx].v >= 0 ? FLAG_NONNEG : 0);
                        n->in0 = n->in1 = n->in2 = WIRE_NONE;
                        n->imm = (int32_t)cf_add_const(work[idx].v);
                        g_cf.stat_const_fold++;
                    }
                } else if (n->op == OP_FFLOP_WR && n->imm >= 0) {
                    if (wr_dead[i - start]) continue;
                    int idx = flop_slot_index(s_flop_slots, nslots, n->imm);
                    if (idx >= 0) {
                        work[idx] = flop_wire_value(n->in0, work, s_flop_slots, nslots);
                        if (work[idx].st == 0) work[idx].st = 2;
                        if (cond_on)
                            cond_work[idx] = cond_of_wire(n->in0, cond_work, s_flop_slots, nslots, bc_idx, start, end, 0);
                        s_flop_slots[idx].since = i + 1;
                    }
                }
            }
        }
    }
    if (flop_t0) {
        int64_t el = cf_now_ns() - flop_t0;
        if (el > 2000000)
            fprintf(stderr, "[flop] core=%d %s nodes=%u nbb=%u nslots=%u ncond=%u pops=%llu %.2f ms\n",
                    (int)(core - g_cf.cores), core->origin ? core->origin : "?",
                    end - start, nbb, nslots, ncond, (unsigned long long)wl_pops,
                    (double)el / 1e6);
    }
    free(is_leader); free(bb_of); free(leaders); free(succ_off);
    free(succ); free(in_state); free(out_state); free(work); free(bb_reach);
    free(cond_in); free(cond_out); free(cond_work); free(cond_adj); free(bc_idx); free(slot_wire);
    free(pure_call_keys);
    free(is_pure_key);
    s_rd_snap = NULL; s_rd_snap_ok = NULL; s_rd_snap_cond = NULL; s_rd_snap_epoch = NULL;
    free(wl_queue); free(wl_inq); free(wr_dead);
    free(in_chg_f); free(in_chg_c); free(touch_f); free(touch_c);
    free(eff_f); free(eff_c); free(edge_touch);
    s_cond_touch_words = NULL;
    s_flop_slot_map = NULL; s_flop_slot_map_n = 0;
}

static void pass_fold_pure_consts(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    /* Two rounds: branch folding can make a predecessor block dead, which
     * changes flop meets on the next round (and vice versa).  Skip the
     * second when the first changed nothing (common case). */
    for (int round = 0; round < 2; round++) {
    bool br_folded = false;
    fold_flop_consts(core);
    for (int iter = 0; iter < 2; iter++) {
        bool changed = false;
        for (uint32_t i = start; i < end; i++) {
            Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint8_t op = n->op;
            switch (op) {
            case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
            case OP_ADD: case OP_SUB: case OP_MUL:
            case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD:
            case OP_AND: case OP_OR: case OP_XOR:
            case OP_SHL: case OP_ASR: case OP_LSR:
            case OP_CMP: case OP_CMP_IMM: case OP_AND_IMM:
            case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
            case OP_SXTB: case OP_SXTH: case OP_SXTW:
            case OP_UXTB: case OP_UXTH: case OP_UXTW:
                break;
            default:
                continue;
            }
            int64_t c0 = 0, c1 = 0;
            bool k0 = n->in0 != WIRE_NONE && fold_const_value(n->in0, &c0);
            bool k1 = n->in1 != WIRE_NONE && fold_const_value(n->in1, &c1);
            /* Branches on constants become unconditional jumps or nops. */
            if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP || op == OP_BR_CMP_IMM) {
                bool cond;
                if (op == OP_BR_CMP_IMM) {
                    if (!k0) continue;
                    /* imm is the destination label, next is the comparand. */
                    cond = fold_eval_cc(n->aux, c0, n->next);
                } else if (op == OP_BR_CMP) {
                    if (!k0 || !k1) continue;
                    cond = fold_eval_cc(n->aux, c0, c1);
                } else {
                    if (!k0) continue;
                    cond = (op == OP_BRNZ) ? (c0 != 0) : (c0 == 0);
                }
                if (cond) {
                    n->op = OP_JMP;
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                } else {
                    n->op = OP_NOP;
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                    n->flags |= FLAG_DEAD;
                }
                br_folded = true;
                changed = true;
                continue;
            }
            if (k0 && k1) {
                int64_t r = 0;
                bool ok = true;
                switch (op) {
                case OP_ADD: r = c0 + c1; break;
                case OP_SUB: r = c0 - c1; break;
                case OP_MUL: r = c0 * c1; break;
                case OP_SDIV: if (!c1 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 / c1; break;
                case OP_SMOD: if (!c1 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 % c1; break;
                case OP_UDIV: if (!c1) ok = false; else r = (int64_t)((uint64_t)c0 / (uint64_t)c1); break;
                case OP_UMOD: if (!c1) ok = false; else r = (int64_t)((uint64_t)c0 % (uint64_t)c1); break;
                case OP_AND: r = c0 & c1; break;
                case OP_OR:  r = c0 | c1; break;
                case OP_XOR: r = c0 ^ c1; break;
                case OP_SHL: r = (int64_t)((uint64_t)c0 << (c1 & 63)); break;
                case OP_ASR: r = c0 >> (c1 & 63); break;
                case OP_LSR: r = (int64_t)((uint64_t)c0 >> (c1 & 63)); break;
                case OP_CMP: r = fold_eval_cc(n->aux, c0, c1); break;
                default: ok = false; break;
                }
                if (ok) {
                    n->op = OP_CONST;
                    n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                    n->imm = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    changed = true;
                    continue;
                }
            }
            /* One-constant identities (x & 0, x | 0, x + 0, x * 1, x << 0):
             * these arise from configuration macros that expand to 0
             * (e.g. IOMAP_F_BUFFER_HEAD without CONFIG_BUFFER_HEAD) and
             * guard otherwise-unreachable calls. */
            if (k0 != k1) {
                int64_t c = k0 ? c0 : c1;
                uint16_t other = k0 ? n->in1 : n->in0;
                bool to_const = false;
                int64_t cr = 0;
                bool to_copy = false;
                switch (op) {
                case OP_AND: if (c == 0) { to_const = true; cr = 0; } else if (c == -1) to_copy = true; break;
                case OP_OR:  if (c == 0) to_copy = true; else if (c == -1) { to_const = true; cr = -1; } break;
                case OP_XOR: if (c == 0) to_copy = true; break;
                case OP_ADD: if (c == 0) to_copy = true; break;
                case OP_SUB: if (k1 && c == 0) to_copy = true; break;
                case OP_MUL: if (c == 0) { to_const = true; cr = 0; } else if (c == 1) to_copy = true; break;
                case OP_SHL: case OP_LSR: case OP_ASR:
                    if (k1 && c == 0) to_copy = true;
                    break;
                default: break;
                }
                if (to_const) {
                    n->op = OP_CONST;
                    n->flags = FLAG_PURE | (cr >= 0 ? FLAG_NONNEG : 0);
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                    n->imm = (int32_t)cf_add_const(cr);
                    g_cf.stat_const_fold++;
                    changed = true;
                    continue;
                }
                if (to_copy) {
                    n->op = OP_COPY;
                    n->in0 = other;
                    n->in1 = n->in2 = WIRE_NONE;
                    g_cf.stat_const_fold++;
                    changed = true;
                    continue;
                }
            }
            if (op == OP_AND_IMM && n->imm >= 0 && (uint32_t)n->imm < g_cf.const_count &&
                g_cf.consts[n->imm] == 0) {
                n->op = OP_CONST;
                n->flags = FLAG_PURE | FLAG_NONNEG;
                n->in0 = n->in1 = n->in2 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(0);
                g_cf.stat_const_fold++;
                changed = true;
                continue;
            }
            if (k0 && op == OP_CMP_IMM) {
                int64_t r = fold_eval_cc(n->aux, c0, n->imm);
                n->op = OP_CONST;
                n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                n->in0 = n->in1 = n->in2 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(r);
                g_cf.stat_const_fold++;
                changed = true;
                continue;
            }
            if (k0) {
                int64_t r = 0;
                bool ok = true;
                switch (op) {
                case OP_NEG:  r = (int64_t)(0 - (uint64_t)c0); break;
                case OP_BITNOT: r = ~c0; break;
                case OP_LNOT: r = (c0 == 0); break;
                case OP_ABS:  r = c0 < 0 ? -c0 : c0; break;
                case OP_SXTB: r = (int64_t)(int8_t)c0; break;
                case OP_SXTH: r = (int64_t)(int16_t)c0; break;
                case OP_SXTW: r = (int64_t)(int32_t)c0; break;
                case OP_UXTB: r = (uint8_t)c0; break;
                case OP_UXTH: r = (uint16_t)c0; break;
                case OP_UXTW: r = (uint32_t)c0; break;
                default: ok = false; break;
                }
                if (ok) {
                    n->op = OP_CONST;
                    n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                    n->imm = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    changed = true;
                }
            }
        }
        if (!changed) break;
    }
    if (!br_folded) break;
    }
}

/* Reachability pruning for cores the CFG peephole refuses to touch
 * (address-taken labels): blocks not reachable from the entry — with
 * address-taken label blocks as extra roots, since they may be entered
 * indirectly — are dead, including their side-effect nodes (backward
 * DCE alone would keep a trap call in a dead arm as a root).  Bails out
 * entirely on indirect jumps, whose targets are not statically known. */
static CF_SCRATCH(uint32_t, s_unreach_stack, MAX_NODES);
static uint8_t s_unreach_seen[MAX_NODES];

static void pass_prune_unreachable(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op == OP_JMP_IND) return;   /* targets unknowable: keep all */
        if (n->op == OP_LABEL && (uint32_t)n->imm < MAX_LABELS)
            s_opt_lbl_pos[n->imm] = i;
    }
    memset(s_unreach_seen + start, 0, (end - start) * sizeof(*s_unreach_seen));
    uint32_t sp = 0;
    s_unreach_stack[sp++] = start;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_LABEL_ADDR) continue;
        if ((uint32_t)n->imm < MAX_LABELS) {
            uint32_t pos = s_opt_lbl_pos[n->imm];
            if (pos >= start && pos < end) s_unreach_stack[sp++] = pos;
        }
    }
    /* Asm-goto / asm label references live only in asm-section chunk
     * relocs (no IR branch node points at them), so their blocks look
     * unreachable from the entry even though the emitted asm jumps to
     * them.  The traversal below treats OP_ASM_SECTION_DATA as a branch
     * edge to those labels (only when the asm statement itself is
     * reached, so const-folded dead arms containing asm-gotos stay
     * dead), or the arm they name (e.g. _static_cpu_has's t_no) is
     * pruned away entirely. */
    while (sp) {
        uint32_t i = s_unreach_stack[--sp];
        if (i >= end || s_unreach_seen[i]) continue;
        s_unreach_seen[i] = 1;
        const Node *n = &g_cf.nodes[i];
        uint8_t op = n->op;
        if (n->flags & FLAG_DEAD) {
            if (i + 1 < end) s_unreach_stack[sp++] = i + 1;
            continue;
        }
        switch (op) {
        case OP_ASM_SECTION_DATA: {
            if (i + 1 < end) s_unreach_stack[sp++] = i + 1;
            if (n->imm >= 0 && (uint32_t)n->imm < g_cf.asmsec_chunk_count) {
                const CfAsmSecChunk *ch = &g_cf.asmsec_chunks[n->imm];
                for (uint32_t ri = 0; ri < ch->nreloc; ri++) {
                    const CfAsmSecReloc *r = &g_cf.asmsec_relocs[ch->reloc_start + ri];
                    if (r->sym_kind != CF_ASMSEC_SYM_IRLABEL) continue;
                    if (r->sym_id >= MAX_LABELS) continue;
                    uint32_t pos = s_opt_lbl_pos[r->sym_id];
                    if (pos >= start && pos < end) s_unreach_stack[sp++] = pos;
                }
            }
            continue;
        }
        case OP_JMP:
            break;
        case OP_RET: case OP_CORE_TAIL:
            continue;
        case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
            if (i + 1 < end) s_unreach_stack[sp++] = i + 1;
            break;
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            if (tid < MAX_SWITCH_TABLES) {
                uint32_t targets[2 + 256];
                uint32_t nt = 0;
                targets[nt++] = g_cf.switch_tables[tid].default_lbl;
                for (uint32_t k = 0; k < g_cf.switch_tables[tid].count && nt < sizeof(targets) / sizeof(*targets); k++)
                    targets[nt++] = g_cf.switch_labels[g_cf.switch_tables[tid].entry_offset + k];
                for (uint32_t k = 0; k < nt; k++)
                    if (targets[k] < MAX_LABELS) {
                        uint32_t pos = s_opt_lbl_pos[targets[k]];
                        if (pos >= start && pos < end) s_unreach_stack[sp++] = pos;
                    }
            }
            continue;
        }
        default:
            if (i + 1 < end) s_unreach_stack[sp++] = i + 1;
            continue;
        }
        if ((uint32_t)n->imm < MAX_LABELS) {
            uint32_t pos = s_opt_lbl_pos[n->imm];
            if (pos >= start && pos < end) s_unreach_stack[sp++] = pos;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (!s_unreach_seen[i] && !(n->flags & FLAG_DEAD)) {
            n->op = OP_NOP;
            n->in0 = n->in1 = n->in2 = WIRE_NONE;
            n->flags |= FLAG_DEAD;
        }
    }
}

static bool is_opt_branch(uint8_t op);
static void pass_dce(uint32_t start, uint32_t end) {
    /* Local dead-store elimination for Flip-Flop slots: within a single basic
     * block, an OP_FFLOP_WR(s) overwritten by a later OP_FFLOP_WR(s) with no
     * intervening OP_FFLOP_RD(s) is unconditionally dead.
     * Use generation counters instead of clearing MAX_LOCALS (16384) entries
     * on every label/branch/call and every pass_dce() entry. */
    static uint32_t last_wr[MAX_LOCALS];
    static uint32_t last_wr_gen[MAX_LOCALS];
    static uint32_t wr_gen = 0;
    if (++wr_gen == 0u) {
        memset(last_wr_gen, 0, sizeof(last_wr_gen));
        wr_gen = 1u;
    }
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        if (op == OP_LABEL || is_opt_branch(op) || op == OP_JMP_IND ||
            op == OP_RET || op == OP_CORE_TAIL ||
            op == OP_CORE_CALL || op == OP_EXTERN_CALL || op == OP_CALL_IND) {
            if (++wr_gen == 0u) {
                memset(last_wr_gen, 0, sizeof(last_wr_gen));
                wr_gen = 1u;
            }
            continue;
        }
        if (op == OP_FFLOP_RD && n->imm >= 0 && n->imm < MAX_LOCALS) {
            last_wr_gen[n->imm] = 0u;
        } else if (op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS) {
            if (last_wr_gen[n->imm] == wr_gen) {
                Node *pn = &g_cf.nodes[last_wr[n->imm]];
                pn->op = OP_NOP;
                pn->in0 = pn->in1 = pn->in2 = WIRE_NONE;
                pn->flags |= FLAG_DEAD;
            }
            last_wr_gen[n->imm] = wr_gen;
            last_wr[n->imm] = i;
        }
    }

    /* Exact fixed-point DCE including dead Flip-Flop store elimination:
     * OP_FFLOP_WR(slot) is only live if at least one live OP_FFLOP_RD(slot) exists! */
    static uint32_t s_dce_live_gen[MAX_LOCALS];
    static uint32_t s_dce_wr_gen[MAX_LOCALS];
    static uint32_t s_dce_gen = 0;
    if (++s_dce_gen == 0u) {
        memset(s_dce_live_gen, 0, sizeof(s_dce_live_gen));
        memset(s_dce_wr_gen, 0, sizeof(s_dce_wr_gen));
        s_dce_gen = 1u;
    }

    uint32_t sp = 0;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        n->flags &= (uint8_t)~(FLAG_LIVE | FLAG_DEAD);
        s_dce_wr_next[i] = WIRE_NONE;
        if (n->op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS) {
            uint32_t head = (s_dce_wr_gen[n->imm] == s_dce_gen) ? s_dce_wr_head[n->imm] : WIRE_NONE;
            s_dce_wr_next[i] = head;
            s_dce_wr_head[n->imm] = i;
            s_dce_wr_gen[n->imm] = s_dce_gen;
        }
        bool result_read = n->op == OP_MEM_LD && (n->aux & MEM_AUX_RESULT) &&
                           !(n->aux & MEM_AUX_VOLATILE);
        if (is_side_effect_root(n->op) || (cf_mem_is_volatile(n) && !result_read)) {
            n->flags |= FLAG_LIVE;
            s_dce_stack[sp++] = i;
        }
    }

    while (sp > 0) {
        uint32_t i = s_dce_stack[--sp];
        Node *n = &g_cf.nodes[i];

        if (n->op == OP_FFLOP_RD && n->imm >= 0 && n->imm < MAX_LOCALS &&
            s_dce_live_gen[n->imm] != s_dce_gen) {
            s_dce_live_gen[n->imm] = s_dce_gen;
            if (s_dce_wr_gen[n->imm] == s_dce_gen) {
                for (uint32_t w = s_dce_wr_head[n->imm]; w != WIRE_NONE; w = s_dce_wr_next[w]) {
                    if (!(g_cf.nodes[w].flags & FLAG_LIVE)) {
                        g_cf.nodes[w].flags |= FLAG_LIVE;
                        s_dce_stack[sp++] = w;
                    }
                }
            }
        }
        if (n->in0 != WIRE_NONE && !(g_cf.nodes[n->in0].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in0].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in0;
        }
        if (n->in1 != WIRE_NONE && !(g_cf.nodes[n->in1].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in1].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in1;
        }
        if (n->in2 != WIRE_NONE && !(g_cf.nodes[n->in2].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in2].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in2;
        }
    }

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_LIVE)) n->flags |= FLAG_DEAD;
    }
}

#include "opt_inline.inc"
#include "opt_ifconv.inc"
#include "opt_licm.inc"
#include "opt_unroll.inc"
#include "opt_copyvec.inc"
#include "opt_sroa.inc"
#include "opt_demand.inc"

static void pass_sibling_tail_calls(IPCore *core, uint32_t cid) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP))) {
        return;
    }
    if (core->local_mem_bytes != 0 || core->dynamic_stack || core->uses_va_start ||
        core->label_addresses || cf_core_has_quad_abi(core)) {
        return;
    }
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return;

    uint32_t pending_args[MAX_CALL_ARGS];
    uint32_t n_pending = 0;
    bool changed = false;
    bool caller_void = (core->ret_type.base == TY_VOID && core->ret_type.ptr_depth == 0);
    bool caller_fp   = ty_is_float(core->ret_type);
    bool caller_f32  = ty_is_f32(core->ret_type);
    uint32_t caller_sz = caller_void ? 0u : cf_type_size(core->ret_type);
    bool caller_uns  = caller_void ? false : ty_is_unsigned(core->ret_type);
    uint32_t max_int_reg = (g_cf.target_arch == ARCH_X64) ? 6u : 8u;

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        uint8_t op = n->op;
        if (op == OP_LABEL || op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || is_opt_branch(op)) {
            n_pending = 0;
            continue;
        }
        if (op == OP_ARG) {
            if (n_pending < MAX_CALL_ARGS) pending_args[n_pending++] = i;
            continue;
        }
        if (op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_CORE_TAIL) {
            n_pending = 0;
            continue;
        }
        if (op != OP_CORE_CALL) continue;

        uint32_t cur_pending = n_pending;
        n_pending = 0;

        uint32_t callee_id = (uint32_t)n->imm;
        if (callee_id == cid || callee_id >= g_cf.core_count) continue;
        const IPCore *callee = &g_cf.cores[callee_id];
        if (!callee->is_defined || callee->is_variadic ||
            cf_preemptible_function(callee) || cf_core_has_quad_abi(callee)) {
            continue;
        }
        if (n->in2 != WIRE_NONE || n->next != 0) continue;

        bool callee_void = (callee->ret_type.base == TY_VOID && callee->ret_type.ptr_depth == 0);
        if (caller_void != callee_void) continue;
        if (!caller_void) {
            if (caller_fp != ty_is_float(callee->ret_type) ||
                caller_f32 != ty_is_f32(callee->ret_type) ||
                caller_sz != cf_type_size(callee->ret_type) ||
                caller_uns != ty_is_unsigned(callee->ret_type)) {
                continue;
            }
        }

        uint32_t ret_idx = i + 1u;
        while (ret_idx < end &&
               ((g_cf.nodes[ret_idx].flags & FLAG_DEAD) || g_cf.nodes[ret_idx].op == OP_NOP)) {
            ret_idx++;
        }
        if (ret_idx >= end || g_cf.nodes[ret_idx].op != OP_RET) continue;
        Node *rn = &g_cf.nodes[ret_idx];
        if (caller_void) {
            if (rn->in0 != WIRE_NONE) continue;
        } else {
            if (rn->in0 != (uint16_t)i) continue;
        }

        if (cur_pending != (uint32_t)n->aux) continue;
        bool regs_ok = true;
        if (cf_target_windows()) {
            /* Win64 has four positional argument slots total; arguments past
             * those live in the caller's outgoing stack area, which tail-call
             * epilogue restoration discards. */
            if (cur_pending > 4u) regs_ok = false;
            for (uint32_t a = 0; regs_ok && a < cur_pending; a++) {
                const Node *an = &g_cf.nodes[pending_args[a]];
                if (an->next != 0xFFFFu || (an->aux & ARG_QUAD)) regs_ok = false;
            }
        } else {
            for (uint32_t a = 0; a < cur_pending; a++) {
                const Node *an = &g_cf.nodes[pending_args[a]];
                if (an->next != 0xFFFFu || (an->aux & ARG_QUAD)) { regs_ok = false; break; }
                uint32_t limit = (an->flags & FLAG_FLOAT) ? 8u : max_int_reg;
                if ((uint32_t)an->aux >= limit) { regs_ok = false; break; }
            }
        }
        if (!regs_ok) continue;

        n->op = OP_CORE_TAIL;
        rn->in0 = WIRE_NONE;
        rn->flags |= FLAG_DEAD;
        changed = true;
    }

    if (changed) {
        uint8_t calls = 0;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL ||
                n->op == OP_CALL_IND || n->op == OP_TLS_ADDR) {
                calls = 1;
                break;
            }
        }
        core->has_calls = calls;
    }
}

static bool cf_opt_skip_pass(const char *list, const char *name) {
    /* -Os keeps code size small: skip transforms that trade code size for
     * speed and are not needed for semantics. */
    if (g_cf.opt_size && name &&
        (!strcmp(name, "inline") || !strcmp(name, "if_convert") ||
         !strcmp(name, "loop_peel") || !strcmp(name, "loop_unroll") ||
         !strcmp(name, "copy_vectorize")))
        return true;
    if (!list || !*list || !name || !*list) return false;
    size_t nl = strlen(name);
    for (const char *p = list; *p; ) {
        const char *q = strchr(p, ',');
        size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n == nl && !strncmp(p, name, n)) return true;
        p = q ? q + 1 : p + strlen(p);
    }
    return false;
}

/* Pair two adjacent in-place double updates with the same scalar operand.
 * The two loads and arithmetic results must be private to these stores.
 * Restrict the intervening instructions to constants and register reads:
 * moving the second load ahead of an aliasing store would be observable. */
static bool pair_f64_updates(uint32_t first, uint32_t end, uint32_t *last, uint16_t *splat) {
    uint16_t w[6];
    int count = 0;
    for (uint32_t j = first; j < end && count < 6; j++) {
        const Node *n = &g_cf.nodes[j];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP || n->op == OP_CONST ||
            n->op == OP_FFLOP_RD) continue;
        if (count % 3 == 1) {
            if ((n->op != OP_FADD && n->op != OP_FSUB && n->op != OP_FMUL) ||
                (n->flags & FLAG_F32) || s_dsp_uses[j] != 1) return false;
        } else {
            bool load = count % 3 == 0;
            if (n->op != (load ? OP_MEM_LD : OP_MEM_ST) || n->in1 != WIRE_NONE ||
                MEM_AUX_KIND(n->aux) != MEM_F64 || cf_mem_is_volatile(n) ||
                (load && s_dsp_uses[j] != 1)) return false;
            if (n->in0 != g_cf.nodes[first].in0 ||
                (int64_t)n->imm != (int64_t)g_cf.nodes[first].imm + (count >= 3 ? 8 : 0))
                return false;
        }
        w[count++] = (uint16_t)j;
    }
    if (count != 6) return false;
    Node *x = &g_cf.nodes[w[1]], *y = &g_cf.nodes[w[4]];
    if (x->op != y->op || g_cf.nodes[w[2]].in2 != w[1] || g_cf.nodes[w[5]].in2 != w[4])
        return false;
    bool left = x->in0 == w[0] && y->in0 == w[3] && x->in1 == y->in1;
    bool right = x->in1 == w[0] && y->in1 == w[3] && x->in0 == y->in0;
    if (!left && !right) return false;

    uint16_t scalar = left ? x->in1 : x->in0;
    uint8_t op = x->op == OP_FMUL ? OP_VMUL : x->op == OP_FSUB ? OP_VSUB : OP_VADD;
    uint8_t fp = FLAG_FLOAT | FLAG_PURE;
    Node *load = &g_cf.nodes[first];
    load->op = OP_VLOAD;
    load->aux = VEC_F64x2;
    if (*splat != WIRE_NONE && g_cf.nodes[*splat].in0 == scalar) {
        x->flags |= FLAG_DEAD;
    } else {
        *x = (Node){OP_VSPLAT, fp, REG_NONE, VEC_F64x2, scalar, WIRE_NONE, WIRE_NONE, 0, 0};
        *splat = w[1];
    }
    *y = (Node){op, fp, REG_NONE, VEC_F64x2, left ? w[0] : *splat,
                left ? *splat : w[0], WIRE_NONE, 0, 0};
    g_cf.nodes[w[2]].flags |= FLAG_DEAD;
    g_cf.nodes[w[3]].flags |= FLAG_DEAD;
    g_cf.nodes[w[5]] = (Node){OP_VSTORE, 0, REG_NONE, VEC_F64x2, load->in0,
                              WIRE_NONE, w[4], 0, load->imm};
    *last = w[5];
    return true;
}

/* ARM64 stores two neighbouring words with one stp, but only when nothing sits
 * between the stores.  Initializers read `st; const; st; const; ...`, so move
 * the constant of every second store above the first of its pair. */
static bool pairable_store(const Node *n, int *stride) {
    uint8_t mk = MEM_AUX_KIND(n->aux);
    if (n->op != OP_MEM_ST || n->in1 != WIRE_NONE || cf_mem_is_volatile(n)) return false;
    *stride = (mk == MEM_I64 || mk == MEM_F64) ? 8 : (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32) ? 4 : 0;
    return *stride != 0;
}

static void pass_pair_const_stores(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    memset(s_dsp_uses + start, 0, (end - start) * sizeof(*s_dsp_uses));
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        const uint16_t in[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++)
            if (in[k] != WIRE_NONE && in[k] >= start && in[k] < end && s_dsp_uses[in[k]] < 2) s_dsp_uses[in[k]]++;
    }
    uint16_t splat = WIRE_NONE;
    bool widen = !g_cf.no_simd && !CF_DEBUG && cf_bulk_mem_ok() && !(g_cf.cli_flags & CLI_DENSITY);
    uint32_t live[3];
    int have = 0;
    for (uint32_t i = start; i < end; i++) {
        if ((g_cf.nodes[i].flags & FLAG_DEAD) || g_cf.nodes[i].op == OP_NOP) continue;
        if (widen && g_cf.nodes[i].op == OP_MEM_LD &&
            MEM_AUX_KIND(g_cf.nodes[i].aux) == MEM_F64 && pair_f64_updates(i, end, &i, &splat)) {
            have = 0;
            continue;
        }
        splat = WIRE_NONE; /* Only share a broadcast across consecutive pairs. */
        if (have == 3) { live[0] = live[1]; live[1] = live[2]; have = 2; }
        live[have++] = i;
        if (have < 3) continue;
        Node *a = &g_cf.nodes[live[0]], *k = &g_cf.nodes[live[1]], *b = &g_cf.nodes[live[2]];
        int sa, sb;
        if (k->op != OP_CONST || s_dsp_uses[live[1]] != 1 || b->in2 != live[1] ||
            !pairable_store(a, &sa) || !pairable_store(b, &sb) || sa != sb || a->in0 != b->in0 ||
            MEM_AUX_KIND(a->aux) != MEM_AUX_KIND(b->aux) ||
            ((int64_t)a->imm - b->imm != sa && (int64_t)b->imm - a->imm != sa)) continue;
        Node store = *a;
        *a = *k;
        *k = store;
        b->in2 = (uint16_t)live[0];
        CfDebug *debug = CF_DEBUG;
        if (debug) {
            CfLocation loc = debug->nodes[live[0]];
            debug->nodes[live[0]] = debug->nodes[live[1]];
            debug->nodes[live[1]] = loc;
        }
        have = 0; /* both stores are paired now */
    }
}

/* Incremental optimization of a single freshly lowered core.  Called by the
 * Rust frontend while lowering a module so dead nodes can be reclaimed before
 * the global 16-bit wire space fills up on very large crates.  The caller
 * moves the rewritten core back to its original node range. */
void cf_opt_rust_core(IPCore *core) {
    if (g_cf.no_opt || getenv("CF_NO_OPT")) return;
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP)) return;
    if (!cf_core_has_body(core) || core->start_node >= core->end_node) return;
    pass_const_and_sr(core->start_node, core->end_node,
                      core->num_params, core->num_locals);
    for (int si = 0; si < 4; si++) {
        if (!pass_sroa(core)) break;
        pass_const_and_sr(core->start_node, core->end_node,
                          core->num_params, core->num_locals);
    }
    pass_cfg_peephole(core);
    pass_dce(core->start_node, core->end_node);
}

/* Call arguments are evaluated before the contiguous OP_ARG nodes. Drop only
 * the argument transfer and the call, preserving effects such as free(f()).
 * CFPerl also declares byte buffers as char * in its direct IR path. */
void cf_elide_free_calls(void) {
    for (uint32_t i = 1; i < g_cf.node_count; i++) {
        Node *call = &g_cf.nodes[i];
        if (call->op != OP_EXTERN_CALL || call->aux != 1 || call[-1].op != OP_ARG ||
            (uint32_t)call->imm >= g_cf.extern_count) continue;
        const ExternFn *fn = &g_cf.externs[call->imm];
        if (strcmp(fn->name, "free") || fn->is_var || fn->is_variadic || fn->no_prototype ||
            fn->num_params != 1 || fn->weak || fn->weak_undefined || fn->asm_label ||
            fn->no_inline || fn->visibility > VIS_DEFAULT ||
            fn->ret_type.base != TY_VOID || fn->ret_type.ptr_depth) continue;
        CType arg = g_cf.param_types[fn->param_offset];
        if (arg.ptr_depth != 1 || arg.fn_sig || arg.is_array ||
            (arg.base != TY_VOID && arg.base != TY_I8)) continue;
        call[-1] = (Node){OP_NOP, 0, REG_NONE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0, 0};
        *call = (Node){OP_CONST, FLAG_PURE | FLAG_NONNEG, REG_NONE, 0,
                       WIRE_NONE, WIRE_NONE, WIRE_NONE, 0, (int32_t)cf_add_const(0)};
    }
}

void cf_opt_netlist(void) {
    cf_ir_validate("pre-opt");
    if (g_cf.no_free) cf_elide_free_calls();
    g_cf.stat_const_fold  = 0;
    g_cf.stat_dsp_fusions = 0;
    g_cf.stat_dead_pruned = 0;
    g_cf.stat_nodes_live  = 0;

    /* Per-pass timing, off unless CF_OPT_TRACE is set.  Kept in the compiler
     * because compile time is a first-class metric here: when a pass is made
     * faster the next one simply becomes the hot spot, and guessing which one
     * wastes more time than these four counters cost. */
    enum { P_CAS, P_SROA, P_TAIL, P_IFC, P_IDIOM, P_DIV, P_DSP, P_DCE,
           P_INLINE, P_LICM, P_PEEL, P_HOIST, P_OUTLINE, P_CFG, P_NULL, P_RANGE,
           P_SWT, P_BSINK, P_LSFWD, P_UNROLL, P_COPYVEC, P_TAILCALL, P_CSCAN, P_PAIR, P_DEMAND, P_SPECIALIZE, P_FOLD, P_COUNT };
    static int64_t pass_ns[P_COUNT];
    static const char *pass_names[P_COUNT];
    bool trace = cf_safe_getenv("CF_OPT_TRACE") != NULL;
    if (trace) memset(pass_ns, 0, sizeof(pass_ns));

    /* Debug aid: CF_SKIP_PASS=name[,name] runs the pipeline with the named
     * passes disabled, so a miscompile can be bisected to one pass. */
    const char *skip_list = cf_safe_getenv("CF_SKIP_PASS");

#define OPT_PASS(slot, call) do {                                   \
        if (!cf_opt_skip_pass(skip_list, pass_names[slot])) {          \
            int64_t _t0 = trace ? cf_now_ns() : 0;                    \
            call;                                                     \
            if (trace) pass_ns[slot] += cf_now_ns() - _t0;            \
        }                                                             \
    } while (0)
#define OPT_NAME(slot, text) do { pass_names[slot] = (text); } while (0)
    OPT_NAME(P_CAS, "const_and_sr"); OPT_NAME(P_SROA, "sroa");
    OPT_NAME(P_TAIL, "tail_accum");
    OPT_NAME(P_IFC, "if_convert");   OPT_NAME(P_IDIOM, "bit_idioms");
    OPT_NAME(P_DIV, "const_div");    OPT_NAME(P_DSP, "dsp_fusion");
    OPT_NAME(P_DCE, "dce");          OPT_NAME(P_INLINE, "inline");
    OPT_NAME(P_LICM, "licm");        OPT_NAME(P_PEEL, "loop_peel");
    OPT_NAME(P_HOIST, "hoist_globals");
    OPT_NAME(P_OUTLINE, "outline_cold"); OPT_NAME(P_CFG, "cfg_peephole");
    OPT_NAME(P_NULL, "null_checks");
    OPT_NAME(P_RANGE, "contract_ranges");
    OPT_NAME(P_SWT, "switch_tail");   OPT_NAME(P_BSINK, "branch_sink");
    OPT_NAME(P_LSFWD, "loop_store_fwd"); OPT_NAME(P_UNROLL, "loop_unroll");
    OPT_NAME(P_COPYVEC, "copy_vectorize");
    OPT_NAME(P_TAILCALL, "sibling_tail"); OPT_NAME(P_CSCAN, "callsite_scan");
    OPT_NAME(P_PAIR, "pair_const_stores");
    OPT_NAME(P_DEMAND, "demand");
    OPT_NAME(P_SPECIALIZE, "specialize");
    OPT_NAME(P_FOLD, "fold_pure");

    cf_opt_validate_parallel();
    cf_opt_validate_unrolled();
    s_globals_hoisted = false;
    cf_layout_static_bss();
    cf_compute_global_addr_taken();

    if (g_cf.no_opt || cf_safe_getenv("CF_NO_OPT")) {
        cf_ir_validate("post-opt");
        return;
    }

    bool has_result_contracts = false;
    for (uint32_t i = 0; i < g_cf.core_count && !has_result_contracts; i++)
        has_result_contracts = g_cf.cores[i].nullability.returns_nonnull;
    for (uint32_t i = 0; i < g_cf.extern_count && !has_result_contracts; i++)
        has_result_contracts = g_cf.externs[i].nullability.returns_nonnull;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state != CF_CORE_PRUNED && cf_core_has_body(core) &&
            core->state == CF_CORE_DECLARED) {
            core->state = CF_CORE_SYNTHESIZED;
        }
    }

#define RUN_CAS_IF_DIRTY(cptr) do {                                           \
    if ((cptr)->state != CF_CORE_LOCAL_CLEAN) {                               \
        OPT_PASS(P_FOLD, pass_fold_pure_consts(cptr)); \
        OPT_PASS(P_CAS, pass_const_and_sr((cptr)->start_node,                 \
                                          (cptr)->end_node,                   \
                                          (cptr)->num_params,                 \
                                          (cptr)->num_locals));               \
        (cptr)->state = CF_CORE_LOCAL_CLEAN;                                  \
    }                                                                         \
} while (0)

    /* Round 1: Optimize every core so leaf sizes & dead writes are accurate before inlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !cf_core_has_body(core)) continue;
        core->has_volatile_memory = false;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            if (cf_mem_is_volatile(&g_cf.nodes[i])) {
                core->has_volatile_memory = true;
                break;
            }
        }
        if (core->has_checked_memory || core->has_volatile_memory) {
            /* Preserve checked and volatile accesses on their original paths:
             * no reordering generated passes, but pure constant folding
             * (which touches no memory node) and unreachable-arm pruning
             * are still safe and required to drop compile-time-dead trap
             * arms (switch(sizeof) defaults, BUILD_BUG_ON branches). */
            OPT_PASS(P_FOLD, pass_fold_pure_consts(core));
            pass_prune_unreachable(core);
            OPT_PASS(P_CFG, pass_cfg_peephole(core));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
            continue;
        }
        if (recursive_inline_candidate(c)) {
            bool expanded = false;
            OPT_PASS(P_INLINE, expanded = inline_into_core(c, true));
            if (expanded) cf_core_mark_dirty(core);
        }
        OPT_PASS(P_NULL, pass_null_checks(core, has_result_contracts));
        RUN_CAS_IF_DIRTY(core);
        bool full_unrolled = false;
        OPT_PASS(P_UNROLL, full_unrolled = pass_full_unroll_small_loops(core));
        if (full_unrolled) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        if (!core->label_addresses) {
            for (int si = 0; si < 4; si++) {
                bool sroa_ch = false;
                OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
                if (!sroa_ch) break;
                cf_core_mark_dirty(core);
                RUN_CAS_IF_DIRTY(core);
            }
        }
        if (core->label_addresses) {
            /* Address-taken labels keep their identity and can have indirect
             * predecessors. Restrict these functions to local rewrites. */
            OPT_PASS(P_DSP, pass_dsp_fusion(core));
            pass_prune_unreachable(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
            continue;
        }
        OPT_PASS(P_RANGE, pass_contract_ranges(core));
        bool tailed = false;
        OPT_PASS(P_TAIL, tailed = pass_tail_accum_loop(c));
        if (tailed) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        for (int it = 0; it < 4; it++) {
            bool conv = false;
            OPT_PASS(P_CFG, pass_cfg_peephole(core));
            OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            OPT_PASS(P_IFC, conv = pass_if_convert(core));
            if (!conv) break;
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        bool _idiom = false;
        OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
        if (_idiom) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        bool _div = false;
        OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
        if (_div) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        OPT_PASS(P_DSP, pass_dsp_fusion(core));
        OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
        /* Reachability pruning also for ordinary cores: the CFG peephole
         * drops no labels at all when the core contains any SWITCH_TBL,
         * which would otherwise keep folded-away switch arms (and their
         * trap calls) alive forever. */
        pass_prune_unreachable(core);
    }

    /* Round 2: Multi-round inlining (bottom-up up to 2 rounds) & re-optimize expanded callers */
    for (int inl_round = 0; inl_round < 2; inl_round++) {
        invalidate_callsite_counts();
        bool any_inlined = false;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (!cf_core_has_body(core) || core->label_addresses || core->has_volatile_memory ||
                (core->has_checked_memory && !core->checked_scalar_inline)) continue;
            bool inlined = false;
            OPT_PASS(P_INLINE, inlined = inline_into_core(c, false));
            if (inlined) {
                any_inlined = true;
                cf_core_mark_dirty(core);
                if (core->has_checked_memory) {
                    OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
                    continue;
                }
                RUN_CAS_IF_DIRTY(core);
                for (int si = 0; si < 4; si++) {
                    bool sroa_ch = false;
                    OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
                    if (!sroa_ch) break;
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                OPT_PASS(P_RANGE, pass_contract_ranges(core));
                for (int it = 0; it < 4; it++) {
                    bool conv = false;
                    OPT_PASS(P_CFG, pass_cfg_peephole(core));
                    OPT_PASS(P_SWT, pass_switch_tail_dup(core));
                    OPT_PASS(P_IFC, conv = pass_if_convert(core));
                    if (!conv) break;
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                bool _idiom = false;
                OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
                if (_idiom) {
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                bool _div = false;
                OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
                if (_div) {
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                OPT_PASS(P_DSP, pass_dsp_fusion(core));
                OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
                OPT_PASS(P_CFG, pass_cfg_peephole(core));
                OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            }
        }
        if (!any_inlined) break;
    }

    bool demand_stable = false;
    OPT_PASS(P_DEMAND, demand_stable = pass_demand());
    if (demand_stable) OPT_PASS(P_SPECIALIZE, pass_specialize());

    /* Prune statically-linked helpers unreachable from any root. A single
     * callsite-count pass keeps a helper that is called only by another dead
     * helper; that survivor still emits external references (for example a
     * prelude formatter pulled in by a reduced CORE unit), which then become
     * undefined imports in the final image. Walk the call graph from every
     * root instead, so whole dead chains disappear together. */
    if (!g_cf.object_ir_batched && !cf_target_gpu() &&
        !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_GPU_RUN | CLI_GPU_DUMP)) &&
        g_cf.target_arch != ARCH_WASM) {
        uint32_t ncores = g_cf.core_count;
        CfCoreQueue queue;
        cf_core_queue_init(&queue);
        for (uint32_t c = 0; c < ncores; c++) {
            const IPCore *core = &g_cf.cores[c];
            bool root = !core->is_defined || !cf_core_has_body(core) ||
                        !core->is_static ||
                        (int32_t)c == g_cf.main_core_id ||
                        (int32_t)c == g_cf.init_core_id ||
                        strncmp(core->name, "__cf_par_", 9) == 0 ||
                        cf_function_gc_is_explicit_root(core->name) ||
                        ((g_cf.cli_flags & CLI_HOSTED_OBJ) && core->label_addresses);
            if (root) cf_queue_core(&queue, c);
            /* Even a discarded body can take an address. Live bodies
             * will be scanned for addresses and calls together below. */
            if (!cf_core_queued(&queue, c))
                cf_queue_references(&queue, core, true);
        }
        uint32_t icnt = 0;
        const GlobalInit *inits = cf_global_initializers(&icnt);
        for (uint32_t i = 0; i < icnt; i++) {
            if (inits[i].sym_kind == INIT_CORE) cf_queue_core(&queue, inits[i].sym_id);
        }
        for (uint32_t head = 0; head < queue.count; head++) {
            const IPCore *core = &g_cf.cores[queue.ids[head]];
            if (cf_core_has_body(core)) cf_queue_references(&queue, core, false);
        }
        for (uint32_t c = 0; c < ncores; c++) {
            IPCore *core = &g_cf.cores[c];
            if (cf_core_queued(&queue, c) || !cf_core_has_body(core) || !core->is_static ||
                core->state == CF_CORE_PRUNED) continue;
            core->start_node = core->end_node = 0;
            core->is_defined = 0;
            core->state = CF_CORE_PRUNED;
        }
        invalidate_callsite_counts();
    }

    /* Round 3: General LICM, global base hoisting & cold loop-exit outlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !cf_core_has_body(core) ||
            core->label_addresses || core->has_checked_memory ||
            core->has_volatile_memory) continue;
        bool _bsink = false;
        OPT_PASS(P_BSINK, _bsink = pass_branch_sink(core));
        if (_bsink) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _lsfwd = false;
        OPT_PASS(P_LSFWD, _lsfwd = pass_loop_store_forward(core));
        if (_lsfwd) {
            cf_core_mark_dirty(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool licm = false;
        OPT_PASS(P_LICM, licm = pass_licm(core));
        if (licm) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DSP, pass_dsp_fusion(core));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _unroll = false;
        OPT_PASS(P_UNROLL, _unroll = pass_loop_unroll(core));
        if (_unroll) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool peeled = false;
        OPT_PASS(P_PEEL, peeled = pass_loop_entry_peel(core));
        if (peeled) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool copyvec = false;
        OPT_PASS(P_COPYVEC, copyvec = pass_copy_vectorize(core));
        if (copyvec) {
            cf_core_mark_dirty(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        OPT_PASS(P_HOIST, pass_hoist_global_addrs(core));
        OPT_PASS(P_OUTLINE, pass_outline_cold_exits(core));
        OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
        OPT_PASS(P_TAILCALL, pass_sibling_tail_calls(core, c));
    }

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state != CF_CORE_PRUNED && cf_core_has_body(core)) {
            if (g_cf.target_arch == ARCH_ARM64 && !core->label_addresses &&
                !core->has_checked_memory && !core->has_volatile_memory)
                OPT_PASS(P_PAIR, pass_pair_const_stores(core));
            if ((g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_X64) &&
                !core->label_addresses && !core->has_checked_memory &&
                pass_fuse_branches_x86(core))
                g_cf.stat_const_fold++;
            if (g_cf.target_arch == ARCH_X86 && !core->label_addresses &&
                !core->has_checked_memory && pass_forward_passthrough_x86(core))
                g_cf.stat_const_fold++;
            if (g_cf.target_arch == ARCH_X86 && !core->label_addresses &&
                !core->has_checked_memory && !core->has_volatile_memory &&
                pass_forward_single_write_flops_x86(core))
                g_cf.stat_const_fold++;
            core->state = CF_CORE_OPTIMIZED;
            /* DCE can run repeatedly and inlining can replace whole ranges.
             * Count each surviving node once in the final netlist. */
            if (g_cf.cli_flags & CLI_DUMP_STATS) {
                for (uint32_t i = core->start_node; i < core->end_node; i++)
                    if (!(g_cf.nodes[i].flags & FLAG_DEAD)) g_cf.stat_nodes_live++;
            }
        }
    }
    if (g_cf.cli_flags & CLI_DUMP_STATS)
        g_cf.stat_dead_pruned = g_cf.node_count - g_cf.stat_nodes_live;
    cf_unit_transition(CF_UNIT_OPTIMIZED);
#undef RUN_CAS_IF_DIRTY

    if (trace) {
        fprintf(stderr, "[opt]");
        for (int i = 0; i < P_COUNT; i++) {
            if (pass_names[i] && pass_ns[i] > 0)
                fprintf(stderr, " %s=%.3f", pass_names[i], (double)pass_ns[i] / 1e6);
        }
        fprintf(stderr, " ms\n");
    }
#undef OPT_PASS
#undef OPT_NAME
}

#ifdef CF_EMBED
const CfScratch cf_scratch_opt[] = {
    CF_SCRATCH_ENTRY(s_opt_lbl_uses),
    CF_SCRATCH_ENTRY(s_opt_lbl_pos),
    CF_SCRATCH_ENTRY(s_min_branch_pos),
    CF_SCRATCH_ENTRY(s_val_width),
    CF_SCRATCH_ENTRY(s_flop_epoch),
    CF_SCRATCH_ENTRY(s_flop_slots),
    CF_SCRATCH_ENTRY(s_dsp_uses),
    CF_SCRATCH_ENTRY(s_dce_wr_next),
    CF_SCRATCH_ENTRY(s_dce_stack),
    CF_SCRATCH_ENTRY(s_unreach_stack),
    CF_SCRATCH_ENTRY(s_demand),
    CF_SCRATCH_ENTRY(s_call_outputs),
    CF_SCRATCH_ENTRY(g_cf_node_heat),
    CF_SCRATCH_ENTRY(s_inl_buf),
    CF_SCRATCH_ENTRY(s_caller_map),
    CF_SCRATCH_ENTRY(s_cal_map),
    CF_SCRATCH_ENTRY(s_lbl_remap),
    CF_SCRATCH_ENTRY(s_opt_loop_end),
    CF_SCRATCH_ENTRY(s_opt_skip_node),
    CF_SCRATCH_ENTRY(s_ifc_subst),
    CF_SCRATCH_ENTRY(s_ifc_arm_map),
    CF_SCRATCH_ENTRY(s_licm_var_idx),
    CF_SCRATCH_ENTRY(s_licm_imm_off),
    CF_SCRATCH_ENTRY(s_licm_node_h),
    CF_SCRATCH_ENTRY(s_glob_elig),
    CF_SCRATCH_ENTRY(s_glob_ldepth),
    CF_SCRATCH_ENTRY(s_glob_diff),
    CF_SCRATCH_ENTRY(s_copyvec_dep),
    CF_SCRATCH_ENTRY(s_copyvec_map),
    CF_SCRATCH_ENTRY(s_cfg_lbl_jmp),
    CF_SCRATCH_ENTRY(s_cfg_lbl_ref),
    {NULL, 0}
};
#endif
