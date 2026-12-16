/* Type parameters are erased. The runtime keeps the collection kind on the
 * object so it survives a round trip through a property or an any value. */
static TsValue collection_constructor(TsParser *p, TsToken name, int kind) {
    collection_type_arguments(p, kind);
    bool init = take(p, '(');
    TsValue args[2];
    args[0] = ts_value(TY_I64, constant(p, FLAG_NONNEG, kind));
    args[1] = init && p->lex.token.kind != ')' ? coerce(p, name.line, TS_TYPE_ANY, expression(p, 1))
                                              : empty_value(p, false);
    if (init) {
        take(p, ',');
        expect(p, ')', "')' after collection initializer");
    }
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_collection"), TS_TYPE_ANY, args, 2);
}

static bool collection_method(TsParser *p, TsValue receiver, TsToken method, TsValue *result, bool direct) {
    static const char *const methods[] = {
        "get", "set", "add", "delete", "has", "clear", "keys", "values", "entries", "next", NULL
    };
    unsigned i = 0;
    while (methods[i] && !cf_str_eq(method.text, cf_str_cstr(methods[i]))) i++;
    if (!methods[i]) return false;
    TsValue args[4];
    args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
    args[1] = ascii_literal(p, method.text);
    args[2] = p->lex.token.kind == ')' ? empty_value(p, false) : coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
    args[3] = take(p, ',') && p->lex.token.kind != ')' ? coerce(p, method.line, TS_TYPE_ANY, expression(p, 1))
                                                       : empty_value(p, false);
    take(p, ',');
    expect(p, ')', "')' after collection arguments");
    CfStr helper = direct ? CF_STR_LIT("__cf_ts_collection_base") : CF_STR_LIT("__cf_ts_collection_op");
    *result = throwing_builtin(p, helper, TS_TYPE_ANY, args, 4);
    return true;
}
