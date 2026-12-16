/* Regexps keep their source spelling, including backslashes. Decoding the
 * surrounding literal as an ordinary string would consume escape sequences. */
static TsValue regexp_literal(TsParser *p) {
    TsToken token = p->lex.token;
    CfStr raw = syntax_regexp(&p->lex);
    size_t i = raw.len;
    while (i && raw.ptr[i-1] != '/') i--;
    token.text = cf_str_between(raw.ptr, raw.ptr + i);
    TsValue args[] = {string_literal(p, token), ascii_literal(p, cf_str_between(raw.ptr+i, raw.ptr+raw.len))};
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_regexp"), TS_TYPE_ANY, args, 2);
}

static TsValue regexp_new(TsParser *p) {
    expect(p, '(', "'(' after RegExp");
    TsValue args = argument_array(p);
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_regexp_new"), TS_TYPE_ANY, &args, 1);
}

static bool text_method(TsParser *p, TsValue receiver, TsToken method, TsValue *result) {
    static const char *const names[] = {
        "exec", "test", "match", "search", "replace", "replaceAll", "split", "lastIndexOf",
        "substring", "substr", "startsWith", "endsWith", "charCodeAt", "charAt", "concat", "repeat"
    };
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); i++) {
        if (!cf_str_eq(method.text, cf_str_cstr(names[i]))) continue;
        TsValue args[3];
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[1] = ascii_literal(p, method.text);
        args[2] = argument_array(p);
        CfStr helper = i < 7 ? CF_STR_LIT("__cf_ts_regexp_method") : CF_STR_LIT("__cf_ts_text_method");
        *result = throwing_builtin(p, helper, TS_TYPE_ANY, args, 3);
        return true;
    }
    return false;
}
