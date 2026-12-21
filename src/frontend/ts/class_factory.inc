/* A class factory has a statically identifiable result only when its body
 * defines a class, optionally installs properties, then returns that class.
 * Reject any other statements instead of dropping their side effects. */
static void expect_class_name(TsParser *p, TsToken inner) {
    TsToken name = name_token(p);
    if (!cf_str_eq(name.text, inner.text))
        ts_die(name.line, "expected factory class '%.*s'", CF_STR_FMT(inner.text));
}

/* Data initializers run in source order once per class. Keep the prototype
 * separate from instances so mutations shadow inherited values and JSON only
 * enumerates own properties. */
static void register_prototype_data(TsParser *p, uint32_t id, TsToken key, bool read_only) {
    TsClass *info = &classes[id];
    if (initializer_count == MAX_CORES)
        ts_die(key.line, "too many module initializers");
    if (info->prototype < 0) {
        info->prototype = (int)allocate_global(key.line);
        info->first_property = initializer_count;
    }
    if (class_method(id, key.text) >= 0 || class_member(id, key.text, TS_GETTER) >= 0 ||
        class_member(id, key.text, TS_SETTER) >= 0 || class_read_only(id, key.text))
        ts_die(key.line, "conflicting prototype property '%.*s'", CF_STR_FMT(key.text));
    uint32_t init_index = initializer_count++;
    initializers[init_index] = (TsInitializer){
        .lex = p->lex, .file = p->file, .global = info->prototype,
        .prototype_of = id, .key = key, .read_only = read_only,
    };
    info->end_property = initializer_count;
    p->syntax_only = true;
    syntax_expr(p, 1);
    p->syntax_only = false;
    initializers[init_index].end = p->lex.token.text.ptr;
    initializers[init_index].closures = initializer_range_closures(
        initializers[init_index].lex.token.text.ptr, p->lex.token.text.ptr);
}

static void register_prototype_descriptor(TsParser *p, TsToken inner, uint32_t id) {
    if (find_binding(p->file, CF_STR_LIT("Object")))
        ts_die(p->lex.token.line, "class factory requires the built-in Object");
    expect_word(p, "Object");
    expect(p, '.', "'.' after Object");
    expect_word(p, "defineProperty");
    expect(p, '(', "'(' after defineProperty");
    expect_class_name(p, inner);
    expect(p, '.', "'.' before prototype");
    expect_word(p, "prototype");
    expect(p, ',', "',' before property name");
    TsToken key = p->lex.token;
    key.text = string_text(p, "a literal property name");
    if (memchr(key.text.ptr, '\\', key.text.len))
        ts_die(key.line, "escaped accessor names are unsupported");
    expect(p, ',', "',' before property descriptor");
    expect(p, '{', "'{' before property descriptor");
    if (take_word(p, CF_STR_LIT("value"))) {
        expect(p, ':', "':' before descriptor value");
        register_prototype_data(p, id, key, true);
        take(p, ',');
    } else do {
        enum TsMemberKind kind;
        if (take_word(p, CF_STR_LIT("get"))) kind = TS_GETTER;
        else if (take_word(p, CF_STR_LIT("set"))) kind = TS_SETTER;
        else ts_die(p->lex.token.line, "expected a getter or setter descriptor");
        expect(p, ':', "':' before accessor");
        expect(p, TS_FUNCTION, "an accessor function");
        if (p->lex.token.kind == TS_NAME) name_token(p);
        register_accessor(p, id, key, kind);
    } while (take(p, ',') && p->lex.token.kind != '}');
    expect(p, '}', "'}' after property descriptor");
    expect(p, ')', "')' after defineProperty");
    syntax_end(p);
}

static bool register_class_factory(TsParser *p, TsToken name, bool exported, TsBinding *target) {
    TsLexer saved = p->lex;
    if (!begin_module_wrapper(p) || !take(p, TS_CLASS)) {
        p->lex = saved;
        return false;
    }
    TsToken inner = name_token(p);
    if (!target) target = bind_name(p, name, TS_CLASS_DECL, 0, exported);
    register_class_body(p, inner, target);
    while (!take(p, TS_RETURN)) {
        if (take(p, ';')) continue;
        if (cf_str_eq(p->lex.token.text, inner.text)) {
            advance(&p->lex);
            expect(p, '.', "'.' before prototype");
            expect_word(p, "prototype");
            expect(p, '.', "'.' before prototype property");
            TsToken key = name_token(p);
            expect(p, '=', "'=' in prototype assignment");
            register_prototype_data(p, target->id, key, false);
            syntax_end(p);
        } else register_prototype_descriptor(p, inner, target->id);
    }
    if (p->lex.previous_line != p->lex.token.line)
        ts_die(p->lex.token.line, "expected factory result on the return line");
    expect_class_name(p, inner);
    syntax_end(p);
    end_invocation(p);
    return true;
}
