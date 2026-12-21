/* Shared CFabric lightweight JSON codec core.
 *
 * Language-agnostic helpers for quoting strings and reading string / integer
 * fields from JSON objects without pulling in external libraries. */

static uint64_t cf_js_len(const char *s) {
    uint64_t n = 0;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static char *cf_js_alloc(uint64_t n) {
    char *p = (char *)malloc((size_t)n + 1u);
    if (!p) abort();
    p[n] = '\0';
    return p;
}

void *cfrt_json_quote(const char *s) {
    uint64_t n = cf_js_len(s);
    uint64_t need = 2u;
    for (uint64_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t') need += 2u;
        else need += 1u;
    }
    char *out = cf_js_alloc(need);
    uint64_t w = 0u;
    out[w++] = '"';
    for (uint64_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '"' || c == '\\') { out[w++] = '\\'; out[w++] = c; }
        else if (c == '\n') { out[w++] = '\\'; out[w++] = 'n'; }
        else if (c == '\r') { out[w++] = '\\'; out[w++] = 'r'; }
        else if (c == '\t') { out[w++] = '\\'; out[w++] = 't'; }
        else out[w++] = c;
    }
    out[w++] = '"';
    out[w] = '\0';
    return out;
}

static const char *cf_js_find_key_val(const char *json, const char *key) {
    if (!json || !key) return (const char *)0;
    uint64_t kl = cf_js_len(key);
    const char *p = json;
    while (*p) {
        if (*p == '"') {
            p++;
            const char *ks = p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            uint64_t len = (uint64_t)(p - ks);
            if (*p == '"') p++;
            if (len == kl) {
                uint64_t i = 0;
                while (i < kl && ks[i] == key[i]) i++;
                if (i == kl) {
                    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
                    if (*p == ':') {
                        p++;
                        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
                        return p;
                    }
                }
            }
        } else {
            p++;
        }
    }
    return (const char *)0;
}

void *cfrt_json_get_str(const char *json, const char *key) {
    const char *v = cf_js_find_key_val(json, key);
    if (!v || *v != '"') return cf_js_alloc(0);
    v++;
    const char *s = v;
    while (*v && *v != '"') {
        if (*v == '\\' && v[1]) v++;
        v++;
    }
    uint64_t n = (uint64_t)(v - s);
    char *out = cf_js_alloc(n);
    uint64_t w = 0u;
    for (uint64_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1u < n) {
            i++;
            if (s[i] == 'n') out[w++] = '\n';
            else if (s[i] == 't') out[w++] = '\t';
            else if (s[i] == 'r') out[w++] = '\r';
            else out[w++] = s[i];
        } else {
            out[w++] = s[i];
        }
    }
    out[w] = '\0';
    return out;
}

long long cfrt_json_get_i64(const char *json, const char *key) {
    const char *v = cf_js_find_key_val(json, key);
    if (!v) return 0;
    int neg = 0;
    if (*v == '-') { neg = 1; v++; }
    long long acc = 0;
    while (*v >= '0' && *v <= '9') {
        acc = acc * 10 + (*v - '0');
        v++;
    }
    return neg ? -acc : acc;
}
