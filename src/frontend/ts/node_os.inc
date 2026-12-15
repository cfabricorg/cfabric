/* POSIX directory queries. Resolve them on the target at execution time. */
enum TsOsMethod { OS_TMPDIR, OS_HOMEDIR };
static const char *const os_methods[] = {
    [OS_TMPDIR] = "tmpdir", [OS_HOMEDIR] = "homedir",
};

static TsValue parse_os_call(TsParser *p, uint32_t method, int line) {
    (void)line;
    expect(p, '(', "'(' after node:os method");
    expect(p, ')', "')' after node:os method");
    CfStr helper = method == OS_TMPDIR ? CF_STR_LIT("__cf_ts_os_tmpdir") : CF_STR_LIT("__cf_ts_os_homedir");
    return call_builtin(p, helper, TS_TYPE_STRING, NULL, 0);
}
