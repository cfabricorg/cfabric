
/* ============================================================================
 * Automatic Loop Parallelization (--parallel)
 *
 * A counted `for` loop whose body writes nothing shared is outlined into
 *     void __cf_par_N(int64 chunk, int64 nchunks, void *ctx)
 * and driven by cf_run_parallel(). Out-of-loop locals the body reads are
 * captured by value into a context struct on the CALLER's stack, so regions are
 * re-entrant and need no global state. The split is cyclic over CF_PAR_CHUNKS
 * chunks; per-chunk reduction partials are folded back in chunk order, which
 * keeps integer results bit-identical to the serial loop.
 *
 * Check pointer captures before committing the outline. The IR validator
 * additionally checks global stores, volatile accesses and callee purity.
 * ============================================================================ */
#include "dependence.h"
#include "vector_axpy.h"

static uint32_t for_clause_end(uint32_t p, uint16_t delimiter) {
    unsigned depth = 0;
    for (;; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_EOF || (!depth && k == delimiter)) return p;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        if (depth && (k == TOK_RPAREN || k == TOK_RBRACK)) depth--;
    }
}

/* Also recognize j = i + K inside a fully unrolled outer loop. */
static bool for_constant_init(uint32_t start, uint32_t end, CfStr iv, int64_t *value) {
    if (end < start + 4) return false;
    const Token *t = &g_cf.tokens[end-2];
    if (t->kind != TOK_INT) return false;
    int64_t base = 0;
    bool minus = t[-1].kind == TOK_MINUS;
    if (minus || t[-1].kind == TOK_PLUS) {
        if (end < start + 5) return false;
        if (t[-2].kind == TOK_IDENT) {
            if (end < start + 6) return false;
            int id = cf_synth_find_local(tok_name(t-2));
            if (id < 0 || !slot_const_value(s_locals[id].slot, &base)) return false;
            t--;
        }
        t--;
    }
    if (t[-1].kind != TOK_ASSIGN || !tok_is_ident_eq(t-2, iv)) return false;
    int64_t k = g_cf.tokens[end-2].val;
    return minus ? !__builtin_sub_overflow(base, k, value) : !__builtin_add_overflow(base, k, value);
}

#define CF_PAR_MAX_SITES 16
#define CF_PAR_MAX_CAPS  12
#define CF_PAR_CHUNKS    32

typedef struct {
    CfStr    name;
    CType    type;
    uint32_t ctx_off;
    uint8_t  red_op;
    uint16_t slot;
    bool known;
    bool fresh;
    uint16_t source;
    uint16_t stride, low, high, readonly, first_mul, last_mul;
    CfAccessWindow window;
    int32_t value;
} ParCap;

typedef struct {
    int      used;
    int      core_id;
    uint32_t body_pos, body_end;
    uint32_t scope;           /* type/enumerator scope enclosing the loop */
    CfStr    iv_name;
    CType    iv_type;
    int64_t  init_c, step_c;
    bool inclusive, dynamic_start;
    uint8_t compare;
    uint8_t  bound_is_const;
    int64_t  bound_c;
    CfStr    bound_name;
    uint32_t ncaps;
    ParCap   caps[CF_PAR_MAX_CAPS];
    ParCap *arrays[CF_PAR_MAX_CAPS];
    unsigned narrays;
    bool needs_guard;
    CfAffineBinding facts[CF_PAR_MAX_CAPS + 9];
    uint32_t nfacts;
    const char *rejected;
    uint8_t work_shift;
    uint32_t ctx_size;
    uint32_t nred;
} ParSite;

static ParSite  s_par_sites[CF_PAR_MAX_SITES];
static uint32_t s_par_site_count;
static bool     s_in_par_synth;      /* synthesizing an outlined body: no nesting */

static bool par_decls_name(uint32_t s, uint32_t e, CfStr name) {
    for (uint32_t p = s + 1; p < e; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        uint32_t q = p;
        while (q > s && g_cf.tokens[q-1].kind == TOK_STAR) q--;
        if (q > s && cf_is_type_start(q-1)) return true;
    }
    return false;
}

/* A reduction must discard the update's value. In particular, x = n++
 * and sum += (n += i) observe the running accumulator. */
static bool par_statement_start(const Token *t, uint32_t s, uint32_t p) {
    if (p == s) return true;
    uint16_t prev = t[--p].kind;
    if (prev != TOK_RPAREN)
        return prev == TOK_LBRACE || prev == TOK_RBRACE || prev == TOK_SEMI || prev == TOK_KW_ELSE;
    unsigned depth = 1;
    while (p > s && depth) {
        uint16_t k = t[--p].kind;
        depth += (k == TOK_RPAREN) - (k == TOK_LPAREN);
    }
    return p > s && (t[p-1].kind == TOK_KW_IF || t[p-1].kind == TOK_KW_FOR || t[p-1].kind == TOK_KW_WHILE);
}

static uint8_t par_reduction(uint32_t s, uint32_t e, CfStr name) {
    const Token *t = g_cf.tokens;
    uint8_t op = 0;
    int depth = 0;
    for (uint32_t p = s; p < e; p++) {
        depth += (t[p].kind == TOK_LPAREN) - (t[p].kind == TOK_RPAREN);
        if (!tok_is_ident_eq(&t[p], name)) continue;
        if (depth) return 0;
        bool prefix = p > s && (t[p-1].kind == TOK_INC || t[p-1].kind == TOK_DEC);
        if (p+1 >= e || !par_statement_start(t, s, p-prefix)) return 0;
        uint16_t k = prefix ? t[p-1].kind : t[p+1].kind;
        if (k == TOK_INC || k == TOK_DEC) {
            uint32_t end = p + (prefix ? 1 : 2);
            if (end >= e || t[end].kind != TOK_SEMI) return 0;
            k = TOK_PLUSEQ;
        }
        uint8_t next = k == TOK_PLUSEQ ? OP_ADD : k == TOK_CARETEQ ? OP_XOR : k == TOK_PIPEEQ ? OP_OR : 0;
        if (!next || (op && op != next)) return 0;
        op = next;
    }
    return op;
}

/* Reject control flow that would cross the parallel split. */
static bool par_body_has_escaping_flow(uint32_t s, uint32_t e) {
    int depth = 0;
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACE) { depth++; continue; }
        if (tk == TOK_RBRACE) { depth--; continue; }
        if (tk == TOK_KW_RETURN || tk == TOK_KW_GOTO) return true;
        if ((tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE) && depth <= 1) return true;
    }
    return false;
}

static int par_get_extern_id(void) {
    CfStr name = CF_STR_LIT("cf_run_parallel");
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    if (eid >= 0) return eid;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many externs for parallel runtime");
    eid = (int)g_cf.extern_count++;
    ExternFn *ef = &g_cf.externs[eid];
    memset(ef, 0, sizeof(*ef));
    cf_str_terminate(ef->name, name);
    sym_index_add(SYM_EXTERN, eid, name);
    ef->ret_type    = make_type(TY_VOID);
    ef->num_params  = 4;
    ef->is_variadic = 0;
    ef->param_offset = cf_reserve_param_types(ef->num_params);
    CType *params = g_cf.param_types + ef->param_offset;
    params[0] = make_type(TY_I64);            /* body code pointer */
    params[1] = make_type(TY_I32);            /* nchunks */
    params[2] = cf_ptr_to(make_type(TY_VOID));  /* ctx pointer */
    params[3] = make_type(TY_I64);            /* trip estimate */
    ef->resolved_addr  = NULL;
    return eid;
}

static bool par_cap_ok(CType t) {
    if (t.volatile_quals || t.is_array || ty_is_struct(t)) return false;
    if (ty_is_f32(t)) return false;          /* keep 8-byte ctx slots exact */
    if (t.ptr_depth > 0) return true;
    return t.base == TY_I8 || t.base == TY_U8 || t.base == TY_I16 || t.base == TY_U16 ||
           t.base == TY_I32 || t.base == TY_U32 || t.base == TY_I64 || t.base == TY_U64 ||
           t.base == TY_F64;
}

static bool par_add_capture(ParSite *ps, CfStr name, CType ty, uint8_t red_op) {
    if (ps->ncaps >= CF_PAR_MAX_CAPS) return false;
    ParCap *c = &ps->caps[ps->ncaps];
    c->name = name;
    c->type    = ty;
    c->red_op = red_op;
    if (red_op) c->ctx_off = ps->nred++ * CF_PAR_CHUNKS * 8u;
    ps->ncaps++;
    return true;
}

/* Store one capture / reduction partial slot. Helpers for the call site. */
static void par_ctx_store(uint16_t ctxp, uint32_t off, CType ty, uint16_t val) {
    uint8_t mk = type_to_mem_kind(ty);
    uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), ctxp, WIRE_NONE, val, (int32_t)off);
}

/* A pointer parameter is private only when every incoming edge supplies a
 * stack address. Match the complete source argument list, failing closed on
 * hidden arguments, indirect calls and ABI expansions. */
static bool par_private_args(uint32_t call, const IPCore *callee) {
    if (g_cf.nodes[call].aux != callee->num_params) return false;
    for (int p = callee->num_params - 1; p >= 0; p--) {
        while (call && g_cf.nodes[call-1].op == OP_FFLOP_WR) call--;
        if (!call) return false;
        const Node *arg = &g_cf.nodes[--call];
        if (arg->op != OP_ARG) return false;
        CType t = g_cf.param_types[callee->param_offset + p];
        if ((t.ptr_depth || t.is_array) &&
            (arg->in0 >= call || g_cf.nodes[arg->in0].op != OP_STACK_ADDR)) return false;
    }
    return true;
}

static bool par_safe_extern(int id) {
    if (id < 0 || (uint32_t)id >= g_cf.extern_count) return false;
    const char *name = g_cf.externs[id].name;
    return cf_par_extern_pure(name) && strncmp(name, "mem", 3) && strncmp(name, "str", 3);
}

/* Summarize the reachable graph once per root. Every call edge is checked
 * even on recursion. Only the complete root result can be cached. */
enum { PAR_SHARED_READ = 1, PAR_PRIVATE_WRITE = 2, PAR_UNSAFE = 4, PAR_KNOWN = 8 };
static uint8_t s_par_summary[MAX_CORES];
static uint8_t par_effects_rec(int cid, int depth, uint8_t *seen) {
    if (cid < 0 || (uint32_t)cid >= g_cf.core_count || depth > 16) return PAR_UNSAFE;
    if (seen[cid]) return 0;
    seen[cid] = 1;
    const IPCore *c = &g_cf.cores[cid];
    if (!c->is_defined || c->end_node <= c->start_node ||
        CF_CSTR_PREFIX(c->name, "__cf_par_")) return PAR_UNSAFE;
    uint8_t effects = 0;
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        CfMemoryAccess m = cf_memory_access(n);
        if (m.effects & (CF_MEM_ORDERED | CF_MEM_UNKNOWN)) return PAR_UNSAFE;
        if (n->op == OP_FFLOP_WR && (uint32_t)n->imm < c->num_params &&
            g_cf.param_types[c->param_offset + n->imm].ptr_depth) return PAR_UNSAFE;
        if (m.effects & CF_MEM_WRITE) {
            if (n->in0 >= i) return PAR_UNSAFE;
            const Node *base = &g_cf.nodes[n->in0];
            if (base->op != OP_STACK_ADDR &&
                (base->op != OP_FFLOP_RD || (uint32_t)base->imm >= c->num_params ||
                 !g_cf.param_types[c->param_offset + base->imm].ptr_depth)) return PAR_UNSAFE;
            effects |= PAR_PRIVATE_WRITE;
        }
        if ((m.effects & CF_MEM_READ) && (n->in0 >= i || g_cf.nodes[n->in0].op != OP_STACK_ADDR))
            effects |= PAR_SHARED_READ;
        if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) return PAR_UNSAFE;
        if (n->op == OP_EXTERN_CALL && !par_safe_extern(n->imm)) return PAR_UNSAFE;
        if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) {
            if ((uint32_t)n->imm >= g_cf.core_count ||
                !par_private_args(i, &g_cf.cores[n->imm])) return PAR_UNSAFE;
            effects |= par_effects_rec(n->imm, depth + 1, seen);
        }
    }
    return effects;
}

static uint8_t par_summary(int cid) {
    if ((uint32_t)cid >= g_cf.core_count) return PAR_UNSAFE;
    if (s_par_summary[cid]) return s_par_summary[cid];
    static uint8_t seen[MAX_CORES];
    memset(seen, 0, g_cf.core_count);
    uint8_t result = par_effects_rec(cid, 0, seen);
    if (!(result & PAR_UNSAFE)) s_par_summary[cid] = result | PAR_KNOWN;
    return result;
}

/* A helper can read globals while writing an image only if there was no
 * opportunity to publish the allocation before entering the region. */
static bool par_fresh_allocation(uint16_t w) {
    if (w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_EXTERN_CALL || (uint32_t)n->imm >= g_cf.extern_count) return false;
    const char *name = g_cf.externs[n->imm].name;
    if (strcmp(name, "malloc") && strcmp(name, "calloc")) return false;
    for (uint32_t i = w+1; i < g_cf.node_count; i++) {
        const Node *u = &g_cf.nodes[i];
        if (u->in0 == w || u->in1 == w || u->in2 == w) return false;
    }
    return true;
}

/* Only constant-valued captures, the outer IV and bounded inner loops
 * contribute facts. Never use an inner range outside its own loop body. */
static ParSite *s_par_body;
static struct {
    uint32_t body;
    const char *reason;
} s_par_previous[CF_PAR_MAX_SITES];
static int s_par_previous_count;

static void par_add_fact(ParSite *ps, uint16_t slot, uint32_t first, uint32_t end, CfAffine a) {
    if (ps->nfacts < sizeof(ps->facts) / sizeof(ps->facts[0]))
        ps->facts[ps->nfacts++] = (CfAffineBinding){slot, first, end, a};
}

static void par_inner_range(uint16_t slot, uint32_t first, int64_t start, int64_t step,
                            bool constant, int64_t limit, const LocalVar *bound, bool inclusive) {
    ParSite *ps = s_par_body;
    if (!constant) {
        if (!bound) return;
        bool found = false;
        for (uint32_t j = 0; j < ps->ncaps; j++) {
            const ParCap *cap = &ps->caps[j];
            if (cap->slot == bound->slot && cap->known) {
                limit = cap->value;
                found = true;
                break;
            }
        }
        if (!found) return;
    }
    if (limit >= INT32_MAX && inclusive) return;
    limit += inclusive;
    if (start < 0 || start >= limit || step <= 0 || limit > INT32_MAX ||
        step > INT32_MAX - limit + 1) return;
    par_add_fact(ps, slot, first, g_cf.node_count, (CfAffine){0, (int32_t)start, (int32_t)limit-1});
}

/* The caller precedes the worker in the netlist. Bind its private
 * constants once the worker's byte intervals are known, before optimization. */
static void par_bind_constant(uint16_t w, int32_t value) {
    Node *n = &g_cf.nodes[w];
    g_cf.consts[n->imm] = value;
    if (value < 0) n->flags &= ~FLAG_NONNEG;
}

static const char *par_prove_window(ParSite *ps, uint32_t first, uint32_t end) {
    bool down = ps->step_c < 0;
    int64_t start = ps->dynamic_start ? (down ? INT32_MAX : INT32_MIN) : ps->init_c;
    int64_t last = ps->bound_is_const ? ps->bound_c : (down ? INT32_MIN : INT32_MAX);
    /* Scalar-only workers never query the 32-bit array proof range. */
    if (ps->iv_type.base == TY_I64 && !ps->narrays) start = last = 0;
    else if (last > INT32_MAX || last < INT32_MIN || start < INT32_MIN || start > INT32_MAX)
        return "unsupported iteration range";
    if (!ps->inclusive) last += down ? 1 : -1;
    CfAffineEnv env = {g_cf.nodes, g_cf.consts, end, g_cf.const_count, ps->facts, ps->nfacts,
                       (int32_t)(down ? last : start), (int32_t)(down ? start : last), first};
    bool shared_read = false;
    for (uint32_t i = first; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        CfMemoryAccess m = cf_memory_access(n);
        if (m.effects & (CF_MEM_ORDERED | CF_MEM_UNKNOWN)) return "ordered or unknown memory effect";
        if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) return "shared argument";
        if (n->op == OP_EXTERN_CALL && !par_safe_extern(n->imm)) return "unproven external call";
        if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) {
            uint8_t effects = par_summary(n->imm);
            if ((effects & PAR_UNSAFE) || !par_private_args(i, &g_cf.cores[n->imm])) return "unproven private arguments";
            if (effects & PAR_SHARED_READ) shared_read = true;
        }
        if (!(m.effects & (CF_MEM_READ | CF_MEM_WRITE))) continue;
        if (n->in0 >= i) return "unknown memory base";
        const Node *base = &g_cf.nodes[n->in0];
        if (base->op == OP_STACK_ADDR) continue;
        if (!ps->narrays && !(m.effects & CF_MEM_WRITE)) continue;
        CfAffine a;
        if (!cf_affine_bytes(&env, n, &a)) return "unproven affine offset";
        ParCap *cap = NULL;
        unsigned budget = 64;
        for (uint16_t w = n->in0; w < i && budget; ) {
            budget--;
            base = &g_cf.nodes[w];
            if (base->op == OP_FFLOP_RD) {
                for (unsigned j = 0; j < ps->narrays; j++)
                    if (ps->arrays[j]->slot == base->imm) cap = ps->arrays[j];
                if (cap) break;
                w = cf_affine_definition(&env, w);
                continue;
            }
            /* Pointer arithmetic has already scaled the displacement to bytes. */
            if (base->op == OP_ADD || base->op == OP_SUB) {
                CfAffine d;
                if (!cf_affine_eval(&env, base->in1, &budget, &d) ||
                    (base->op == OP_SUB && !cf_affine_scale(d, -1, &d)) ||
                    !cf_affine_add(a, d, &a)) return "unproven pointer offset";
            } else if (base->op != OP_COPY) break;
            w = base->in0;
        }
        if (!cap) return "unproven array base";
        if (!cf_access_window_add(&cap->window, a, (m.effects & CF_MEM_WRITE) != 0))
            return "inconsistent array strides";
    }
    for (unsigned i = 0; i < ps->narrays; i++) {
        const ParCap *a = ps->arrays[i];
        if (!a->window.seen) return "no direct array access";
        if (!cf_access_window_disjoint(&a->window, ps->step_c))
            return "overlapping iteration ranges";
        if (shared_read && a->window.written && !a->fresh)
            return "callee may read the output array";
        for (unsigned j = 0; j < i; j++) {
            const ParCap *b = ps->arrays[j];
            if (!a->window.written && !b->window.written) continue;
            /* An unpublished allocation cannot already be reachable through
             * a different capture. Two names for the same wire still alias. */
            if (a->source == b->source) return "same array capture";
        }
        if (ps->needs_guard) {
            CfAffine v = a->window.bytes;
            par_bind_constant(a->stride, v.stride);
            par_bind_constant(a->low, v.lo);
            par_bind_constant(a->high, v.hi);
            par_bind_constant(a->readonly, !a->window.written);
            if ((v.stride < 0) != down) {
                Node *lo = &g_cf.nodes[a->first_mul], *hi = &g_cf.nodes[a->last_mul];
                uint16_t first_iv = lo->in0;
                lo->in0 = hi->in0;
                hi->in0 = first_iv;
            }
        }
    }
    return NULL;
}

static bool par_unit_range_i32(const ParSite *ps) {
    return !ps->dynamic_start && ps->init_c == 0 && ps->step_c == 1 && !ps->inclusive &&
           (ps->bound_is_const ? ps->bound_c >= 0 && ps->bound_c <= INT32_MAX
                               : ps->caps[0].type.base == TY_I32);
}

/* Resolve derived bases and actual writes in the IR. */
static bool par_candidate_accesses(ParSite *ps) {
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *cap = &ps->caps[i];
        if (!cap->type.ptr_depth) continue;
        if (cap->type.ptr_depth != 1 || cap->red_op || cap->type.volatile_quals)
            return false;
        ps->arrays[ps->narrays++] = cap;
    }
    if (ps->narrays) {
        if (!ps->bound_is_const && ps->caps[0].type.base != TY_I32) return false;
        /* Fab uses i64 indices. A zero-based unit range below an i32
         * extent fits the affine proof domain without narrowing the IV. */
        if (ps->iv_type.base != TY_I32 &&
            !(ps->iv_type.base == TY_I64 && par_unit_range_i32(ps)))
            return false;
    }
    const Token *t = g_cf.tokens;
    uint32_t end = ps->body_end;
    if (ident_modified_in_tokens(ps->body_pos, end, ps->iv_name) ||
        par_decls_name(ps->body_pos, end, ps->iv_name)) return false;
    for (uint32_t p = ps->body_pos; p < end; p++) {
        if (t[p].kind == TOK_IDENT) {
            CfStr name = tok_name(&t[p]);
            int global = cf_synth_find_symbol(SYM_GLOBAL, name);
            int ext = cf_synth_find_symbol(SYM_EXTERN, name);
            if (global >= 0 && (ps->narrays || g_cf.globals[global].type.ptr_depth ||
                                ident_modified_in_tokens(ps->body_pos, end, name))) return false;
            if (ext >= 0 && g_cf.externs[ext].is_var) return false;
            if (global >= 0 && p+1 < end && t[p+1].kind == TOK_LBRACK) {
                uint32_t q = for_clause_end(p+2, TOK_RBRACK);
                if (q+1 < end && (t[q+1].kind == TOK_ASSIGN ||
                    (t[q+1].kind >= TOK_PLUSEQ && t[q+1].kind <= TOK_RSHIFTEQ))) return false;
            }
        }
        if (!ps->narrays) continue;
        if (t[p].kind == TOK_ARROW) return false;
        /* A data-dependent inner walk cannot supply a bounded induction
         * fact. Avoid speculatively outlining its moving subscripts. */
        if (t[p].kind == TOK_KW_WHILE || t[p].kind == TOK_KW_DO) {
            for (uint32_t q = p+1; q+2 < end; q++)
                if (t[q].kind == TOK_LBRACK && t[q+1].kind == TOK_IDENT &&
                    ident_modified_in_tokens(p, end, tok_name(&t[q+1]))) return false;
        }
        /* Permit bit masks such as (x + y) & 31, never &array[i]. */
        if (t[p].kind == TOK_AMP && (p + 1 >= end || t[p + 1].kind != TOK_INT)) {
            if (p + 1 >= end || t[p+1].kind != TOK_IDENT ||
                cf_synth_find_local(tok_name(&t[p+1])) >= 0) return false;
        }
        if (t[p].kind != TOK_IDENT) continue;
        for (unsigned j = 0; j < ps->narrays; j++)
            if (tok_is_ident_eq(&t[p], ps->arrays[j]->name) &&
                (p + 1 >= end || (t[p+1].kind != TOK_LBRACK && t[p+1].kind != TOK_PLUS &&
                                  t[p+1].kind != TOK_MINUS))) return false;
    }
    return true;
}

static uint16_t par_binary(uint8_t op, uint16_t a, uint16_t b) {
    return emit_node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}

static uint16_t par_compare(uint8_t cc, uint16_t a, uint16_t b) {
    return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a, b, WIRE_NONE, 0);
}

/* The signed 32-bit IV and stride product fits a word. Address wrap
 * reverses the unsigned ordering implied by the displacement sign. */
static uint16_t par_endpoint(uint16_t base, uint16_t iv, uint16_t stride, uint16_t bias,
                             uint16_t *mul, uint16_t *ok) {
    *mul = par_binary(OP_MUL, iv, stride);
    uint16_t offset = par_binary(OP_ADD, *mul, bias);
    uint16_t addr = par_binary(OP_ADD, base, offset);
    uint16_t negative = par_compare(CC_LT, offset, emit_const_int(0));
    uint16_t below = par_compare(CC_LO, addr, base);
    *ok = par_binary(OP_AND, *ok, par_compare(CC_EQ, negative, below));
    return addr;
}

static uint16_t par_guard_chunks(const ParSite *ps, uint16_t start, uint16_t distance, uint16_t chunks) {
    uint16_t lo[CF_PAR_MAX_CAPS], hi[CF_PAR_MAX_CAPS];
    uint16_t ok = par_compare(CC_LT, emit_const_int(0), distance);
    uint16_t span = par_binary(OP_SUB, distance, emit_const_int(1));
    bool down = ps->step_c < 0;
    int64_t magnitude = down ? -ps->step_c : ps->step_c;
    if (magnitude > 1) {
        uint16_t step = emit_const_int(magnitude);
        span = par_binary(OP_MUL, par_binary(OP_SDIV, span, step), step);
    }
    uint16_t last = par_binary(down ? OP_SUB : OP_ADD, start, span);
    for (unsigned i = 0; i < ps->narrays; i++) {
        ParCap *a = ps->arrays[i];
        a->stride = emit_const_int(0);
        a->low = emit_const_int(0);
        a->high = emit_const_int(0);
        a->readonly = emit_const_int(0);
        lo[i] = par_endpoint(a->source, start, a->stride, a->low, &a->first_mul, &ok);
        hi[i] = par_endpoint(a->source, last, a->stride, a->high, &a->last_mul, &ok);
        for (unsigned j = 0; j < i; j++) {
            uint16_t inputs = par_binary(OP_AND, a->readonly, ps->arrays[j]->readonly);
            uint16_t before = par_compare(CC_LO, hi[i], lo[j]);
            uint16_t after = par_compare(CC_LO, hi[j], lo[i]);
            ok = par_binary(OP_AND, ok, par_binary(OP_OR, inputs, par_binary(OP_OR, before, after)));
        }
    }
    /* One chunk sets the worker's IV step to the original source step.
     * Running 32 cyclic chunks on one thread would still reorder writes. */
    return emit_node(OP_MUX, FLAG_PURE, 0, chunks, emit_const_int(1), ok, 0);
}

/* The runtime budgets 16 work units per worker. Discount a flat loop,
 * then credit the approximate inner trip counts, saturating at full cost.
 * Unknown inner bounds keep the original dispatch budget. */
static uint8_t par_work_shift(uint32_t first, uint32_t end) {
    unsigned weight = end - first, credit = 0;
    const Token *t = g_cf.tokens;
    for (uint32_t p = first; p + 1 < end; p++) {
        if (t[p].kind == TOK_KW_WHILE || t[p].kind == TOK_KW_DO) return 0;
        if (t[p].kind == TOK_IDENT && t[p+1].kind == TOK_LPAREN) weight += 128;
        if (t[p].kind != TOK_KW_FOR) continue;
        uint32_t q = for_clause_end(p+2, TOK_SEMI);
        if (q+4 >= end || t[q+4].kind != TOK_SEMI || t[q+3].kind != TOK_INT) return 0;
        /* Round the estimated work up so a nearly full batch can use
         * all available workers, e.g. 240 expensive samples per row. */
        int64_t n = t[q+3].val;
        if (n > 1) for (n--; n && credit < 13; n >>= 1) credit++;
    }
    unsigned shift = weight <= 48 ? 13 : weight <= 128 ? 11 : 8;
    return credit < shift ? shift - credit : 0;
}

/* Buffer reports until dependence checks have committed a lowering pass.
 * A failed speculative outline must never print an acceptance. */
typedef struct {
    uint32_t line;
    const char *reason;
    const ParSite *site;
} ParReport;

static ParReport s_par_reports[1024];
static uint32_t s_par_reports_used;

static ParReport *par_begin_report(void) {
    if (!g_cf.explain_parallel) return NULL;
    unsigned i = s_par_reports_used++;
    if (i >= sizeof(s_par_reports) / sizeof(s_par_reports[0])) return NULL;
    s_par_reports[i] = (ParReport){cur_line(), s_in_par_synth ? "nested region" :
                                   "specialized loop lowering", NULL};
    return &s_par_reports[i];
}

static void par_print_reports(void) {
    for (unsigned i = 0; i < s_par_reports_used; i++) {
        if (i >= sizeof(s_par_reports) / sizeof(s_par_reports[0])) {
            fprintf(stderr, "[parallel] omitted %u further loops\n", s_par_reports_used - i);
            break;
        }
        const ParReport *r = &s_par_reports[i];
        const ParSite *ps = r->site;
        fprintf(stderr, "[parallel] line %u ", r->line);
        if (!ps) {
            fprintf(stderr, "serial (%s)\n", r->reason);
            continue;
        }
        fprintf(stderr, "outlined %s", g_cf.cores[ps->core_id].name);
        if (ps->narrays > 1)
            fprintf(stderr, " arrays=%u %s", ps->narrays,
                    ps->needs_guard ? "runtime alias check" : "static separation");
        for (unsigned j = 0; j < ps->narrays; j++) {
            CfAffine window = ps->arrays[j]->window.bytes;
            fprintf(stderr, " stride=%lld span=%lld bytes",
                    (long long)window.stride * ps->step_c,
                    (long long)window.hi - window.lo + 1);
        }
        if (ps->nred) fprintf(stderr, " %u integer reduction%s", ps->nred, ps->nred == 1 ? "" : "s");
        fprintf(stderr, " worker threshold=%u trips\n", 32u << ps->work_shift);
    }
}

static const char *s_par_reject = "ok";
#define PAR_REJECT(r) do { \
    s_par_reject = (r); \
    if (cf_safe_getenv("CF_PAR_DIAG")) \
        fprintf(stderr, "[par] %-20s line=%u iv=%.*s REJECT: %s\n", \
                s_cur_core->name, g_cf.tokens[body_pos].line, \
                (int)iv_name.len, iv_name.ptr, (r)); \
    return false; \
} while (0)

static bool try_synth_parallel_for(uint32_t body_pos, uint32_t body_end,
                                   CfStr iv_name, const LocalVar *iv_loc,
                                   bool bound_is_const, int64_t bound_c,
                                   const LocalVar *bound_loc,
                                   int64_t init_c, int64_t step_c, bool inclusive, bool dynamic_start,
                                   uint32_t prev_locals, bool multi_only) {
    if (iv_loc < &s_locals[prev_locals]) PAR_REJECT("loop counter visible after join");
    if (cf_ptr_size() != 8) PAR_REJECT("requires 64-bit range checks");
    if (g_cf.target_arch != HOST_ARCH || (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        PAR_REJECT("requires hosted native runtime");
    if (!g_cf.par_threads || g_cf.par_unroll) PAR_REJECT("threading disabled");
    if (s_in_par_synth) PAR_REJECT("nested");                     /* no nested regions */
    if (CF_CSTR_PREFIX(s_cur_core->name, "__cf_par_")) PAR_REJECT("in par core");
    if (s_par_site_count >= CF_PAR_MAX_SITES) PAR_REJECT("max sites");
    if (!par_cap_ok(iv_loc->type)) PAR_REJECT("iv type");
    if (g_cf.node_count + 4096 >= MAX_NODES) PAR_REJECT("node budget");
    if (s_cur_core->local_mem_bytes > 8192) PAR_REJECT("stack budget");
    if (par_body_has_escaping_flow(body_pos, body_end)) PAR_REJECT("escaping flow");
    /* Struct/union locals make the declaration scan unreliable: refuse. */
    for (uint32_t p = body_pos; p < body_end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_STRUCT || tk == TOK_KW_UNION) PAR_REJECT("struct in body");
    }

    ParSite *ps = &s_par_sites[s_par_site_count];
    memset(ps, 0, sizeof(*ps));
    ps->body_pos = body_pos;
    ps->body_end = body_end;
    ps->scope = s_current_scope;
    ps->iv_name = iv_name;
    ps->iv_type        = iv_loc->type;
    if (iv_loc->type.base == TY_I32 && (inclusive || dynamic_start || step_c < 0) &&
        (bound_is_const ? bound_c > INT32_MAX : bound_loc->type.base != TY_I32))
        PAR_REJECT("unsupported inclusive width");
    ps->inclusive = inclusive;
    ps->dynamic_start = dynamic_start;
    ps->compare = step_c < 0 ? (inclusive ? CC_GE : CC_GT) : (inclusive ? CC_LE : CC_LT);
    ps->init_c         = init_c;
    ps->step_c         = step_c;
    ps->bound_is_const = bound_is_const ? 1 : 0;
    ps->bound_c        = bound_c;

    ps->work_shift = par_work_shift(body_pos, body_end);
    int64_t limit = bound_c;
    int64_t magnitude = step_c < 0 ? -step_c : step_c;
    if (!dynamic_start && (bound_is_const || slot_const_value(bound_loc->slot, &limit))) {
        int64_t distance;
        if (__builtin_sub_overflow(step_c < 0 ? init_c : limit, step_c < 0 ? limit : init_c, &distance))
            PAR_REJECT("trip count overflow");
        if (distance <= ((32LL << ps->work_shift) - 1) * magnitude - inclusive)
            PAR_REJECT("too little work for two workers");
    }

    /* The bound is evaluated in the outlined core, so capture it if dynamic. */
    if (!bound_is_const) {
        if (!bound_loc || !par_cap_ok(bound_loc->type)) PAR_REJECT("unsupported bound");
        ps->bound_name = s_local_names[bound_loc - s_locals];
        if (!par_add_capture(ps, ps->bound_name, bound_loc->type, false)) PAR_REJECT("capture limit");
    }

    /* ---- Capture scan: every outer local the body touches must be captured
     *      read-only, or be a pure reduction target. ---- */
    for (uint32_t p = body_pos; p < body_end; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        if (p+1 < body_end && g_cf.tokens[p+1].kind == TOK_LPAREN) {
            int core = cf_synth_find_symbol(SYM_CORE, nm);
            int ext = cf_synth_find_symbol(SYM_EXTERN, nm);
            if (core >= 0 && (par_summary(core) & PAR_UNSAFE)) PAR_REJECT("impure callee");
            if (ext >= 0 && !par_safe_extern(ext)) PAR_REJECT("impure call");
        }
        if (cf_str_eq(nm, iv_name)) continue;
        int li = cf_synth_find_local(nm);
        if (li < 0) continue;  /* body-local, global or function */
        unsigned j = 0;
        while (j < ps->ncaps && !cf_str_eq(ps->caps[j].name, nm)) j++;
        if (j < ps->ncaps) continue;
        if (par_decls_name(body_pos, body_end, nm)) PAR_REJECT("shadowed capture");
        LocalVar *lv = &s_locals[li];
        if (lv->on_stack || !par_cap_ok(lv->type)) PAR_REJECT("uncapturable local");

        uint8_t op = par_reduction(body_pos, body_end, nm);
        if (!op && ident_modified_in_tokens(body_pos, body_end, nm)) PAR_REJECT("modified capture");
        if (op && ty_is_float(lv->type)) PAR_REJECT("floating-point reduction");
        if (!par_add_capture(ps, nm, lv->type, op)) PAR_REJECT("capture limit");
    }

    if (multi_only && ps->nred < 2) return false;
    if (!par_candidate_accesses(ps)) PAR_REJECT("unproven pointer independence");

    if (s_par_previous_count >= 0) {
        int i = 0;
        while (i < s_par_previous_count && s_par_previous[i].body != body_pos) i++;
        if (i == s_par_previous_count) PAR_REJECT("unproven memory dependence");
        if (s_par_previous[i].reason) PAR_REJECT(s_par_previous[i].reason);
    }
    /* ---- Reserve the outlined core ---- */
    if (g_cf.core_count >= MAX_CORES) PAR_REJECT("core capacity");
    int cid = (int)g_cf.core_count++;
    IPCore *pc = &g_cf.cores[cid];
    cf_reset_core(pc);
    snprintf(pc->name, sizeof(pc->name), "__cf_par_%u", s_par_site_count);
    sym_index_add(SYM_CORE, cid, cf_str_cstr(pc->name));
    pc->ret_type   = make_type(TY_I64);
    pc->num_params = 3;
    pc->param_offset = cf_reserve_param_types(pc->num_params);
    CType *params = g_cf.param_types + pc->param_offset;
    params[0] = make_type(TY_I64);
    params[1] = make_type(TY_I64);
    params[2] = cf_ptr_to(make_type(TY_VOID));
    pc->is_defined = 1;
    pc->state      = CF_CORE_SYNTHESIZED;
    pc->is_static  = 1;

    ps->core_id  = cid;
    uint32_t partial_bytes = ps->nred * CF_PAR_CHUNKS * 8u;
    uint32_t capture = partial_bytes;
    ps->ctx_size = partial_bytes + (ps->ncaps - ps->nred + dynamic_start) * 8u;
    if (!ps->ctx_size) ps->ctx_size = 8;

    /* ---- Call site: ctx on the caller's stack ---- */
    uint32_t ctx_off = (s_cur_core->local_mem_cursor + 15u) & ~15u;
    s_cur_core->local_mem_cursor = ctx_off + ps->ctx_size;
    if (s_cur_core->local_mem_cursor > s_cur_core->local_mem_bytes)
        s_cur_core->local_mem_bytes = s_cur_core->local_mem_cursor;
    uint16_t ctxp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)ctx_off);

    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *c = &ps->caps[i];
        if (c->red_op) continue;
        c->ctx_off = capture;
        capture += 8u;
        int li = cf_synth_find_local(c->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        int64_t value;
        if (is_unroll_int_var(lv) && slot_const_value(lv->slot, &value) &&
            value >= INT32_MIN && value <= INT32_MAX) {
            c->value = (int32_t)value;
            c->known = true;
        }
        uint16_t w = read_flop(lv->slot);
        if (c->type.ptr_depth) {
            c->source = w;
            c->fresh = par_fresh_allocation(w);
        }
        par_ctx_store(ctxp, c->ctx_off, c->type, w);
    }

    uint16_t start = dynamic_start ? read_flop(iv_loc->slot) : emit_const_int(init_c);
    if (dynamic_start) par_ctx_store(ctxp, ps->ctx_size - 8, make_type(TY_I64), start);
    uint16_t bound = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t trips_w = step_c < 0 ? par_binary(OP_SUB, start, bound) : par_binary(OP_SUB, bound, start);
    if (inclusive) trips_w = par_binary(OP_ADD, trips_w, emit_const_int(1));

    uint16_t distance = trips_w;
    unsigned shift = ps->work_shift;
    /* Round a dynamic loop's step down to a power of two for a cheap
     * upper bound on trips. The estimate never controls loop termination. */
    for (int64_t step = magnitude; step > 1 && shift < 62; step >>= 1) shift++;
    if (shift)
        trips_w = emit_node(OP_ASR_IMM, FLAG_PURE, shift, trips_w, WIRE_NONE, WIRE_NONE, 0);
    uint16_t body_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
    uint16_t nch_w    = emit_const_int(CF_PAR_CHUNKS);

    unsigned unknown = 0;
    for (unsigned i = 0; i < ps->narrays; i++) unknown += !ps->arrays[i]->fresh;
    ps->needs_guard = unknown > 1;
    if (ps->needs_guard) nch_w = par_guard_chunks(ps, start, distance, nch_w);
    if (iv_loc->type.base == TY_I64) {
        /* Leave room for inactive lanes and the last cyclic increment.
         * Near either limit use the original step, even for empty ranges. */
        int64_t margin = magnitude * CF_PAR_CHUNKS;
        uint16_t edge = emit_const_int(step_c < 0 ? INT64_MIN + margin : INT64_MAX - margin);
        uint8_t cc = step_c < 0 ? CC_GE : CC_LE;
        uint16_t ok = par_binary(OP_AND, par_compare(cc, start, edge), par_compare(cc, bound, edge));
        nch_w = emit_node(OP_MUX, FLAG_PURE, 0, nch_w, emit_const_int(1), ok, 0);
    }
    /* A single chunk writes only the first partial of each reduction. */
    if (ps->nred && (ps->needs_guard || iv_loc->type.base == TY_I64))
        emit_zero_stack_bytes(ctx_off, partial_bytes);
    uint16_t argw[4] = { body_ptr, nch_w, ctxp, trips_w };
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t an = emit_node(OP_ARG, 0, i, argw[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    int eid = par_get_extern_id();
    flush_dirty_flops();
    emit_node(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);

    /* Fold each accumulator with its own operator and original value. */
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *rc = &ps->caps[i];
        if (!rc->red_op) continue;
        int li = cf_synth_find_local(rc->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint8_t mk = type_to_mem_kind(rc->type);
        uint16_t acc = read_flop(lv->slot);
        for (uint32_t c = 0; c < CF_PAR_CHUNKS; c++) {
            uint16_t part = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                      (int32_t)(rc->ctx_off + c * 8u));
            acc = par_binary(rc->red_op, acc, part);
        }
        write_flop(lv->slot, coerce_wire(acc, make_type(TY_I64), lv->type));
    }

    if (cf_safe_getenv("CF_PAR_DIAG")) {
        fprintf(stderr, "[par] %-20s line=%u iv=%.*s READY: %s (caps=%u%s)\n",
                s_cur_core->name, g_cf.tokens[body_pos].line,
                (int)iv_name.len, iv_name.ptr, pc->name, ps->ncaps,
                ps->nred ? ", reduction" : "");
    }
    s_par_site_count++;
    return true;
}

/* ============================================================================
 * Spatial unrolling (--verilog --parallel=N, --par-unroll=N)
 *
 * For RTL there are no threads: the same idea becomes N independent copies of
 * the body evaluated in one FSM state, i.e. N datapath lanes sharing a clock --
 * HLS `UNROLL`. Only straight-line, memory-free, call-free bodies qualify: the
 * module has a single external memory port, so two accesses cannot share a
 * cycle, and a call would need a second FSM instance wired to this one.
 *
 * The transformation is target-independent, so the same code path backs
 * --par-unroll=N on a native target, which is what makes it testable by
 * differential comparison against the serial build.
 * ============================================================================ */
static bool par_body_unrollable(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACK) return false;                    /* memory access */
        if (tk == TOK_KW_IF || tk == TOK_KW_FOR || tk == TOK_KW_WHILE ||
            tk == TOK_KW_DO || tk == TOK_KW_SWITCH || tk == TOK_QUEST ||
            tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE || tk == TOK_KW_GOTO ||
            tk == TOK_KW_RETURN) return false;                 /* not straight-line */
        if (tk == TOK_IDENT && p + 1 < e && g_cf.tokens[p + 1].kind == TOK_LPAREN) {
            CfStr nm = tok_name(&g_cf.tokens[p]);
            /* only intrinsics that become pure ops, never a real call */
            if (!cf_str_eq(nm, CF_STR_LIT("sqrt")) && !cf_str_eq(nm, CF_STR_LIT("fabs")) && !cf_str_eq(nm, CF_STR_LIT("floor")) &&
                !cf_str_eq(nm, CF_STR_LIT("abs"))) return false;
        }
    }
    return true;
}

/* Emit: group loop of N lanes, then a serial tail loop. */
static bool try_synth_unroll_for(uint32_t body_pos, uint32_t body_end,
                                 const LocalVar *iv_loc,
                                 bool bound_is_const, int64_t bound_c,
                                 const LocalVar *bound_loc, int64_t step_c,
                                 int nlanes) {
    if (nlanes < 2 || nlanes > 8) return false;
    if (!par_body_unrollable(body_pos, body_end)) return false;
    if (!bound_is_const && !bound_loc) return false;
    if (g_cf.node_count + 2048 >= MAX_NODES) return false;

    uint16_t iv_slot = iv_loc->slot;
    int64_t  span    = (int64_t)(nlanes - 1) * step_c;
    uint32_t node_lo = g_cf.node_count;

    uint32_t lbl_top  = alloc_label();
    uint32_t lbl_tail = alloc_label();
    uint32_t lbl_end  = alloc_label();

    /* helper: bound wire */
    #define PAR_BOUND_W() (bound_is_const ? emit_const_int(bound_c) \
                                          : read_flop(bound_loc->slot))

    /* entry guard: if !(i + span < bound) -> tail */
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, iv, emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    /* The loop head must re-read its operands from the flip-flops: the wire
     * cache describes this basic block only. */
    emit_block_label(lbl_top);

    /* N independent lanes: all see their own value of the induction variable */
    for (int k = 0; k < nlanes; k++) {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_cursor;

        uint16_t base = read_flop(iv_slot);
        uint16_t ivk  = (k == 0) ? base
                                 : emit_node(OP_ADD, FLAG_PURE, 0, base,
                                             emit_const_int((int64_t)k * step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivk, word_int_type(false), iv_loc->type));
        cf_token_pos = body_pos;
        synth_stmt();

        /* release per-lane block locals so the next lane starts clean */
        if (s_cur_core->local_mem_cursor == saved_lmem) {
            for (uint16_t q = saved_nloc; q < s_cur_core->num_locals; q++) {
                s_var_wire[q]  = WIRE_NONE;
                s_var_dirty[q] = 0;
            }
            s_cur_core->num_locals    = saved_nloc;
            s_cur_core->num_int_flops = saved_nif;
            s_cur_core->num_fp_flops  = saved_nff;
        }
        /* restore the lane's base so the next lane starts from the same i */
        if (k + 1 < nlanes) write_flop(iv_slot, base);
    }

    /* i += step (last lane held i + span), then close the group */
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));

        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(iv_slot),
                                emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        emit_cond_branch(OP_BRNZ, c, lbl_top);
    }
    #undef PAR_BOUND_W

    /* serial tail: handles the remainder when the trip count is not a multiple */
    emit_label(lbl_tail);
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t bw = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
    }
    {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_cursor;
        (void)saved_nloc; (void)saved_nif; (void)saved_nff; (void)saved_lmem;
        cf_token_pos = body_pos;
        synth_stmt();
    }
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));
        flush_dirty_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    emit_label(lbl_end);
    flush_and_invalidate_flops();

    s_cur_core->par_unrolled    = (uint8_t)nlanes;
    s_cur_core->par_unroll_start = node_lo;
    s_cur_core->par_unroll_end   = g_cf.node_count;
    cf_token_pos = body_end;
    return true;
}

/* Escaped-local prescan for an outlined body. Conservative: any `&ident` makes
 * that local stack-resident, which is always correct (only slower). Pass B's
 * prescan_escaped_locals() is bounded by the function braces, which do not exist
 * around an arbitrary loop body, so the range is explicit here. */
static void par_prescan_escaped(uint32_t s, uint32_t e) {
    reset_escaped_names();
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_AMP) continue;
        /* `&x` and the macro-friendly `&(x)` / `&((x))`.  A false positive
         * here only forces the local to stack storage, so no cast/binary
         * disambiguation is needed. */
        uint32_t q = p + 1, open = 0;
        while (q < e && g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
        if (q >= e || g_cf.tokens[q].kind != TOK_IDENT) continue;
        bool wrapped = true;
        for (uint32_t k = 0; k < open; k++) {
            if (q + 1 + k >= e || g_cf.tokens[q + 1 + k].kind != TOK_RPAREN) {
                wrapped = false;
                break;
            }
        }
        if (wrapped) record_escaped_name(tok_name(&g_cf.tokens[q]));
    }
}

/* Append one local to the outlined core (params and captures are locals here). */
static LocalVar *par_new_local(CfStr name, CType ty) {
    if (s_cur_core->num_locals >= MAX_LOCALS) cf_die(0, "parallel region: too many flip-flops");
    bool is_fp = ty_is_float(ty);
    uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(ty),
    });
    cf_flop_count(s_cur_core, is_fp);
    LocalVar *lv = push_local(name);
    memset(lv, 0, sizeof(*lv));
    lv->asm_reg    = -1; /* Captures and loop indices live in slots, never physical register zero. */
    lv->type       = ty;
    lv->slot       = slot;
    lv->on_stack   = 0;
    lv->global_idx = -1;
    s_var_wire[slot]  = WIRE_NONE;
    s_var_dirty[slot] = 0;
    return lv;
}

/* Synthesize every recorded parallel region, after all function cores. */
static void synth_parallel_sites(void) {
    for (uint32_t si = 0; si < s_par_site_count; si++) {
        ParSite *ps = &s_par_sites[si];
        IPCore *core = &g_cf.cores[ps->core_id];

        s_cur_core_id = ps->core_id;
        s_cur_core    = core;
        core->start_node      = g_cf.node_count;
        core->num_locals      = 0;
        core->num_int_flops   = 0;
        core->num_fp_flops    = 0;
        core->local_mem_bytes = 0;
        core->local_mem_cursor = 0;
        s_local_count    = 0;
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_loop_sp        = 0;
        s_if_body_depth  = 0;
        s_user_lbl_count = s_user_lbl_base = s_user_lbl_highwater = 0;
        var_cache_reset();

        par_prescan_escaped(ps->body_pos, ps->body_end);

        par_new_local(CF_STR_LIT("__cf_chunk"),   make_type(TY_I64));
        par_new_local(CF_STR_LIT("__cf_nchunks"), make_type(TY_I64));
        LocalVar *lv_ctx = par_new_local(CF_STR_LIT("__cf_ctx"), make_type(TY_VOID));
        lv_ctx->type.ptr_depth = 1;
        uint16_t ctx_slot = lv_ctx->slot;

        /* Seed captures from the caller's context block. */
        for (uint32_t i = 0; i < ps->ncaps; i++) {
            ParCap *c = &ps->caps[i];
            LocalVar *lv = par_new_local(c->name, c->type);
            c->slot = lv->slot;
            if (c->known)
                par_add_fact(ps, lv->slot, core->start_node, MAX_NODES,
                             (CfAffine){0, c->value, c->value});
            if (c->red_op) {
                write_flop(lv->slot, emit_const_int(0));
                continue;
            }
            uint8_t mk = type_to_mem_kind(c->type);
            uint8_t fl = (mk == MEM_F64) ? (FLAG_FLOAT | FLAG_PURE) : FLAG_PURE;
            uint16_t v = emit_node(OP_MEM_LD, fl, MEM_AUX(mk, 0), read_flop(ctx_slot),
                                   WIRE_NONE, WIRE_NONE, (int32_t)c->ctx_off);
            write_flop(lv->slot, v);
        }
        flush_and_invalidate_flops();

        LocalVar *lv_iv = par_new_local(ps->iv_name, ps->iv_type);
        uint16_t iv_slot = lv_iv->slot;

        int bi = ps->bound_is_const ? -1 : cf_synth_find_local(ps->bound_name);
        int limit_slot = bi < 0 ? -1 : s_locals[bi].slot;
        uint16_t ch = read_flop(0);
        uint16_t i0;
        /* Partition [0,n) at floor(n * chunk / nchunks). Adjacent chunks
         * share only a boundary, so unit-stride writes stay cache-local.
         * Array bounds fit i32 and chunk counts are small, so both products
         * fit i64. A single chunk preserves serial order on alias fallback. */
        bool contiguous = ps->narrays && par_unit_range_i32(ps);
        if (contiguous) {
            uint16_t n = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(limit_slot);
            uint16_t count = read_flop(1);
            uint16_t next = par_binary(OP_ADD, ch, emit_const_int(1));
            i0 = par_binary(OP_SDIV, par_binary(OP_MUL, n, ch), count);
            uint16_t end = par_binary(OP_SDIV, par_binary(OP_MUL, n, next), count);
            limit_slot = alloc_temp_int_slot();
            emit_node(OP_FFLOP_WR, 0, 0, end, WIRE_NONE, WIRE_NONE, limit_slot);
        } else {
            uint16_t m = par_binary(OP_MUL, ch, emit_const_int(ps->step_c));
            uint16_t start = ps->dynamic_start
                ? emit_node(OP_MEM_LD, 0, MEM_I64, read_flop(ctx_slot), WIRE_NONE, WIRE_NONE, ps->ctx_size - 8)
                : emit_const_int(ps->init_c);
            i0 = par_binary(OP_ADD, m, start);
        }
        write_flop(iv_slot, i0);
        flush_and_invalidate_flops();

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t iv0, bw0;
        iv0 = read_flop(iv_slot);
        bw0 = limit_slot < 0 ? emit_const_int(ps->bound_c) : read_flop(limit_slot);
        uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, ps->compare, iv0, bw0, WIRE_NONE, 0);
        emit_cond_branch(OP_BRZ, c0, lbl_end);
        emit_label(lbl_top);

        uint32_t prev_locals = s_local_count;
        s_break_lbl[s_loop_sp]       = lbl_end;
        s_cont_lbl[s_loop_sp]        = lbl_step;
        s_loop_is_switch[s_loop_sp]  = 0;
        s_loop_local_base[s_loop_sp] = (uint16_t)s_local_count;
        s_loop_sp++;
        cf_token_pos = ps->body_pos;
        uint32_t prev_type_scope = s_current_scope;
        s_current_scope = ps->scope;
        uint32_t first = g_cf.node_count;
        par_add_fact(ps, iv_slot, first, MAX_NODES, (CfAffine){1,0,0});
        s_par_body = ps;
        s_in_par_synth = true;
        synth_stmt();
        s_in_par_synth = false;
        s_par_body = NULL;
        ps->rejected = par_prove_window(ps, first, g_cf.node_count);
        s_current_scope = prev_type_scope;
        s_local_count = prev_locals;
        s_loop_sp--;

        emit_block_label(lbl_step);

        uint16_t ivc = read_flop(iv_slot);
        uint16_t str = contiguous ? emit_const_int(1)
                                  : par_binary(OP_MUL, read_flop(1), emit_const_int(ps->step_c));
        uint16_t ivn = emit_node(OP_ADD, FLAG_PURE, 0, ivc, str, WIRE_NONE, 0);
        write_flop(iv_slot, ivn);
        flush_dirty_flops();
        /* if (i < bound) goto top */
        uint16_t ivc2 = read_flop(iv_slot);
        uint16_t bw2  = limit_slot < 0 ? emit_const_int(ps->bound_c) : read_flop(limit_slot);
        uint16_t c2   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, ps->compare, ivc2, bw2, WIRE_NONE, 0);
        emit_cond_branch(OP_BRNZ, c2, lbl_top);
        emit_label(lbl_end);

        if (ps->nred) {
            uint16_t off = par_binary(OP_MUL, read_flop(0), emit_const_int(8));
            uint16_t addr = par_binary(OP_ADD, read_flop(ctx_slot), off);
            for (uint32_t i = 0; i < ps->ncaps; i++) {
                ParCap *rc = &ps->caps[i];
                if (rc->red_op) par_ctx_store(addr, rc->ctx_off, rc->type, read_flop(rc->slot));
            }
        }
        flush_and_invalidate_flops();
        emit_node(OP_RET, FLAG_PURE, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);

        core->local_mem_cursor = (core->local_mem_cursor + 15u) & ~15u;
        if (core->local_mem_cursor > core->local_mem_bytes) core->local_mem_bytes = core->local_mem_cursor;
        core->end_node = g_cf.node_count;
    }
}

/* Split a two-statement body at the first top-level ';'.  Returns the start of
 * the second statement, or 0 when the body is not exactly two statements. */
static uint32_t simd_split_pair2(uint32_t in_s, uint32_t in_e) {
    int depth = 0;
    for (uint32_t k = in_s; k < in_e; k++) {
        uint16_t kind = g_cf.tokens[k].kind;
        if (kind == TOK_LPAREN || kind == TOK_LBRACE || kind == TOK_LBRACK) depth++;
        else if (kind == TOK_RPAREN || kind == TOK_RBRACE || kind == TOK_RBRACK) depth--;
        else if (kind == TOK_SEMI && depth == 0) {
            if (k + 1 < in_e && g_cf.tokens[in_e - 1].kind == TOK_SEMI)
                return k + 1;
            return 0;
        }
    }
    return 0;
}

static const char *s_simd_reason = "unmatched_shape";

/* Exclusive limit on chunk starts. Subtracting the last lane's offset
 * must never turn a short or empty range into a full SIMD or unrolled loop.
 * For signed word bounds a wrapped result is greater than the original. */
static uint16_t chunk_bound_limit(uint16_t bound_w, uint16_t gap, const LocalVar *iv,
                                  const LocalVar *bound) {
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bound_w, gap, WIRE_NONE, 0);
    if (iv_cmp_cc(iv) == CC_LO) {
        uint16_t under = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO,
                                   bound_w, gap, WIRE_NONE, 0);
        lim = emit_node(OP_MUX, FLAG_PURE, 0, emit_const_int(0), lim, under, 0);
    } else if ((!bound || bound->type.base == TY_I64) &&
               !(g_cf.nodes[bound_w].flags & FLAG_NONNEG)) {
        uint16_t under = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                                   lim, bound_w, WIRE_NONE, 0);
        lim = emit_node(OP_MUX, FLAG_PURE, 0, emit_const_int(INT64_MIN), lim, under, 0);
    }
    return lim;
}

typedef struct {
    SimdArr arr;
    LocalVar *offset;
    int32_t literal_offset;
    bool fp16;
} SimdRow;

static uint16_t emit_simd_row_base(const SimdRow *row);
static bool match_simd_reduction(uint32_t start, uint32_t end, CfStr iv, LocalVar *iv_loc,
                                 LocalVar *bound, SimdRow *x, SimdRow *y, bool *dot);
static bool try_synth_axpy(uint32_t start, uint32_t end, uint32_t body_pos,
                           CfStr iv_name, LocalVar *iv_loc, bool bound_is_const,
                           int64_t bound_c, LocalVar *bound_loc);

static bool match_scaled_row(uint32_t start, uint32_t end, CfStr iv, CfStr *dst,
                             CfStr *x, CfStr *weight, CfStr *scale,
                             LocalVar *iv_loc, SimdRow *packed, bool *residual);

static void strip_range_parens(uint32_t *s, uint32_t *e) {
    for (;;) {
        if (*s >= *e || g_cf.tokens[*s].kind != TOK_LPAREN ||
            g_cf.tokens[*e - 1].kind != TOK_RPAREN) return;
        int depth = 0;
        bool encloses = true;
        for (uint32_t i = *s; i < *e; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK) {
                depth--;
                if (!depth && i != *e - 1) { encloses = false; break; }
            }
        }
        if (!encloses) return;
        (*s)++;
        (*e)--;
    }
}

/* Match a local scalar or literal, including cast wrappers emitted by
 * numeric frontends such as ((float)(2.0)). */
static bool match_scalar_range(uint32_t s, uint32_t e, CfStr *name,
                               bool *literal, double *value) {
    *literal = false;
    for (;;) {
        strip_range_parens(&s, &e);
        if (s + 2 < e && g_cf.tokens[s].kind == TOK_LPAREN &&
            (g_cf.tokens[s + 1].kind == TOK_KW_FLOAT ||
             g_cf.tokens[s + 1].kind == TOK_KW_DOUBLE) &&
            g_cf.tokens[s + 2].kind == TOK_RPAREN) {
            s += 3;
            continue;
        }
        break;
    }
    bool negative = false;
    if (s + 1 < e && g_cf.tokens[s].kind == TOK_MINUS) { negative = true; s++; }
    if (s + 1 != e) return false;
    if (!negative && g_cf.tokens[s].kind == TOK_IDENT) {
        *name = tok_name(&g_cf.tokens[s]);
        return true;
    }
    if (g_cf.tokens[s].kind == TOK_FLOAT) {
        memcpy(value, &g_cf.tokens[s].val, 8);
        if (negative) *value = -*value;
        *literal = true;
        return true;
    }
    if (g_cf.tokens[s].kind == TOK_INT) {
        *value = (double)g_cf.tokens[s].val;
        if (negative) *value = -*value;
        *literal = true;
        return true;
    }
    return false;
}

static bool match_broadcast_term(uint32_t s, uint32_t e, CfStr iv_name,
                                 CfStr *arr_name, bool *scaled, CfStr *scalar_name,
                                 bool *literal, double *value, bool *scalar_left) {
    *scaled = false;
    *scalar_name = (CfStr){0};
    *literal = false;
    *value = 0.0;
    *scalar_left = false;
    strip_range_parens(&s, &e);
    if (e == s + 4 && tok_is_arr_iv(s, iv_name, arr_name)) return true;
    int depth = 0;
    uint32_t mul = e, muls = 0;
    for (uint32_t i = s; i < e; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
        else if (!depth && k == TOK_STAR) { mul = i; muls++; }
    }
    if (muls != 1) return false;
    uint32_t ls = s, le = mul, rrs = mul + 1, rre = e;
    strip_range_parens(&ls, &le);
    strip_range_parens(&rrs, &rre);
    if (le == ls + 4 && tok_is_arr_iv(ls, iv_name, arr_name)) {
        if (!match_scalar_range(rrs, rre, scalar_name, literal, value)) return false;
        *scaled = true;
        *scalar_left = false;
        return true;
    }
    if (rre == rrs + 4 && tok_is_arr_iv(rrs, iv_name, arr_name)) {
        if (!match_scalar_range(ls, le, scalar_name, literal, value)) return false;
        *scaled = true;
        *scalar_left = true;
        return true;
    }
    return false;
}

static bool match_int_scalar_range(uint32_t s, uint32_t e, CfStr *name,
                                   bool *literal, int64_t *value) {
    *literal = false;
    *name = (CfStr){0};
    *value = 0;
    strip_range_parens(&s, &e);
    bool negative = false;
    if (s + 1 < e && g_cf.tokens[s].kind == TOK_MINUS) { negative = true; s++; }
    if (s + 1 != e) return false;
    if (!negative && g_cf.tokens[s].kind == TOK_IDENT) {
        *name = tok_name(&g_cf.tokens[s]);
        return true;
    }
    if (g_cf.tokens[s].kind == TOK_INT) {
        *value = negative ? -g_cf.tokens[s].val : g_cf.tokens[s].val;
        *literal = true;
        return true;
    }
    return false;
}

static bool match_product_range(uint32_t s, uint32_t e, CfStr iv_name,
                                CfStr *a_name, CfStr *b_name) {
    strip_range_parens(&s, &e);
    int depth = 0;
    uint32_t mul = e, muls = 0;
    for (uint32_t i = s; i < e; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
        else if (!depth && k == TOK_STAR) { mul = i; muls++; }
    }
    if (muls != 1) return false;
    uint32_t ls = s, le = mul, rrs = mul + 1, rre = e;
    strip_range_parens(&ls, &le);
    strip_range_parens(&rrs, &rre);
    return le == ls + 4 && tok_is_arr_iv(ls, iv_name, a_name) &&
           rre == rrs + 4 && tok_is_arr_iv(rrs, iv_name, b_name);
}

/* Predicated reductions require an explicit destination. Never enable
 * them through a host probe or in a JIT that could execute locally. */
static bool predicated_dot_target(void) {
    if (!(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_HOSTED_EXE))) return false;
    if (g_cf.target_arch == ARCH_X64) {
        const char *cpu = cf_safe_getenv("CF_X64_CPU");
        return cpu && !strcmp(cpu, "v4") && !cf_safe_getenv("CF_X64_NO_AVX") &&
               !cf_safe_getenv("CF_X64_NO_FMA");
    }
    if (g_cf.target_arch != ARCH_ARM64) return false;
    const char *cpu = cf_safe_getenv("CF_ARM64_CPU");
    return cpu && (!strcmp(cpu, "sve") || !strcmp(cpu, "sve2"));
}

/* Four independent FP32 dots share one input load per vector. Only the
 * reduction locals are modified, so read-only streams may overlap. */
static bool four_dots(uint32_t start, uint32_t end, uint32_t body, CfStr name,
                      LocalVar *iv, LocalVar *bound) {
    if (end - start != 48 || body >= start || !sum_register(bound) || !sum_register(iv) ||
        iv->type.base != TY_I64 || bound->type.base != TY_I32 ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64)) return false;
    const char *rows = cf_safe_getenv("CF_SIMD_DOT_ROWS");
    if (!rows || strcmp(rows, "4")) return false;
    SimdRow x[4], w[4];
    int acc[4], vec[4];
    for (int j = 0; j < 4; j++) {
        uint32_t i = start + 12*j;
        bool dot;
        if (g_cf.tokens[i].kind != TOK_IDENT || g_cf.tokens[i+1].kind != TOK_PLUSEQ ||
            g_cf.tokens[i+11].kind != TOK_SEMI ||
            !match_simd_reduction(i+2, i+11, name, iv, bound, &x[j], &w[j], &dot) ||
            !dot || x[j].arr.base_ty != TY_F32 || w[j].arr.base_ty != TY_F32 ||
            x[j].arr.is_glob || x[j].arr.on_stack || x[j].offset || x[j].literal_offset ||
            x[j].arr.id != x[0].arr.id || w[j].offset || w[j].literal_offset) return false;
        int local = cf_synth_find_local(tok_name(&g_cf.tokens[i]));
        if (local < 0) return false;
        LocalVar *v = &s_locals[local];
        if (v->global_idx >= 0 || v->on_stack || v->type.base != TY_F32 || v->type.ptr_depth ||
            v->type.is_array || v->type.volatile_quals || v->type.atomic_level) return false;
        acc[j] = v->slot;
        for (int k = 0; k < j; k++) if (acc[k] == acc[j]) return false;
    }
    uint8_t kind = x[0].arr.vec_kind, vf = FLAG_PURE | FLAG_FLOAT, sf = vf | FLAG_F32;
    int lanes = x[0].arr.lanes;
    uint32_t loop = alloc_label(), tail = alloc_label(), done = alloc_label();
    uint16_t limit = emit_node(OP_SUB, FLAG_PURE, 0, read_flop(bound->slot),
                               emit_const_int(lanes-1), WIRE_NONE, 0);
    uint16_t ok = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, read_flop(iv->slot), limit, WIRE_NONE, 0);
    emit_cond_branch(OP_BRZ, ok, tail);
    uint16_t zero = emit_node(OP_VSPLAT, vf, kind, emit_const_f32(0), WIRE_NONE, WIRE_NONE, 0);
    for (int j = 0; j < 4; j++) {
        vec[j] = alloc_temp_vec_slot(kind);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, zero, WIRE_NONE, WIRE_NONE, vec[j]);
    }
    emit_block_label(loop);
    uint16_t pos = read_flop(iv->slot), bytes = emit_simd_scaled_iv(pos, 2);
    uint16_t xp = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(x), bytes, WIRE_NONE, 0);
    uint16_t input = emit_node(OP_VLOAD, vf, kind, xp, WIRE_NONE, WIRE_NONE, 0);
    for (int j = 0; j < 4; j++) {
        uint16_t wp = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(&w[j]), bytes, WIRE_NONE, 0);
        uint16_t weight = emit_node(OP_VLOAD, vf, kind, wp, WIRE_NONE, WIRE_NONE, 0);
        uint16_t old = emit_node(OP_FFLOP_RD, vf, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vec[j]);
        uint16_t val = emit_node(OP_VFMA, vf, kind, input, weight, old, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, val, WIRE_NONE, WIRE_NONE, vec[j]);
    }
    uint16_t next = emit_node(OP_ADD, FLAG_PURE, 0, pos, emit_const_int(lanes), WIRE_NONE, 0);
    write_flop(iv->slot, next);
    limit = emit_node(OP_SUB, FLAG_PURE, 0, read_flop(bound->slot), emit_const_int(lanes-1), WIRE_NONE, 0);
    emit_cond_branch(OP_BRNZ, emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, next, limit, WIRE_NONE, 0), loop);
    for (int j = 0; j < 4; j++) {
        uint16_t v = emit_node(OP_FFLOP_RD, vf, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vec[j]);
        uint16_t sum = emit_node(OP_VHSUM, sf, kind, v, WIRE_NONE, WIRE_NONE, 0);
        write_flop(acc[j], emit_node(OP_FADD, sf, 0, read_flop(acc[j]), sum, WIRE_NONE, 0));
    }
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body, iv, false, 0, bound, tail, done);
    return true;
}

static bool try_synth_simd_for_impl(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    s_simd_reason = "unmatched_shape";
    if (g_cf.no_sse) { s_simd_reason = "no_sse"; return false; }   /* -mno-sse: scalarize like GCC */
    if (g_cf.cli_flags & CLI_VERILOG) { s_simd_reason = "verilog"; return false; }
    /* The SIMD templates emit their own arithmetic, which would bypass the
     * per-operation overflow checks; keep those loops scalar when enabled. */
    if (s_check_overflow) { s_simd_reason = "overflow_check"; return false; }
    if (g_cf.target_arch == ARCH_RV64) { s_simd_reason = "no_simd_arch"; return false; }
    if (g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_Z80 ||
        g_cf.target_arch == ARCH_6502 || g_cf.target_arch == ARCH_M68K ||
        cf_target_int16() || g_cf.target_arch == ARCH_PDP11 ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 || g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_SH2 ||
        g_cf.target_arch == ARCH_S390X || g_cf.target_arch == ARCH_X86 ||
        g_cf.target_arch == ARCH_LOONGARCH64 || g_cf.target_arch == ARCH_6809 || g_cf.target_arch == ARCH_65816)
        { s_simd_reason = "no_simd_arch"; return false; }
    if (g_cf.target_arch == ARCH_LLVM) { s_simd_reason = "llvm_backend"; return false; }
    if (g_cf.target_arch == ARCH_WASM) { s_simd_reason = "wasm_mvp"; return false; }
    if (g_cf.target_arch == ARCH_JVM)  { s_simd_reason = "jvm_scalar"; return false; }
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL))
        { s_simd_reason = "x64_bare_metal"; return false; }
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) { s_simd_reason = "locals_full"; return false; }
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
    if (in_len < 6 || g_cf.tokens[in_e - 1].kind != TOK_SEMI) { s_simd_reason = "body_too_short"; return false; }

    CfStr n0, n1, n2;

    if (!bound_is_const && four_dots(in_s, in_e, body_pos, iv_name, iv_loc, bound_loc)) return true;

    /* --- V1: 64B/iter SIMD Fill: dst[iv] = const_or_var; --- */
    if (in_len >= 6 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        SimdArr dst;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
            bool is_fp_arr = dst.base_ty == TY_F32 || dst.base_ty == TY_F64;
            bool is_int_arr = dst.base_ty == TY_I8 || dst.base_ty == TY_U8 ||
                              dst.base_ty == TY_I32 || dst.base_ty == TY_U32 ||
                              dst.base_ty == TY_I64 || dst.base_ty == TY_U64;
            uint32_t rs = in_s + 5, re = in_e - 1;
            strip_range_parens(&rs, &re);
            CfStr vname = {0};
            bool literal = false;
            double fp_c = 0.0;
            int64_t iv_c = 0;
            bool ok_val = false;
            LocalVar *vloc = NULL;
            if (is_fp_arr && match_scalar_range(rs, re, &vname, &literal, &fp_c)) {
                ok_val = true;
            } else if (is_int_arr && match_int_scalar_range(rs, re, &vname, &literal, &iv_c)) {
                ok_val = true;
            }
            if (ok_val && !literal) {
                int vi = cf_synth_find_local(vname);
                if (vi >= 0 && !s_locals[vi].on_stack && s_locals[vi].type.ptr_depth == 0 &&
                    !s_locals[vi].type.is_array && &s_locals[vi] != iv_loc && &s_locals[vi] != bound_loc &&
                    is_fp_arr == ty_is_float(s_locals[vi].type)) {
                    vloc = &s_locals[vi];
                } else ok_val = false;
            }
            if (ok_val) {
                int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                int chunks = step_e / dst.lanes;
                int cur_slot = alloc_temp_int_slot();
                int end_slot = alloc_temp_int_slot();
                int vec_slot = alloc_temp_vec_slot(dst.vec_kind);
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst   = emit_const_int(step_e - 1);
                uint16_t lim   = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                uint16_t iv0   = read_flop(iv_loc->slot);
                uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t scalar_w;
                if (vloc) {
                    scalar_w = coerce_wire(read_flop(vloc->slot), vloc->type, make_type(dst.base_ty));
                } else if (dst.base_ty == TY_F32) {
                    scalar_w = emit_const_f32((float)fp_c);
                } else if (dst.base_ty == TY_F64) {
                    int64_t fbits = 0; memcpy(&fbits, &fp_c, 8);
                    scalar_w = emit_const_f64(fbits);
                } else {
                    scalar_w = emit_const_int(iv_c);
                }
                uint16_t vs   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
                uint16_t base = emit_simd_arr_base(&dst);
                uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(iv0, dst.elem_sh), WIRE_NONE, 0);
                uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(lim, dst.elem_sh), WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, vec_slot);
                emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                emit_block_label(lbl_vec);
                {
                    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t vv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vec_slot);
                    for (int u = 0; u < chunks; u++) {
                        emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, u * (int32_t)cf_vec_bytes(dst.vec_kind));
                    }
                    uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                    uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, kstp, WIRE_NONE, 0);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t base2 = emit_simd_arr_base(&dst);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, cp, base2, WIRE_NONE, 0);
                    uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                    write_flop(iv_loc->slot, niv);
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V2 & V3: 64B/iter SIMD Copy (`dst[iv] = src[iv]`) or In-Place Op (`dst[iv] op= src[iv]`) --- */
    if (in_len == 10 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        tok_is_arr_iv(in_s + 5, iv_name, &n1)) {
        uint16_t aop = g_cf.tokens[in_s + 4].kind;
        SimdArr dst, src;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
            dst.elem_sz == src.elem_sz &&
            dst.vec_kind == src.vec_kind &&
            dst.base_ty == src.base_ty &&
            (aop == TOK_ASSIGN ||
             ((aop == TOK_PIPEEQ || aop == TOK_AMPEQ || aop == TOK_CARETEQ) &&
              dst.base_ty != TY_F32 && dst.base_ty != TY_F64) ||
             ((aop == TOK_PLUSEQ || aop == TOK_MINUSEQ) && dst.vec_kind != VEC_I8x16 && dst.base_ty == src.base_ty) ||
             (aop == TOK_STAREQ && (dst.vec_kind == VEC_I32x4 || dst.vec_kind == VEC_F32x4 || dst.vec_kind == VEC_F64x2) &&
              dst.base_ty == src.base_ty))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
            int chunks = step_e / dst.lanes;
            int d_slot = alloc_temp_int_slot();
            int s_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t sb = emit_simd_arr_base(&src);
            if (!(dst.is_glob && src.is_glob && dst.id != src.id)) {
                emit_simd_alias_guard(db, sb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
            }
            uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
            uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
            uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
            uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
            uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
            emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                    uint16_t vs = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vo = vs;
                    if (aop != TOK_ASSIGN) {
                        uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                        if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ) {
                            uint8_t bkind = (aop == TOK_AMPEQ) ? 0 : (aop == TOK_PIPEEQ ? 1 : 2);
                            vo = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, bkind, vd, vs, WIRE_NONE, 0);
                        } else {
                            uint8_t vop = (aop == TOK_PLUSEQ) ? OP_VADD : (aop == TOK_MINUSEQ ? OP_VSUB : OP_VMUL);
                            vo = emit_node(vop, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vd, vs, WIRE_NONE, 0);
                        }
                    }
                    emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                }
                uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t sb2  = emit_simd_arr_base(&src);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                write_flop(iv_loc->slot, niv);
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V4e: in-place scalar compound assignment: dst[iv] (+=|-=|*=) k --- */
    if (in_len >= 7 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        (g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ ||
         g_cf.tokens[in_s + 4].kind == TOK_MINUSEQ ||
         g_cf.tokens[in_s + 4].kind == TOK_STAREQ) &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        CfStr scalar_name = {0};
        bool literal = false;
        double literal_value = 0.0;
        int64_t int_value = 0;
        SimdArr dst;
        LocalVar *scal = NULL;
        uint16_t aop = g_cf.tokens[in_s + 4].kind;
        bool fp = false, integer = false;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
            fp = dst.base_ty == TY_F32 || dst.base_ty == TY_F64;
            integer = dst.base_ty == TY_I32 || dst.base_ty == TY_I64;
        }
        if ((fp || integer) &&
            (fp ? match_scalar_range(rs, re, &scalar_name, &literal, &literal_value)
                : match_int_scalar_range(rs, re, &scalar_name, &literal, &int_value)) &&
            !(literal && dst.base_ty == TY_I32 &&
              (int_value < INT32_MIN || int_value > INT32_MAX)) &&
            ((literal && (fp || integer)) || (!literal &&
             simd_scalar_local(scalar_name, iv_loc, bound_loc, dst.base_ty, &scal) &&
             scal->global_idx < 0 && !scal->type.volatile_quals && !scal->type.atomic_level))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
            int chunks = step_e / dst.lanes;
            int d_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int v_slot = alloc_temp_vec_slot(dst.vec_kind);
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t scalar_w;
            if (literal) {
                if (dst.base_ty == TY_F32) scalar_w = emit_const_f32((float)literal_value);
                else if (dst.base_ty == TY_F64) { int64_t bits = 0; memcpy(&bits, &literal_value, 8); scalar_w = emit_const_f64(bits); }
                else scalar_w = emit_const_int(int_value);
            } else scalar_w = read_flop(scal->slot);
            uint16_t vv = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vv, WIRE_NONE, WIRE_NONE, v_slot);
            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, emit_simd_scaled_iv(iv0, dst.elem_sh), WIRE_NONE, 0);
            uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, db, emit_simd_scaled_iv(lim, dst.elem_sh), WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t mv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                    uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                    uint8_t vop = aop == TOK_PLUSEQ ? OP_VADD : aop == TOK_MINUSEQ ? OP_VSUB : OP_VMUL;
                    uint16_t vo = emit_node(vop, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vd, mv, WIRE_NONE, 0);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                }
                uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, ndp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t dp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t db2  = emit_simd_arr_base(&dst);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, dp, db2, WIRE_NONE, 0);
                uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                write_flop(iv_loc->slot, niv);
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V4d: unary negation, flipping sign bits without touching NaN payloads --- */
    if (in_len >= 11 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        bool neg = rs < re && g_cf.tokens[rs].kind == TOK_MINUS;
        if (neg) { rs++; strip_range_parens(&rs, &re); }
        SimdArr dst, src;
        if (neg && re == rs + 4 && tok_is_arr_iv(rs, iv_name, &n1) &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
            (dst.base_ty == TY_F32 || dst.base_ty == TY_F64) &&
            dst.elem_sz == src.elem_sz && dst.vec_kind == src.vec_kind &&
            dst.base_ty == src.base_ty) {
            int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
            int chunks = step_e / dst.lanes;
            int d_slot = alloc_temp_int_slot();
            int s_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int m_slot = alloc_temp_vec_slot(dst.vec_kind);
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t sb = emit_simd_arr_base(&src);
            if (!(dst.is_glob && src.is_glob && dst.id != src.id))
                emit_simd_alias_guard(db, sb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
            uint16_t mask_w;
            if (dst.base_ty == TY_F32) mask_w = emit_const_f32(-0.0f);
            else { double z = -0.0; int64_t bits = 0; memcpy(&bits, &z, 8); mask_w = emit_const_f64(bits); }
            uint16_t vm = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, mask_w, WIRE_NONE, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vm, WIRE_NONE, WIRE_NONE, m_slot);
            uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
            uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
            uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
            uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
            uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
            emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t mv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, m_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vo = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, vx, mv, WIRE_NONE, 0);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                }
                uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t sb2  = emit_simd_arr_base(&src);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                write_flop(iv_loc->slot, niv);
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V4f: scaled array plus an unscaled array: dst = x*k +/- z --- */
    if (in_len >= 12 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        int depth = 0;
        uint32_t plus = re, pluses = 0;
        for (uint32_t i = rs; i < re; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
            else if (!depth && (k == TOK_PLUS || k == TOK_MINUS)) { plus = i; pluses++; }
        }
        if (pluses == 1) {
            CfStr xa = {0}, ya = {0}, sx = {0}, sy = {0};
            bool xs = false, ys = false, xlit = false, ylit = false;
            bool xleft = false, yleft = false;
            double xval = 0.0, yval = 0.0;
            if (match_broadcast_term(rs, plus, iv_name, &xa, &xs, &sx, &xlit, &xval, &xleft) &&
                match_broadcast_term(plus + 1, re, iv_name, &ya, &ys, &sy, &ylit, &yval, &yleft) &&
                xs != ys) {
                bool left_scaled = xs;
                CfStr aname = left_scaled ? xa : ya;
                CfStr bname = left_scaled ? ya : xa;
                CfStr sname = left_scaled ? sx : sy;
                bool slit = left_scaled ? xlit : ylit;
                double svalue = left_scaled ? xval : yval;
                SimdArr dst, arr_a, arr_b;
                LocalVar *scal = NULL;
                if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
                    resolve_simd_arr(aname, iv_loc, bound_loc, &arr_a) &&
                    resolve_simd_arr(bname, iv_loc, bound_loc, &arr_b) &&
                    (dst.base_ty == TY_F32 || dst.base_ty == TY_F64) &&
                    dst.elem_sz == arr_a.elem_sz && dst.elem_sz == arr_b.elem_sz &&
                    dst.vec_kind == arr_a.vec_kind && dst.vec_kind == arr_b.vec_kind &&
                    dst.base_ty == arr_a.base_ty && dst.base_ty == arr_b.base_ty &&
                    (slit || (simd_scalar_local(sname, iv_loc, bound_loc, dst.base_ty, &scal) &&
                              scal->global_idx < 0 && !scal->type.volatile_quals && !scal->type.atomic_level))) {
                    int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                    int chunks = step_e / dst.lanes;
                    int d_slot = alloc_temp_int_slot();
                    int a_slot = alloc_temp_int_slot();
                    int b_slot = alloc_temp_int_slot();
                    int e_slot = alloc_temp_int_slot();
                    int s_slot = alloc_temp_vec_slot(dst.vec_kind);
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    uint16_t db = emit_simd_arr_base(&dst);
                    uint16_t ab = emit_simd_arr_base(&arr_a);
                    uint16_t bb = emit_simd_arr_base(&arr_b);
                    if (!(dst.is_glob && arr_a.is_glob && dst.id != arr_a.id))
                        emit_simd_alias_guard(db, ab, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    if (!(dst.is_glob && arr_b.is_glob && dst.id != arr_b.id))
                        emit_simd_alias_guard(db, bb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    uint16_t scalar_w;
                    if (slit) {
                        if (dst.base_ty == TY_F32) scalar_w = emit_const_f32((float)svalue);
                        else { int64_t bits = 0; memcpy(&bits, &svalue, 8); scalar_w = emit_const_f64(bits); }
                    } else scalar_w = read_flop(scal->slot);
                    uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, s_slot);
                    uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
                    uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
                    uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
                    uint16_t a0 = emit_node(OP_ADD, FLAG_PURE, 0, ab, scaled_iv, WIRE_NONE, 0);
                    uint16_t b0 = emit_node(OP_ADD, FLAG_PURE, 0, bb, scaled_iv, WIRE_NONE, 0);
                    uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, ab, scaled_lim, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, a0, WIRE_NONE, WIRE_NONE, a_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, b0, WIRE_NONE, WIRE_NONE, b_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
                    emit_block_label(lbl_vec);
                    {
                        uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                        uint16_t ap = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                        uint16_t bp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, b_slot);
                        uint16_t sv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                        for (int u = 0; u < chunks; u++) {
                            int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                            uint16_t va = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, ap, WIRE_NONE, WIRE_NONE, off);
                            uint16_t vb = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, bp, WIRE_NONE, WIRE_NONE, off);
                            uint16_t vo;
                            if (g_cf.tokens[plus].kind == TOK_PLUS) {
                                vo = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sv, va, vb, 0);
                            } else {
                                uint16_t t = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sv, va, WIRE_NONE, 0);
                                vo = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, dst.vec_kind,
                                               left_scaled ? t : vb, left_scaled ? vb : t, WIRE_NONE, 0);
                            }
                            emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                        }
                        uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                        uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                        uint16_t nap = emit_node(OP_ADD, FLAG_PURE, 0, ap, kstp, WIRE_NONE, 0);
                        uint16_t nbp = emit_node(OP_ADD, FLAG_PURE, 0, bp, kstp, WIRE_NONE, 0);
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, nap, WIRE_NONE, WIRE_NONE, a_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, nbp, WIRE_NONE, WIRE_NONE, b_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nap, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint16_t ap   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                        uint16_t ab2  = emit_simd_arr_base(&arr_a);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, ap, ab2, WIRE_NONE, 0);
                        uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                        write_flop(iv_loc->slot, niv);
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V4g: array product plus a scalar or array: dst = x*y +/- b/z --- */
    if (in_len >= 12 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        int depth = 0;
        uint32_t plus = re, pluses = 0;
        for (uint32_t i = rs; i < re; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
            else if (!depth && (k == TOK_PLUS || k == TOK_MINUS)) { plus = i; pluses++; }
        }
        if (pluses == 1) {
            CfStr pa = {0}, pb = {0}, oa = {0};
            bool lprod = match_product_range(rs, plus, iv_name, &pa, &pb);
            CfStr pa2 = {0}, pb2 = {0};
            bool rprod = match_product_range(plus + 1, re, iv_name, &pa2, &pb2);
            if (lprod != rprod) {
                if (rprod) { pa = pa2; pb = pb2; }
                bool prod_left = lprod;
                uint32_t os = prod_left ? plus + 1 : rs;
                uint32_t oe = prod_left ? re : plus;
                strip_range_parens(&os, &oe);
                bool other_array = oe == os + 4 && tok_is_arr_iv(os, iv_name, &oa);
                CfStr sname = {0};
                bool slit = false;
                double svalue = 0.0;
                bool other_scalar = !other_array &&
                    match_scalar_range(os, oe, &sname, &slit, &svalue);
                SimdArr dst, arr_a, arr_b, arr_o;
                LocalVar *scal = NULL;
                if ((other_array || other_scalar) &&
                    resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
                    resolve_simd_arr(pa, iv_loc, bound_loc, &arr_a) &&
                    resolve_simd_arr(pb, iv_loc, bound_loc, &arr_b) &&
                    (other_array ? resolve_simd_arr(oa, iv_loc, bound_loc, &arr_o) : true) &&
                    (dst.base_ty == TY_F32 || dst.base_ty == TY_F64) &&
                    dst.elem_sz == arr_a.elem_sz && dst.elem_sz == arr_b.elem_sz &&
                    dst.vec_kind == arr_a.vec_kind && dst.vec_kind == arr_b.vec_kind &&
                    dst.base_ty == arr_a.base_ty && dst.base_ty == arr_b.base_ty &&
                    (other_array ? (dst.elem_sz == arr_o.elem_sz && dst.vec_kind == arr_o.vec_kind &&
                                     dst.base_ty == arr_o.base_ty)
                                 : (slit || (simd_scalar_local(sname, iv_loc, bound_loc, dst.base_ty, &scal) &&
                                             scal->global_idx < 0 && !scal->type.volatile_quals && !scal->type.atomic_level))) &&
                    !(other_scalar && other_array)) {
                    int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                    int chunks = step_e / dst.lanes;
                    int d_slot = alloc_temp_int_slot();
                    int a_slot = alloc_temp_int_slot();
                    int b_slot = alloc_temp_int_slot();
                    int o_slot = alloc_temp_int_slot();
                    int e_slot = alloc_temp_int_slot();
                    int s_slot = alloc_temp_vec_slot(dst.vec_kind);
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    uint16_t db = emit_simd_arr_base(&dst);
                    uint16_t ab = emit_simd_arr_base(&arr_a);
                    uint16_t bb = emit_simd_arr_base(&arr_b);
                    uint16_t ob = other_array ? emit_simd_arr_base(&arr_o) : WIRE_NONE;
                    if (!(dst.is_glob && arr_a.is_glob && dst.id != arr_a.id))
                        emit_simd_alias_guard(db, ab, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    if (!(dst.is_glob && arr_b.is_glob && dst.id != arr_b.id))
                        emit_simd_alias_guard(db, bb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    if (other_array && !(dst.is_glob && arr_o.is_glob && dst.id != arr_o.id))
                        emit_simd_alias_guard(db, ob, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    uint16_t scalar_w = WIRE_NONE;
                    if (!other_array) {
                        if (slit) {
                            if (dst.base_ty == TY_F32) scalar_w = emit_const_f32((float)svalue);
                            else { int64_t bits = 0; memcpy(&bits, &svalue, 8); scalar_w = emit_const_f64(bits); }
                        } else scalar_w = read_flop(scal->slot);
                    }
                    uint16_t vs = WIRE_NONE;
                    if (!other_array) {
                        vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, s_slot);
                    }
                    uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
                    uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, scaled_iv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, a_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, bb, scaled_iv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, b_slot);
                    if (other_array)
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ob, scaled_iv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, o_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, scaled_lim, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    emit_block_label(lbl_vec);
                    {
                        uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                        uint16_t ap = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                        uint16_t bp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, b_slot);
                        uint16_t op = other_array ? emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, o_slot) : WIRE_NONE;
                        uint16_t sv = other_array ? WIRE_NONE : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                        for (int u = 0; u < chunks; u++) {
                            int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                            uint16_t va = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, ap, WIRE_NONE, WIRE_NONE, off);
                            uint16_t vb = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, bp, WIRE_NONE, WIRE_NONE, off);
                            uint16_t prod = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, va, vb, WIRE_NONE, 0);
                            uint16_t other = other_array
                                ? emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, op, WIRE_NONE, WIRE_NONE, off)
                                : sv;
                            uint16_t vo;
                            if (g_cf.tokens[plus].kind == TOK_PLUS) {
                                vo = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, prod, other, WIRE_NONE, 0);
                            } else if (prod_left) {
                                vo = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, prod, other, WIRE_NONE, 0);
                            } else {
                                vo = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, other, prod, WIRE_NONE, 0);
                            }
                            emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                        }
                        uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                        uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                        uint16_t nap = emit_node(OP_ADD, FLAG_PURE, 0, ap, kstp, WIRE_NONE, 0);
                        uint16_t nbp = emit_node(OP_ADD, FLAG_PURE, 0, bp, kstp, WIRE_NONE, 0);
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, nap, WIRE_NONE, WIRE_NONE, a_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, nbp, WIRE_NONE, WIRE_NONE, b_slot);
                        if (other_array) {
                            uint16_t nop = emit_node(OP_ADD, FLAG_PURE, 0, op, kstp, WIRE_NONE, 0);
                            emit_node(OP_FFLOP_WR, 0, 0, nop, WIRE_NONE, WIRE_NONE, o_slot);
                        }
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nap, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint16_t ap   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                        uint16_t ab2  = emit_simd_arr_base(&arr_a);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, ap, ab2, WIRE_NONE, 0);
                        uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                        write_flop(iv_loc->slot, niv);
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V4b: broadcast scalar add/sub: dst[iv] = src[iv] (+|-) k or k (+) src[iv] --- */
    if (in_len >= 12 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        int depth = 0;
        uint32_t oi = re, ops = 0;
        for (uint32_t i = rs; i < re; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
            else if (!depth && (k == TOK_PLUS || k == TOK_MINUS || k == TOK_STAR)) {
                oi = i; ops++;
            }
        }
        bool arr_left = false, arr_right = false;
        if (ops == 1) {
            uint32_t ls = rs, le = oi, rrs = oi + 1, rre = re;
            strip_range_parens(&ls, &le);
            strip_range_parens(&rrs, &rre);
            arr_left = le == ls + 4 && tok_is_arr_iv(ls, iv_name, &n1);
            arr_right = rre == rrs + 4 && tok_is_arr_iv(rrs, iv_name, &n1);
            if (arr_left && arr_right) arr_left = arr_right = false;
        }
        if (ops == 1 && (arr_left || arr_right)) {
            uint16_t op = g_cf.tokens[oi].kind;
            uint32_t ss = arr_left ? oi + 1 : rs;
            uint32_t se = arr_left ? re : oi;
            CfStr scalar_name = {0};
            bool literal = false;
            double literal_value = 0.0;
            int64_t int_value = 0;
            SimdArr dst, src;
            LocalVar *scal = NULL;
            bool fp = false, integer = false;
            if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
                fp = dst.base_ty == TY_F32 || dst.base_ty == TY_F64;
                integer = dst.base_ty == TY_I32 || dst.base_ty == TY_I64;
            }
            if ((fp || integer) &&
                (fp ? match_scalar_range(ss, se, &scalar_name, &literal, &literal_value)
                    : match_int_scalar_range(ss, se, &scalar_name, &literal, &int_value)) &&
                (op == TOK_PLUS || op == TOK_MINUS || (op == TOK_STAR && (literal || integer))) &&
                !(literal && dst.base_ty == TY_I32 &&
                  (int_value < INT32_MIN || int_value > INT32_MAX)) &&
                resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
                dst.elem_sz == src.elem_sz && dst.vec_kind == src.vec_kind &&
                dst.base_ty == src.base_ty &&
                ((literal && (fp || integer)) || (!literal &&
                 simd_scalar_local(scalar_name, iv_loc, bound_loc, dst.base_ty, &scal) &&
                 scal->global_idx < 0 && !scal->type.volatile_quals && !scal->type.atomic_level))) {
                int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                int chunks = step_e / dst.lanes;
                int d_slot = alloc_temp_int_slot();
                int s_slot = alloc_temp_int_slot();
                int e_slot = alloc_temp_int_slot();
                int v_slot = alloc_temp_vec_slot(dst.vec_kind);
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst = emit_const_int(step_e - 1);
                uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                uint16_t iv0 = read_flop(iv_loc->slot);
                uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t db = emit_simd_arr_base(&dst);
                uint16_t sb = emit_simd_arr_base(&src);
                if (!(dst.is_glob && src.is_glob && dst.id != src.id))
                    emit_simd_alias_guard(db, sb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                uint16_t scalar_w;
                if (literal) {
                    if (dst.base_ty == TY_F32) scalar_w = emit_const_f32((float)literal_value);
                    else if (dst.base_ty == TY_F64) { int64_t bits = 0; memcpy(&bits, &literal_value, 8); scalar_w = emit_const_f64(bits); }
                    else scalar_w = emit_const_int(int_value);
                } else scalar_w = read_flop(scal->slot);
                uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind,
                                        scalar_w, WIRE_NONE, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);
                uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
                uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
                uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
                uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
                uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
                emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
                emit_block_label(lbl_vec);
                {
                    uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                    uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                    uint16_t vv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
                    for (int u = 0; u < chunks; u++) {
                        int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                        uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                        uint16_t vo;
                        if (op == TOK_PLUS) vo = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vv, vx, WIRE_NONE, 0);
                        else if (op == TOK_STAR) vo = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vv, vx, WIRE_NONE, 0);
                        else if (arr_left) vo = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vx, vv, WIRE_NONE, 0);
                        else vo = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vv, vx, WIRE_NONE, 0);
                        emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                    }
                    uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                    uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                    uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                    uint16_t sb2  = emit_simd_arr_base(&src);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                    uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                    write_flop(iv_loc->slot, niv);
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V4c: broadcast scale+bias: dst[iv] = src[iv] * k (+|-) b --- */
    if (in_len >= 12 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
        g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
        uint32_t rs = in_s + 5, re = in_e - 1;
        strip_range_parens(&rs, &re);
        int depth = 0;
        uint32_t plus = re, pluses = 0;
        for (uint32_t i = rs; i < re; i++) {
            uint16_t k = g_cf.tokens[i].kind;
            if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
            else if (!depth && (k == TOK_PLUS || k == TOK_MINUS)) { plus = i; pluses++; }
        }
        if (pluses == 1) {
            uint32_t lrs = rs, lre = plus, brs = plus + 1, bre = re;
            strip_range_parens(&lrs, &lre);
            strip_range_parens(&brs, &bre);
            int cdepth = 0;
            uint32_t mul = lre, muls = 0;
            for (uint32_t i = lrs; i < lre; i++) {
                uint16_t k = g_cf.tokens[i].kind;
                if (k == TOK_LPAREN || k == TOK_LBRACK) cdepth++;
                else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (cdepth) cdepth--; }
                else if (!cdepth && k == TOK_STAR) { mul = i; muls++; }
            }
            bool arr_left = false, arr_right = false;
            if (muls == 1) {
                uint32_t ls = lrs, le = mul, rrs = mul + 1, rre = lre;
                strip_range_parens(&ls, &le);
                strip_range_parens(&rrs, &rre);
                arr_left = le == ls + 4 && tok_is_arr_iv(ls, iv_name, &n1);
                arr_right = rre == rrs + 4 && tok_is_arr_iv(rrs, iv_name, &n1);
                if (arr_left && arr_right) arr_left = arr_right = false;
            }
            if (muls == 1 && (arr_left || arr_right)) {
                uint32_t srs = arr_left ? mul + 1 : lrs;
                uint32_t sre = arr_left ? lre : mul;
                CfStr scale_name = {0}, bias_name = {0};
                bool scale_lit = false, bias_lit = false;
                double scale_value = 0.0, bias_value = 0.0;
                SimdArr dst, src;
                LocalVar *scale_loc = NULL, *bias_loc = NULL;
                if (match_scalar_range(srs, sre, &scale_name, &scale_lit, &scale_value) &&
                    match_scalar_range(brs, bre, &bias_name, &bias_lit, &bias_value) &&
                    resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
                    resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
                    (dst.base_ty == TY_F32 || dst.base_ty == TY_F64) &&
                    dst.elem_sz == src.elem_sz && dst.vec_kind == src.vec_kind &&
                    dst.base_ty == src.base_ty &&
                    (scale_lit || (simd_scalar_local(scale_name, iv_loc, bound_loc, dst.base_ty, &scale_loc) &&
                                   scale_loc->global_idx < 0 && !scale_loc->type.volatile_quals && !scale_loc->type.atomic_level)) &&
                    (bias_lit || (simd_scalar_local(bias_name, iv_loc, bound_loc, dst.base_ty, &bias_loc) &&
                                  bias_loc->global_idx < 0 && !bias_loc->type.volatile_quals && !bias_loc->type.atomic_level))) {
                    int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                    int chunks = step_e / dst.lanes;
                    int d_slot = alloc_temp_int_slot();
                    int s_slot = alloc_temp_int_slot();
                    int e_slot = alloc_temp_int_slot();
                    int sc_slot = alloc_temp_vec_slot(dst.vec_kind);
                    int bi_slot = alloc_temp_vec_slot(dst.vec_kind);
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    uint16_t db = emit_simd_arr_base(&dst);
                    uint16_t sb = emit_simd_arr_base(&src);
                    if (!(dst.is_glob && src.is_glob && dst.id != src.id))
                        emit_simd_alias_guard(db, sb, chunks * (int32_t)cf_vec_bytes(dst.vec_kind), lbl_rem_check);
                    uint16_t scale_w, bias_w;
                    if (scale_lit) {
                        if (dst.base_ty == TY_F32) scale_w = emit_const_f32((float)scale_value);
                        else { int64_t bits = 0; memcpy(&bits, &scale_value, 8); scale_w = emit_const_f64(bits); }
                    } else scale_w = read_flop(scale_loc->slot);
                    if (bias_lit) {
                        if (dst.base_ty == TY_F32) bias_w = emit_const_f32((float)bias_value);
                        else { int64_t bits = 0; memcpy(&bits, &bias_value, 8); bias_w = emit_const_f64(bits); }
                    } else bias_w = read_flop(bias_loc->slot);
                    if (g_cf.tokens[plus].kind == TOK_MINUS)
                        bias_w = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, bias_w, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scale_w, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t vb = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, bias_w, WIRE_NONE, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, sc_slot);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vb, WIRE_NONE, WIRE_NONE, bi_slot);
                    uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
                    uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
                    uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
                    uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
                    uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
                    emit_block_label(lbl_vec);
                    {
                        uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                        uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                        uint16_t vv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, sc_slot);
                        uint16_t bv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, bi_slot);
                        for (int u = 0; u < chunks; u++) {
                            int32_t off = u * (int32_t)cf_vec_bytes(dst.vec_kind);
                            uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                            uint16_t vo = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vv, vx, bv, 0);
                            emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                        }
                        uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(dst.vec_kind));
                        uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                        uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                        uint16_t sb2  = emit_simd_arr_base(&src);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                        uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                        write_flop(iv_loc->slot, niv);
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* V4a: unit-stride FP32/FP64 updates, including indexed rows. */
    if (in_len >= 12 && try_synth_axpy(in_s, in_e - 1, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) return true;

    /* --- V5: 32B/iter SIMD Reduction: acc += a[iv]; or acc += a[iv] * b[iv]; --- */
    if (in_len >= 7 && g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ) {
        SimdRow x, y;
        bool is_dot;
        if (match_simd_reduction(in_s + 2, in_e - 1, iv_name, iv_loc, bound_loc, &x, &y, &is_dot)) {
            int ai = cf_synth_find_local(tok_name(&g_cf.tokens[in_s]));
            SimdArr a_arr = x.arr;
            if (ai >= 0 && !s_locals[ai].on_stack && s_locals[ai].type.ptr_depth == 0 &&
                !s_locals[ai].type.is_array && !s_locals[ai].type.volatile_quals &&
                !s_locals[ai].type.atomic_level && s_locals[ai].global_idx < 0 &&
                &s_locals[ai] != iv_loc && &s_locals[ai] != bound_loc) {
                LocalVar *acc_loc = &s_locals[ai];
                bool ok_red = false;
                if (a_arr.base_ty == TY_F64 && acc_loc->type.base == TY_F64) ok_red = true;
                else if (a_arr.base_ty == TY_F32 && acc_loc->type.base == TY_F32) ok_red = true;
                else if (a_arr.base_ty == TY_I32 && acc_loc->type.base == TY_I32) ok_red = true;
                else if (a_arr.base_ty == TY_I64 && acc_loc->type.base == TY_I64 && !is_dot) ok_red = true;
                /* u8 sums widen each 16-byte load into lanes as wide as the
                 * accumulator (OP_VPADAL), so no lane overflows early. */
                else if (a_arr.base_ty == TY_U8 && !is_dot &&
                         (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) &&
                         (acc_loc->type.base == TY_I32 || acc_loc->type.base == TY_U32 ||
                          acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64))
                    ok_red = true;

                if (ok_red) {
                    if (is_dot && a_arr.base_ty == TY_F32 && y.arr.base_ty == TY_F32 &&
                        !bound_is_const && bound_loc->type.base == TY_I32 && iv_loc->type.base == TY_I64 &&
                        predicated_dot_target()) {
                        uint32_t done = alloc_label();
                        uint16_t pos = read_flop(iv_loc->slot), stop = read_flop(bound_loc->slot);
                        uint16_t ok = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, pos, stop, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, ok, WIRE_NONE, WIRE_NONE, done);
                        uint16_t bytes = emit_simd_scaled_iv(pos, 2);
                        uint16_t a = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(&x), bytes, WIRE_NONE, 0);
                        uint16_t b = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(&y), bytes, WIRE_NONE, 0);
                        uint16_t count = emit_node(OP_SUB, FLAG_PURE, 0, stop, pos, WIRE_NONE, 0);
                        uint16_t part = emit_node(OP_DOT_F32, FLAG_FLOAT | FLAG_F32, 0, a, b, count, 0);
                        write_flop(acc_loc->slot, emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT | FLAG_F32,
                                   0, read_flop(acc_loc->slot), part, WIRE_NONE, 0));
                        write_flop(iv_loc->slot, stop);
                        emit_block_label(done);
                        return true;
                    }
                    /* For separate ARM64 projection streams, hide FMA latency
                     * with four chains, or eight for the smaller packed rows.
                     * Keep short fixed trips and single-buffer dots compact. */
                    int pairs = 1;
                    if (g_cf.target_arch == ARCH_ARM64 && is_dot && a_arr.base_ty == TY_F32 &&
                        (y.offset || (x.offset && y.arr.base_ty == TY_U16)) && x.arr.id != y.arr.id) {
                        if (!bound_is_const || bound_c >= 16) pairs = 2;
                        if (y.arr.base_ty == TY_U16 && (!bound_is_const || bound_c >= 32)) pairs = 4;
                    }
                    /* Packed-weight widening yields 128-bit vectors, so
                     * that form stays at 4 lanes even when a_arr widened. */
                    bool packed_weights = is_dot && y.arr.base_ty == TY_U16;
                    uint8_t ekind = packed_weights ? VEC_F32x4 : a_arr.vec_kind;
                    int elanes = packed_weights ? 4 : a_arr.lanes;
                    int step_e = elanes * 2 * pairs;
                    int p0_slot = alloc_temp_int_slot();
                    /* A sum of squares needs just one input stream. Slot numbers
                     * are unique only within the same storage class. */
                    bool square = is_dot && !packed_weights && x.arr.is_glob == y.arr.is_glob &&
                                  x.arr.on_stack == y.arr.on_stack && x.arr.id == y.arr.id &&
                                  x.offset == y.offset && x.literal_offset == y.literal_offset;
                    int p1_slot = is_dot && !square ? alloc_temp_int_slot() : -1;
                    int e_slot  = alloc_temp_int_slot();
                    int accum[8];
                    for (int i = 0; i < 2 * pairs; i++) accum[i] = alloc_temp_vec_slot(ekind);
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    bool is_fp = (a_arr.base_ty == TY_F32 || a_arr.base_ty == TY_F64);
                    bool u8_sum = (a_arr.base_ty == TY_U8);
                    /* 32-bit lanes wrap exactly like a 32-bit accumulator; a
                     * 64-bit one needs 64-bit lanes. */
                    bool wide_sum = u8_sum && (acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64);
                    uint8_t acc_kind = wide_sum ? VEC_I64x2 : u8_sum ? VEC_I32x4 : ekind;
                    uint8_t pad_kind = wide_sum ? VEC_I64x2 : VEC_I8x16;
                    uint16_t z_sc = is_fp ? (a_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0))
                                          : emit_const_int(0);
                    uint16_t vz   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, acc_kind, z_sc, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t ab   = emit_simd_row_base(&x);
                    uint16_t siv  = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                    uint16_t slm  = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                    for (int i = 0; i < 2 * pairs; i++)
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, accum[i]);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    if (p1_slot >= 0) {
                        uint16_t bb = emit_simd_row_base(&y);
                        uint16_t start = packed_weights ? emit_simd_scaled_iv(iv0, y.arr.elem_sh) : siv;
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, bb, start, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    }
                    emit_block_label(lbl_vec);
                    {
                        uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1  = p1_slot >= 0 ? emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot) : WIRE_NONE;
                        for (int pair = 0; pair < pairs; pair++) {
                            uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, accum[2 * pair]);
                            uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, accum[2 * pair + 1]);
                            uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, ekind, p0, WIRE_NONE, WIRE_NONE, pair * 2 * (int32_t)cf_vec_bytes(ekind));
                            uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, ekind, p0, WIRE_NONE, WIRE_NONE, pair * 2 * (int32_t)cf_vec_bytes(ekind) + (int32_t)cf_vec_bytes(ekind));
                            if (is_dot) {
                                uint16_t b0 = a0, b1 = a1;
                                if (packed_weights) {
                                    int widen = y.fp16 ? OP_VF16_F32 : OP_VBF16_F32;
                                    uint8_t flags = FLAG_PURE | FLAG_FLOAT;
                                    uint16_t packed = emit_node(OP_VLOAD, flags, VEC_I8x16, p1, WIRE_NONE, WIRE_NONE, pair * 16);
                                    b0 = emit_node(widen, flags, VEC_F32x4, packed, WIRE_NONE, WIRE_NONE, 0);
                                    b1 = emit_node(widen, flags, VEC_F32x4, packed, WIRE_NONE, WIRE_NONE, 1);
                                } else if (!square) {
                                    b0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, ekind, p1, WIRE_NONE, WIRE_NONE, pair * 2 * (int32_t)cf_vec_bytes(ekind));
                                    b1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, ekind, p1, WIRE_NONE, WIRE_NONE, pair * 2 * (int32_t)cf_vec_bytes(ekind) + (int32_t)cf_vec_bytes(ekind));
                                }
                                if (is_fp) {
                                    ac0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, ekind, a0, b0, ac0, 0);
                                    ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, ekind, a1, b1, ac1, 0);
                                } else {
                                    uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, ekind, a0, b0, WIRE_NONE, 0);
                                    uint16_t m1 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, ekind, a1, b1, WIRE_NONE, 0);
                                    ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, ekind, ac0, m0, WIRE_NONE, 0);
                                    ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, ekind, ac1, m1, WIRE_NONE, 0);
                                }
                            } else if (u8_sum) {
                                ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, pad_kind, ac0, a0, WIRE_NONE, 0);
                                ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, pad_kind, ac1, a1, WIRE_NONE, 0);
                            } else {
                                ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, ekind, ac0, a0, WIRE_NONE, 0);
                                ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, ekind, ac1, a1, WIRE_NONE, 0);
                            }
                            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, accum[2 * pair]);
                            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, accum[2 * pair + 1]);
                        }
                        uint16_t step_bytes = emit_const_int(2 * pairs * (int32_t)cf_vec_bytes(ekind));
                        uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, step_bytes, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                        if (p1_slot >= 0) {
                            uint16_t np1 = emit_node(OP_ADD, FLAG_PURE, 0, p1, packed_weights ? emit_const_int(16 * pairs) : step_bytes, WIRE_NONE, 0);
                            emit_node(OP_FFLOP_WR, 0, 0, np1, WIRE_NONE, WIRE_NONE, p1_slot);
                        }
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    /* Combine independent chains, then horizontally reduce. */
                    {
                        uint16_t vsm = WIRE_NONE;
                        for (int i = 0; i < 2 * pairs; i++) {
                            uint16_t part = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0,
                                                      WIRE_NONE, WIRE_NONE, WIRE_NONE, accum[i]);
                            vsm = i ? emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, acc_kind,
                                                vsm, part, WIRE_NONE, 0) : part;
                        }
                        uint8_t  hfl = FLAG_PURE | (is_fp ? (FLAG_FLOAT | (a_arr.base_ty == TY_F32 ? FLAG_F32 : 0)) : 0);
                        uint16_t hsm = emit_node(OP_VHSUM, hfl, acc_kind, vsm, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t cur_acc = read_flop(acc_loc->slot);
                        uint16_t new_acc = emit_node(is_fp ? OP_FADD : OP_ADD, hfl, 0, cur_acc, hsm, WIRE_NONE, 0);
                        if (acc_loc->type.base == TY_I32) {
                            new_acc = emit_node(OP_SXTW, FLAG_PURE, 0, new_acc, WIRE_NONE, WIRE_NONE, 0);
                        } else if (acc_loc->type.base == TY_U32) {
                            new_acc = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, new_acc, WIRE_NONE, WIRE_NONE, 0);
                        }
                        write_flop(acc_loc->slot, new_acc);
                        uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t ab2  = emit_simd_row_base(&x);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                        uint8_t shift = ty_is_unsigned(iv_loc->type) ? OP_LSR_IMM : OP_ASR_IMM;
                        write_flop(iv_loc->slot, emit_node(shift, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                    }
                    flush_and_invalidate_flops();
                    /* A shorter vector tree changes rounding. Only use it
                     * when explicitly requested, and never widen a packed
                     * load beyond the last eight accessible weights. */
                    const char *tails = cf_safe_getenv("CF_SIMD_DOT_TAIL");
                    if (is_dot && a_arr.base_ty == TY_F32 && !square &&
                        (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) &&
                        tails && !strcmp(tails, "1")) {
                        /* Bypass all tail checks on exact multiples. */
                        uint16_t pos = read_flop(iv_loc->slot);
                        uint16_t stop = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        emit_cond_branch(OP_BRZ, emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                         iv_cmp_cc(iv_loc), pos, stop, WIRE_NONE, 0), lbl_end);
                        for (int n = step_e / 2; n >= (packed_weights ? 8 : 4); n /= 2) {
                            emit_label(lbl_rem_check);
                            lbl_rem_check = alloc_label();
                            uint16_t iv = read_flop(iv_loc->slot);
                            uint16_t end = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t limit = chunk_bound_limit(end, emit_const_int(n - 1), iv_loc, bound_loc);
                            uint16_t fits = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc),
                                                      iv, limit, WIRE_NONE, 0);
                            emit_cond_branch(OP_BRZ, fits, lbl_rem_check);
                            uint16_t px = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(&x),
                                                    emit_simd_scaled_iv(iv, 2), WIRE_NONE, 0);
                            uint16_t py = emit_node(OP_ADD, FLAG_PURE, 0, emit_simd_row_base(&y),
                                                    emit_simd_scaled_iv(iv, y.arr.elem_sh), WIRE_NONE, 0);
                            uint8_t vf = FLAG_PURE | FLAG_FLOAT, sf = vf | FLAG_F32;
                            uint16_t sum = WIRE_NONE, bits = WIRE_NONE;
                            for (int j = 0; j < n; j += 4) {
                                uint16_t a = emit_node(OP_VLOAD, vf, VEC_F32x4, px, WIRE_NONE, WIRE_NONE, j*4);
                                uint16_t b;
                                if (packed_weights) {
                                    if (!(j & 4)) bits = emit_node(OP_VLOAD, vf, VEC_I8x16, py, WIRE_NONE, WIRE_NONE, j*2);
                                    b = emit_node(y.fp16 ? OP_VF16_F32 : OP_VBF16_F32, vf, VEC_F32x4,
                                                  bits, WIRE_NONE, WIRE_NONE, (j >> 2) & 1);
                                } else {
                                    b = emit_node(OP_VLOAD, vf, VEC_F32x4, py, WIRE_NONE, WIRE_NONE, j*4);
                                }
                                sum = emit_node(j ? OP_VFMA : OP_VMUL, vf, VEC_F32x4, a, b, sum, 0);
                            }
                            uint16_t part = emit_node(OP_VHSUM, sf, VEC_F32x4, sum, WIRE_NONE, WIRE_NONE, 0);
                            write_flop(acc_loc->slot, emit_node(OP_FADD, sf, 0, read_flop(acc_loc->slot), part, WIRE_NONE, 0));
                            write_flop(iv_loc->slot, emit_node(OP_ADD, FLAG_PURE, 0, iv, emit_const_int(n), WIRE_NONE, 0));
                            flush_and_invalidate_flops();
                        }
                    }
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V9: 32B/iter byte scan: sum += a[iv]; hits += (a[iv] == K); --------
     * Two reductions share one loaded 16-byte vector:
     *   sum  widens the bytes with OP_VPADAL (u8 -> u64 lanes, no overflow);
     *   hits turns the bytes into an all-ones mask (xor with the splatted key,
     *        compare to zero) and widens that too.  A mask byte is 0xFF, so the
     *        accumulated total counts 255 per match and one exact /255 at the
     *        end recovers the hit count.
     * Win64 has too few volatile xmm registers for the four vector slots. */
    if ((g_cf.target_arch == ARCH_ARM64 || (g_cf.target_arch == ARCH_X64 && !cf_target_windows())) && in_len == 18 &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
        g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 8].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 9].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 10, iv_name, &n1) && cf_str_eq(n0, n1) &&
        g_cf.tokens[in_s + 14].kind == TOK_EQ &&
        (g_cf.tokens[in_s + 15].kind == TOK_INT || g_cf.tokens[in_s + 15].kind == TOK_CHAR) &&
        g_cf.tokens[in_s + 16].kind == TOK_RPAREN &&
        g_cf.tokens[in_s + 17].kind == TOK_SEMI) {
        CfStr sum_name = tok_name(&g_cf.tokens[in_s]);
        CfStr cnt_name = tok_name(&g_cf.tokens[in_s + 7]);
        int64_t key = g_cf.tokens[in_s + 15].val;
        int ai = cf_synth_find_local(sum_name);
        int ci = cf_synth_find_local(cnt_name);
        SimdArr a_arr;
        if (key >= 0 && key <= 255 && ai >= 0 && ci >= 0 && ai != ci &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) && a_arr.base_ty == TY_U8) {
            LocalVar *sum_loc = &s_locals[ai], *cnt_loc = &s_locals[ci];
            bool sum_int = sum_loc->type.ptr_depth == 0 && !sum_loc->type.is_array &&
                           (sum_loc->type.base == TY_I32 || sum_loc->type.base == TY_U32 ||
                            sum_loc->type.base == TY_I64 || sum_loc->type.base == TY_U64);
            bool cnt_int = cnt_loc->type.ptr_depth == 0 && !cnt_loc->type.is_array &&
                           (cnt_loc->type.base == TY_I32 || cnt_loc->type.base == TY_U32 ||
                            cnt_loc->type.base == TY_I64 || cnt_loc->type.base == TY_U64);
            if (!sum_loc->on_stack && !cnt_loc->on_stack && sum_int && cnt_int &&
                sum_loc != iv_loc && sum_loc != bound_loc &&
                cnt_loc != iv_loc && cnt_loc != bound_loc) {
                int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                int p0_slot = alloc_temp_int_slot();
                int e_slot  = alloc_temp_int_slot();
                int va0_sl = alloc_temp_vec_slot(a_arr.vec_kind), va1_sl = alloc_temp_vec_slot(a_arr.vec_kind);
                int vc0_sl = alloc_temp_vec_slot(a_arr.vec_kind), vk_sl  = alloc_temp_vec_slot(a_arr.vec_kind);
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst = emit_const_int(step_e - 1);
                uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                uint16_t iv0 = read_flop(iv_loc->slot);
                uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t z32 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I64x2,
                                         emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);
                uint16_t kv  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                         emit_const_int(key), WIRE_NONE, WIRE_NONE, 0);
                uint16_t ab  = emit_simd_arr_base(&a_arr);
                uint16_t siv = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                uint16_t slm = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va1_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, vc0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, kv,  WIRE_NONE, WIRE_NONE, vk_sl);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                emit_block_label(lbl_vec);
                {
                    uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t ksv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vk_sl);
                    uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 16);
                    ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, ac0, a0, WIRE_NONE, 0);
                    ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, ac1, a1, WIRE_NONE, 0);
                    uint16_t x0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a0, ksv, WIRE_NONE, 0);
                    uint16_t x1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a1, ksv, WIRE_NONE, 0);
                    uint16_t m0 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t m1 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x1, WIRE_NONE, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, cc0, m0, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, cc0, m1, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, cc0, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t k32 = emit_const_int(32);
                    uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, ac0, ac1, WIRE_NONE, 0);
                    uint16_t hsm = emit_node(OP_VHSUM, FLAG_PURE, VEC_I64x2, vsm, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t cur = read_flop(sum_loc->slot);
                    uint16_t na  = emit_node(OP_ADD, FLAG_PURE, 0, cur, hsm, WIRE_NONE, 0);
                    if (sum_loc->type.base == TY_I32)
                        na = emit_node(OP_SXTW, FLAG_PURE, 0, na, WIRE_NONE, WIRE_NONE, 0);
                    else if (sum_loc->type.base == TY_U32)
                        na = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, na, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(sum_loc->slot, na);

                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t hc  = emit_node(OP_VHSUM, FLAG_PURE, VEC_I64x2, cc0, WIRE_NONE, WIRE_NONE, 0);
                    /* Each match contributed 0xFF per byte; the total is 255x. */
                    uint16_t hits = emit_node(OP_UDIV, FLAG_PURE | FLAG_NONNEG, 0, hc,
                                              emit_const_int(255), WIRE_NONE, 0);
                    uint16_t curc = read_flop(cnt_loc->slot);
                    uint16_t nc   = emit_node(OP_ADD, FLAG_PURE, 0, curc, hits, WIRE_NONE, 0);
                    if (cnt_loc->type.base == TY_I32)
                        nc = emit_node(OP_SXTW, FLAG_PURE, 0, nc, WIRE_NONE, WIRE_NONE, 0);
                    else if (cnt_loc->type.base == TY_U32)
                        nc = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, nc, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(cnt_loc->slot, nc);

                    uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ab2  = emit_simd_arr_base(&a_arr);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop_stmts(body_pos, 2, iv_loc, bound_is_const, bound_c, bound_loc,
                                          lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V8: SIMD complex dot accumulation (DFT butterfly shape) -----------
     * Matches a PAIR of scalar accumulations sharing one loaded element pair:
     *
     *   sr += A[iv] * x - B[iv] * y;    (16 tokens)
     *   si += A[iv] * y + B[iv] * x;
     *
     * x, y are loop-invariant scalars (splat once); A, B same-type FP arrays.
     * Matched TOGETHER so the (A,B) pair loads once: two accumulators, two
     * VFMA per lane per chunk, same 32-byte skeleton as V5.
     *
     * NOTE: an array-factor variant (x/y as same-iv arrays, for fissioned
     * twiddle tables) was implemented and measured: 1.29ms vs 1.16ms scalar
     * per-iter on the DFT accumulation loop. The 4-load form has no ALU
     * advantage over scalar once pointer traffic is counted. Removed. */
    if (bound_is_const && in_len == 32) {
        uint32_t s2 = simd_split_pair2(in_s, in_e);
        if (s2 == in_s + 16 &&
            g_cf.tokens[in_s].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
            g_cf.tokens[s2].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 1].kind == TOK_PLUSEQ &&
            tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
            g_cf.tokens[in_s + 6].kind == TOK_STAR &&
            g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 8].kind == TOK_MINUS &&
            tok_is_arr_iv(in_s + 9, iv_name, &n1) &&
            g_cf.tokens[in_s + 13].kind == TOK_STAR &&
            g_cf.tokens[in_s + 14].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 15].kind == TOK_SEMI &&
            tok_is_arr_iv(s2 + 2, iv_name, &n2) &&
            g_cf.tokens[s2 + 6].kind == TOK_STAR &&
            g_cf.tokens[s2 + 7].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 8].kind == TOK_PLUS &&
            tok_is_arr_iv(s2 + 9, iv_name, &n1) &&
            g_cf.tokens[s2 + 13].kind == TOK_STAR &&
            g_cf.tokens[s2 + 14].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 15].kind == TOK_SEMI) {
            CfStr acc0 = tok_name(&g_cf.tokens[in_s]);
            CfStr acc1 = tok_name(&g_cf.tokens[s2]);
            CfStr xa = tok_name(&g_cf.tokens[in_s + 7]);
            CfStr xb = tok_name(&g_cf.tokens[in_s + 14]);
            CfStr ya = tok_name(&g_cf.tokens[s2 + 7]);
            CfStr yb = tok_name(&g_cf.tokens[s2 + 14]);
            CfStr an0 = tok_name(&g_cf.tokens[in_s + 2]);
            CfStr an1 = tok_name(&g_cf.tokens[in_s + 9]);
            CfStr bn0 = tok_name(&g_cf.tokens[s2 + 2]);
            CfStr bn1 = tok_name(&g_cf.tokens[s2 + 9]);
            if (!cf_str_eq(acc0, acc1) &&
                cf_str_eq(an0, bn0) && cf_str_eq(an1, bn1) &&
                cf_str_eq(xa, yb) && cf_str_eq(xb, ya)) {
                SimdArr x_arr, y_arr;
                LocalVar *sx_loc = NULL, *sy_loc = NULL;
                LocalVar *a0_loc = NULL, *a1_loc = NULL;
                int ai0 = cf_synth_find_local(acc0), ai1 = cf_synth_find_local(acc1);
                if (ai0 >= 0) a0_loc = &s_locals[ai0];
                if (ai1 >= 0) a1_loc = &s_locals[ai1];
                if (a0_loc && a1_loc && a0_loc != iv_loc && a1_loc != iv_loc &&
                    a0_loc != bound_loc && a1_loc != bound_loc &&
                    !a0_loc->on_stack && !a1_loc->on_stack &&
                    a0_loc->type.ptr_depth == 0 && a1_loc->type.ptr_depth == 0 &&
                    !a0_loc->type.is_array && !a1_loc->type.is_array &&
                    resolve_simd_arr(an0, iv_loc, bound_loc, &x_arr) &&
                    resolve_simd_arr(an1, iv_loc, bound_loc, &y_arr) &&
                    x_arr.base_ty == y_arr.base_ty &&
                    (x_arr.base_ty == TY_F32 || x_arr.base_ty == TY_F64) &&
                    a0_loc->type.base == x_arr.base_ty && a1_loc->type.base == x_arr.base_ty &&
                    simd_scalar_local(xa, iv_loc, bound_loc, x_arr.base_ty, &sx_loc) &&
                    simd_scalar_local(xb, iv_loc, bound_loc, x_arr.base_ty, &sy_loc)) {
                    /* V8EMIT-1: prologue: bounds, splats, pointers. */
                    int step_e = x_arr.lanes * 2;
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = alloc_temp_int_slot();
                    int e_slot  = alloc_temp_int_slot();
                    int vr_sl = alloc_temp_vec_slot(x_arr.vec_kind);
                    int vi_sl = alloc_temp_vec_slot(x_arr.vec_kind);
                    int vx_sl = alloc_temp_vec_slot(x_arr.vec_kind);
                    int vy_sl = alloc_temp_vec_slot(x_arr.vec_kind);
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
                    uint16_t bw0 = emit_const_int(bound_c);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                    uint8_t f32f = (x_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
                    uint16_t vz = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind,
                                            x_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0),
                                            WIRE_NONE, WIRE_NONE, 0);
                    uint16_t xb = emit_simd_arr_base(&x_arr);
                    uint16_t yb = emit_simd_arr_base(&y_arr);
                    uint16_t siv = emit_simd_scaled_iv(iv0, x_arr.elem_sh);
                    uint16_t slm = emit_simd_scaled_iv(lim, x_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vr_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vi_sl);
                    {
                        uint16_t sxw = coerce_wire(read_flop(sx_loc->slot), sx_loc->type, make_type(x_arr.base_ty));
                        uint16_t syw = coerce_wire(read_flop(sy_loc->slot), sy_loc->type, make_type(x_arr.base_ty));
                        uint16_t vvx = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, sxw, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t vvy = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, syw, WIRE_NONE, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvx, WIRE_NONE, WIRE_NONE, vx_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvy, WIRE_NONE, WIRE_NONE, vy_sl);
                    }
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    emit_block_label(lbl_vec);
                    {
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t vx = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vx_sl);
                        uint16_t vy = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vy_sl);
                        uint16_t xr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t yr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t t0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vx, ac0, 0);
                        uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vy, WIRE_NONE, 0);
                        ac0 = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, t0, m0, WIRE_NONE, 0);
                        uint16_t s0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vy, ac1, 0);
                        ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vx, s0, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, vr_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t k16 = emit_const_int((int32_t)cf_vec_bytes(x_arr.vec_kind));
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p0, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p1, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, p0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint8_t hfl = FLAG_PURE | FLAG_FLOAT | f32f;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t h0 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t h1 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac1, WIRE_NONE, WIRE_NONE, 0);
                        write_flop(a0_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a0_loc->slot), h0, WIRE_NONE, 0));
                        write_flop(a1_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a1_loc->slot), h1, WIRE_NONE, 0));
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t xb2 = emit_simd_arr_base(&x_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, xb2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, x_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V7: SIMD two-term FMA update (integrator shape) -------------------
     * Matches a floating-point array update whose right-hand side is a sum of
     * two scaled terms - the body of a symplectic/velocity integrator:
     *
     *   (a) dst[iv] += x[iv] * s1 (+|-) y[iv] * s2;    (19 tokens)
     *   (b) dst[iv] += (x[iv] (+|-) y[iv]) * s;        (19 tokens)
     *
     * s / s1 / s2 are loop-invariant scalars broadcast once before the vector
     * loop, so the body is two fused multiply-adds.  Combined with the 16-byte
     * step above, a 3-element loop (which could never reach a 32B step) now
     * emits one vector iteration plus the exact scalar tail.
     * float and double arrays; `-=` on the destination stays scalar. */
    bool scaled_row = g_cf.tokens[in_s].kind == TOK_KW_FLOAT ||
                      g_cf.tokens[in_s].kind == TOK_KW_DOUBLE;
    /* A zip or promoted expression is a write-only map of two arrays.
     * Share the two input streams, alias guards and exact tail below. */
    bool pair = (in_len == 15 || (in_len == 17 && g_cf.tokens[in_s+5].kind == TOK_LPAREN &&
                                g_cf.tokens[in_s+15].kind == TOK_RPAREN)) &&
                tok_is_arr_iv(in_s, iv_name, &n0) && g_cf.tokens[in_s+4].kind == TOK_ASSIGN &&
                g_cf.tokens[in_s+in_len-1].kind == TOK_SEMI;
    if (pair || scaled_row || (in_len == 19 && tok_is_arr_iv(in_s, iv_name, &n0) &&
                       (g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ ||
                        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN))) {
        bool form_b = !pair && !scaled_row && g_cf.tokens[in_s + 5].kind == TOK_LPAREN;
        bool assign = !pair && !scaled_row && g_cf.tokens[in_s + 4].kind == TOK_ASSIGN;
        bool one_scale = form_b || scaled_row;
        CfStr xa = {0}, ya = {0}, sa = {0}, sb = {0};
        bool sub_term = false, shape_ok = false, residual = false;
        SimdRow packed = {0};
        uint8_t pair_op = 0;
        if (pair) {
            uint32_t first = in_s + (in_len == 17 ? 6 : 5);
            uint16_t op = g_cf.tokens[first + 4].kind;
            pair_op = op == TOK_PLUS ? OP_VADD : op == TOK_MINUS ? OP_VSUB : OP_VMUL;
            shape_ok = (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR) &&
                       tok_is_arr_iv(first, iv_name, &xa) && tok_is_arr_iv(first + 5, iv_name, &ya) &&
                       sum_register(iv_loc) && (bound_is_const || sum_register(bound_loc));
        } else if (scaled_row) {
            shape_ok = match_scaled_row(in_s, in_e - 1, iv_name, &n0, &xa, &ya, &sa,
                                        iv_loc, &packed, &residual);
        } else if (form_b) {
            shape_ok = tok_is_arr_iv(in_s + 6, iv_name, &xa) &&
                       (g_cf.tokens[in_s + 10].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 10].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 11, iv_name, &ya) &&
                       g_cf.tokens[in_s + 15].kind == TOK_RPAREN &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 10].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 17]);
            }
        } else {
            shape_ok = tok_is_arr_iv(in_s + 5, iv_name, &xa) &&
                       g_cf.tokens[in_s + 9].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 10].kind == TOK_IDENT &&
                       (g_cf.tokens[in_s + 11].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 11].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 12, iv_name, &ya) &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 11].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 10]);
                sb = tok_name(&g_cf.tokens[in_s + 17]);
            }
        }
        bool narrow = packed.arr.base_ty == TY_U16;
        SimdArr d_arr, x_arr, y_arr = packed.arr;
        LocalVar *s1_loc = NULL, *s2_loc = NULL;
        if (shape_ok &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &d_arr) &&
            resolve_simd_arr(xa, iv_loc, bound_loc, &x_arr) &&
            (narrow || resolve_simd_arr(ya, iv_loc, bound_loc, &y_arr)) &&
            d_arr.base_ty == x_arr.base_ty && d_arr.base_ty == (narrow ? TY_F32 : y_arr.base_ty) &&
            (d_arr.base_ty == TY_F32 || d_arr.base_ty == TY_F64) &&
            (pair || simd_scalar_local(sa, iv_loc, bound_loc, d_arr.base_ty, &s1_loc)) &&
            (pair || one_scale || simd_scalar_local(sb, iv_loc, bound_loc, d_arr.base_ty, &s2_loc))) {
            if (scaled_row && (d_arr.base_ty != (g_cf.tokens[in_s].kind == TOK_KW_FLOAT ? TY_F32 : TY_F64) ||
                s1_loc->global_idx >= 0 || s1_loc->type.volatile_quals || s1_loc->type.atomic_level ||
                !sum_register(iv_loc) || (!bound_is_const && !sum_register(bound_loc)))) return false;
            int step_e = narrow ? 8 : simd_step_elems(bound_is_const, bound_c, d_arr.lanes, 2);
            int chunks = step_e / d_arr.lanes;
            int d_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int y_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int vs1_sl = pair ? -1 : alloc_temp_vec_slot(d_arr.vec_kind);
            int vs2_sl = pair || one_scale ? -1 : alloc_temp_vec_slot(d_arr.vec_kind);
            uint8_t f32f = (d_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&d_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            uint16_t yb = emit_simd_arr_base(&y_arr);
            if (!(d_arr.is_glob && x_arr.is_glob && d_arr.id != x_arr.id)) {
                emit_simd_alias_guard(db, xb, chunks * (int32_t)cf_vec_bytes(d_arr.vec_kind), lbl_rem_check);
            }
            /* The packed stream advances by half as many bytes. A fixed
             * distance at entry cannot prove non-overlap across iterations. */
            if (narrow) {
                uint16_t ds = emit_node(OP_ADD, FLAG_PURE, 0, db, emit_simd_scaled_iv(iv0, 2), WIRE_NONE, 0);
                uint16_t de = emit_node(OP_ADD, FLAG_PURE, 0, db, emit_simd_scaled_iv(bw0, 2), WIRE_NONE, 0);
                uint16_t ys = emit_node(OP_ADD, FLAG_PURE, 0, yb, emit_simd_scaled_iv(iv0, 1), WIRE_NONE, 0);
                uint16_t ye = emit_node(OP_ADD, FLAG_PURE, 0, yb, emit_simd_scaled_iv(bw0, 1), WIRE_NONE, 0);
                uint16_t before = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, ys, de, WIRE_NONE, 0);
                uint16_t after = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, ds, ye, WIRE_NONE, 0);
                uint16_t safe = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, before, after, WIRE_NONE, 0);
                emit_node(OP_BRZ, 0, 0, safe, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
            } else if (!(d_arr.is_glob && y_arr.is_glob && d_arr.id != y_arr.id)) {
                emit_simd_alias_guard(db, yb, chunks * (int32_t)cf_vec_bytes(d_arr.vec_kind), lbl_rem_check);
            }
            if (!pair) {
                uint16_t s1w = coerce_wire(read_flop(s1_loc->slot), s1_loc->type, make_type(d_arr.base_ty));
                uint16_t v1  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                         s1w, WIRE_NONE, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v1, WIRE_NONE, WIRE_NONE, vs1_sl);
                if (!one_scale) {
                    uint16_t s2w = coerce_wire(read_flop(s2_loc->slot), s2_loc->type, make_type(d_arr.base_ty));
                    if (sub_term) {
                        s2w = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT | f32f, 0, s2w, WIRE_NONE, WIRE_NONE, 0);
                    }
                    uint16_t v2 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                            s2w, WIRE_NONE, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v2, WIRE_NONE, WIRE_NONE, vs2_sl);
                }
            }
            uint16_t siv = emit_simd_scaled_iv(iv0, d_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, d_arr.elem_sh);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, narrow ? emit_simd_scaled_iv(iv0, 1) : siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t vs1 = pair ? WIRE_NONE : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs1_sl);
                uint16_t vs2 = pair || one_scale ? WIRE_NONE
                             : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs2_sl);
                uint16_t halves = narrow ? emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                                      yp, WIRE_NONE, WIRE_NONE, 0) : WIRE_NONE;
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * (int32_t)cf_vec_bytes(d_arr.vec_kind);
                    uint16_t vd = pair || scaled_row || assign ? WIRE_NONE : emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = narrow
                        ? emit_node(packed.fp16 ? OP_VF16_F32 : OP_VBF16_F32, FLAG_PURE | FLAG_FLOAT,
                                    VEC_F32x4, halves, WIRE_NONE, WIRE_NONE, u)
                        : emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr;
                    if (pair) {
                        vr = emit_node(pair_op, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vy, WIRE_NONE, 0);
                    } else if (scaled_row) {
                        /* Round the scaled value once and reuse both operands.
                         * The output is write-only, including on an in-place row. */
                        uint16_t z = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind,
                                               vx, vs1, WIRE_NONE, 0);
                        vr = residual
                            ? emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, z, vy, z, 0)
                            : emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, z, vy, WIRE_NONE, 0);
                    } else if (form_b) {
                        uint16_t sum = emit_node(sub_term ? OP_VSUB : OP_VADD,
                                                 FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vy, WIRE_NONE, 0);
                        vr = assign
                            ? emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, sum, vs1, WIRE_NONE, 0)
                            : emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, sum, vs1, vd, 0);
                    } else {
                        /* vd + x*s1, then + y*s2 (s2 pre-negated for '-') */
                        uint16_t t = assign
                            ? emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vs1, WIRE_NONE, 0)
                            : emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vs1, vd, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vy, vs2, t, 0);
                    }
                    emit_node(OP_VSTORE, 0, d_arr.vec_kind, dp, WIRE_NONE, vr, off);
                }
                uint16_t kstp = emit_const_int(chunks * (int32_t)cf_vec_bytes(d_arr.vec_kind));
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, kstp, WIRE_NONE, 0);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, narrow ? emit_const_int(16) : kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, d_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    return false;
}

/* --- V6: 32B/iter SIMD Conditional Min/Max Relaxation ---
 * Matches:
 *   1) T tmp = scalar + src[iv]; if (tmp < dst[iv]) dst[iv] = tmp;   (also src[iv]+scalar, >)
 *   2) if (src[iv] < dst[iv]) dst[iv] = src[iv];                     (also >)
 * Supports int32_t (VEC_I32x4), float (VEC_F32x4), double (VEC_F64x2). */
/* CF_SIMD_DEBUG=1 reports every loop the vectoriser is offered, and whether a
 * template claimed it.  The templates match on token count and shape, so the
 * only useful question is "why did this loop not match" - and a loop that does
 * not match is otherwise completely invisible.  This is the tool that answers
 * it: run it over a benchmark and read off the shapes that were rejected. */
static bool try_synth_simd_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    const int dbg = (cf_safe_getenv("CF_SIMD_DEBUG") || cf_safe_getenv("CF_VEC_DIAG")) ? 1 : 0;
    if (g_cf.no_simd) return false;
    bool ok = try_synth_simd_for_impl(in_s, in_e, body_pos, iv_name, iv_loc,
                                      bound_is_const, bound_c, bound_loc);
    if (dbg) {
        uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
        uint32_t line = (in_s < g_cf.tok_count) ? g_cf.tokens[in_s].line : 0u;
        fprintf(stderr, "[simd] %-8s core=%-20s L%-4u in_len=%-3u reason=%-16s | ",
                ok ? "MATCH" : "no match", s_cur_core->name, line, in_len,
                ok ? "template" : s_simd_reason);
        for (uint32_t k = in_s; k < in_e && k < in_s + 14u; k++) {
            const Token *t = &g_cf.tokens[k];
            if (t->kind == TOK_IDENT || t->kind == TOK_INT)
                fprintf(stderr, "%.*s ", CF_STR_FMT(tok_text(t)));
            else
                fprintf(stderr, "<k%u> ", (unsigned)t->kind);
        }
        fprintf(stderr, "\n");
    }
    return ok;
}

static bool try_synth_simd_minmax_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                      CfStr iv_name, LocalVar *iv_loc,
                                      bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.no_simd || g_cf.no_sse) return false;
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_S390X ||
        g_cf.target_arch == ARCH_LOONGARCH64 || g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_SH2 ||
        g_cf.target_arch == ARCH_WASM ||
        g_cf.target_arch == ARCH_JVM || g_cf.target_arch == ARCH_LLVM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

    CfStr dst_name = {0}, src_name = {0}, sc_name = {0};
    bool has_scalar = false;
    bool is_max = false;
    bool matched = false;

    /* Shape 1: T tmp = scalar + src[iv]; if (tmp <| > dst[iv]) dst[iv] = tmp; (26 tokens) */
    if (in_len == 26 &&
        g_cf.tokens[in_s + 1].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 2].kind == TOK_ASSIGN &&
        g_cf.tokens[in_s + 9].kind == TOK_SEMI &&
        g_cf.tokens[in_s + 10].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 11].kind == TOK_LPAREN) {
        CfStr tmp_name = tok_name(&g_cf.tokens[in_s + 1]);
        bool lhs_sc = (g_cf.tokens[in_s + 3].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 4].kind == TOK_PLUS &&
                       tok_is_arr_iv(in_s + 5, iv_name, &src_name));
        bool rhs_sc = (!lhs_sc && tok_is_arr_iv(in_s + 3, iv_name, &src_name) &&
                       g_cf.tokens[in_s + 7].kind == TOK_PLUS &&
                       g_cf.tokens[in_s + 8].kind == TOK_IDENT);
        if (lhs_sc || rhs_sc) {
            sc_name = tok_name(&g_cf.tokens[lhs_sc ? (in_s + 3) : (in_s + 8)]);
            uint16_t cmpk = g_cf.tokens[in_s + 13].kind;
            CfStr dst2 = {0};
            if (tok_is_ident_eq(&g_cf.tokens[in_s + 12], tmp_name) &&
                (cmpk == TOK_LT || cmpk == TOK_GT) &&
                tok_is_arr_iv(in_s + 14, iv_name, &dst_name) &&
                g_cf.tokens[in_s + 18].kind == TOK_RPAREN &&
                tok_is_arr_iv(in_s + 19, iv_name, &dst2) &&
                cf_str_eq(dst_name, dst2) &&
                g_cf.tokens[in_s + 23].kind == TOK_ASSIGN &&
                tok_is_ident_eq(&g_cf.tokens[in_s + 24], tmp_name) &&
                g_cf.tokens[in_s + 25].kind == TOK_SEMI) {
                has_scalar = true;
                is_max = (cmpk == TOK_GT);
                matched = true;
            }
        }
    }
    /* Shape 2: if (src[iv] <|> dst[iv]) dst[iv] = src[iv]; (22 tokens) */
    if (!matched && in_len == 22 &&
        g_cf.tokens[in_s].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 1].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 2, iv_name, &src_name) &&
        (g_cf.tokens[in_s + 6].kind == TOK_LT || g_cf.tokens[in_s + 6].kind == TOK_GT) &&
        tok_is_arr_iv(in_s + 7, iv_name, &dst_name) &&
        g_cf.tokens[in_s + 11].kind == TOK_RPAREN) {
        CfStr dst2 = {0}, src2 = {0};
        if (tok_is_arr_iv(in_s + 12, iv_name, &dst2) && cf_str_eq(dst_name, dst2) &&
            g_cf.tokens[in_s + 16].kind == TOK_ASSIGN &&
            tok_is_arr_iv(in_s + 17, iv_name, &src2) && cf_str_eq(src_name, src2) &&
            g_cf.tokens[in_s + 21].kind == TOK_SEMI) {
            is_max = (g_cf.tokens[in_s + 6].kind == TOK_GT);
            matched = true;
        }
    }
    if (!matched) return false;

    SimdArr dst_arr, src_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    LocalVar *sc_loc = NULL;
    if (has_scalar) {
        int si = cf_synth_find_local(sc_name);
        if (si < 0 || s_locals[si].on_stack || s_locals[si].type.ptr_depth != 0 ||
            s_locals[si].type.is_array || &s_locals[si] == iv_loc || &s_locals[si] == bound_loc)
            return false;
        bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
        if (is_fp != ty_is_float(s_locals[si].type)) return false;
        sc_loc = &s_locals[si];
    }

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot();
    int s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot();
    int v_slot = has_scalar ? alloc_temp_vec_slot(dst_arr.vec_kind) : -1;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 2 * (int32_t)cf_vec_bytes(dst_arr.vec_kind), lbl_rem_check);
    }
    if (has_scalar) {
        uint16_t sw = coerce_wire(read_flop(sc_loc->slot), sc_loc->type, make_type(dst_arr.base_ty));
        uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);
    }
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
    emit_block_label(lbl_vec);
    uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t v0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t v1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    if (has_scalar) {
        uint16_t vs = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
        v0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, vs, WIRE_NONE, 0);
        v1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, vs, WIRE_NONE, 0);
    }
    uint16_t d0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint8_t  mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint16_t k32 = emit_const_int(2 * (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    /* Recover final scalar iv = (spn - sb) >> elem_sh */
    uint16_t sb2 = emit_simd_arr_base(&src_arr);
    uint16_t df  = emit_node(OP_SUB, FLAG_PURE, 0, spn, sb2, WIRE_NONE, 0);
    uint16_t fiv = (dst_arr.elem_sh > 0)
                 ? emit_node(OP_LSR_IMM, FLAG_PURE, 0, df, WIRE_NONE, WIRE_NONE, dst_arr.elem_sh)
                 : df;
    write_flop(iv_loc->slot, fiv);
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    if (cf_safe_getenv("CF_SIMD_DEBUG") || cf_safe_getenv("CF_VEC_DIAG")) {
        uint32_t line = (in_s < g_cf.tok_count) ? g_cf.tokens[in_s].line : 0u;
        fprintf(stderr, "[simd] MATCH    core=%-20s L%-4u in_len=%-3u reason=minmax\n",
                s_cur_core->name, line, in_len);
    }
    return true;
}

/* A token range, for matching expressions with macro-style parentheses. */
typedef struct { uint32_t s, e; } TokRange;

/* Drop parentheses that enclose the whole range. */
static TokRange tok_strip_parens(TokRange r) {
    while (r.e > r.s + 1u && g_cf.tokens[r.s].kind == TOK_LPAREN) {
        uint32_t depth = 0, p = r.s;
        for (; p < r.e; p++) {
            uint16_t k = g_cf.tokens[p].kind;
            if (k == TOK_LPAREN) depth++;
            else if (k == TOK_RPAREN && --depth == 0) break;
        }
        if (p != r.e - 1u) break;
        r.s++;
        r.e--;
    }
    return r;
}

/* Position of the only `kind` token outside parentheses and subscripts, or r.e. */
static uint32_t tok_find_top(TokRange r, uint16_t kind) {
    uint32_t found = r.e, depth = 0;
    for (uint32_t p = r.s; p < r.e; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
        else if (k == kind && !depth) {
            if (found != r.e) return r.e;
            found = p;
        }
    }
    return found;
}

static bool match_packed_input(TokRange r, CfStr iv, LocalVar *iv_loc, SimdRow *row);

/* Direct and zero-centered RMSNorm rows share the scaled input z.
 * Match only y[i] = z*w[i] or y[i] = z + z*w[i] after its definition.
 * end excludes the final semicolon. */
static bool match_scaled_row(uint32_t start, uint32_t end, CfStr iv, CfStr *dst,
                             CfStr *x, CfStr *weight, CfStr *scale,
                             LocalVar *iv_loc, SimdRow *packed, bool *residual) {
    const Token *t = g_cf.tokens;
    if (end < start + 21 || t[start + 1].kind != TOK_IDENT || t[start + 2].kind != TOK_ASSIGN)
        return false;
    CfStr tmp = tok_name(&t[start + 1]);
    uint32_t cut = tok_find_top((TokRange){start + 3, end}, TOK_SEMI);
    if (cut + 6 >= end || !tok_is_arr_iv(cut + 1, iv, dst) || t[cut + 5].kind != TOK_ASSIGN)
        return false;
    TokRange init = tok_strip_parens((TokRange){start + 3, cut});
    if (init.e != init.s + 6 || !tok_is_arr_iv(init.s, iv, x) ||
        t[init.s + 4].kind != TOK_STAR || t[init.s + 5].kind != TOK_IDENT) return false;
    *scale = tok_name(&t[init.s + 5]);
    TokRange rhs = tok_strip_parens((TokRange){cut + 6, end});
    if (rhs.e < rhs.s + 6 || !tok_is_ident_eq(&t[rhs.s], tmp)) return false;
    *residual = t[rhs.s + 1].kind == TOK_PLUS;
    TokRange product = *residual ? tok_strip_parens((TokRange){rhs.s + 2, rhs.e}) : rhs;
    if (product.e < product.s + 6 || !tok_is_ident_eq(&t[product.s], tmp) ||
        t[product.s + 1].kind != TOK_STAR) return false;
    TokRange w = tok_strip_parens((TokRange){product.s + 2, product.e});
    if (w.e == w.s + 4 && tok_is_arr_iv(w.s, iv, weight)) {
        /* Ordinary FP32 or FP64 row. */
    } else {
        if (!match_packed_input(w, iv, iv_loc, packed) || packed->offset ||
            packed->literal_offset) return false;
        *weight = tok_name(&t[w.s + 2]);
    }
    return !cf_str_eq(tmp, iv) && !cf_str_eq(tmp, *x) && !cf_str_eq(tmp, *dst) &&
           !cf_str_eq(tmp, *weight) && !cf_str_eq(tmp, *scale);
}

/* Recognize p[i], p[base+i] and p[i+base]. A signed 64-bit index or
 * register base prevents narrower arithmetic from wrapping at a row edge. */
static bool match_row_index(TokRange r, CfStr iv, LocalVar *iv_loc,
                           SimdRow *row) {
    r = tok_strip_parens(r);
    const Token *t = g_cf.tokens;
    if (r.e < r.s + 4 || t[r.s].kind != TOK_IDENT || t[r.s + 1].kind != TOK_LBRACK ||
        t[r.e - 1].kind != TOK_RBRACK) return false;
    TokRange index = tok_strip_parens((TokRange){r.s + 2, r.e - 1});
    row->offset = NULL;
    row->literal_offset = 0;
    if (index.e == index.s + 3 && t[index.s + 1].kind == TOK_PLUS) {
        uint32_t base = index.s, counter = index.s + 2;
        if (tok_is_ident_eq(&t[base], iv)) { base = index.s + 2; counter = index.s; }
        if (!tok_is_ident_eq(&t[counter], iv) || ty_is_unsigned(iv_loc->type)) return false;
        if (t[base].kind == TOK_INT) {
            if (iv_loc->type.base != TY_I64 || (uint64_t)t[base].val > INT32_MAX) return false;
            row->literal_offset = (int32_t)t[base].val;
        } else {
            if (t[base].kind != TOK_IDENT) return false;
            int local = cf_synth_find_local(tok_name(&t[base]));
            if (local < 0) return false;
            LocalVar *offset = &s_locals[local];
            if (offset == iv_loc || !sum_register(offset) || offset->type.base != TY_I64) return false;
            row->offset = offset;
        }
    } else if (index.e != index.s + 1 || !tok_is_ident_eq(&t[index.s], iv)) {
        return false;
    }
    return true;
}

static bool match_simd_row(TokRange r, CfStr iv, LocalVar *iv_loc,
                           LocalVar *bound_loc, SimdRow *row) {
    r = tok_strip_parens(r);
    return match_row_index(r, iv, iv_loc, row) &&
           resolve_simd_arr(tok_name(&g_cf.tokens[r.s]), iv_loc, bound_loc, &row->arr);
}

/* One packed load supplies two FP32 vectors, including offset rows. */
static bool match_packed_input(TokRange r, CfStr iv, LocalVar *iv_loc, SimdRow *row) {
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return false;
    r = tok_strip_parens(r);
    const Token *t = &g_cf.tokens[r.s];
    if (r.e - r.s < 7 || t[0].kind != TOK_IDENT || t[1].kind != TOK_LPAREN ||
        g_cf.tokens[r.e - 1].kind != TOK_RPAREN) return false;
    row->fp16 = cf_str_eq(tok_name(t), CF_STR_LIT("__builtin_cfabric_fp16"));
    if (row->fp16 ? (g_cf.target_arch != ARCH_ARM64 && !x64_target_f16c()) :
        !cf_str_eq(tok_name(t), CF_STR_LIT("__builtin_cfabric_bf16"))) return false;
    if (t[2].kind != TOK_IDENT ||
        !match_row_index((TokRange){r.s + 2, r.e - 1}, iv, iv_loc, row)) return false;
    int li = cf_synth_find_local(tok_name(&t[2]));
    if (li < 0) return false;
    LocalVar *v = &s_locals[li];
    if (v->on_stack || v->type.ptr_depth != 1 || v->type.is_array ||
        v->type.base != TY_U16 || v->type.volatile_quals || v->type.atomic_level) return false;
    row->arr = (SimdArr){.id = v->slot, .base_ty = TY_U16, .elem_sh = 1, .elem_sz = 2};
    return true;
}

/* Share the row recognizer with AXPY. Extended indexing is limited to
 * native floating reductions so an integer accumulator cannot also be a
 * changing row offset. GPU threads have their own reduction schedule. */
static bool match_simd_reduction(uint32_t start, uint32_t end, CfStr iv, LocalVar *iv_loc,
                                 LocalVar *bound, SimdRow *x, SimdRow *y, bool *dot) {
    TokRange rhs = tok_strip_parens((TokRange){start, end});
    uint32_t mul = tok_find_top(rhs, TOK_STAR);
    *dot = mul != rhs.e;
    /* Normalize a packed left operand to the secondary (16-bit)
     * stream. Its byte stride differs from the FP32 accumulator stream. */
    if (*dot && match_packed_input((TokRange){rhs.s, mul}, iv, iv_loc, y))
        return match_simd_row((TokRange){mul + 1, rhs.e}, iv, iv_loc, bound, x) &&
               x->arr.base_ty == TY_F32 && sum_register(iv_loc) && (!bound || sum_register(bound));
    if (!match_simd_row((TokRange){rhs.s, mul}, iv, iv_loc, bound, x)) return false;
    if (*dot && x->arr.base_ty == TY_F32 &&
        match_packed_input((TokRange){mul + 1, rhs.e}, iv, iv_loc, y))
        return sum_register(iv_loc) && (!bound || sum_register(bound));
    if (*dot && (!match_simd_row((TokRange){mul + 1, rhs.e}, iv, iv_loc, bound, y) ||
                 x->arr.base_ty != y->arr.base_ty)) return false;
    if (!x->offset && !x->literal_offset && (!*dot || (!y->offset && !y->literal_offset))) return true;
    return (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) &&
           (x->arr.base_ty == TY_F32 || x->arr.base_ty == TY_F64) &&
           sum_register(iv_loc) && (!bound || sum_register(bound));
}

static uint16_t emit_simd_row_base(const SimdRow *row) {
    uint16_t base = emit_simd_arr_base(&row->arr);
    if (row->literal_offset) {
        int64_t bytes = (int64_t)row->literal_offset << row->arr.elem_sh;
        return emit_node(OP_ADD, FLAG_PURE, 0, base, emit_const_int(bytes), WIRE_NONE, 0);
    }
    if (!row->offset) return base;
    uint16_t bytes = emit_simd_scaled_iv(read_flop(row->offset->slot), row->arr.elem_sh);
    return emit_node(OP_ADD, FLAG_PURE, 0, base, bytes, WIRE_NONE, 0);
}

/* C, Fab and Chapel reach this matcher with different parenthesization. */
static bool match_scaled_input(TokRange term, CfStr iv, LocalVar *iv_loc, LocalVar *bound,
                               uint16_t type, SimdRow *row, LocalVar **scale) {
    term = tok_strip_parens(term);
    uint32_t mul = tok_find_top(term, TOK_STAR);
    if (mul == term.e) return false;
    TokRange left = tok_strip_parens((TokRange){term.s, mul});
    TokRange right = tok_strip_parens((TokRange){mul + 1, term.e});
    /* Scalar multiplication commutes in Chapel and C. Accept the scalar
     * on either side so `x[i] * k` reaches the same vector template. */
    for (int side = 0; side < 2; side++) {
        TokRange factor = side ? right : left;
        TokRange operand = side ? left : right;
        SimdRow candidate;
        LocalVar *found = NULL;
        if (factor.e != factor.s + 1 || g_cf.tokens[factor.s].kind != TOK_IDENT) continue;
        if (!match_simd_row(operand, iv, iv_loc, bound, &candidate) ||
            candidate.arr.base_ty != type) continue;
        if (!simd_scalar_local(tok_name(&g_cf.tokens[factor.s]), iv_loc, bound, type, &found) ||
            found->global_idx >= 0 || found->type.volatile_quals || found->type.atomic_level) continue;
        *row = candidate;
        *scale = found;
        return true;
    }
    return false;
}

/* Split the left spine only. In y + (a*x + b*z) the parenthesized
 * sum must round before adding y and cannot become two updates. */
static uint32_t axpy_last_plus(TokRange r) {
    uint32_t plus = r.e, depth = 0;
    for (uint32_t i = r.s; i < r.e; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth) depth--; }
        else if (k == TOK_PLUS && !depth) plus = i;
    }
    return plus;
}

static bool try_synth_axpy(uint32_t start, uint32_t end, uint32_t body_pos,
                           CfStr iv_name, LocalVar *iv_loc, bool bound_is_const,
                           int64_t bound_c, LocalVar *bound_loc) {
    uint32_t assign = tok_find_top((TokRange){start, end}, TOK_PLUSEQ);
    if (assign == end) assign = tok_find_top((TokRange){start, end}, TOK_ASSIGN);
    if (assign == end) return false;
    SimdRow y, x[CF_AXPY_TERMS];
    LocalVar *scale[CF_AXPY_TERMS], *decay = NULL;
    if (!match_simd_row((TokRange){start, assign}, iv_name, iv_loc, bound_loc, &y) ||
        (y.arr.base_ty != TY_F32 && y.arr.base_ty != TY_F64) ||
        !sum_register(iv_loc) || (!bound_is_const && !sum_register(bound_loc))) return false;

    TokRange rhs = tok_strip_parens((TokRange){assign + 1, end});
    int count = 0;
    if (g_cf.tokens[assign].kind == TOK_ASSIGN) {
        for (;;) {
            uint32_t plus = axpy_last_plus(rhs);
            if (plus == rhs.e) break;
            if (count == CF_AXPY_TERMS)
                return false;
            if (match_scaled_input((TokRange){plus + 1, rhs.e}, iv_name, iv_loc, bound_loc,
                                   y.arr.base_ty, &x[count], &scale[count])) {
                count++;
                rhs = tok_strip_parens((TokRange){rhs.s, plus});
                continue;
            }
            /* Scalar addition commutes: accept x*s + dst with the old
             * destination on the right and the scaled row on the left. */
            if (!count && match_scaled_input((TokRange){rhs.s, plus}, iv_name, iv_loc, bound_loc,
                                             y.arr.base_ty, &x[0], &scale[0])) {
                count = 1;
                rhs = tok_strip_parens((TokRange){plus + 1, rhs.e});
                break;
            }
            return false;
        }
    }
    bool overwrite = !count && g_cf.tokens[assign].kind == TOK_ASSIGN;
    if (count) {
        SimdRow old;
        if (!match_simd_row(rhs, iv_name, iv_loc, bound_loc, &old) &&
            (count != 1 || !match_scaled_input(rhs, iv_name, iv_loc, bound_loc,
                                               y.arr.base_ty, &old, &decay))) return false;
        if (old.arr.base_ty != y.arr.base_ty || old.arr.is_glob != y.arr.is_glob ||
            old.arr.on_stack != y.arr.on_stack || old.arr.id != y.arr.id ||
            old.offset != y.offset || old.literal_offset != y.literal_offset) return false;
    } else {
        if (!match_scaled_input(rhs, iv_name, iv_loc, bound_loc, y.arr.base_ty, x, scale)) return false;
        count = 1;
    }
    if (s_cur_core->num_locals + 10 + 2 * (count - 1) >= MAX_LOCALS) return false;

    int step = simd_step_elems(bound_is_const, bound_c, y.arr.lanes, 2);
    CfIrAxpy op = {0};
    op.kind = y.arr.vec_kind;
    op.overwrite = overwrite;
    op.count = count;
    op.chunks = step / y.arr.lanes;
    op.dst_slot = alloc_temp_int_slot();
    op.end_slot = alloc_temp_int_slot();
    for (int i = 0; i < count; i++) {
        op.terms[i].src_slot = alloc_temp_int_slot();
        op.terms[i].scale_slot = alloc_temp_vec_slot(op.kind);
    }
    if (decay) op.dst_scale_slot = alloc_temp_vec_slot(op.kind);
    op.loop = alloc_label();
    uint32_t tail = alloc_label(), done = alloc_label();

    uint16_t bound = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    op.first = read_flop(iv_loc->slot);
    op.limit = chunk_bound_limit(bound, emit_const_int(step - 1), iv_loc, bound_loc);
    uint16_t fits = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc),
                              op.first, op.limit, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, (int32_t)tail);
    op.dst = emit_simd_row_base(&y);
    for (int i = 0; i < count; i++) {
        /* Terms were matched from the rightmost plus back to y. */
        int j = count - 1 - i;
        CfIrAxpyTerm *term = &op.terms[i];
        term->src = emit_simd_row_base(&x[j]);
        if (!(y.arr.is_glob && x[j].arr.is_glob && y.arr.id != x[j].arr.id))
            emit_simd_alias_guard(op.dst, term->src, op.chunks * (int32_t)cf_vec_bytes(op.kind), tail);
        term->scale = read_flop(scale[j]->slot);
    }
    op.dst_scale = decay ? read_flop(decay->slot) : WIRE_NONE;
    flush_and_invalidate_flops();
    cf_ir_emit_axpy(&op, emit_node);

    /* Resume the original scalar loop relative to the same effective row. */
    uint16_t next = read_flop(op.terms[0].src_slot);
    uint16_t bytes = emit_node(OP_SUB, FLAG_PURE, 0, next, emit_simd_row_base(&x[count - 1]), WIRE_NONE, 0);
    uint8_t shift = ty_is_unsigned(iv_loc->type) ? OP_LSR_IMM : OP_ASR_IMM;
    write_flop(iv_loc->slot, emit_node(shift, FLAG_PURE, y.arr.elem_sh, bytes, WIRE_NONE, WIRE_NONE, 0));
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, tail, done);
    return true;
}

/* 1 when the range is arr[iv], 0 when it is `acc`, -1 for anything else. */
static int tok_minmax_side(TokRange r, CfStr iv_name, CfStr acc, CfStr *arr) {
    CfStr name;
    r = tok_strip_parens(r);
    if (r.e == r.s + 1u) return tok_is_ident_eq(&g_cf.tokens[r.s], acc) ? 0 : -1;
    if (r.e != r.s + 4u || !tok_is_arr_iv(r.s, iv_name, &name)) return -1;
    if (arr->len && !cf_str_eq(*arr, name)) return -1;
    *arr = name;
    return 1;
}

/* Match `acc = max(acc, arr[iv])` or min, spelled as
 *     if (arr[iv] > acc) acc = arr[iv];     acc = arr[iv] > acc ? arr[iv] : acc;
 * in either operand order.  The four comparisons differ only in which of two
 * equal integers they keep. */
static bool tok_match_minmax_reduce(TokRange r, CfStr iv_name, CfStr *acc, CfStr *arr, bool *is_max) {
    const Token *t = g_cf.tokens;
    TokRange cond, yes, no = {0, 0};
    if (r.e < r.s + 14u) return false;
    if (t[r.s].kind == TOK_KW_IF) {
        uint32_t p = r.s + 1u, depth = 0;
        for (; p < r.e; p++) {
            if (t[p].kind == TOK_LPAREN) depth++;
            else if (t[p].kind == TOK_RPAREN && --depth == 0) break;
        }
        if (p >= r.e) return false;
        cond = (TokRange){ r.s + 1u, p + 1u };
        yes  = (TokRange){ p + 1u, r.e };
        if (yes.e > yes.s && t[yes.s].kind == TOK_LBRACE && t[yes.e - 1u].kind == TOK_RBRACE) { yes.s++; yes.e--; }
        if (yes.e < yes.s + 7u || t[yes.s + 1u].kind != TOK_ASSIGN) return false;
        *acc = tok_name(&t[yes.s]);
    } else {
        if (t[r.s].kind != TOK_IDENT || t[r.s + 1u].kind != TOK_ASSIGN) return false;
        *acc = tok_name(&t[r.s]);
        cond = yes = r;
    }
    if (t[yes.s].kind != TOK_IDENT || t[yes.e - 1u].kind != TOK_SEMI) return false;
    yes.s += 2u;
    yes.e--;
    if (t[r.s].kind != TOK_KW_IF) {
        TokRange value = tok_strip_parens(yes);
        uint32_t q = tok_find_top(value, TOK_QUEST), c = tok_find_top(value, TOK_COLON);
        if (q == value.e || c == value.e || c < q) return false;
        cond = (TokRange){ value.s, q };
        yes  = (TokRange){ q + 1u, c };
        no   = (TokRange){ c + 1u, value.e };
    }
    cond = tok_strip_parens(cond);
    static const uint16_t kinds[4] = { TOK_GT, TOK_GE, TOK_LT, TOK_LE };
    uint32_t at = cond.e;
    bool greater = false;
    for (int k = 0; k < 4 && at == cond.e; k++) {
        at = tok_find_top(cond, kinds[k]);
        greater = k < 2;
    }
    if (at == cond.e) return false;
    int left  = tok_minmax_side((TokRange){ cond.s, at }, iv_name, *acc, arr);
    int right = tok_minmax_side((TokRange){ at + 1u, cond.e }, iv_name, *acc, arr);
    int taken = tok_minmax_side(yes, iv_name, *acc, arr);
    if (left < 0 || right < 0 || taken < 0 || left == right) return false;
    if (no.e) {
        int other = tok_minmax_side(no, iv_name, *acc, arr);
        if (other < 0 || other == taken) return false;
    } else if (taken != 1) {
        return false;
    }
    *is_max = greater == (taken == left);
    return true;
}

/* --- 32B/iter int32 minimum/maximum reduction ------------------------------
 * Floats stay scalar: `a > m` drops NaNs where a vector maximum keeps them. */
static bool try_synth_simd_minmax_reduce_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                             CfStr iv_name, LocalVar *iv_loc,
                                             bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.no_simd || (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)) || cf_target_gpu()) return false;
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;

    CfStr acc_name = {0}, arr_name = {0};
    bool is_max = false;
    if (!tok_match_minmax_reduce((TokRange){ in_s, in_e }, iv_name, &acc_name, &arr_name, &is_max)) return false;
    int ai = cf_synth_find_local(acc_name);
    if (ai < 0 || s_locals[ai].on_stack || s_locals[ai].type.ptr_depth != 0 || s_locals[ai].type.is_array ||
        s_locals[ai].type.base != TY_I32 || &s_locals[ai] == iv_loc || &s_locals[ai] == bound_loc) return false;
    LocalVar *acc = &s_locals[ai];
    SimdArr arr;
    if (!resolve_simd_arr(arr_name, iv_loc, bound_loc, &arr) || arr.base_ty != TY_I32) return false;

    uint8_t mop = is_max ? OP_VMAX : OP_VMIN;
    int p_slot = alloc_temp_int_slot(), e_slot = alloc_temp_int_slot();
    int v_slot[2] = { alloc_temp_vec_slot(arr.vec_kind), alloc_temp_vec_slot(arr.vec_kind) };
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bound = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t lim = chunk_bound_limit(bound, emit_const_int(arr.lanes * 2 - 1), iv_loc, bound_loc);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t enter = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, enter, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t base = emit_simd_arr_base(&arr);
    uint16_t first = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(iv0, arr.elem_sh), WIRE_NONE, 0);
    uint16_t last  = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(lim, arr.elem_sh), WIRE_NONE, 0);
    uint16_t splat = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, arr.vec_kind, read_flop(acc->slot), WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, first, WIRE_NONE, WIRE_NONE, p_slot);
    emit_node(OP_FFLOP_WR, 0, 0, last, WIRE_NONE, WIRE_NONE, e_slot);
    for (int k = 0; k < 2; k++) emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, splat, WIRE_NONE, WIRE_NONE, v_slot[k]);

    emit_block_label(lbl_vec);
    uint16_t ptr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p_slot);
    for (int k = 0; k < 2; k++) {
        uint16_t best = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot[k]);
        uint16_t val  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, arr.vec_kind, ptr, WIRE_NONE, WIRE_NONE, (int32_t)cf_vec_bytes(arr.vec_kind) * k);
        best = emit_node(mop, FLAG_PURE | FLAG_FLOAT, arr.vec_kind, best, val, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, best, WIRE_NONE, WIRE_NONE, v_slot[k]);
    }
    uint16_t next = emit_node(OP_ADD, FLAG_PURE, 0, ptr, emit_const_int(2 * (int32_t)cf_vec_bytes(arr.vec_kind)), WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, next, WIRE_NONE, WIRE_NONE, p_slot);
    uint16_t stop = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t more = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, next, stop, WIRE_NONE, 0);
    emit_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    flush_and_invalidate_flops();

    uint16_t half[2];
    for (int k = 0; k < 2; k++)
        half[k] = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot[k]);
    uint16_t both = emit_node(mop, FLAG_PURE | FLAG_FLOAT, arr.vec_kind, half[0], half[1], WIRE_NONE, 0);
    write_flop(acc->slot, emit_node(OP_VHSUM, FLAG_PURE, arr.vec_kind, both, WIRE_NONE, WIRE_NONE, mop));
    ptr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p_slot);
    uint16_t done = emit_node(OP_SUB, FLAG_PURE, 0, ptr, emit_simd_arr_base(&arr), WIRE_NONE, 0);
    write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, arr.elem_sh, done, WIRE_NONE, WIRE_NONE, 0));
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    return true;
}

/* --- V6b: 32B/iter shifted-index max/min relaxation ------------------------
 * Matches the DP/update shape
 *     dst[iv] = max_int(c + src[iv - k], dst[iv]);
 * where c and k are scalar locals that the loop body does not modify and
 * src/dst are unit-stride int32/f32/f64 arrays.  Both the shift and the
 * broadcast addend are loop-invariant, so a 16-byte load from src + (iv - k)
 * is the lane-for-lane counterpart of the scalar access; the vector loop
 * stops at bound - (step-1), keeping every shifted lane in bounds. */
static bool try_synth_simd_shift_max_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                         CfStr iv_name, LocalVar *iv_loc,
                                         bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.no_simd) return false;
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_S390X ||
        g_cf.target_arch == ARCH_LOONGARCH64 || g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_SH2 ||
        g_cf.target_arch == ARCH_WASM ||
        g_cf.target_arch == ARCH_JVM || g_cf.target_arch == ARCH_LLVM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    if (in_e <= in_s || in_e - in_s > 24) return false;

    const Token *t = g_cf.tokens;
    CfStr dst_name = {0}, src_name = {0}, cmp_name = {0}, c_name = {0}, k_name = {0};
    bool is_max = false;
    uint32_t p = in_s;

    /* dst[iv] = name( ... ) ; */
    if (t[p].kind == TOK_IDENT) dst_name = tok_name(&t[p]); else return false;
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_ASSIGN) return false;
    if (t[p].kind != TOK_IDENT) return false;
    CfStr fn = tok_name(&t[p]);
    is_max = cf_str_eq(fn, CF_STR_LIT("max")) || cf_str_eq(fn, CF_STR_LIT("max_int")) ||
             cf_str_eq(fn, CF_STR_LIT("max_i32"));
    bool is_min = cf_str_eq(fn, CF_STR_LIT("min")) || cf_str_eq(fn, CF_STR_LIT("min_int"));
    if (!is_max && !is_min) return false;
    p++;
    if (t[p++].kind != TOK_LPAREN) return false;

    /* c + src[iv - k], or the commutative src[iv - k] + c */
    bool sc_first = (t[p].kind == TOK_IDENT && t[p + 1].kind == TOK_PLUS);
    if (sc_first) {
        c_name = tok_name(&t[p]);
        p += 2;
    }
    if (t[p].kind != TOK_IDENT || t[p + 1].kind != TOK_LBRACK ||
        !tok_is_ident_eq(&t[p + 2], iv_name) || t[p + 3].kind != TOK_MINUS ||
        t[p + 4].kind != TOK_IDENT || t[p + 5].kind != TOK_RBRACK) return false;
    src_name = tok_name(&t[p]);
    k_name = tok_name(&t[p + 4]);
    p += 6;
    if (sc_first) {
        if (t[p++].kind != TOK_COMMA) return false;
    } else {
        if (t[p++].kind != TOK_PLUS) return false;
        c_name = tok_name(&t[p++]);
        if (t[p++].kind != TOK_COMMA) return false;
    }
    /* The compared array need not be the stored-to array: knapsack writes
     * row[w] but takes max(..., prev[w]). */
    if (t[p].kind != TOK_IDENT) return false;
    cmp_name = tok_name(&t[p]);
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_RPAREN || t[p++].kind != TOK_SEMI || p != in_e) return false;

    SimdArr dst_arr, src_arr, cmp_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr) ||
        !resolve_simd_arr(cmp_name, iv_loc, bound_loc, &cmp_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty || dst_arr.base_ty != cmp_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    int ci = cf_synth_find_local(c_name), ki = cf_synth_find_local(k_name);
    if (ci < 0 || ki < 0) return false;
    LocalVar *c_loc = &s_locals[ci], *k_loc = &s_locals[ki];
    if (c_loc->on_stack || c_loc->type.ptr_depth != 0 || c_loc->type.is_array ||
        c_loc == iv_loc || c_loc == bound_loc) return false;
    if (k_loc->on_stack || k_loc->type.ptr_depth != 0 || k_loc->type.is_array ||
        k_loc == iv_loc || k_loc == bound_loc || ty_is_float(k_loc->type)) return false;
    bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
    if (is_fp != ty_is_float(c_loc->type)) return false;
    if (ident_modified_in_tokens(in_s, in_e, c_name) ||
        ident_modified_in_tokens(in_s, in_e, k_name)) return false;

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot(), s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot(), c_slot = alloc_temp_int_slot();
    int v_slot = alloc_temp_vec_slot(dst_arr.vec_kind);
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = chunk_bound_limit(bw0, kst, iv_loc, bound_loc);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, iv_cmp_cc(iv_loc), iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    uint16_t cb = emit_simd_arr_base(&cmp_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 2 * (int32_t)cf_vec_bytes(dst_arr.vec_kind), lbl_rem_check);
    }
    if (!(dst_arr.is_glob && cmp_arr.is_glob && dst_arr.id != cmp_arr.id)) {
        emit_simd_alias_guard(db, cb, 2 * (int32_t)cf_vec_bytes(dst_arr.vec_kind), lbl_rem_check);
    }
    uint16_t sw = coerce_wire(read_flop(c_loc->slot), c_loc->type, make_type(dst_arr.base_ty));
    uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);

    uint16_t kv  = read_flop(k_loc->slot);
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    uint16_t skv = emit_simd_scaled_iv(kv, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sbase = emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0);
    uint16_t ebase = emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, sbase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, ebase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, e_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, cb, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, c_slot);
    emit_block_label(lbl_vec);
    uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t a0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t a1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint16_t bc = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
    a0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, bc, WIRE_NONE, 0);
    a1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, bc, WIRE_NONE, 0);
    uint16_t d0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint8_t mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint16_t k32 = emit_const_int(2 * (int32_t)cf_vec_bytes(dst_arr.vec_kind));
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    uint16_t cpn = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, cpn, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    /* Advance the induction variable inside the loop body, before the back edge,
     * so the scalar tail starts at the first element the vector loop did not do. */
    uint16_t ivr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    uint16_t kstep = emit_const_int(step_e);
    uint16_t niv = emit_node(OP_ADD, FLAG_PURE, 0, ivr, kstep, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, niv, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    if (cf_safe_getenv("CF_SIMD_DEBUG")) {
        fprintf(stderr, "[simd] V6b MATCH L%u: %.*s[%.*s - k] max\n",
                g_cf.tokens[in_s].line, CF_STR_FMT(dst_name), CF_STR_FMT(src_name));
    }
    return true;
}

static bool expr_has_short_circuit(uint32_t pos, uint16_t end_tok) {
    int depth = 0;
    bool found = false;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) {
            depth++;
        } else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) {
                if (tk == end_tok) break;
                return false;
            }
            depth--;
        } else if (depth == 0) {
            if (tk == end_tok) break;
            if (tk == TOK_LAND || tk == TOK_LOR) found = true;
            else if (tk == TOK_COMMA || tk == TOK_QUEST || tk == TOK_COLON ||
                     tk == TOK_ASSIGN || (tk >= TOK_PLUSEQ && tk <= TOK_RSHIFTEQ)) {
                return false;
            }
        }
        pos++;
    }
    return found;
}

static bool scan_next_top_op(uint32_t pos, uint16_t stop_tok, uint16_t target_op) {
    int depth = 0;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0) {
            if (tk == target_op) return true;
            if (tk == stop_tok || tk == TOK_SEMI) return false;
        }
        pos++;
    }
    return false;
}
