/* JS var bindings live for the whole call. Collect their slots once, then
 * create named closures so mutually recursive functions share the cells. */
typedef struct TsHoists {
    TsLexer functions[64];
    unsigned count, depth;
} TsHoists;

static void skip_parameters_and_body(TsParser *p) {
    expect(p, '(', "'(' before parameters");
    skip_to_closing(p, '(', ')');
    expect(p, ')', "')' after parameters");
    if (take(p, ':')) parse_type(p, true, false, false);
    skip_body(p);
}

static void hoist_variable(TsParser *p, TsToken name) {
    if (find_local(p, name.text)) return;
    add_local(p, name, TS_TYPE_ANY, false);
    TsLocal *local = &p->locals[p->local_count - 1];
    write_slot(p, empty_value(p, false), local->slot);
    share_local(p, local);
}

static void record_local_function(TsParser *p, TsLexer start) {
    TsHoists *h = p->hoists;
    if (h->count == sizeof(h->functions) / sizeof(*h->functions))
        ts_die(start.token.line, "too many local functions");
    h->functions[h->count++] = start;
}

static void declare_local_function(TsParser *p, TsToken name) {
    hoist_variable(p, name);
    TsValue args[] = {inline_closure(p), ascii_literal(p, name.text)};
    assign_local(p, name, call_builtin(p, CF_STR_LIT("__cf_ts_named_function"), TS_TYPE_ANY, args, 2));
}

static void hoist_js_locals(TsParser *p) {
    /* AUDIT[RED] TS-07 (source): skips local function hoisting in .ts when !has_var; double-emits with var */
    if (!js_class_file(files[p->file].path) && !functions[p->core - g_cf.cores].has_var) return;
    TsLexer body = p->lex;
    TsHoists locals = {0};
    p->hoists = &locals;
    p->syntax_only = true;
    syntax_statement(p);
    p->syntax_only = false;
    p->hoists = NULL;
    for (unsigned i = 0; i < locals.count; i++) {
        TsLexer next = p->lex = locals.functions[i];
        advance(&next);
        if (next.token.kind == '*') advance(&next);
        declare_local_function(p, next.token);
    }
    p->lex = body;
}
