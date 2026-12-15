/* Static CommonJS declarations share ES module bindings. A require with a
 * computed specifier, or a reassigned module object, needs a dynamic loader. */
static bool cjs_end(const TsParser *p) {
    return p->lex.token.kind == ';' || p->lex.token.kind == '}' || !p->lex.token.kind ||
           p->lex.previous_line != p->lex.token.line;
}

/* Module wrappers and static class factories share the same invocation
 * syntax. Only parameterless, immediately called functions qualify. */
static bool begin_module_wrapper(TsParser *p) {
    TsLexer saved = p->lex;
    if (take(p, '(') && take(p, TS_FUNCTION) && take(p, '(') && take(p, ')') && take(p, '{'))
        return true;
    p->lex = saved;
    return false;
}

static void end_invocation(TsParser *p) {
    expect(p, '}', "'}' after module body");
    expect(p, ')', "')' after module function");
    if (take(p, '.')) {
        expect_word(p, "call");
        expect(p, '(', "'(' after call");
        expect(p, TS_THIS, "'this' in module wrapper");
    } else expect(p, '(', "'(' invoking module wrapper");
    expect(p, ')', "')' after module invocation");
}

static void end_module_wrapper(TsParser *p) {
    end_invocation(p);
    syntax_end(p);
    if (p->lex.token.kind) cf_die(p->lex.token.line, "TypeScript: expected end of wrapped module");
}

static void require_alias(TsParser *p, TsToken name, bool exported, TsBinding *target,
                          uint32_t file, const TsBinding *item) {
    if (!target) {
        if (item) bind_alias(p, name, item, exported);
        else bind_name(p, name, TS_NAMESPACE, file, exported);
        return;
    }
    if (!target->deferred) cf_die(name.line, "TypeScript: expected an uninitialized module variable");
    target->kind = !item ? TS_NAMESPACE : item->kind == TS_MUTABLE ? TS_GLOBAL : item->kind;
    target->id = item ? item->id : file;
    target->lower = item ? item->lower : NULL;
    target->deferred = false;
}

static bool register_require(TsParser *p, TsToken name, bool exported, TsBinding *target) {
    TsLexer saved = p->lex;
    if (!find_binding(p->file, CF_STR_LIT("exports")) && take_word(p, CF_STR_LIT("exports"))) {
        if (cjs_end(p) || p->lex.token.kind == ',') {
            require_alias(p, name, exported, target, p->file, NULL);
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
    const TsBinding *item = find_export(file, key);
    if (!item && member)
        cf_die(name.line, "TypeScript: '%.*s' is not exported by '%.*s'", CF_STR_FMT(key), CF_STR_FMT(spec));
    require_alias(p, name, exported, target, file, item);
    return true;
}

#include "class_factory.inc"

/* A module-scope function or class expression has no dynamic enclosing
 * scope. Give it the same private core or class table as a declaration. */
static bool register_static_value(TsParser *p, TsToken name, bool exported, TsBinding *target) {
    if (register_require(p, name, exported, target)) return true;
    if (p->lex.token.kind == '(' && register_class_factory(p, name, exported, target)) return true;
    bool class_value = take(p, TS_CLASS);
    if (!class_value && !take(p, TS_FUNCTION)) return false;
    TsToken inner = p->lex.token.kind == TS_NAME ? name_token(p) : name;
    if (!target) target = bind_name(p, name, TS_FUNC, 0, exported);
    if (class_value) register_class_body(p, inner, target);
    else {
        target->kind = TS_FUNC;
        target->id = register_callable(p, inner, 0, true, -1);
        target->deferred = false;
    }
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
    if (!register_static_value(p, hidden, false, NULL)) {
        if (p->lex.token.kind == TS_NAME) {
            TsToken local = name_token(p);
            uint32_t source = p->file;
            TsBinding *binding = find_binding(p->file, local.text);
            if (binding && binding->deferred && take(p, '=')) {
                if (!register_static_value(p, local, false, binding))
                    cf_die(local.line, "TypeScript: chained export of '%.*s' requires a class, function or literal require()",
                           CF_STR_FMT(local.text));
                add_export(p, source, local, name);
                syntax_end(p);
                return true;
            }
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
        register_global(p, hidden, false, false, false);
    } else syntax_end(p);
    add_export(p, p->file, hidden, name);
    return true;

ordinary:
    p->lex = saved;
    return false;
}

/* A destructured require uses the same static exports as a named import. */
static void destructure_require(TsParser *p, bool assignment, bool exported) {
    TsLexer names = p->lex;
    skip_to_closing(p, '{', '}');
    expect(p, '}', "'}' after require bindings");
    expect(p, '=', "'=' after require bindings");
    if (find_binding(p->file, CF_STR_LIT("require")))
        cf_die(p->lex.token.line, "TypeScript: shadowed require");
    expect_word(p, "require");
    expect(p, '(', "'(' after require");
    CfStr spec = string_text(p, "a literal module name in require()");
    expect(p, ')', "')' after require argument");
    if (assignment) expect(p, ')', "')' after destructuring assignment");
    syntax_end(p);
    uint32_t file = load_module(p, spec, names.token.line, CF_STR_LIT("require"));
    TsLexer after = p->lex;
    p->lex = names;
    while (p->lex.token.kind != '}') {
        TsToken key = name_token(p);
        TsToken local = take(p, ':') ? name_token(p) : key;
        const TsBinding *item = find_export(file, key.text);
        if (!item) cf_die(key.line, "TypeScript: '%.*s' is not exported by '%.*s'",
                          CF_STR_FMT(key.text), CF_STR_FMT(spec));
        TsBinding *target = assignment ? find_binding(p->file, local.text) : NULL;
        if (assignment && !target) cf_die(local.line, "TypeScript: unknown variable '%.*s'", CF_STR_FMT(local.text));
        require_alias(p, local, exported, target, file, item);
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after require bindings");
    p->lex = after;
}

static bool register_deferred(TsParser *p) {
    TsLexer saved = p->lex;
    if (take(p, '(')) {
        if (take(p, '{')) {
            destructure_require(p, true, false);
            return true;
        }
        p->lex = saved;
    }
    if (p->lex.token.kind != TS_NAME) return false;
    TsBinding *target = find_binding(p->file, p->lex.token.text);
    if (!target || !target->deferred) return false;
    TsToken name = name_token(p);
    if (take(p, '=')) {
        if (register_static_value(p, name, false, target)) {
            syntax_end(p);
            return true;
        }
        target->deferred = false;
    }
    p->lex = saved;
    return false;
}
