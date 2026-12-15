/* node:fs exports and call lowering. The runtime lives in src/runtime/ts/ts_fs.c. */
static uint32_t dirent_class;
static bool is_dirent_class(uint32_t id);
static void register_dirent_class(TsParser *p, int line);

enum TsFsMethod { FS_EXISTS, FS_READ, FS_WRITE, FS_RENAME, FS_UNLINK, FS_STAT, FS_LSTAT, FS_READDIR };
static const char *const fs_methods[] = {
    [FS_EXISTS] = "existsSync", [FS_READ] = "readFileSync", [FS_WRITE] = "writeFileSync",
    [FS_RENAME] = "renameSync", [FS_UNLINK] = "unlinkSync",
    [FS_STAT] = "statSync", [FS_LSTAT] = "lstatSync", [FS_READDIR] = "readdirSync",
    "promises", "openSync", "readSync", "close", "closeSync", "mkdirSync", "mkdtempSync",
    "rmSync", "rmdirSync", "copyFileSync", "chmodSync", "realpathSync", "createReadStream", "createWriteStream",
    "stat", "lstat", "readdir", "readlink", "readlinkSync",
};

static const char *const fsp_methods[] = {
    "stat", "lstat", "readdir", "mkdir", "rename", "rm", "rmdir", "unlink"
};

static TsValue node_member(TsParser *p, const char *module, const char *method, int line) {
    TsValue path = ascii_literal(p, cf_str_cstr(module));
    TsValue ns = call_builtin(p, CF_STR_LIT("__cf_ts_node_namespace"), TS_TYPE_ANY, &path, 1);
    TsValue args[] = {ns, coerce(p, line, TS_TYPE_ANY, ascii_literal(p, cf_str_cstr(method)))};
    return call_builtin(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
}

static TsValue parse_fsp_call(TsParser *p, uint32_t method, int line) {
    return node_member(p, "node:fs/promises", fsp_methods[method], line);
}

static TsValue parse_fs_call(TsParser *p, uint32_t method, int line) {
    if (method > FS_READDIR || p->lex.token.kind != '(')
        return node_member(p, "node:fs", fs_methods[method], line);
    TsValue args[3];
    bool text = false;
    expect(p, '(', "'(' before node:fs arguments");
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    if (method == FS_READDIR || method == FS_STAT || method == FS_LSTAT) {
        args[1] = take(p, ',') && p->lex.token.kind != ')' ? coerce(p, line, TS_TYPE_ANY, expression(p, 1))
                                                          : empty_value(p, false);
        take(p, ',');
        expect(p, ')', "')' after filesystem options");
        if (method == FS_READDIR)
            return throwing_builtin(p, CF_STR_LIT("__cf_ts_readdir"), TS_TYPE_ANY, args, 2);
        args[2] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, method == FS_LSTAT));
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_stat"), TS_TYPE_ANY, args, 3);
    }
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

static bool file_type_method(TsParser *p, TsValue self, TsToken method, TsValue *result) {
    static const char *const names[] = {
        "isFile", "isDirectory", "isSymbolicLink", "isFIFO", "isSocket", "isCharacterDevice", "isBlockDevice"
    };
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); i++) {
        if (!cf_str_eq(method.text, cf_str_cstr(names[i]))) continue;
        expect(p, ')', "')' after file type predicate");
        TsValue args[] = {coerce(p, method.line, TS_TYPE_ANY, self), ts_value(TY_I64, constant(p, FLAG_NONNEG, i+1))};
        *result = call_builtin(p, CF_STR_LIT("__cf_ts_file_type"), TY_BOOL, args, 2);
        return true;
    }
    return false;
}
