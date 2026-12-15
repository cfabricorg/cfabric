/* POSIX node:os directory queries. Environment strings remain owned by libc. */
char *getenv(const char *key);
uid_t getuid(void);

CfTsString *__cf_ts_os_tmpdir(void) {
    const char *dir = getenv("TMPDIR");
    size_t n = 0;
    if (!dir || !dir[0]) dir = getenv("TMP");
    if (!dir || !dir[0]) dir = getenv("TEMP");
    if (!dir || !dir[0]) dir = "/tmp";
    while (dir[n]) n++;
    if (n > 1 && dir[n - 1] == '/') n--;
    return cf_ts_decode_utf8((const unsigned char *)dir, n);
}

CfTsString *__cf_ts_os_homedir(void) {
    const char *dir = getenv("HOME");
    if (!dir) {
        struct passwd *entry = getpwuid(getuid());
        if (!entry || !entry->pw_dir) cf_ts_core_error("node:os cannot find home directory");
        dir = entry->pw_dir;
    }
    return cf_ts_node_text(dir);
}
