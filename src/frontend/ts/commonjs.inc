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
    if (p->lex.token.kind) ts_die(p->lex.token.line, "expected end of wrapped module");
}

/* A CommonJS dependency can require its still-loading parent and take
 * a snapshot of an already published namespace. Only completed modules
 * are safe here: the parent has not run its own initializers yet. */
static const TsBinding *require_export(uint32_t file, CfStr key, int line) {
    if (!files[file].loading) return find_export(file, key);
    for (uint32_t i = 0; i < export_count; i++) {
        const TsExport *item = &exports[i];
        if (item->file != file || !cf_str_eq(item->name.text, key)) continue;
        const TsBinding *value = item->source == file ? find_binding(file, item->local.text)
                                                      : find_export(item->source, item->local.text);
        if (value && value->kind == TS_NAMESPACE && !files[value->id].loading) return value;
        ts_die(line, "circular require of uninitialized export '%.*s'", CF_STR_FMT(key));
    }
    if (!cf_str_eq(key, CF_STR_LIT("default")))
        ts_die(line, "circular require before export '%.*s' is available", CF_STR_FMT(key));
    return NULL;
}

static void require_alias(TsParser *p, TsToken name, bool exported, TsBinding *target,
                          uint32_t file, const TsBinding *item) {
    enum TsBindingKind space = file != p->file && files[file].loading ? TS_CJS_PARTIAL : TS_NAMESPACE;
    if (!target) {
        if (item) bind_alias(p, name, item, exported);
        else bind_name(p, name, space, file, exported);
        return;
    }
    if (!target->deferred) ts_die(name.line, "expected an uninitialized module variable");
    target->kind = !item ? space : item->kind == TS_MUTABLE ? TS_GLOBAL : item->kind;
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
    uint32_t file = load_module(p, spec, name.line, TS_REQUIRE);
    CfStr key = CF_STR_LIT("default");
    bool member = take(p, '.');
    if (member) key = name_token(p).text;
    const TsBinding *item = require_export(file, key, name.line);
    if (!item && member)
        ts_die(name.line, "'%.*s' is not exported by '%.*s'", CF_STR_FMT(key), CF_STR_FMT(spec));
    require_alias(p, name, exported, target, file, item);
    return true;
}

#include "class_factory.inc"

/* A module-scope function or class expression has no dynamic enclosing
 * scope. Give it the same private core or class table as a declaration. */
static bool register_static_value(TsParser *p, TsToken name, bool exported, TsBinding *target) {
    if (register_require(p, name, exported, target)) return true;
    if (p->lex.token.kind == TS_NAME) {
        const TsBinding *source = find_binding(p->file, p->lex.token.text);
        if (source && (source->kind == TS_CJS_PARTIAL ||
                       (source->kind == TS_NAMESPACE && source->id != p->file))) {
            TsLexer saved = p->lex;
            advance(&p->lex);
            if (take(p, '.') && p->lex.token.kind == TS_NAME) {
                TsToken key = name_token(p);
                if (cjs_end(p) || p->lex.token.kind == ',') {
                    const TsBinding *item = require_export(source->id, key.text, key.line);
                    if (item && item->kind == TS_NAMESPACE) {
                        require_alias(p, name, exported, target, source->id, item);
                        return true;
                    }
                }
            }
            p->lex = saved;
        }
    }
    if (p->lex.token.kind == '(' && register_class_factory(p, name, exported, target)) return true;
    bool class_value = take(p, TS_CLASS);
    if (!class_value && !take(p, TS_FUNCTION)) return false;
    bool generator = !class_value && take(p, '*');
    TsToken inner = p->lex.token.kind == TS_NAME ? name_token(p) : name;
    if (!target) target = bind_name(p, name, TS_FUNC, 0, exported);
    if (class_value) register_class_body(p, inner, target);
    else {
        target->kind = TS_FUNC;
        target->id = register_callable(p, inner, 0, true, -1);
        functions[target->id].expression_name = !cf_str_eq(name.text, inner.text);
        if (generator) mark_generator(target->id, inner.line);
        target->deferred = false;
    }
    return true;
}

static TsToken cjs_key(TsParser *p) {
    TsToken key = p->lex.token;
    if (!take(p, TS_DEFAULT)) return name_token(p);
    return key;
}

/* Transpilers declare exports before filling them, often in one chain:
 * exports.read = exports.write = void 0. Keep the undefined binding for
 * names that never receive a definition. Only this exact RHS is inert. */
static bool export_placeholders(TsParser *p, TsToken name) {
    TsLexer saved = p->lex;
    uint32_t first = export_count;
    TsToken empty = {CF_STR_LIT(".void"), TS_VOID, name.line};
    for (;;) {
        add_export(p, p->file, empty, name);
        if (find_binding(p->file, CF_STR_LIT("exports")) || !take_word(p, CF_STR_LIT("exports"))) break;
        if (!take(p, '.') || (p->lex.token.kind != TS_NAME && p->lex.token.kind != TS_DEFAULT)) goto restore;
        name = cjs_key(p);
        if (!take(p, '=')) goto restore;
    }
    if (!take(p, TS_VOID) || !cf_str_eq(p->lex.token.text, CF_STR_LIT("0")) ||
        !take(p, TS_NUM) || !cjs_end(p)) goto restore;
    if (!find_binding(p->file, empty.text)) {
        uint32_t id = allocate_global(empty.line);
        bind_name(p, empty, TS_GLOBAL, id, false);
        initializers[initializer_count++] = (TsInitializer){
            .lex = saved, .file = p->file, .global = (int)id, .empty = true,
        };
    }
    syntax_end(p);
    return true;
restore:
    export_count = first;
    p->lex = saved;
    return false;
}

static void publish_commonjs(TsParser *p, uint32_t source, TsToken local, TsToken name) {
    for (uint32_t i = 0; i < export_count; i++) {
        TsExport *item = &exports[i];
        if (item->file == p->file && item->local.kind == TS_VOID && cf_str_eq(item->name.text, name.text)) {
            item->source = source;
            item->local = local;
            return;
        }
    }
    add_export(p, source, local, name);
}

/* Compile simple data descriptors, including the usual __esModule marker.
 * The value is evaluated in module order, like an exports.key assignment. */
static bool export_descriptor(TsParser *p) {
    TsLexer saved = p->lex;
    if (find_binding(p->file, CF_STR_LIT("Object")) || find_binding(p->file, CF_STR_LIT("exports")) ||
        !take_word(p, CF_STR_LIT("Object")) || !take(p, '.') ||
        !take_word(p, CF_STR_LIT("defineProperty")) || !take(p, '(') ||
        !take_word(p, CF_STR_LIT("exports")) || !take(p, ',')) {
        p->lex = saved;
        return false;
    }
    TsToken name = p->lex.token;
    name.text = string_text(p, "a literal CommonJS property name");
    if (memchr(name.text.ptr, '\\', name.text.len))
        ts_die(name.line, "escaped CommonJS export names are unsupported");
    expect(p, ',', "',' before export descriptor");
    expect(p, '{', "'{' before export descriptor");
    if (take_word(p, CF_STR_LIT("enumerable"))) {
        expect(p, ':', "':' after enumerable");
        expect(p, TS_TRUE, "true after enumerable");
        expect(p, ',', "',' before export descriptor");
    }
    uint32_t source = p->file;
    TsToken local;
    if (take_word(p, CF_STR_LIT("get"))) {
        /* A transpiled re-export getter must read the live binding. Only
         * a single return of a name or namespace member qualifies. */
        expect(p, ':', "':' before export getter");
        expect(p, TS_FUNCTION, "function in export getter");
        expect(p, '(', "'(' before getter parameters");
        expect(p, ')', "')' after getter parameters");
        expect(p, '{', "'{' before export getter");
        expect(p, TS_RETURN, "return in export getter");
        int line = p->lex.previous_line;
        local = name_token(p);
        if (line != local.line) ts_die(line, "line break in export getter");
        if (take(p, '.')) {
            const TsBinding *ns = find_binding(p->file, local.text);
            if (!ns || ns->kind != TS_NAMESPACE)
                ts_die(local.line, "export getter requires a module namespace");
            source = ns->id;
            local = cjs_key(p);
        }
        take(p, ';');
        expect(p, '}', "'}' after export getter");
    } else {
        expect_word(p, "value");
        expect(p, ':', "':' before export value");
        local = (TsToken){cf_str_between(saved.token.text.ptr, p->lex.token.text.ptr), TS_DEFAULT, name.line};
        register_global(p, local, false, false, false);
    }
    take(p, ',');
    expect(p, '}', "'}' after export descriptor");
    expect(p, ')', "')' after export descriptor");
    syntax_end(p);
    files[p->file].commonjs = true;
    publish_commonjs(p, source, local, name);
    return true;
}

/* exports.name = local; module.exports = local; exports.name = lib.member;
 * Keep aliases out of the local scope, just like an ES export list. */
static bool register_commonjs_export(TsParser *p) {
    TsLexer saved = p->lex;
    TsToken start = p->lex.token;
    if (start.kind != TS_NAME) return false;
    if (export_descriptor(p)) return true;
    const TsBinding *object = find_binding(p->file, start.text);
    TsToken name = {CF_STR_LIT("default"), TS_DEFAULT, start.line};
    if (object) {
        if (object->kind != TS_NAMESPACE || object->id != p->file) return false;
        advance(&p->lex);
        if (!take(p, '.')) goto ordinary;
        name = cjs_key(p);
    } else if (take_word(p, CF_STR_LIT("module"))) {
        if (!take(p, '.') || !take_word(p, CF_STR_LIT("exports"))) goto ordinary;
        if (take(p, '.')) name = cjs_key(p);
    } else if (take_word(p, CF_STR_LIT("exports")) && take(p, '.')) name = cjs_key(p);
    else goto ordinary;
    if (!take(p, '=')) goto ordinary;
    files[p->file].commonjs = true;
    if (export_placeholders(p, name)) return true;
    TsLexer rhs = p->lex;
    TsToken hidden = {cf_str_between(start.text.ptr, rhs.token.text.ptr), TS_DEFAULT, name.line};
    if (!register_static_value(p, hidden, false, NULL)) {
        if (p->lex.token.kind == TS_NAME) {
            TsToken local = name_token(p);
            uint32_t source = p->file;
            TsBinding *binding = find_binding(p->file, local.text);
            if (binding && binding->deferred && take(p, '=')) {
                if (!register_static_value(p, local, false, binding))
                    ts_die(local.line, "chained export of '%.*s' requires a class, function or literal require()",
                           CF_STR_FMT(local.text));
                publish_commonjs(p, source, local, name);
                syntax_end(p);
                return true;
            }
            if (binding && binding->kind == TS_NAMESPACE && take(p, '.')) {
                source = binding->id;
                local = name_token(p);
            }
            /* Mutable globals need a snapshot of their current value. */
            if (cjs_end(p) && (!binding || binding->kind != TS_MUTABLE)) {
                publish_commonjs(p, source, local, name);
                syntax_end(p);
                return true;
            }
        }
        p->lex = rhs;
        /* Keep an expression's private binding separate from the public key. */
        register_global(p, hidden, false, false, false);
    } else syntax_end(p);
    publish_commonjs(p, p->file, hidden, name);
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
        ts_die(p->lex.token.line, "shadowed require");
    expect_word(p, "require");
    expect(p, '(', "'(' after require");
    CfStr spec = string_text(p, "a literal module name in require()");
    expect(p, ')', "')' after require argument");
    if (assignment) expect(p, ')', "')' after destructuring assignment");
    syntax_end(p);
    uint32_t file = load_module(p, spec, names.token.line, TS_REQUIRE);
    TsLexer after = p->lex;
    p->lex = names;
    while (p->lex.token.kind != '}') {
        TsToken key = name_token(p);
        TsToken local = take(p, ':') ? name_token(p) : key;
        const TsBinding *item = require_export(file, key.text, key.line);
        if (!item) ts_die(key.line, "'%.*s' is not exported by '%.*s'",
                          CF_STR_FMT(key.text), CF_STR_FMT(spec));
        TsBinding *target = assignment ? find_binding(p->file, local.text) : NULL;
        if (assignment && !target) ts_die(local.line, "unknown variable '%.*s'", CF_STR_FMT(local.text));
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
