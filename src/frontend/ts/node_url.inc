/* POSIX file URL conversions. Path resolution uses the target's cwd. */
enum TsUrlMethod { URL_FROM_PATH, URL_TO_PATH };
static const char *const url_methods[] = {
    [URL_FROM_PATH] = "pathToFileURL", [URL_TO_PATH] = "fileURLToPath",
};

static TsValue parse_url_call(TsParser *p, uint32_t method, int line) {
    expect(p, '(', "'(' before node:url argument");
    bool encode = method == URL_FROM_PATH;
    TsValue arg = coerce(p, line, encode ? TS_TYPE_STRING : TS_TYPE_ANY, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after node:url argument");
    if (encode) return call_builtin(p, CF_STR_LIT("__cf_ts_path_to_file_url"), TS_TYPE_ANY, &arg, 1);
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_file_url_to_path"), TS_TYPE_ANY, &arg, 1);
}
