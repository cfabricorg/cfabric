/* node:fs exports and call lowering. The runtime lives in src/runtime/ts/ts_fs.c. */
static void utf8_encoding(TsParser *p) {
    int line = p->lex.token.line;
    CfStr enc = string_text(p, "a literal UTF-8 encoding");
    if (!cf_str_eq(enc, CF_STR_LIT("utf8")) && !cf_str_eq(enc, CF_STR_LIT("utf-8")))
        cf_die(line, "TypeScript: only 'utf8' and 'utf-8' encodings are supported");
    take(p, ',');
}

static TsValue buffer_to_string(TsParser *p, TsValue receiver, int line) {
    if (p->lex.token.kind != ')') utf8_encoding(p);
    expect(p, ')', "')' after method arguments");
    TsValue arg = coerce(p, line, TS_TYPE_ANY, receiver);
    return call_builtin(p, CF_STR_LIT("__cf_ts_buffer_text"), TS_TYPE_STRING, &arg, 1);
}

enum TsFsMethod { FS_EXISTS, FS_READ, FS_WRITE, FS_RENAME, FS_UNLINK };
static const char *const fs_methods[] = {
    [FS_EXISTS] = "existsSync", [FS_READ] = "readFileSync", [FS_WRITE] = "writeFileSync",
    [FS_RENAME] = "renameSync", [FS_UNLINK] = "unlinkSync",
};

static TsValue parse_fs_call(TsParser *p, uint32_t method, int line) {
    TsValue args[2];
    bool text = false;
    expect(p, '(', "'(' before node:fs arguments");
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    if (method == FS_WRITE || method == FS_RENAME) {
        expect(p, ',', "',' before second node:fs argument");
        args[1] = coerce(p, line, method == FS_WRITE ? TS_TYPE_ANY : TS_TYPE_STRING, expression(p, 1));
    }
    if (take(p, ',') && p->lex.token.kind != ')' && (method == FS_READ || method == FS_WRITE)) {
        utf8_encoding(p);
        text = true;
    }
    expect(p, ')', "')' after node:fs arguments");
    switch (method) {
    case FS_EXISTS: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_exists"), TY_BOOL, args, 1);
    case FS_UNLINK: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_unlink"), TY_VOID, args, 1);
    case FS_RENAME: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_rename"), TY_VOID, args, 2);
    case FS_WRITE: return call_builtin(p, CF_STR_LIT("__cf_ts_fs_write"), TY_VOID, args, 2);
    case FS_READ:
        args[0] = call_builtin(p, CF_STR_LIT("__cf_ts_fs_read"), TS_TYPE_ANY, args, 1);
        return text ? call_builtin(p, CF_STR_LIT("__cf_ts_buffer_text"), TS_TYPE_STRING, args, 1) : args[0];
    }
    cf_die(line, "TypeScript: invalid node:fs method");
}
