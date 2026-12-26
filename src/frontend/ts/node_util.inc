/* util.inherits changes the class graph during module registration. */
enum TsUtilMethod { UTIL_INHERITS, UTIL_PARSE_ARGS, UTIL_STYLE_TEXT, UTIL_USV };
static const char *const util_methods[] = {
    [UTIL_USV] = "toUSVString", [UTIL_INHERITS] = "inherits", [UTIL_PARSE_ARGS] = "parseArgs", [UTIL_STYLE_TEXT] = "styleText",
};

static TsValue parse_util_call(TsParser *p, uint32_t method, int line) {
    if (method == UTIL_INHERITS)
        ts_die(line, "util.inherits requires a static module-level call");
    expect(p, '(', "'(' before node:util arguments");
    if (method == UTIL_USV) {
        TsValue arg = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after toUSVString argument");
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_usv_string"), TS_TYPE_STRING, &arg, 1);
    }
    if (method == UTIL_PARSE_ARGS) {
        TsValue config = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after parseArgs configuration");
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_parse_args"), TS_TYPE_ANY, &config, 1);
    }
    TsValue args[2];
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    expect(p, ',', "',' before text to style");
    args[1] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after styleText arguments");
    return call_builtin(p, CF_STR_LIT("__cf_ts_style_text"), TS_TYPE_STRING, args, 2);
}
