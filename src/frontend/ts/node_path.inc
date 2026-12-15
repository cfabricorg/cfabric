/* POSIX node:path. Constants are emitted as ordinary immortal TS strings. */
enum TsPathMethod {
    PATH_JOIN, PATH_RESOLVE, PATH_NORMALIZE, PATH_ABSOLUTE, PATH_DIRNAME,
    PATH_BASENAME, PATH_EXTNAME, PATH_PARSE, PATH_RELATIVE, PATH_SEP, PATH_DELIMITER
};
static const char *const path_methods[] = {
    [PATH_JOIN] = "join", [PATH_RESOLVE] = "resolve", [PATH_NORMALIZE] = "normalize",
    [PATH_ABSOLUTE] = "isAbsolute", [PATH_DIRNAME] = "dirname", [PATH_BASENAME] = "basename",
    [PATH_EXTNAME] = "extname", [PATH_PARSE] = "parse", [PATH_RELATIVE] = "relative",
    [PATH_SEP] = "sep", [PATH_DELIMITER] = "delimiter",
};

static TsValue path_parts(TsParser *p, bool resolve, int line) {
    TsValue args[2];
    args[0] = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != ')') {
        TsValue part = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
        args[1] = coerce(p, line, TS_TYPE_ANY, part);
        runtime_call(p, CF_STR_LIT("__cf_ts_array_push"), TY_F64, args, 2);
        release_value(p, args[1]);
        if (!take(p, ',')) break;
    }
    expect(p, ')', "')' after path components");
    args[1] = ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, resolve));
    return call_builtin(p, CF_STR_LIT("__cf_ts_path_join"), TS_TYPE_STRING, args, 2);
}

static TsValue parse_path_call(TsParser *p, uint32_t method, int line) {
    if (method == PATH_SEP) return ascii_literal(p, CF_STR_LIT("/"));
    if (method == PATH_DELIMITER) return ascii_literal(p, CF_STR_LIT(":"));
    if (p->lex.token.kind != '(') return node_member(p, "node:path", path_methods[method], line);
    expect(p, '(', "'(' before node:path arguments");
    if (method == PATH_JOIN || method == PATH_RESOLVE) return path_parts(p, method == PATH_RESOLVE, line);
    TsValue args[2];
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    if (method == PATH_RELATIVE) {
        expect(p, ',', "',' before target path");
        args[1] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    }
    take(p, ',');
    expect(p, ')', "')' after node:path arguments");
    switch (method) {
    case PATH_NORMALIZE: return call_builtin(p, CF_STR_LIT("__cf_ts_path_normalize"), TS_TYPE_STRING, args, 1);
    case PATH_ABSOLUTE: return call_builtin(p, CF_STR_LIT("__cf_ts_path_absolute"), TY_BOOL, args, 1);
    case PATH_DIRNAME: return call_builtin(p, CF_STR_LIT("__cf_ts_path_dirname"), TS_TYPE_STRING, args, 1);
    case PATH_BASENAME: return call_builtin(p, CF_STR_LIT("__cf_ts_path_basename"), TS_TYPE_STRING, args, 1);
    case PATH_EXTNAME: return call_builtin(p, CF_STR_LIT("__cf_ts_path_extname"), TS_TYPE_STRING, args, 1);
    case PATH_PARSE: return call_builtin(p, CF_STR_LIT("__cf_ts_path_parse"), TS_TYPE_ANY, args, 1);
    case PATH_RELATIVE: return call_builtin(p, CF_STR_LIT("__cf_ts_path_relative"), TS_TYPE_STRING, args, 2);
    }
    cf_die(line, "TypeScript: invalid node:path method");
}
