/* A class factory has a statically identifiable result only when its body
 * defines a class, optionally installs accessors, then returns that class.
 * Reject any other statements instead of dropping their side effects. */
static void expect_class_name(TsParser *p, TsToken inner) {
    TsToken name = name_token(p);
    if (!cf_str_eq(name.text, inner.text))
        cf_die(name.line, "TypeScript: expected factory class '%.*s'", CF_STR_FMT(inner.text));
}

static void register_prototype_descriptor(TsParser *p, TsToken inner, uint32_t id) {
    if (find_binding(p->file, CF_STR_LIT("Object")))
        cf_die(p->lex.token.line, "TypeScript: class factory requires the built-in Object");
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
        cf_die(key.line, "TypeScript: escaped accessor names are unsupported");
    expect(p, ',', "',' before property descriptor");
    expect(p, '{', "'{' before property descriptor");
    do {
        enum TsMemberKind kind;
        if (take_word(p, CF_STR_LIT("get"))) kind = TS_GETTER;
        else if (take_word(p, CF_STR_LIT("set"))) kind = TS_SETTER;
        else cf_die(p->lex.token.line, "TypeScript: expected a getter or setter descriptor");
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
        register_prototype_descriptor(p, inner, target->id);
    }
    if (p->lex.previous_line != p->lex.token.line)
        cf_die(p->lex.token.line, "TypeScript: expected factory result on the return line");
    expect_class_name(p, inner);
    syntax_end(p);
    end_invocation(p);
    return true;
}
