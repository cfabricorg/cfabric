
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
    uint8_t  is_red;
    uint16_t slot;
    bool known;
    bool fresh;
    uint16_t source;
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
    const CfAccessWindow *guard;
    CfAffineBinding facts[CF_PAR_MAX_CAPS + 9];
    uint32_t nfacts;
    const char *rejected;
    uint8_t work_shift;
    uint32_t ctx_size;
    int32_t  red_cap;
    uint8_t  red_op;          /* OP_ADD / OP_XOR / OP_OR */
} ParSite;

static ParSite  s_par_sites[CF_PAR_MAX_SITES];
static uint32_t s_par_site_count;
static bool     s_in_par_synth;      /* synthesizing an outlined body: no nesting */

/* Calls that cannot appear in a parallel body: shared state, or a scheduler/
 * allocator the runtime must not enter from several threads at once. */
static const CfStr k_par_impure_call[] = {
    CF_STR_INIT("printf"), CF_STR_INIT("fprintf"), CF_STR_INIT("sprintf"), CF_STR_INIT("snprintf"),
    CF_STR_INIT("puts"), CF_STR_INIT("putchar"), CF_STR_INIT("fputc"), CF_STR_INIT("fputs"),
    CF_STR_INIT("fwrite"), CF_STR_INIT("fopen"), CF_STR_INIT("fclose"), CF_STR_INIT("fread"),
    CF_STR_INIT("fseek"), CF_STR_INIT("ftell"), CF_STR_INIT("fflush"), CF_STR_INIT("exit"),
    CF_STR_INIT("abort"), CF_STR_INIT("malloc"), CF_STR_INIT("calloc"), CF_STR_INIT("realloc"),
    CF_STR_INIT("free"), CF_STR_INIT("rand"), CF_STR_INIT("srand"), CF_STR_INIT("time"),
    CF_STR_INIT("clock"), CF_STR_INIT("getenv"), CF_STR_INIT("system"), CF_STR_INIT("strtok"),
    CF_STR_INIT("localtime"), CF_STR_INIT("scanf"), CF_STR_INIT("fscanf"), CF_STR_INIT("sscanf"),
};

static bool par_body_calls_impure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        for (size_t i = 0; i < sizeof(k_par_impure_call) / sizeof(k_par_impure_call[0]); i++) {
            if (cf_str_eq(nm, k_par_impure_call[i])) return true;
        }
    }
    return false;
}

/* Cheap pre-filter for "this body writes a global": skips a call site we would
 * have to abort on later. The netlist validator is still the authority (it also
 * catches writes through pointers); this only keeps the common case silent. */static bool par_body_writes_global(uint32_t s, uint32_t e) {
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        CfStr gname = symbol_name(SYM_GLOBAL, g);
        for (uint32_t p = s; p < e; p++) {
            if (!tok_is_ident_eq(&g_cf.tokens[p], gname)) continue;
            if (p > s) {
                uint16_t prev = g_cf.tokens[p - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field access */
            }
            uint32_t q = p + 1;
            for (;;) {                                  /* skip g[...] and g.f / g->f */
                if (q < e && g_cf.tokens[q].kind == TOK_LBRACK) {
                    int depth = 0;
                    while (q < e) {
                        if (g_cf.tokens[q].kind == TOK_LBRACK) depth++;
                        else if (g_cf.tokens[q].kind == TOK_RBRACK && --depth == 0) { q++; break; }
                        q++;
                    }
                } else if (q + 1 < e && (g_cf.tokens[q].kind == TOK_DOT ||
                                         g_cf.tokens[q].kind == TOK_ARROW) &&
                           g_cf.tokens[q + 1].kind == TOK_IDENT) {
                    q += 2;
                } else {
                    break;
                }
            }
            if (q >= e) continue;
            uint16_t nx = g_cf.tokens[q].kind;
            if (nx == TOK_ASSIGN || nx == TOK_INC || nx == TOK_DEC ||
                nx == TOK_PLUSEQ || nx == TOK_MINUSEQ || nx == TOK_STAREQ ||
                nx == TOK_SLASHEQ || nx == TOK_PERCENTEQ || nx == TOK_AMPEQ ||
                nx == TOK_PIPEEQ || nx == TOK_CARETEQ ||
                nx == TOK_LSHIFTEQ || nx == TOK_RSHIFTEQ) return true;
        }
    }
    return false;
}

static bool par_decls_name(uint32_t s, uint32_t e, CfStr name) {
    for (uint32_t p = s + 1; p < e; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        uint32_t q = p;
        while (q > s && g_cf.tokens[q-1].kind == TOK_STAR) q--;
        if (q > s && cf_is_type_start(q-1)) return true;
    }
    return false;
}

/* Every occurrence of `name` must be the target of the same compound
 * assignment, and only order-independent ops are supported. */
static bool par_reduction_only(uint32_t s, uint32_t e, CfStr name,
                               bool *seen, uint8_t *op_out) {
    *seen = false;
    uint16_t first = 0;
    for (uint32_t p = s; p < e; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        if (p > s) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            if (prev == TOK_INC || prev == TOK_DEC || prev == TOK_AMP) return false;
        }
        if (p + 1 >= e) return false;
        uint16_t next = g_cf.tokens[p + 1].kind;
        if (next != TOK_PLUSEQ && next != TOK_MINUSEQ && next != TOK_STAREQ &&
            next != TOK_PIPEEQ && next != TOK_AMPEQ && next != TOK_CARETEQ &&
            next != TOK_LSHIFTEQ && next != TOK_RSHIFTEQ) return false;
        if (!*seen) { first = next; *seen = true; }
        else if (next != first) return false;
    }
    /* Only ops whose neutral per-chunk accumulator is 0 fold correctly here. */
    if      (first == TOK_PLUSEQ)  *op_out = OP_ADD;
    else if (first == TOK_CARETEQ) *op_out = OP_XOR;
    else if (first == TOK_PIPEEQ)  *op_out = OP_OR;
    else return false;
    return true;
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

static uint8_t par_mem_kind(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return cf_target_ilp32() ? MEM_U32 : MEM_I64;
    switch (t.base) {
    case TY_F64: return MEM_F64;
    case TY_I8:  return MEM_I8;
    case TY_U8:  return MEM_U8;
    case TY_I16: return MEM_I16;
    case TY_U16: return MEM_U16;
    case TY_I64:
    case TY_U64: return MEM_I64;
    default:     return MEM_I32;
    }
}

static bool par_cap_ok(CType t) {
    if (t.is_array || ty_is_struct(t)) return false;
    if (ty_is_f32(t)) return false;          /* keep 8-byte ctx slots exact */
    if (t.ptr_depth > 0) return true;
    return t.base == TY_I8 || t.base == TY_U8 || t.base == TY_I16 || t.base == TY_U16 ||
           t.base == TY_I32 || t.base == TY_U32 || t.base == TY_I64 || t.base == TY_U64 ||
           t.base == TY_F64;
}

static bool par_add_capture(ParSite *ps, CfStr name, CType ty, bool is_red) {
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        if (cf_str_eq(ps->caps[i].name, name)) return true;
    }
    if (ps->ncaps >= CF_PAR_MAX_CAPS) return false;
    ParCap *c = &ps->caps[ps->ncaps];
    memset(c, 0, sizeof(*c));
    c->name = name;
    c->type    = ty;
    c->ctx_off = ps->ncaps * 8u;
    c->is_red  = is_red ? 1 : 0;
    ps->ncaps++;
    return true;
}

/* Store one capture / reduction partial slot. Helpers for the call site. */
static void par_ctx_store(uint16_t ctxp, uint32_t off, CType ty, uint16_t val) {
    uint8_t mk = par_mem_kind(ty);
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
        !strncmp(c->name, "__cf_par_", 9)) return PAR_UNSAFE;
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

static bool par_body_passes_shared(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        int depth = 0;
        for (uint32_t q = p + 1; q < e; q++) {
            uint16_t tk = g_cf.tokens[q].kind;
            if (tk == TOK_LPAREN) { depth++; continue; }
            if (tk == TOK_RPAREN) { if (--depth == 0) break; continue; }
            if (tk != TOK_IDENT) continue;
            if (q > p + 1) {
                uint16_t prev = g_cf.tokens[q - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field */
            }
            CfStr nm = tok_name(&g_cf.tokens[q]);
            if (cf_synth_find_symbol(SYM_GLOBAL, nm) >= 0) return true;
        }
    }
    return false;
}

static bool par_body_callees_pure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        int cid = cf_synth_find_symbol(SYM_CORE, nm);
        if (cid < 0) continue;                           /* extern: filtered earlier */
        if (par_summary(cid) & PAR_UNSAFE) return false;
    }
    return true;
}

/* Only constant-valued captures, the outer IV and bounded inner loops
 * contribute facts. Never use an inner range outside its own loop body. */
static ParSite *s_par_body;
static struct {
    uint32_t body;
    const char *reason;
    unsigned guarded_arrays;
    CfAccessWindow windows[CF_PAR_MAX_CAPS];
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

static const char *par_prove_window(ParSite *ps, uint32_t first, uint32_t end) {
    bool down = ps->step_c < 0;
    int64_t start = ps->dynamic_start ? (down ? INT32_MAX : INT32_MIN) : ps->init_c;
    int64_t last = ps->bound_is_const ? ps->bound_c : (down ? INT32_MIN : INT32_MAX);
    if (last > INT32_MAX || last < INT32_MIN || start < INT32_MIN || start > INT32_MAX)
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
            if (!a->fresh && !b->fresh) ps->needs_guard = true;
        }
    }
    if (ps->needs_guard && cf_ptr_size() != 8) return "requires 64-bit range checks";
    if (ps->needs_guard && s_par_previous_count >= 0 && !ps->guard)
        return "missing range check on replay";
    if (ps->guard) {
        for (unsigned i = 0; i < ps->narrays; i++) {
            const CfAccessWindow *a = &ps->arrays[i]->window, *b = &ps->guard[i];
            if (a->written != b->written || a->bytes.stride != b->bytes.stride ||
                a->bytes.lo != b->bytes.lo || a->bytes.hi != b->bytes.hi)
                return "array range changed on replay";
        }
    }
    return NULL;
}

/* Resolve derived bases and actual writes in the IR. */
static bool par_candidate_accesses(ParSite *ps) {
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *cap = &ps->caps[i];
        if (!cap->type.ptr_depth) continue;
        if (cap->type.ptr_depth != 1 || cap->is_red || cap->type.volatile_quals)
            return false;
        ps->arrays[ps->narrays++] = cap;
    }
    if (ps->narrays && (ps->iv_type.base != TY_I32 ||
        (!ps->bound_is_const && ps->caps[0].type.base != TY_I32))) return false;
    const Token *t = g_cf.tokens;
    uint32_t end = ps->body_end;
    if (ident_modified_in_tokens(ps->body_pos, end, ps->iv_name) ||
        par_decls_name(ps->body_pos, end, ps->iv_name)) return false;
    for (uint32_t p = ps->body_pos; p < end; p++) {
        if (t[p].kind == TOK_IDENT) {
            CfStr name = tok_name(&t[p]);
            int global = cf_synth_find_symbol(SYM_GLOBAL, name);
            int ext = cf_synth_find_symbol(SYM_EXTERN, name);
            if (global >= 0 && (ps->narrays || g_cf.globals[global].type.ptr_depth)) return false;
            if (ext >= 0 && g_cf.externs[ext].is_var) return false;
        }
        if (!ps->narrays) continue;
        if (t[p].kind == TOK_ARROW) return false;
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
static uint16_t par_endpoint(uint16_t base, uint16_t iv, int32_t stride, int32_t bias, uint16_t *ok) {
    uint16_t offset = par_binary(OP_MUL, iv, emit_const_int(stride));
    if (bias) offset = par_binary(OP_ADD, offset, emit_const_int(bias));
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
        const CfAffine a = ps->guard[i].bytes;
        uint16_t base = ps->arrays[i]->source;
        bool reverse = (a.stride < 0) != down;
        lo[i] = par_endpoint(base, reverse ? last : start, a.stride, a.lo, &ok);
        hi[i] = par_endpoint(base, reverse ? start : last, a.stride, a.hi, &ok);
        for (unsigned j = 0; j < i; j++) {
            if (!ps->guard[i].written && !ps->guard[j].written) continue;
            uint16_t before = par_compare(CC_LO, hi[i], lo[j]);
            uint16_t after = par_compare(CC_LO, hi[j], lo[i]);
            ok = par_binary(OP_AND, ok, par_binary(OP_OR, before, after));
        }
    }
    /* One chunk sets the worker's IV step to the original source step.
     * Running 32 cyclic chunks on one thread would still reorder writes. */
    return emit_node(OP_MUX, FLAG_PURE, 0, chunks, emit_const_int(1), ok, 0);
}

/* The dispatcher budgets 16 work units per thread. Flat arithmetic
 * needs roughly 2^18 iterations to amortize a second worker on M1 Max.
 * Retain the original budget for nested loops. Calls and long expressions
 * land between those extremes. This affects dispatch only, never IVs. */
static uint8_t par_work_shift(uint32_t first, uint32_t end) {
    unsigned weight = end - first;
    for (uint32_t p = first; p < end; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_DO) return 0;
        if (k == TOK_IDENT && p + 1 < end && g_cf.tokens[p+1].kind == TOK_LPAREN)
            weight += 128;
    }
    return weight <= 48 ? 13 : weight <= 128 ? 11 : 8;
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
                    ps->guard ? "runtime alias check" : "static separation");
        for (unsigned j = 0; j < ps->narrays; j++) {
            CfAffine window = ps->arrays[j]->window.bytes;
            fprintf(stderr, " stride=%lld span=%lld bytes",
                    (long long)window.stride * ps->step_c,
                    (long long)window.hi - window.lo + 1);
        }
        if (ps->red_cap >= 0) fprintf(stderr, " integer reduction");
        fprintf(stderr, " worker threshold=%u trips\n", 32u << ps->work_shift);
    }
}

static const char *s_par_reject = "ok";
#define PAR_REJECT(r) do { s_par_reject = (r); return false; } while (0)

static bool try_synth_parallel_for(uint32_t body_pos, uint32_t body_end,
                                   CfStr iv_name, const LocalVar *iv_loc,
                                   bool bound_is_const, int64_t bound_c,
                                   const LocalVar *bound_loc,
                                   int64_t init_c, int64_t step_c, bool inclusive, bool dynamic_start) {
    if (s_in_par_synth) PAR_REJECT("nested");                     /* no nested regions */
    if (strncmp(s_cur_core->name, "__cf_par_", 9) == 0) PAR_REJECT("in par core");
    if (s_par_site_count >= CF_PAR_MAX_SITES) PAR_REJECT("max sites");
    if (!par_cap_ok(iv_loc->type)) PAR_REJECT("iv type");
    if (par_body_calls_impure(body_pos, body_end)) PAR_REJECT("impure call");
    if (par_body_writes_global(body_pos, body_end)) PAR_REJECT("global write");
    if (!par_body_callees_pure(body_pos, body_end)) PAR_REJECT("impure callee");
    if (par_body_passes_shared(body_pos, body_end)) PAR_REJECT("shared arg");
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
    if ((inclusive || dynamic_start || step_c < 0) && (iv_loc->type.base != TY_I32 ||
        (bound_is_const ? bound_c > INT32_MAX : bound_loc->type.base != TY_I32)))
        PAR_REJECT("unsupported inclusive width");
    ps->inclusive = inclusive;
    ps->dynamic_start = dynamic_start;
    ps->compare = step_c < 0 ? (inclusive ? CC_GE : CC_GT) : (inclusive ? CC_LE : CC_LT);
    ps->init_c         = init_c;
    ps->step_c         = step_c;
    ps->bound_is_const = bound_is_const ? 1 : 0;
    ps->bound_c        = bound_c;
    ps->red_cap        = -1;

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
        if (cf_str_eq(nm, iv_name)) continue;
        int li = cf_synth_find_local(nm);
        if (li < 0) continue;  /* body-local, global or function */
        if (par_decls_name(body_pos, body_end, nm)) PAR_REJECT("shadowed capture");
        LocalVar *lv = &s_locals[li];
        if (lv->on_stack || !par_cap_ok(lv->type)) PAR_REJECT("uncapturable local");

        bool seen = false;
        uint8_t rop = 0;
        bool red = par_reduction_only(body_pos, body_end, nm, &seen, &rop);
        if (!red) {
            /* read-only use: reject if the body writes it at all */
            if (ident_modified_in_tokens(body_pos, body_end, nm)) PAR_REJECT("modified capture");
            if (!par_add_capture(ps, nm, lv->type, false)) PAR_REJECT("capture limit");
        } else {
            if (ps->red_cap >= 0) PAR_REJECT("multiple reductions");                 /* one reduction in v1 */
            /* Integer reductions are exactly associative, so folding per-chunk
             * partials is bit-identical to the serial loop. FP addition is not,
             * and changing a program's rounding is not an "optimization". */
            if (ty_is_float(lv->type)) PAR_REJECT("floating-point reduction");
            if (!par_add_capture(ps, nm, lv->type, true)) PAR_REJECT("capture limit");
            ps->red_cap = (int32_t)(ps->ncaps - 1);
            ps->red_op  = rop;
        }
    }

    if (!par_candidate_accesses(ps)) PAR_REJECT("unproven pointer independence");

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

    if (s_par_previous_count >= 0) {
        int i = 0;
        while (i < s_par_previous_count && s_par_previous[i].body != body_pos) i++;
        if (i == s_par_previous_count) PAR_REJECT("unproven memory dependence");
        if (s_par_previous[i].reason) PAR_REJECT(s_par_previous[i].reason);
        if (s_par_previous[i].guarded_arrays) {
            if (s_par_previous[i].guarded_arrays != ps->narrays)
                PAR_REJECT("array captures changed on replay");
            ps->guard = s_par_previous[i].windows;
        }
    }
    /* ---- Reserve the outlined core ---- */
    if (g_cf.core_count >= MAX_CORES) return false;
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
    ps->ctx_size = (ps->ncaps + CF_PAR_CHUNKS + dynamic_start) * 8u;

    /* ---- Call site: ctx on the caller's stack ---- */
    uint32_t ctx_off = (s_cur_core->local_mem_bytes + 15u) & ~15u;
    s_cur_core->local_mem_bytes = ctx_off + ps->ctx_size;
    uint16_t ctxp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)ctx_off);

    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *c = &ps->caps[i];
        if (c->is_red) continue;                    /* caller's value folded after join */
        int li = cf_synth_find_local(c->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        int64_t value;
        if (!c->is_red && is_unroll_int_var(lv) && slot_const_value(lv->slot, &value) &&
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

    if (ps->guard) {
        nch_w = par_guard_chunks(ps, start, distance, nch_w);
        /* A fallback writes only the first partial. Keep the remaining fold
         * inputs at the integer reduction identity. */
        if (ps->red_cap >= 0)
            emit_zero_stack_bytes(ctx_off + ps->ncaps * 8u, CF_PAR_CHUNKS * 8u);
    }
    uint16_t argw[4] = { body_ptr, nch_w, ctxp, trips_w };
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t an = emit_node(OP_ARG, 0, i, argw[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    int eid = par_get_extern_id();
    flush_dirty_flops();
    emit_node(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);

    /* ---- Fold the per-chunk partials back into the reduction ---- */
    if (ps->red_cap >= 0) {
        ParCap *rc = &ps->caps[ps->red_cap];
        int li = cf_synth_find_local(rc->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint8_t mk = par_mem_kind(rc->type);
        uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
        uint16_t acc = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                 (int32_t)(ps->ncaps * 8u));
        for (uint32_t c = 1; c < CF_PAR_CHUNKS; c++) {
            uint16_t part = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                      (int32_t)(ps->ncaps * 8u + c * 8u));
            acc = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, acc, part, WIRE_NONE, 0);
        }
        uint16_t prev = read_flop(lv->slot);
        uint16_t sum  = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, prev, acc, WIRE_NONE, 0);
        write_flop(lv->slot, coerce_wire(sum, make_type(fl ? TY_F64 : TY_I64), lv->type));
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
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;

        uint16_t base = read_flop(iv_slot);
        uint16_t ivk  = (k == 0) ? base
                                 : emit_node(OP_ADD, FLAG_PURE, 0, base,
                                             emit_const_int((int64_t)k * step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivk, word_int_type(false), iv_loc->type));
        cf_token_pos = body_pos;
        synth_stmt();

        /* release per-lane block locals so the next lane starts clean */
        if (s_cur_core->local_mem_bytes == saved_lmem) {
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
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;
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
        s_local_count    = 0;
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = s_user_lbl_highwater = 0;
        for (uint32_t i = 0; i < MAX_LOCALS; i++) {
            s_var_wire[i]  = WIRE_NONE;
            s_var_dirty[i] = 0;
        }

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
            if (c->is_red) {
                uint16_t z = ty_is_float(c->type) ? emit_const_f64(0) : emit_const_int(0);
                write_flop(lv->slot, coerce_wire(z, ty_is_float(c->type) ? make_type(TY_F64)
                                                                         : make_type(TY_I64), c->type));
                continue;
            }
            uint8_t mk = par_mem_kind(c->type);
            uint8_t fl = (mk == MEM_F64) ? (FLAG_FLOAT | FLAG_PURE) : FLAG_PURE;
            uint16_t v = emit_node(OP_MEM_LD, fl, MEM_AUX(mk, 0), read_flop(ctx_slot),
                                   WIRE_NONE, WIRE_NONE, (int32_t)c->ctx_off);
            write_flop(lv->slot, v);
        }
        flush_and_invalidate_flops();

        LocalVar *lv_iv = par_new_local(ps->iv_name, ps->iv_type);
        uint16_t iv_slot = lv_iv->slot;

        /* i = init + chunk * step */
        uint16_t ch = read_flop(0);
        uint16_t m  = emit_node(OP_MUL, FLAG_PURE, 0, ch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t start = ps->dynamic_start
            ? emit_node(OP_MEM_LD, 0, MEM_I64, read_flop(ctx_slot), WIRE_NONE, WIRE_NONE, ps->ctx_size - 8)
            : emit_const_int(ps->init_c);
        uint16_t i0 = par_binary(OP_ADD, m, start);
        /* Keep chunk counters wide even when inactive lanes exceed INT_MAX. */
        write_flop(iv_slot, i0);
        flush_and_invalidate_flops();

        /* bound wire: constant, or the captured local */
        int bi = ps->bound_is_const ? -1 : cf_synth_find_local(ps->bound_name);

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t iv0, bw0;
        iv0 = read_flop(iv_slot);
        bw0 = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, ps->compare, iv0, bw0, WIRE_NONE, 0);
        emit_cond_branch(OP_BRZ, c0, lbl_end);
        emit_label(lbl_top);

        uint32_t prev_locals = s_local_count;
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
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

        /* i += nchunks * step */
        uint16_t ivc = read_flop(iv_slot);
        uint16_t nch = read_flop(1);
        uint16_t str = emit_node(OP_MUL, FLAG_PURE, 0, nch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t ivn = emit_node(OP_ADD, FLAG_PURE, 0, ivc, str, WIRE_NONE, 0);
        write_flop(iv_slot, ivn);
        flush_dirty_flops();
        /* if (i < bound) goto top */
        uint16_t ivc2 = read_flop(iv_slot);
        uint16_t bw2  = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c2   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, ps->compare, ivc2, bw2, WIRE_NONE, 0);
        emit_cond_branch(OP_BRNZ, c2, lbl_top);
        emit_label(lbl_end);

        /* Write this chunk's reduction partial (or zero) into ctx->partial[chunk]. */
        uint32_t part_off = ps->ncaps * 8u;
        {
            uint16_t cw = read_flop(0);
            uint16_t st; CType st_ty;
            if (ps->red_cap >= 0) {
                ParCap *rc = &ps->caps[ps->red_cap];
                int li = cf_synth_find_local(rc->name);
                st = read_flop(s_locals[li].slot);
                st_ty = rc->type;
            } else {
                st = emit_const_int(0);
                st_ty = make_type(TY_I64);
            }
            uint8_t mk = par_mem_kind(st_ty);
            uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
            uint16_t offs = emit_node(OP_MUL, FLAG_PURE, 0, cw, emit_const_int(8), WIRE_NONE, 0);
            uint16_t addr = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(ctx_slot), offs, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), addr, WIRE_NONE, st, (int32_t)part_off);
        }
        flush_and_invalidate_flops();
        emit_node(OP_RET, FLAG_PURE, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);

        core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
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

static bool try_synth_simd_for_impl(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    /* The SIMD templates emit their own arithmetic, which would bypass the
     * per-operation overflow checks; keep those loops scalar when enabled. */
    if (s_check_overflow) return false;
    if (g_cf.target_arch == ARCH_RV64) return false; /* RV64IMAFD baseline: scalar/unrolled path */
    if (g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_Z80 ||
        g_cf.target_arch == ARCH_6502 || g_cf.target_arch == ARCH_M68K ||
        g_cf.target_arch == ARCH_I8086 || g_cf.target_arch == ARCH_PDP11 ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 || g_cf.target_arch == ARCH_OR1K ||
        g_cf.target_arch == ARCH_S390X || g_cf.target_arch == ARCH_X86)
        return false; /* no 128-bit SIMD on these targets */
    if (g_cf.target_arch == ARCH_LLVM) return false; /* Leave vectorization to LLVM. */
    if (g_cf.target_arch == ARCH_WASM) return false; /* scalar MVP; Wasm SIMD is a later phase */
    if (g_cf.target_arch == ARCH_JVM) return false;  /* scalar stack IR; SIMD is a later phase */
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
    if (in_len < 6 || g_cf.tokens[in_e - 1].kind != TOK_SEMI) return false;

    CfStr n0, n1, n2;

    /* --- V1: 64B/iter SIMD Fill: dst[iv] = const_or_var; --- */
    if ((in_len == 6 || in_len == 7) &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN) {
        SimdArr dst;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
            uint16_t scalar_w = WIRE_NONE;
            bool is_fp_arr = (dst.base_ty == TY_F32 || dst.base_ty == TY_F64);
            bool ok_val = false;
            int64_t iv_c = 0; double fp_c = 0.0;
            LocalVar *vloc = NULL;
            if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                iv_c = g_cf.tokens[in_s + 5].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                       g_cf.tokens[in_s + 6].kind == TOK_INT) {
                iv_c = -g_cf.tokens[in_s + 6].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_FLOAT && is_fp_arr) {
                memcpy(&fp_c, &g_cf.tokens[in_s + 5].val, 8); ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                n1 = tok_name(&g_cf.tokens[in_s + 5]);
                int vi = cf_synth_find_local(n1);
                if (vi >= 0 && !s_locals[vi].on_stack && s_locals[vi].type.ptr_depth == 0 &&
                    !s_locals[vi].type.is_array && &s_locals[vi] != iv_loc && &s_locals[vi] != bound_loc) {
                    vloc = &s_locals[vi];
                    if (is_fp_arr == ty_is_float(vloc->type)) ok_val = true;
                }
            }
            if (ok_val) {
                int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                int chunks = step_e / dst.lanes;
                int cur_slot = alloc_temp_int_slot();
                int end_slot = alloc_temp_int_slot();
                int vec_slot = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst   = emit_const_int(step_e - 1);
                uint16_t lim   = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0   = read_flop(iv_loc->slot);
                uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                if (vloc) {
                    scalar_w = coerce_wire(read_flop(vloc->slot), vloc->type, make_type(dst.base_ty));
                } else if (is_fp_arr) {
                    if (dst.base_ty == TY_F32) {
                        scalar_w = emit_const_f32((float)fp_c);
                    } else {
                        int64_t fbits = 0; memcpy(&fbits, &fp_c, 8);
                        scalar_w = emit_const_f64(fbits);
                    }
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
                        emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, u * 16);
                    }
                    uint16_t kstp = emit_const_int(chunks * 16);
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
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t sb = emit_simd_arr_base(&src);
            if (!(dst.is_glob && src.is_glob && dst.id != src.id)) {
                emit_simd_alias_guard(db, sb, chunks * 16, lbl_rem_check);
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
                    int32_t off = u * 16;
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
                uint16_t kstp = emit_const_int(chunks * 16);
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

    /* --- V4a: 32B/iter SIMD SAXPY: y[iv] += a * x[iv]; --- */
    if (in_len == 12 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 5].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 6].kind == TOK_STAR &&
        tok_is_arr_iv(in_s + 7, iv_name, &n1)) {
        n2 = tok_name(&g_cf.tokens[in_s + 5]);
        SimdArr y_arr, x_arr;
        int ai = cf_synth_find_local(n2);
        if (ai >= 0 && !s_locals[ai].on_stack && ty_is_float(s_locals[ai].type) &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &y_arr) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &x_arr) &&
            y_arr.base_ty == x_arr.base_ty &&
            (y_arr.base_ty == TY_F32 || y_arr.base_ty == TY_F64)) {
            int step_e = simd_step_elems(bound_is_const, bound_c, y_arr.lanes, 2);
            int chunks = step_e / y_arr.lanes;
            int y_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int a_slot = alloc_temp_vec_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t yb = emit_simd_arr_base(&y_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            if (!(y_arr.is_glob && x_arr.is_glob && y_arr.id != x_arr.id)) {
                emit_simd_alias_guard(yb, xb, chunks * 16, lbl_rem_check);
            }
            uint16_t aw  = coerce_wire(read_flop(s_locals[ai].slot), s_locals[ai].type, make_type(y_arr.base_ty));
            uint16_t va  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, aw, WIRE_NONE, WIRE_NONE, 0);
            uint16_t siv = emit_simd_scaled_iv(iv0, y_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, y_arr.elem_sh);
            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, va, WIRE_NONE, WIRE_NONE, a_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t vav = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr = emit_node(OP_VFMA,  FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, vav, vx, vy, 0);
                    emit_node(OP_VSTORE, 0, y_arr.vec_kind, yp, WIRE_NONE, vr, off);
                }
                uint16_t k32 = emit_const_int(chunks * 16);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, k32, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, k32, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, y_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V5: 32B/iter SIMD Reduction: acc += a[iv]; or acc += a[iv] * b[iv]; --- */
    if ((in_len == 7 || in_len == 12) &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0)) {
        bool is_dot = (in_len == 12 && g_cf.tokens[in_s + 6].kind == TOK_STAR &&
                       tok_is_arr_iv(in_s + 7, iv_name, &n1));
        if (in_len == 7 || is_dot) {
            n2 = tok_name(&g_cf.tokens[in_s]);
            int ai = cf_synth_find_local(n2);
            SimdArr a_arr, b_arr;
            if (ai >= 0 && !s_locals[ai].on_stack && s_locals[ai].type.ptr_depth == 0 &&
                !s_locals[ai].type.is_array && &s_locals[ai] != iv_loc && &s_locals[ai] != bound_loc &&
                resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) &&
                (!is_dot || (resolve_simd_arr(n1, iv_loc, bound_loc, &b_arr) && b_arr.base_ty == a_arr.base_ty))) {
                LocalVar *acc_loc = &s_locals[ai];
                bool ok_red = false;
                if (a_arr.base_ty == TY_F64 && acc_loc->type.base == TY_F64) ok_red = true;
                else if (a_arr.base_ty == TY_F32 && acc_loc->type.base == TY_F32) ok_red = true;
                else if (a_arr.base_ty == TY_I32 && acc_loc->type.base == TY_I32) ok_red = true;
                else if (a_arr.base_ty == TY_I64 && acc_loc->type.base == TY_I64 && !is_dot) ok_red = true;
                /* u8 sums widen each 16-byte load into u32 lanes (OP_VPADAL),
                 * so a byte lane never overflows.  The x64 SWAR path is kept:
                 * its allocator has no register outside every pool to use as
                 * scratch, unlike ARM64's v8-v15. */
                else if (a_arr.base_ty == TY_U8 && !is_dot &&
                         g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                         (acc_loc->type.base == TY_I32 || acc_loc->type.base == TY_U32 ||
                          acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64))
                    ok_red = true;

                if (ok_red) {
                    int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = is_dot ? alloc_temp_int_slot() : -1;
                    int e_slot  = alloc_temp_int_slot();
                    int va0_sl  = alloc_temp_vec_slot();
                    int va1_sl  = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    bool is_fp = (a_arr.base_ty == TY_F32 || a_arr.base_ty == TY_F64);
                    bool u8_sum = (a_arr.base_ty == TY_U8);
                    /* Byte sums accumulate in 32-bit lanes after widening. */
                    uint8_t acc_kind = u8_sum ? VEC_I32x4 : a_arr.vec_kind;
                    uint16_t z_sc = is_fp ? (a_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0))
                                          : emit_const_int(0);
                    uint16_t vz   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, acc_kind, z_sc, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t ab   = emit_simd_arr_base(&a_arr);
                    uint16_t siv  = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                    uint16_t slm  = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    if (is_dot) {
                        uint16_t bb = emit_simd_arr_base(&b_arr);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, bb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    }
                    emit_block_label(lbl_vec);
                    {
                        uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1  = is_dot ? emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot) : WIRE_NONE;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 16);
                        if (is_dot) {
                            uint16_t b0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t b1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 16);
                            if (is_fp) {
                                ac0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, ac0, 0);
                                ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, ac1, 0);
                            } else {
                                uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, WIRE_NONE, 0);
                                uint16_t m1 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, WIRE_NONE, 0);
                                ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, m0, WIRE_NONE, 0);
                                ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, m1, WIRE_NONE, 0);
                            }
                        } else if (u8_sum) {
                            ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
                        } else {
                            ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, a1, WIRE_NONE, 0);
                        }
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t k32 = emit_const_int(32);
                        uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                        if (is_dot) {
                            uint16_t np1 = emit_node(OP_ADD, FLAG_PURE, 0, p1, k32, WIRE_NONE, 0);
                            emit_node(OP_FFLOP_WR, 0, 0, np1, WIRE_NONE, WIRE_NONE, p1_slot);
                        }
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    /* Horizontal reduction -> acc += hsum(va0 + va1); restore iv */
                    {
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, acc_kind, ac0, ac1, WIRE_NONE, 0);
                        uint8_t  hfl = FLAG_PURE | (is_fp ? (FLAG_FLOAT | (a_arr.base_ty == TY_F32 ? FLAG_F32 : 0)) : 0);
                        uint16_t hsm = emit_node(OP_VHSUM, hfl, acc_kind, vsm, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t cur_acc = read_flop(acc_loc->slot);
                        uint16_t new_acc = emit_node(is_fp ? OP_FADD : OP_ADD, hfl, 0, cur_acc, hsm, WIRE_NONE, 0);
                        if (acc_loc->type.base == TY_I32) {
                            new_acc = emit_node(OP_SXTW, FLAG_PURE, 0, new_acc, WIRE_NONE, WIRE_NONE, 0);
                        }
                        write_flop(acc_loc->slot, new_acc);
                        uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t ab2  = emit_simd_arr_base(&a_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V9: 32B/iter byte scan: sum += a[iv]; hits += (a[iv] == K); --------
     * Two reductions share one loaded 16-byte vector:
     *   sum  widens the bytes with OP_VPADAL (u8 -> u32 lanes, no overflow);
     *   hits turns the bytes into an all-ones mask (xor with the splatted key,
     *        compare to zero) and widens that too.  A mask byte is 0xFF, so the
     *        accumulated total counts 255 per match and one exact /255 at the
     *        end recovers the hit count.
     * ARM64 only, since OP_VPADAL lowers there. */
    if (g_cf.target_arch == ARCH_ARM64 && in_len == 18 &&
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
                int va0_sl = alloc_temp_vec_slot(), va1_sl = alloc_temp_vec_slot();
                int vc0_sl = alloc_temp_vec_slot(), vk_sl  = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst = emit_const_int(step_e - 1);
                uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0 = read_flop(iv_loc->slot);
                uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t z32 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I32x4,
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
                    ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                    ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
                    uint16_t x0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a0, ksv, WIRE_NONE, 0);
                    uint16_t x1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a1, ksv, WIRE_NONE, 0);
                    uint16_t m0 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t m1 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x1, WIRE_NONE, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m0, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m1, WIRE_NONE, 0);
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
                    uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_I32x4, ac0, ac1, WIRE_NONE, 0);
                    uint16_t hsm = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, vsm, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t cur = read_flop(sum_loc->slot);
                    uint16_t na  = emit_node(OP_ADD, FLAG_PURE, 0, cur, hsm, WIRE_NONE, 0);
                    if (sum_loc->type.base == TY_I32)
                        na = emit_node(OP_SXTW, FLAG_PURE, 0, na, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(sum_loc->slot, na);

                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t hc  = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, cc0, WIRE_NONE, WIRE_NONE, 0);
                    /* Each match contributed 0xFF per byte; the total is 255x. */
                    uint16_t hits = emit_node(OP_UDIV, FLAG_PURE | FLAG_NONNEG, 0, hc,
                                              emit_const_int(255), WIRE_NONE, 0);
                    uint16_t curc = read_flop(cnt_loc->slot);
                    uint16_t nc   = emit_node(OP_ADD, FLAG_PURE, 0, curc, hits, WIRE_NONE, 0);
                    if (cnt_loc->type.base == TY_I32)
                        nc = emit_node(OP_SXTW, FLAG_PURE, 0, nc, WIRE_NONE, WIRE_NONE, 0);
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
                    int vr_sl = alloc_temp_vec_slot();
                    int vi_sl = alloc_temp_vec_slot();
                    int vx_sl = alloc_temp_vec_slot();
                    int vy_sl = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
                    uint16_t bw0 = emit_const_int(bound_c);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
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
                        uint16_t k16 = emit_const_int(16);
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
    if (in_len == 19 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ) {
        bool form_b = (g_cf.tokens[in_s + 5].kind == TOK_LPAREN);
        CfStr xa = {0}, ya = {0}, sa = {0}, sb = {0};
        bool sub_term = false, shape_ok = false;
        if (form_b) {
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
        SimdArr d_arr, x_arr, y_arr;
        LocalVar *s1_loc = NULL, *s2_loc = NULL;
        if (shape_ok &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &d_arr) &&
            resolve_simd_arr(xa, iv_loc, bound_loc, &x_arr) &&
            resolve_simd_arr(ya, iv_loc, bound_loc, &y_arr) &&
            d_arr.base_ty == x_arr.base_ty && d_arr.base_ty == y_arr.base_ty &&
            (d_arr.base_ty == TY_F32 || d_arr.base_ty == TY_F64) &&
            simd_scalar_local(sa, iv_loc, bound_loc, d_arr.base_ty, &s1_loc) &&
            (form_b || simd_scalar_local(sb, iv_loc, bound_loc, d_arr.base_ty, &s2_loc))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, d_arr.lanes, 2);
            int chunks = step_e / d_arr.lanes;
            int d_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int y_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int vs1_sl = alloc_temp_vec_slot();
            int vs2_sl = form_b ? -1 : alloc_temp_vec_slot();
            uint8_t f32f = (d_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&d_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            uint16_t yb = emit_simd_arr_base(&y_arr);
            if (!(d_arr.is_glob && x_arr.is_glob && d_arr.id != x_arr.id)) {
                emit_simd_alias_guard(db, xb, chunks * 16, lbl_rem_check);
            }
            if (!(d_arr.is_glob && y_arr.is_glob && d_arr.id != y_arr.id)) {
                emit_simd_alias_guard(db, yb, chunks * 16, lbl_rem_check);
            }
            {
                uint16_t s1w = coerce_wire(read_flop(s1_loc->slot), s1_loc->type, make_type(d_arr.base_ty));
                uint16_t v1  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                         s1w, WIRE_NONE, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v1, WIRE_NONE, WIRE_NONE, vs1_sl);
                if (!form_b) {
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
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            emit_block_label(lbl_vec);
            {
                uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t vs1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs1_sl);
                uint16_t vs2 = form_b ? WIRE_NONE
                             : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs2_sl);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr;
                    if (form_b) {
                        uint16_t sum = emit_node(sub_term ? OP_VSUB : OP_VADD,
                                                 FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vy, WIRE_NONE, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, sum, vs1, vd, 0);
                    } else {
                        /* vd + x*s1, then + y*s2 (s2 pre-negated for '-') */
                        uint16_t t = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vs1, vd, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vy, vs2, t, 0);
                    }
                    emit_node(OP_VSTORE, 0, d_arr.vec_kind, dp, WIRE_NONE, vr, off);
                }
                uint16_t kstp = emit_const_int(chunks * 16);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, kstp, WIRE_NONE, 0);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, kstp, WIRE_NONE, 0);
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
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("CF_SIMD_DEBUG") ? 1 : 0;
    /* CF_NO_SIMD=1 disables vectorisation entirely, so the value of the SIMD
     * templates can be measured instead of assumed. */
    static int no_simd = -1;
    if (no_simd < 0) no_simd = getenv("CF_NO_SIMD") ? 1 : 0;
    if (no_simd) return false;
    bool ok = try_synth_simd_for_impl(in_s, in_e, body_pos, iv_name, iv_loc,
                                      bound_is_const, bound_c, bound_loc);
    if (dbg) {
        uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
        uint32_t line = (in_s < g_cf.tok_count) ? g_cf.tokens[in_s].line : 0u;
        fprintf(stderr, "[simd] %-8s L%-4u in_len=%-3u arch=%d bound_const=%d | ",
                ok ? "MATCH" : "no match", line, in_len, (int)g_cf.target_arch,
                (int)bound_is_const);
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
    if (getenv("CF_NO_SIMD")) return false;   /* CF_NO_SIMD must cover EVERY vector path,
                                               * not just try_synth_simd_for, or the tool
                                               * reports "identical code" for benchmarks
                                               * whose vector ops come from here. */
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_WASM ||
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
    int v_slot = has_scalar ? alloc_temp_vec_slot() : -1;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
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
    uint16_t v1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    if (has_scalar) {
        uint16_t vs = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
        v0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, vs, WIRE_NONE, 0);
        v1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, vs, WIRE_NONE, 0);
    }
    uint16_t d0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t  mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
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
    if (getenv("CF_NO_SIMD")) return false;
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
        g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_WASM ||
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
    int v_slot = alloc_temp_vec_slot();
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    uint16_t cb = emit_simd_arr_base(&cmp_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
    }
    if (!(dst_arr.is_glob && cmp_arr.is_glob && dst_arr.id != cmp_arr.id)) {
        emit_simd_alias_guard(db, cb, 32, lbl_rem_check);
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
    uint16_t a1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    uint16_t bc = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
    a0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, bc, WIRE_NONE, 0);
    a1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, bc, WIRE_NONE, 0);
    uint16_t d0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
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
    if (getenv("CF_SIMD_DEBUG")) {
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
