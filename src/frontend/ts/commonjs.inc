/* Static CommonJS declarations share ES module bindings. A require with a
 * computed specifier, or a reassigned module object, needs a dynamic loader. */
static bool cjs_end(const TsParser *p) {
    return p->lex.token.kind == ';' || !p->lex.token.kind ||
           p->lex.previous_line != p->lex.token.line;
}

static bool register_require(TsParser *p, TsToken name, bool exported) {
    TsLexer saved = p->lex;
    if (!find_binding(p->file, CF_STR_LIT("exports")) && take_word(p, CF_STR_LIT("exports"))) {
        if (cjs_end(p)) {
            bind_name(p, name, TS_NAMESPACE, p->file, exported);
            syntax_end(p);
            return true;
        }
        p->lex = saved;
        return false;
    }
    if (find_binding(p->file, CF_STR_LIT("require")) || !take_word(p, CF_STR_LIT("require")) || !take(p, '(')) {
        p->lex = saved;
        return false;
    }
    CfStr spec = string_text(p, "a literal module name in require()");
    expect(p, ')', "')' after require argument");
    uint32_t file = load_module(p, spec, name.line, CF_STR_LIT("require"));
    CfStr key = CF_STR_LIT("default");
    bool member = take(p, '.');
    if (member) key = name_token(p).text;
    syntax_end(p);
    const TsBinding *item = find_export(file, key);
    if (item) bind_alias(p, name, item, exported);
    else if (!member) bind_name(p, name, TS_NAMESPACE, file, exported);
    else cf_die(name.line, "TypeScript: '%.*s' is not exported by '%.*s'", CF_STR_FMT(key), CF_STR_FMT(spec));
    return true;
}

/* exports.name = local; module.exports = local; exports.name = lib.member;
 * Keep aliases out of the local scope, just like an ES export list. */
static bool register_commonjs_export(TsParser *p) {
    TsLexer saved = p->lex;
    TsToken start = p->lex.token;
    if (start.kind != TS_NAME) return false;
    const TsBinding *object = find_binding(p->file, start.text);
    TsToken name = {CF_STR_LIT("default"), TS_DEFAULT, start.line};
    if (object) {
        if (object->kind != TS_NAMESPACE || object->id != p->file) return false;
        advance(&p->lex);
        if (!take(p, '.')) goto ordinary;
        name = name_token(p);
    } else if (take_word(p, CF_STR_LIT("module"))) {
        if (!take(p, '.') || !take_word(p, CF_STR_LIT("exports"))) goto ordinary;
        if (take(p, '.')) name = name_token(p);
    } else if (take_word(p, CF_STR_LIT("exports")) && take(p, '.')) name = name_token(p);
    else goto ordinary;
    if (!take(p, '=')) goto ordinary;
    files[p->file].commonjs = true;
    TsLexer rhs = p->lex;
    TsToken hidden = {cf_str_between(start.text.ptr, rhs.token.text.ptr), TS_DEFAULT, name.line};
    if (!register_require(p, hidden, false)) {
        if (p->lex.token.kind == TS_NAME) {
            TsToken local = name_token(p);
            uint32_t source = p->file;
            const TsBinding *binding = find_binding(p->file, local.text);
            if (binding && binding->kind == TS_NAMESPACE && take(p, '.')) {
                source = binding->id;
                local = name_token(p);
            }
            /* Mutable globals need a snapshot of their current value. */
            if (cjs_end(p) && (!binding || binding->kind != TS_MUTABLE)) {
                add_export(p, source, local, name);
                syntax_end(p);
                return true;
            }
        }
        p->lex = rhs;
        /* Keep an expression's private binding separate from the public key. */
        if (p->lex.token.kind == TS_FUNCTION) {
            register_function(p, false, true, &hidden);
            syntax_end(p);
        } else register_global(p, hidden, false, false, false);
    }
    add_export(p, p->file, hidden, name);
    return true;

ordinary:
    p->lex = saved;
    return false;
}
