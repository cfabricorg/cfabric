/* Source resolution for relative imports and packages. All paths are
 * canonicalized before module caching. No host JS process or package code is
 * run to discover the entry point. */
#include <sys/stat.h>

/* AUDIT[ORANGE] TS-16 (source): stat/realpath probe paths before cf_safe_check_read (existence oracle) */
static bool ts_source_file(const char *candidate, char *out) {
    struct stat st;
    return stat(candidate, &st) == 0 && S_ISREG(st.st_mode) && realpath(candidate, out);
}

static bool ts_source_path(const char *base, char *out, int line, bool index) {
    size_t n = strlen(base);
    char file[PATH_MAX];
    if (n + sizeof("/index.ts") > sizeof(file)) ts_die(line, "module path is too long");
    memcpy(file, base, n + 1);
    /* TS sources conventionally spell sibling imports using their output
     * extension. Fall back to an actual JS source if there is no TS sibling. */
    if (n >= 3 && !strcmp(base + n - 3, ".js")) {
        file[n - 2] = 't';
        return ts_source_file(file, out) || ts_source_file(base, out);
    }
    if ((n >= 3 && !strcmp(base + n - 3, ".ts")) ||
        (n >= 4 && (!strcmp(base + n - 4, ".mjs") || !strcmp(base + n - 4, ".cjs")))) return ts_source_file(file, out);
    static const char *const suffixes[] = {".ts", ".js", "/index.ts", "/index.js"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(*suffixes); i++) {
        if (!index && suffixes[i][0] == '/') break;
        strcpy(file + n, suffixes[i]);
        if (ts_source_file(file, out)) return true;
    }
    return false;
}

/* package.json uses the same quoted keys and delimiters as an object literal.
 * Skip unrelated values, including objects with their own "main" fields. */
static void manifest_skip(TsParser *p) {
    if (!p->lex.token.kind) ts_die(p->lex.token.line, "incomplete package.json");
    if (take(p, '-')) {
        expect(p, TS_NUM, "a number in package.json");
        return;
    }
    int open = p->lex.token.kind;
    advance(&p->lex);
    if (open == '{' || open == '[') {
        int close = open == '{' ? '}' : ']';
        skip_to_closing(p, open, close);
        expect(p, close, "end of package.json value");
    }
}

static CfStr manifest_export(TsParser *p, CfStr subpath, CfStr condition) {
    if (p->lex.token.kind == TS_STRING) {
        CfStr target = string_text(p, "package entry point");
        return subpath.len ? (CfStr){0} : target;
    }
    if (!take(p, '{')) {
        manifest_skip(p);
        return (CfStr){0};
    }
    enter(p);
    CfStr selected = {0};
    bool matched = false;
    while (p->lex.token.kind != '}') {
        CfStr key = string_text(p, "a package export key");
        expect(p, ':', "':' after package export key");
        bool active = subpath.len
            ? key.len == subpath.len + 2 && !memcmp(key.ptr, "./", 2) &&
              !memcmp(key.ptr + 2, subpath.ptr, subpath.len)
            : cf_str_eq(key, CF_STR_LIT(".")) || cf_str_eq(key, condition) ||
              cf_str_eq(key, CF_STR_LIT("node")) || cf_str_eq(key, CF_STR_LIT("default"));
        if (active && !matched) {
            matched = true;
            selected = manifest_export(p, (CfStr){0}, condition);
        } else manifest_skip(p);
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after package exports");
    p->depth--;
    return selected;
}

static CfStr package_entry(TsParser *p, const char *dir, CfStr spec, CfStr subpath, int line, CfStr condition) {
    char name[PATH_MAX];
    int n = snprintf(name, sizeof(name), "%s/package.json", dir);
    if (n < 0 || (size_t)n >= sizeof(name)) ts_die(line, "package path is too long");
    if (!cf_safe_read_allowed(name)) return subpath.len ? subpath : CF_STR_LIT("index");
    FILE *input = cf_safe_fopen(name);
    if (!input) return subpath.len ? subpath : CF_STR_LIT("index");
    /* This slice only needs to survive until the entry path has been copied.
     * The module source may then reuse the same space. */
    char *text = import_text + import_used;
    size_t capacity = sizeof(import_text) - import_used;
    size_t size = fread(text, 1, capacity, input);
    bool failed = ferror(input);
    fclose(input);
    if (failed || size == capacity || memchr(text, 0, size))
        ts_die(line, "cannot read '%s'", name);
    text[size] = 0;

    TsLexer saved = p->lex;
    const char *previous = g_cf.diagnostic_file;
    g_cf.diagnostic_file = name;
    p->lex = (TsLexer){.token.line = 1, .next = text};
    advance(&p->lex);
    expect(p, '{', "an object in package.json");
    CfStr main = CF_STR_LIT("index"), target = {0};
    bool has_exports = false;
    while (p->lex.token.kind != '}') {
        CfStr key = string_text(p, "a package.json key");
        expect(p, ':', "':' after package.json key");
        if (condition.len && cf_str_eq(key, CF_STR_LIT("exports"))) {
            target = manifest_export(p, subpath, condition);
            has_exports = true;
        } else if (cf_str_eq(key, CF_STR_LIT("main")) && p->lex.token.kind == TS_STRING)
            main = string_text(p, "a package entry point");
        else manifest_skip(p);
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after package.json fields");
    p->lex = saved;
    g_cf.diagnostic_file = previous;
    if (!has_exports) return subpath.len ? subpath : main;
    if (!target.len) ts_die(line, "no matching package export for '%.*s'", CF_STR_FMT(spec));
    if (target.len < 3 || memcmp(target.ptr, "./", 2))
        ts_die(line, "invalid package export for '%.*s'", CF_STR_FMT(spec));
    return target;
}

static bool package_segments(CfStr path) {
    size_t start = 0;
    for (size_t i = 0; i <= path.len; i++) {
        if (i < path.len && path.ptr[i] != '/') continue;
        CfStr part = cf_str(path.ptr + start, i - start);
        if (!part.len || cf_str_eq(part, CF_STR_LIT(".")) || cf_str_eq(part, CF_STR_LIT("..")) ||
            cf_str_eq(part, CF_STR_LIT("node_modules"))) return false;
        start = i + 1;
    }
    return true;
}

static bool ts_package_path(char *candidate, int n, CfStr entry, CfStr spec, char *out, int line) {
    if (CF_STR_PREFIX_LIT(entry.ptr, entry.len, "./")) entry = cf_str(entry.ptr + 2, entry.len - 2);
    if (!package_segments(entry) || memchr(entry.ptr, '\\', entry.len))
        ts_die(line, "invalid package entry for '%.*s'", CF_STR_FMT(spec));
    int added = snprintf(candidate + n, PATH_MAX - n, "/%.*s", CF_STR_FMT(entry));
    if (added < 0 || added >= PATH_MAX - n)
        ts_die(line, "package path is too long");
    return ts_source_path(candidate, out, line, true);
}

static void resolve_module(TsParser *p, CfStr spec, int line, char *out, CfStr condition) {
    const char *source = files[p->file].path;
    char dir[PATH_MAX], candidate[PATH_MAX];
    if (!spec.len || spec.len >= PATH_MAX || memchr(spec.ptr, '\\', spec.len) ||
        memchr(spec.ptr, ':', spec.len) || spec.ptr[0] == '/')
        ts_die(line, "invalid module path '%.*s'", CF_STR_FMT(spec));
    const char *slash = source ? strrchr(source, '/') : NULL;
    if (slash) {
        size_t len = slash - source;
        if (len >= sizeof(dir)) ts_die(line, "module path is too long");
        memcpy(dir, source, len);
        dir[len] = 0;
    } else if (!realpath(".", dir)) ts_die(line, "cannot resolve current directory");

    if (cf_str_eq(spec, CF_STR_LIT(".")) || cf_str_eq(spec, CF_STR_LIT("..")) ||
        (CF_STR_PREFIX_LIT(spec.ptr, spec.len, "./")) ||
        (CF_STR_PREFIX_LIT(spec.ptr, spec.len, "../"))) {
        int n = snprintf(candidate, sizeof(candidate), "%s/%.*s", dir, CF_STR_FMT(spec));
        if (n < 0 || (size_t)n >= sizeof(candidate)) ts_die(line, "module path is too long");
        /* Relative directory loads prefer a sibling file, then the
         * package's main field, then index. Exports apply to bare names. */
        if (ts_source_path(candidate, out, line, false)) return;
        struct stat st;
        if (!stat(candidate, &st) && S_ISDIR(st.st_mode)) {
            CfStr entry = package_entry(p, candidate, spec, (CfStr){0}, line, (CfStr){0});
            if (ts_package_path(candidate, n, entry, spec, out, line)) return;
            candidate[n] = 0;
            if (ts_source_path(candidate, out, line, true)) return;
        }
        ts_die(line, "cannot resolve module '%s'", candidate);
    }

    /* A scoped package consumes two components before its subpath. */
    size_t end = 0;
    int components = spec.ptr[0] == '@' ? 2 : 1;
    for (; end < spec.len; end++)
        if (spec.ptr[end] == '/' && !--components) break;
    if (components > 1 || spec.ptr[0] == '.' || !package_segments(spec))
        ts_die(line, "invalid package name '%.*s'", CF_STR_FMT(spec));
    CfStr subpath = end == spec.len ? (CfStr){0} : cf_str(spec.ptr + end + 1, spec.len - end - 1);
    for (;;) {
        int n = snprintf(candidate, sizeof(candidate), "%s/node_modules/%.*s", dir, (int)end, spec.ptr);
        if (n < 0 || (size_t)n >= sizeof(candidate)) ts_die(line, "package path is too long");
        struct stat st;
        if (!stat(candidate, &st) && S_ISDIR(st.st_mode)) {
            CfStr entry = package_entry(p, candidate, spec, subpath, line, condition);
            if (ts_package_path(candidate, n, entry, spec, out, line)) return;
            ts_die(line, "cannot resolve package entry '%s'", candidate);
        }
        char *parent = strrchr(dir, '/');
        if (!parent) break;
        *parent = 0;
    }
    ts_die(line, "cannot resolve package '%.*s' in node_modules", CF_STR_FMT(spec));
}
