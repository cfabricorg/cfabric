/* A slice retains its base allocation and logical indices. Resolve each
 * selector once, immediately before the statement using the view. */
static void before_statement(Parser *p, Stmt *s) {
    Stmt **tail = &p->prelude;
    while (*tail) tail = &(*tail)->next;
    *tail = s;
}

static bool same_bound(Expr *a, Expr *b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind || a->type != b->type || a->symbol != b->symbol ||
        strcmp(a->token.text, b->token.text)) return false;
    return same_bound(a->left, b->left) && same_bound(a->right, b->right);
}

/* 0: statically different bounds, 1: identical, 2: needs a runtime check. */
/* AUDIT[BLACK] CHPL-07 (source): skips CHECK_SHAPE when mutable bound changes between decls */
static int domain_relation(Domain *a, Domain *b) {
    if (a->rank != b->rank) return 0;
    int relation = 1;
    for (int i = 0; i < a->rank; i++) {
        if (a->inclusive[i] != b->inclusive[i]) return 0;
        if (same_bound(a->lo[i], b->lo[i]) && same_bound(a->hi[i], b->hi[i])) continue;
        bool literal = a->lo[i] && a->lo[i]->kind == LITERAL &&
                       b->lo[i] && b->lo[i]->kind == LITERAL &&
                       a->hi[i] && a->hi[i]->kind == LITERAL &&
                       b->hi[i] && b->hi[i]->kind == LITERAL;
        if (literal) return 0;
        relation = 2;
    }
    return relation;
}

static void conform(Parser *p, Symbol *a, Symbol *b, bool same_indices) {
    if (a->domain == b->domain) return;
    if (a->domain->rank != b->domain->rank)
        ch_error(p, b->name, "unsupported array arguments with different domains");
    if (same_indices && !a->slice && !b->slice) {
        int relation = domain_relation(a->domain, b->domain);
        if (relation == 1) return;
        if (relation == 0)
            ch_error(p, b->name, "unsupported array arguments with different domains");
    }
    Stmt *check = ch_alloc(p, sizeof(*check));
    check->kind = CHECK_SHAPE;
    check->symbol = a;
    check->domain = b->domain;
    check->inclusive = same_indices;
    before_statement(p, check);
}

/* Parse one scalar index or range per dimension. Scalar selectors drop
 * an axis. A bare '..' retains the entire dimension, including its origin. */
static Symbol *subscript(Parser *p, Symbol *base, Expr *index) {
    expect(p, "[");
    Domain *d = ch_alloc(p, sizeof(*d));
    Expr *fixed[MAX_RANK] = {0};
    for (int i = 0; i < base->domain->rank; i++) {
        if (i) expect(p, ",");
        if (take(p, "..")) {
            if (!at(p, ",") && !at(p, "]")) ch_error(p, p->token, "expected full or bounded slice");
            d->rank++;
            continue;
        }
        Expr *lo = expression(p, 1);
        check_value(p, I64, lo);
        if (!at(p, "..") && !at(p, "..<")) { fixed[i] = lo; continue; }
        int axis = d->rank++;
        d->lo[axis] = lo;
        d->inclusive[axis] = !strcmp(pop(p).text, "..");
        d->hi[axis] = expression(p, 1);
        check_value(p, I64, d->hi[axis]);
    }
    expect(p, "]");
    if (!d->rank) {
        if (!index) ch_error(p, base->name, "expected an array slice");
        index->kind = INDEX;
        index->left = fixed[0];
        index->right = fixed[1];
        return NULL;
    }
    Symbol *s = ch_alloc(p, sizeof(*s));
    d->id = s->id = ++p->next_id;
    s->name = base->name;
    s->domain = d;
    s->type = base->type;
    s->strided = s->borrowed = true;
    s->immutable = base->immutable;
    s->slice = base;
    memcpy(s->fixed, fixed, sizeof(fixed));
    Stmt *decl = ch_alloc(p, sizeof(*decl));
    decl->kind = DECL;
    decl->token = base->name;
    decl->symbol = s;
    before_statement(p, decl);
    return s;
}

static bool ref_declaration(Parser *p) {
    Scanner start = ch_position(p);
    bool readonly = take(p, "const");
    if (!take(p, "ref")) { ch_restore_source(p, start); return false; }
    Lexeme name = identifier(p);
    expect(p, "=");
    Symbol *base = lookup(p, identifier(p));
    if (!base->domain || !base->type) ch_error(p, name, "expected an array slice");
    if (!readonly && base->immutable) ch_error(p, name, "cannot take mutable ref to constant array");
    Symbol *s = at(p, "[") ? subscript(p, base, NULL) : base;
    Domain *d = s->domain;
    if (take(p, ".")) {
        expect(p, "reindex");
        expect(p, "(");
        d = named_domain(p);
        if (!d) {
            bool braces = take(p, "{");
            d = domain_literal(p);
            if (braces) expect(p, "}");
            Stmt *decl = ch_alloc(p, sizeof(*decl));
            decl->kind = DECL;
            decl->symbol = ch_alloc(p, sizeof(Symbol));
            decl->symbol->domain = decl->domain = d;
            before_statement(p, decl);
        }
        expect(p, ")");
        if (d->rank != s->domain->rank) ch_error(p, name, "reindex requires the same rank");
    }
    expect(p, ";");
    Symbol *binding = bind(p, name, s->type, readonly);
    binding->domain = d;
    binding->strided = binding->borrowed = true;
    binding->slice = s;
    conform(p, s, binding, false);
    Stmt *alias = ch_alloc(p, sizeof(*alias));
    alias->kind = REINDEX;
    alias->symbol = binding;
    alias->token = name;
    before_statement(p, alias);
    return true;
}
