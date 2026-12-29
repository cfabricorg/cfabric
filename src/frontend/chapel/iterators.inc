/* Range-backed serial and standalone iterators. Inline the yielded
 * expression into the consumer rather than allocating an iterator object. */
typedef struct Iterator {
    Symbol *formals, *index;
    Expr *lo, *hi, *yield;
    bool inclusive;
} Iterator;

static void iterator_decl(Parser *p) {
    Lexeme name = identifier(p);
    Symbol *def = find_symbol(p, name);
    if (!def || (!def->serial && !def->standalone)) def = bind(p, name, UNKNOWN, true);
    int scope = p->scope;
    Symbol *saved = p->symbols;
    p->scope = p->next_id;
    Iterator *it = ch_alloc(p, sizeof(*it));
    Symbol **tail = &it->formals;
    expect(p, "(");
    bool parallel = false;
    while (!at(p, ")")) {
        if (take(p, "param")) {
            expect(p, "tag");
            if (take(p, ":")) expect(p, "iterKind");
            parallel = true;
            break;
        }
        Lexeme arg = identifier(p);
        expect(p, ":");
        Type type = parse_type(p);
        if (type != I32 && type != I64) ch_error(p, arg, "expected integer iterator argument");
        *tail = bind(p, arg, type, true);
        tail = &(*tail)->next_param;
        if (!take(p, ",")) break;
    }
    expect(p, ")");
    if (parallel) {
        expect(p, "where");
        expect(p, "tag");
        expect(p, "==");
        expect(p, "iterKind");
        expect(p, ".");
        expect(p, "standalone");
    }
    Iterator **slot = parallel ? &def->standalone : &def->serial;
    if (*slot) ch_error(p, name, "duplicate iterator overload");
    *slot = it;
    expect(p, "{");
    expect(p, parallel ? "forall" : "for");
    Lexeme index = identifier(p);
    expect(p, "in");
    it->lo = expression(p, 1);
    it->inclusive = take(p, "..");
    if (!it->inclusive) expect(p, "..<");
    it->hi = expression(p, 1);
    check_value(p, I64, it->lo);
    check_value(p, I64, it->hi);
    *tail = it->index = bind(p, index, I64, true);
    bool block = take(p, "{");
    if (!block) expect(p, "do");
    expect(p, "yield");
    it->yield = expression(p, 1);
    check_value(p, I64, it->yield);
    check_inline_value(p, it->lo);
    check_inline_value(p, it->hi);
    check_inline_value(p, it->yield);
    expect(p, ";");
    if (block) expect(p, "}");
    expect(p, "}");
    p->symbols = saved;
    p->scope = scope;
}

static Stmt *iterator_range(Parser *p, Stmt *s, Symbol *def) {
    Iterator *it = !strcmp(s->token.text, "forall") ? def->standalone : def->serial;
    if (!it) ch_error(p, def->name, "missing %s iterator for '%s'",
                      def->serial ? "standalone" : "serial", def->name.text);
    pop(p);
    expect(p, "(");
    Expr *args = NULL, **tail = &args;
    for (Symbol *f = it->formals; f != it->index; f = f->next_param) {
        if (args) expect(p, ",");
        Expr *value = expression(p, 1);
        check_value(p, f->type, value);
        if (value->kind != LITERAL && !(value->kind == VARIABLE && value->symbol->immutable)) {
            Stmt *snapshot = ch_alloc(p, sizeof(*snapshot));
            snapshot->kind = DECL;
            snapshot->value = value;
            snapshot->symbol = ch_alloc(p, sizeof(Symbol));
            snapshot->symbol->id = ++p->next_id;
            snapshot->symbol->type = f->type;
            snapshot->symbol->immutable = true;
            before_statement(p, snapshot);
            value = reference(p, snapshot->symbol, f->name, false);
        }
        *tail = value;
        tail = &value->next;
    }
    expect(p, ")");
    s->value = substitute(p, it->lo, it->formals, args);
    s->high = substitute(p, it->hi, it->formals, args);
    s->inclusive = it->inclusive;
    if (it->yield->kind == VARIABLE && it->yield->symbol == it->index) return NULL;
    Symbol *raw = ch_alloc(p, sizeof(*raw));
    raw->id = ++p->next_id;
    raw->type = I64;
    raw->immutable = true;
    *tail = reference(p, raw, it->index->name, false);
    Stmt *yield = ch_alloc(p, sizeof(*yield));
    yield->kind = DECL;
    yield->value = substitute(p, it->yield, it->formals, args);
    s->symbol = raw;
    return yield;
}
