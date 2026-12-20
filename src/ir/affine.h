#ifndef CF_AFFINE_H
#define CF_AFFINE_H

#include "memory_effects.h"

/* Closed interval [stride*i + lo, stride*i + hi]. Keep coefficients
 * signed 32-bit so sums and constant products fit a 64-bit temporary.
 * Slot facts apply only to reads in the specified half-open node range. */
typedef struct { int32_t stride, lo, hi; } CfAffine;
typedef struct {
    uint16_t slot;
    uint32_t first, end;
    CfAffine value;
} CfAffineBinding;
typedef struct {
    const Node *nodes;
    const int64_t *constants;
    uint32_t count, constant_count;
    const CfAffineBinding *facts;
    uint32_t fact_count;
    int32_t first_iv, last_iv;
    uint32_t body;
} CfAffineEnv;

static inline bool cf_affine_set(CfAffine *out, int64_t s, int64_t lo, int64_t hi) {
    if (s < INT32_MIN || s > INT32_MAX || lo > hi || lo < INT32_MIN || hi > INT32_MAX)
        return false;
    *out = (CfAffine){(int32_t)s, (int32_t)lo, (int32_t)hi};
    return true;
}

static inline bool cf_affine_add(CfAffine a, CfAffine b, CfAffine *out) {
    return cf_affine_set(out, (int64_t)a.stride + b.stride,
                         (int64_t)a.lo + b.lo, (int64_t)a.hi + b.hi);
}

static inline bool cf_affine_scale(CfAffine a, int64_t k, CfAffine *out) {
    if (k < INT32_MIN || k > INT32_MAX) return false;
    return cf_affine_set(out, k * a.stride, k * (k < 0 ? a.hi : a.lo),
                         k * (k < 0 ? a.lo : a.hi));
}

static inline bool cf_affine_fits(const CfAffineEnv *env, CfAffine a, int64_t min, int64_t max) {
    int64_t x = (int64_t)a.stride * env->first_iv;
    int64_t y = (int64_t)a.stride * env->last_iv;
    return (x < y ? x : y) + a.lo >= min && (x > y ? x : y) + a.hi <= max;
}

/* A single write in the entry block dominates every later read, even
 * across an inner back edge. Reject conditional or loop-carried writes. */
static inline uint16_t cf_affine_definition(const CfAffineEnv *e, uint16_t rd) {
    uint16_t value = WIRE_NONE;
    bool entry = true;
    for (uint32_t i = e->body; i < e->count; i++) {
        const Node *n = &e->nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if ((n->op >= OP_LABEL && n->op <= OP_BR_FCMP) || n->op == OP_SWITCH_TBL) entry = false;
        if (n->op != OP_FFLOP_WR || n->imm != e->nodes[rd].imm) continue;
        if (!entry || i >= rd || value != WIRE_NONE || n->in0 >= i) return WIRE_NONE;
        value = n->in0;
    }
    return value;
}

/* Recognize the signed select x < k ? k : x (or its upper-bound
 * counterpart). The compared value must be the exact unselected wire. */
static inline bool cf_clamp_arm(const CfAffineEnv *e, uint16_t w, uint8_t cc, int32_t *k) {
    const Node *n = &e->nodes[w];
    if (n->op != OP_MUX || n->in2 >= w || n->in0 >= w || n->in1 >= w) return false;
    const Node *cmp = &e->nodes[n->in2], *v = &e->nodes[n->in0];
    if (cmp->op != OP_CMP || cmp->aux != cc || cmp->in0 != n->in1 || cmp->in1 >= w ||
        v->op != OP_CONST || (v->flags & FLAG_FLOAT) || (uint32_t)v->imm >= e->constant_count)
        return false;
    const Node *rhs = &e->nodes[cmp->in1];
    int64_t bound = e->constants[v->imm];
    if (rhs->op != OP_CONST || (uint32_t)rhs->imm >= e->constant_count ||
        e->constants[rhs->imm] != bound || bound < INT32_MIN || bound > INT32_MAX) return false;
    *k = (int32_t)bound;
    return true;
}

/* Bound total visits as well as depth for expressions with shared operands. */
static inline bool cf_affine_eval(const CfAffineEnv *e, uint16_t w, unsigned *budget,
                                  CfAffine *out) {
    if (!*budget || w == WIRE_NONE || w >= e->count) return false;
    (*budget)--;
    const Node *n = &e->nodes[w];
    if (n->flags & (FLAG_FLOAT | FLAG_DEAD)) return false;
    if (n->op == OP_CONST) {
        if ((uint32_t)n->imm >= e->constant_count) return false;
        int64_t c = e->constants[n->imm];
        return cf_affine_set(out, 0, c, c);
    }
    if (n->op == OP_FFLOP_RD) {
        for (uint32_t i = 0; i < e->fact_count; i++) {
            const CfAffineBinding *f = &e->facts[i];
            if (n->imm == f->slot && w >= f->first && w < f->end) {
                *out = f->value;
                return true;
            }
        }
        return cf_affine_eval(e, cf_affine_definition(e, w), budget, out);
    }
    CfAffine a, b;
    if (n->op == OP_MUX) {
        int32_t lo, hi;
        if ((cf_clamp_arm(e, w, CC_GT, &hi) && cf_clamp_arm(e, n->in1, CC_LT, &lo)) ||
            (cf_clamp_arm(e, w, CC_LT, &lo) && cf_clamp_arm(e, n->in1, CC_GT, &hi)))
            return cf_affine_set(out, 0, lo, hi);
        return false;
    }
    if (n->op == OP_AND && n->in1 < w && e->nodes[n->in1].op == OP_CONST &&
        cf_affine_eval(e, n->in1, budget, &b))
        return cf_affine_set(out, 0, 0, b.hi);
    if (n->in0 >= w || !cf_affine_eval(e, n->in0, budget, &a)) return false;
    switch (n->op) {
    case OP_COPY: *out = a; return true;
    case OP_SXTW: case OP_UXTW:
        *out = a;
        return n->op == OP_SXTW ? cf_affine_fits(e, a, INT32_MIN, INT32_MAX)
                                : cf_affine_fits(e, a, 0, UINT32_MAX);
    case OP_SHL_IMM: return n->aux < 31 && cf_affine_scale(a, 1LL << n->aux, out);
    case OP_ADD_IMM: case OP_SUB_IMM: {
        int64_t d = n->op == OP_ADD_IMM ? n->imm : -(int64_t)n->imm;
        return cf_affine_set(out, a.stride, a.lo + d, a.hi + d);
    }
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_SHL: break;
    default: return false;
    }
    if (n->in1 >= w || !cf_affine_eval(e, n->in1, budget, &b)) return false;
    bool fixed = !b.stride && b.lo == b.hi;
    if (n->op == OP_SHL)
        return fixed && b.lo >= 0 && b.lo < 31 && cf_affine_scale(a, 1LL << b.lo, out);
    if (n->op == OP_MUL) {
        if (fixed) return cf_affine_scale(a, b.lo, out);
        return !a.stride && a.lo == a.hi && cf_affine_scale(b, a.lo, out);
    }
    if (n->op == OP_SUB && !cf_affine_scale(b, -1, &b)) return false;
    return cf_affine_add(a, b, out);
}

/* Caller establishes base identity separately. Include the last touched
 * byte so that a wide store cannot appear disjoint just by its start. */
static inline bool cf_affine_bytes(const CfAffineEnv *e, const Node *n, CfAffine *out) {
    if (n->op != OP_MEM_LD && n->op != OP_MEM_ST) return false;
    CfMemoryAccess mem = cf_memory_access(n);
    if (!mem.width || (mem.effects & (CF_MEM_ORDERED | CF_MEM_UNKNOWN))) return false;
    CfAffine a = {0, 0, 0};
    unsigned budget = 64;
    if (n->in1 != WIRE_NONE && !cf_affine_eval(e, n->in1, &budget, &a)) return false;
    if (!cf_affine_scale(a, 1LL << MEM_AUX_SCALE(n->aux), &a)) return false;
    return cf_affine_set(out, a.stride, (int64_t)a.lo + n->imm,
                         (int64_t)a.hi + n->imm + mem.width - 1);
}
#endif
