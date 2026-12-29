/* Capture a generic procedure's definition environment. Its signature and
 * body are resolved only when a call supplies the missing values or types. */
typedef enum { RUNTIME_ARG, PARAM_ARG, TYPE_ARG, INFERRED_ARG, ELEMENT_ARG } FormalKind;

typedef struct Formal {
    FormalKind kind;
    Lexeme name;
    struct Formal *next;
} Formal;

typedef struct Instance {
    Actual *key;
    Symbol *fn;
    struct Instance *next;
} Instance;

typedef struct Generic {
    Symbol *definition;
    Module *module;
    bool ctypes, math;
    Scanner signature;
    Formal *formals;
    Instance *instances;
    struct Generic *overload;
    bool constrained;
} Generic;

static void procedure(Parser *p, bool exported, bool inline_proc) {
    Lexeme name = identifier(p);
    Symbol *previous = find_symbol(p, name);
    Generic *overload = previous && previous->id > p->scope && !previous->imported ? previous->generic : NULL;
    if (overload && (previous->inline_proc != inline_proc || exported))
        ch_error(p, name, "incompatible overload of '%s'", name.text);
    Symbol *fn = overload ? previous : bind(p, name, UNKNOWN, true);
    fn->procedure = true;
    fn->inline_proc = inline_proc;
    fn->exported = exported;
    Scanner signature = ch_position(p);
    bool generic = false;
    Formal *formals = NULL, **tail = &formals;
    expect(p, "(");
    if (!take(p, ")")) {
        do {
            Formal *f = ch_alloc(p, sizeof(*f));
            *tail = f;
            tail = &f->next;
            if (take(p, "param")) f->kind = PARAM_ARG;
            else if (take(p, "type")) f->kind = TYPE_ARG;
            else {
                take(p, "const");
                take(p, "ref");
            }
            f->name = identifier(p);
            if (take(p, ":")) {
                if (f->kind == TYPE_ARG) ch_error(p, f->name, "unsupported type constraint");
                bool array = at(p, "[");
                if (array) skip_group(p);
                if (f->kind == RUNTIME_ARG && take(p, "?")) {
                    f->kind = array ? ELEMENT_ARG : INFERRED_ARG;
                    identifier(p);
                } else skip_expr(p);
            } else if (f->kind == RUNTIME_ARG) f->kind = INFERRED_ARG;
            if (f->kind == PARAM_ARG && take(p, "=")) skip_expr(p);
            if (f->kind != RUNTIME_ARG) generic = true;
        } while (take(p, ","));
        expect(p, ")");
    }
    if (overload) {
        Formal *a = formals, *b = overload->formals;
        while (a && b && a->kind == b->kind) { a = a->next; b = b->next; }
        if (a || b || !generic) ch_error(p, name, "overloads require matching formal kinds");
    }
    if (!generic) {
        ch_restore_source(p, signature);
        int scope = p->scope;
        p->scope = p->next_id;
        p->function = fn;
        procedure_formals(p, fn, NULL);
        procedure_result(p, fn);
        procedure_body(p, fn);
        p->symbols = fn;
        p->function = NULL;
        p->scope = scope;
        return;
    }
    if (exported || !strcmp(name.text, "main"))
        ch_error(p, name, "generic procedure requires a concrete entry point");
    Generic *g = fn->generic = ch_alloc(p, sizeof(*g));
    g->definition = fn;
    g->overload = overload;
    g->formals = formals;
    g->signature = signature;
    g->module = p->module;
    g->ctypes = p->ctypes;
    g->math = p->math;
    bool returns_param = take(p, "param");
    if (overload && fn->param_result != returns_param) ch_error(p, name, "incompatible param return");
    fn->param_result = returns_param;
    if (take(p, ":")) skip_expr(p);
    g->constrained = take(p, "where");
    if (g->constrained) skip_expr(p);
    else for (Generic *other = overload; other; other = other->overload)
        if (!other->constrained) ch_error(p, name, "duplicate '%s'", name.text);
    if (take(p, "do")) skip_statement(p);
    else if (at(p, "{")) skip_group(p);
    else ch_error(p, p->token, "expected generic procedure body");
}

/* Only types and canonical parameter literals participate in the key.
 * Inferred runtime values can differ between calls to the same instance. */
static bool same_arguments(Formal *f, Actual *a, Actual *b) {
    for (; f; f = f->next, a = a->next, b = b->next) {
        if (a->type != b->type) return false;
        /* Shape and stride values are runtime data. Keep the dense case
         * separate so a later column call can't inhibit vectorization. */
        if (a->array && (a->array->domain->rank != b->array->domain->rank ||
                         a->array->borrowed != b->array->borrowed)) return false;
        if (f->kind == PARAM_ARG && a->value &&
            strcmp(a->value->token.text, b->value->token.text)) return false;
    }
    return true;
}

static Symbol *find_instance(Parser *p, Generic *g, Actual *args) {
    for (Instance *i = g->instances; i; i = i->next) {
        if (!same_arguments(g->formals, args, i->key)) continue;
        if (!i->fn) ch_error(p, g->definition->name, "recursive specialization of '%s'", g->definition->name.text);
        return i->fn;
    }
    return NULL;
}

static Symbol *instantiate(Parser *p, Generic *g, Actual *args, bool probe);

static Symbol *specialize(Parser *p, Generic *g, Actual **runtime) {
    Actual *args = NULL, **tail = &args;
    for (Formal *f = g->formals; f; f = f->next) {
        Actual *a = ch_alloc(p, sizeof(*a));
        *tail = a;
        tail = &a->next;
        if (at(p, ")")) {
            if (f->kind == PARAM_ARG) continue; /* Check default in definition scope. */
            ch_error(p, p->token, "missing argument '%s'", f->name.text);
        }
        if (f != g->formals) expect(p, ",");
        a->start = ch_position(p);
        if (f->kind == PARAM_ARG) {
            Expr *e = expression(p, 1);
            if (!constant(e))
                ch_error(p, e->token, "expected a compile-time value for param '%s'", f->name.text);
            a->type = e->type;
            a->value = ch_eval(p, e, e->type);
        } else if (f->kind == TYPE_ARG) {
            a->type = type_expr(p);
        } else {
            *runtime = a;
            runtime = &a->next_runtime;
            if (f->kind == INFERRED_ARG) {
                a->value = expression(p, 1);
                a->type = a->value->type;
            } else if (f->kind == ELEMENT_ARG) {
                Symbol *base = find_symbol(p, p->token);
                if (!base || !base->domain || !base->type) ch_error(p, p->token, "expected array argument");
                pop(p);
                a->array = at(p, "[") ? subscript(p, base, NULL) : base;
                a->type = base->type;
            } else skip_expr(p);
        }
    }
    expect(p, ")");
    if (g->overload) {
        Generic *winner = NULL, *fallback = NULL;
        for (Generic *candidate = g; candidate; candidate = candidate->overload) {
            if (!candidate->constrained) { fallback = candidate; continue; }
            /* Formal defaults and conversions belong to each candidate.
             * Never resolve a losing body or change the caller's arguments. */
            Actual *copy = NULL, **next = &copy;
            for (Actual *arg = args; arg; arg = arg->next) {
                *next = ch_alloc(p, sizeof(Actual));
                **next = *arg;
                next = &(*next)->next;
            }
            if (!instantiate(p, candidate, copy, true)) continue;
            if (winner) ch_error(p, g->definition->name, "ambiguous where clauses for '%s'", g->definition->name.text);
            winner = candidate;
        }
        if (!winner) winner = fallback;
        if (!winner) ch_error(p, g->definition->name, "no matching where clause for '%s'", g->definition->name.text);
        g = winner;
    }
    Symbol *result = instantiate(p, g, args, false);
    if (!result) ch_error(p, g->definition->name, "no matching where clause for '%s'", g->definition->name.text);
    return result;
}

static Symbol *instantiate(Parser *p, Generic *g, Actual *args, bool probe) {
    Symbol *cached = find_instance(p, g, args);
    if (cached) return cached;

    /* Resolve in declaration order, outside any caller loop or reduction.
     * Keep the shared arena, generated functions and symbol counter live. */
    Scanner resume = ch_position(p);
    Symbol *symbols = p->symbols, *function = p->function;
    Module *module = p->module;
    bool infer_array = p->infer_array;
    p->infer_array = false;
    Expr *view_extent = p->view_extent;
    p->view_extent = NULL;
    Symbol *promotion = p->promotion, *reduction = p->reduction;
    bool reducing = p->reducing, ctypes = p->ctypes, math = p->math;
    int capture = p->forall_scope, scope = p->scope;
    p->symbols = g->definition;
    p->module = g->module;
    p->ctypes = g->ctypes;
    p->math = g->math;
    p->promotion = p->reduction = NULL;
    p->reducing = false;
    p->forall_scope = 0;
    ch_restore_source(p, g->signature);
    Symbol *fn = ch_alloc(p, sizeof(*fn));
    fn->id = ++p->next_id;
    fn->name = g->definition->name;
    fn->procedure = true;
    fn->inline_proc = g->definition->inline_proc;
    p->scope = p->next_id;
    p->function = fn;
    if (procedure_formals(p, fn, args)) cached = find_instance(p, g, args);
    procedure_result(p, fn);
    bool eligible = !take(p, "where") || param_condition(p, expression(p, 1));
    if (eligible && !cached && !probe) {
        if (++p->specializations > 4096)
            ch_error(p, fn->name, "procedure specialization limit exceeded");
        Instance *i = ch_alloc(p, sizeof(*i));
        i->key = args;
        i->next = g->instances;
        g->instances = i;
        procedure_body(p, fn);
        i->fn = fn;
    }
    ch_restore_source(p, resume);
    p->symbols = symbols;
    p->function = function;
    p->scope = scope;
    p->module = module;
    p->infer_array = infer_array;
    p->view_extent = view_extent;
    p->promotion = promotion;
    p->reduction = reduction;
    p->reducing = reducing;
    p->forall_scope = capture;
    p->ctypes = ctypes;
    p->math = math;
    return eligible ? (cached ? cached : fn) : NULL;
}
