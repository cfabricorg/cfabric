/* Buffer constructors and UTF-8 conversion for the Node compatibility modules. */
static void utf8_encoding(TsParser *p) {
    int line = p->lex.token.line;
    CfStr enc = string_text(p, "a literal UTF-8 encoding");
    if (!cf_str_eq(enc, CF_STR_LIT("utf8")) && !cf_str_eq(enc, CF_STR_LIT("utf-8")))
        ts_die(line, "only 'utf8' and 'utf-8' encodings are supported");
    take(p, ',');
}

static TsValue buffer_to_string(TsParser *p, TsValue receiver, int line) {
    if (p->lex.token.kind != ')') utf8_encoding(p);
    expect(p, ')', "')' after method arguments");
    TsValue arg = coerce(p, line, TS_TYPE_ANY, receiver);
    return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_text"), TS_TYPE_STRING, &arg, 1);
}

static TsValue parse_buffer_call(TsParser *p) {
    TsToken method = name_token(p);
    bool alloc = cf_str_eq(method.text, CF_STR_LIT("alloc"));
    bool from = cf_str_eq(method.text, CF_STR_LIT("from"));
    bool concat = cf_str_eq(method.text, CF_STR_LIT("concat"));
    if (!alloc && !from && !concat && !cf_str_eq(method.text, CF_STR_LIT("isBuffer")))
        ts_die(method.line, "unsupported Buffer method '%.*s'", CF_STR_FMT(method.text));
    TsValue args[2];
    expect(p, '(', "'(' before Buffer arguments");
    args[0] = coerce(p, method.line, alloc ? TY_F64 : TS_TYPE_ANY, expression(p, 1));
    bool second = take(p, ',') && p->lex.token.kind != ')';
    if (alloc) {
        args[1] = second ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, 0);
        if (second) take(p, ',');
    } else if (second && from) utf8_encoding(p);
    expect(p, ')', "')' after Buffer arguments");
    if (alloc) return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_alloc"), TS_TYPE_ANY, args, 2);
    if (from) return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_from"), TS_TYPE_ANY, args, 1);
    if (concat) return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_concat"), TS_TYPE_ANY, args, 1);
    return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_is"), TY_BOOL, args, 1);
}

static const char *const buffer_exports[] = {"Buffer", "constants"};

static TsValue parse_buffer_export(TsParser *p, uint32_t method, int line) {
    if (method) return node_member(p, "node:buffer", buffer_exports[method], line);
    expect(p, '.', "'.' after Buffer");
    return parse_buffer_call(p);
}
