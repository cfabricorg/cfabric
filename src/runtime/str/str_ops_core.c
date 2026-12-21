/* Shared CFabric heap string manipulation core.
 *
 * Language-agnostic NUL-terminated UTF-8 byte-string helpers for Python, Lua,
 * Ruby, JS, PHP, V, and Wren-like frontends. */

static uint64_t cf_so_len(const char *s) {
    uint64_t n = 0;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static char *cf_so_alloc(uint64_t n) {
    char *p = (char *)malloc((size_t)n + 1u);
    if (!p) abort();
    p[n] = '\0';
    return p;
}

static char *cf_so_dup_slice(const char *s, uint64_t start, uint64_t len) {
    char *out = cf_so_alloc(len);
    for (uint64_t i = 0; i < len; i++) out[i] = s[start + i];
    return out;
}

uint64_t cfrt_so_len(const char *s) {
    return cf_so_len(s);
}

uint64_t cfrt_so_eq(const char *a, const char *b) {
    if (a == b) return 1u;
    if (!a || !b) return 0u;
    while (*a && *b) {
        if (*a != *b) return 0u;
        a++;
        b++;
    }
    return (*a == *b) ? 1u : 0u;
}

void *cfrt_so_concat(const char *a, const char *b) {
    uint64_t al = cf_so_len(a), bl = cf_so_len(b);
    char *out = cf_so_alloc(al + bl);
    for (uint64_t i = 0; i < al; i++) out[i] = a[i];
    for (uint64_t i = 0; i < bl; i++) out[al + i] = b[i];
    return out;
}

void *cfrt_so_repeat(const char *s, uint64_t count) {
    uint64_t n = cf_so_len(s);
    if (!s || count == 0 || n == 0) return cf_so_alloc(0);
    char *out = cf_so_alloc(n * count);
    for (uint64_t r = 0; r < count; r++) {
        for (uint64_t i = 0; i < n; i++) out[r * n + i] = s[i];
    }
    return out;
}

void *cfrt_so_upper(const char *s) {
    uint64_t n = cf_so_len(s);
    char *out = cf_so_alloc(n);
    for (uint64_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : (char)c;
    }
    return out;
}

void *cfrt_so_lower(const char *s) {
    uint64_t n = cf_so_len(s);
    char *out = cf_so_alloc(n);
    for (uint64_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
    }
    return out;
}

void *cfrt_so_strip(const char *s) {
    uint64_t n = cf_so_len(s);
    uint64_t start = 0, end = n;
    while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
        start++;
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r'))
        end--;
    return cf_so_dup_slice(s, start, end - start);
}

void *cfrt_so_slice(const char *s, uint64_t start_raw, uint64_t stop_raw) {
    long long n = (long long)cf_so_len(s);
    long long a = (long long)start_raw;
    long long b = (long long)stop_raw;
    if (a < 0) a += n;
    if (b < 0) b += n;
    if (a < 0) a = 0;
    if (a > n) a = n;
    if (b < 0) b = 0;
    if (b > n) b = n;
    if (b <= a) return cf_so_alloc(0);
    return cf_so_dup_slice(s, (uint64_t)a, (uint64_t)(b - a));
}

uint64_t cfrt_so_startswith(const char *s, const char *prefix) {
    uint64_t sl = cf_so_len(s), pl = cf_so_len(prefix);
    if (pl > sl) return 0u;
    for (uint64_t i = 0; i < pl; i++)
        if (s[i] != prefix[i]) return 0u;
    return 1u;
}

uint64_t cfrt_so_endswith(const char *s, const char *suffix) {
    uint64_t sl = cf_so_len(s), xl = cf_so_len(suffix);
    if (xl > sl) return 0u;
    uint64_t off = sl - xl;
    for (uint64_t i = 0; i < xl; i++)
        if (s[off + i] != suffix[i]) return 0u;
    return 1u;
}

long long cfrt_so_find(const char *s, const char *sub) {
    uint64_t sl = cf_so_len(s), xl = cf_so_len(sub);
    if (xl == 0) return 0;
    if (xl > sl) return -1;
    for (uint64_t i = 0; i + xl <= sl; i++) {
        uint64_t j = 0;
        while (j < xl && s[i + j] == sub[j]) j++;
        if (j == xl) return (long long)i;
    }
    return -1;
}

void *cfrt_so_replace(const char *s, const char *old_s, const char *new_s) {
    uint64_t sl = cf_so_len(s), ol = cf_so_len(old_s), nl = cf_so_len(new_s);
    if (ol == 0) return cf_so_dup_slice(s, 0, sl);
    uint64_t count = 0;
    for (uint64_t i = 0; i + ol <= sl; ) {
        uint64_t j = 0;
        while (j < ol && s[i + j] == old_s[j]) j++;
        if (j == ol) { count++; i += ol; }
        else i++;
    }
    uint64_t total = sl + count * nl - count * ol;
    char *out = cf_so_alloc(total);
    uint64_t w = 0;
    for (uint64_t i = 0; i < sl; ) {
        uint64_t j = 0;
        if (i + ol <= sl) {
            while (j < ol && s[i + j] == old_s[j]) j++;
        }
        if (j == ol) {
            for (uint64_t k = 0; k < nl; k++) out[w++] = new_s[k];
            i += ol;
        } else {
            out[w++] = s[i++];
        }
    }
    out[w] = '\0';
    return out;
}

void *cfrt_so_from_i64(long long v) {
    char buf[32];
    int neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-(v + 1)) + 1ULL : (unsigned long long)v;
    int pos = 0;
    if (u == 0) buf[pos++] = '0';
    while (u > 0) { buf[pos++] = (char)('0' + (u % 10ULL)); u /= 10ULL; }
    if (neg) buf[pos++] = '-';
    char *out = cf_so_alloc((uint64_t)pos);
    for (int i = 0; i < pos; i++) out[i] = buf[pos - 1 - i];
    return out;
}

void *cfrt_so_chr(uint64_t cp) {
    char *out = cf_so_alloc(1);
    out[0] = (char)(cp & 0xffu);
    return out;
}

uint64_t cfrt_so_ord(const char *s) {
    return (s && s[0]) ? (uint64_t)(unsigned char)s[0] : 0u;
}
