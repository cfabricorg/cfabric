/* C source compiled by CFabric for programs with dynamic values. Small
 * integers are immediate. Zero means undef. Aligned pointers name immutable byte spans.
 * Aligned references use tag 2 for hash objects and 6 for queues.
 * The program owns a pool so values survive collection growth and getline. */
#define MPL_C(...) #__VA_ARGS__ "\n"
static const char mpl_native_strings[] = MPL_C(
static const char *native_text(V v) {
    Str *s = bytes(v);
    char *p = take(s->len + 1);
    memcpy(p, s->ptr, s->len);
    p[s->len] = 0;
    return p;
}
static V native_result(const char *p) { return p ? string(p) : 0; }
);

static const char mpl_values[] =
    "#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
    MPL_C(
typedef intptr_t V;
typedef struct { const char *ptr; size_t len; } Str;
typedef struct Page { struct Page *prev; size_t left; } Page;
static MPL_TLS Page *pages;
static MPL_TLS Page *active;
static MPL_TLS size_t page_size;
static MPL_TLS char *line_buf;
static MPL_TLS size_t line_cap;
static MPL_TLS char *scratch;
static MPL_TLS size_t scratch_cap;
/* AUDIT[ORANGE] PERL-17 (source): bump-only arena never frees until exit (leaks in long loops) */
static void *take(size_t n) {
    if (n > (size_t)-1 - sizeof(Page) - 7) exit(1);
    n = (n + 7) & ~(size_t)7;
    if (!active || active->left < n || n >= 4096) {
        /* Grow the small-object pool gradually. A large array or string
         * gets its own page and leaves the current page available. */
        size_t size = n;
        if (n < 4096) {
            if (!page_size) page_size = 4096;
            else if (page_size < 65536) page_size *= 2;
            size = page_size;
        }
        Page *p = calloc(1, sizeof(Page) + size);
        if (!p) exit(1);
        p->prev = pages;
        pages = p;
        if (n >= 4096) return p + 1;
        p->left = size;
        active = p;
    }
    active->left -= n;
    return (char *)(active + 1) + active->left;
}
static void release(void) {
    MPL_FINISH();
    if (MPL_NO_FREE) return;
    free(line_buf);
    line_buf = 0;
    line_cap = 0;
    scratch = 0;
    scratch_cap = 0;
    active = 0;
    page_size = 0;
    while (pages) {
        Page *prev = pages->prev;
        free(pages);
        pages = prev;
    }
}
static V integer(V n) { return (V)(((uintptr_t)n << 1) | 1); }
/* A view borrows stable storage. Owned bytes follow their descriptor.
 * Only interfaces that require C strings use the per-thread scratch buffer. */
static Str *owned(size_t n) {
    if (n > (size_t)-1 - sizeof(Str)) exit(1);
    Str *s = take(sizeof(Str) + n);
    s->ptr = (char *)(s + 1);
    s->len = n;
    return s;
}
static V view(const char *p, size_t n) {
    Str *s = take(sizeof(Str));
    s->ptr = p;
    s->len = n;
    return (V)s;
}
static V copy_bytes(const char *p, size_t n) {
    Str *s = owned(n);
    if (n) memcpy(s+1, p, n);
    return (V)s;
}
static V string(const char *s) { return copy_bytes(s, strlen(s)); }
static Str *bytes(V v) {
    static Str empty = {"", 0}, hash = {"HASH", 4};
    if (!v) return &empty;
    if ((v & 3) == 2) return &hash;
    if (!(v & 1)) return (Str *)v;
    Str *s = owned(32);
    s->len = snprintf((char *)(s+1), 32, "%lld", (long long)(v >> 1));
    return s;
}
/* length() only needs the decimal width, not an owned conversion. */
static size_t byte_length(V v) {
    if (!(v & 1)) return bytes(v)->len;
    V n = v >> 1;
    size_t width = 1;
    if (n < 0) { width++; n = -n; }
    while (n >= 10) { n /= 10; width++; }
    return width;
}
/* Consumed immediately by a single C call. Do not retain across calls. */
static const char *cstr(V v) {
    Str *s = bytes(v);
    if (s->len >= scratch_cap) {
        if (!scratch_cap) scratch_cap = 256;
        while (s->len >= scratch_cap) {
            if (scratch_cap > (size_t)-1 / 2) exit(1);
            scratch_cap *= 2;
        }
        scratch = take(scratch_cap);
    }
    memcpy(scratch, s->ptr, s->len);
    scratch[s->len] = 0;
    return scratch;
}
static V environment(V name) {
    const char *s = getenv(cstr(name));
    return s ? string(s) : 0;
}
static double number(V v) {
    if (v & 1) return v >> 1;
    if (!v) return 0;
    if ((v & 3) == 2) return v;
    return strtod(cstr(v), 0);
}
static V numeric(double x) {
    if (x >= -1073741824 && x <= 1073741823 && x == (int)x) return integer((int)x);
    Str *s = owned(48);
    s->len = snprintf((char *)(s+1), 48, "%.15g", x);
    return (V)s;
}
static int truth(V v) {
    if (!v || v == 1) return 0;
    if (v & 3) return 1;
    Str *s = (Str *)v;
    return s->len && !(s->len == 1 && s->ptr[0] == '0');
}
static int equal(Str *a, Str *b) {
    return a == b || (a->len == b->len && !memcmp(a->ptr, b->ptr, a->len));
}
static int compare(V a, V b) {
    Str *x = bytes(a), *y = bytes(b);
    int order = memcmp(x->ptr, y->ptr, x->len < y->len ? x->len : y->len);
    return order ? order : (x->len > y->len) - (x->len < y->len);
}
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
/* Both streams contain n readable bytes. Return the first candidate
 * or n, leaving fewer than 16 untested positions to the caller. */
static size_t probe_pair(const char *p, const char *q, size_t n, unsigned a, unsigned b) {
    size_t off = 0;
    while (n-off >= 64) {
        unsigned i = __builtin_cf_first_pair64(p+off, q+off, a, b);
        if (i < 64) return off+i;
        off += 64;
    }
    while (n-off >= 16) {
        unsigned i = __builtin_cf_first_pair16(p+off, q+off, a, b);
        if (i < 16) return off+i;
        off += 16;
    }
    return n;
}
) "#endif\n" MPL_C(
/* Test the two selected bytes of a bounded needle in parallel.
 * Fall back for a short tail or repeated nearby collisions. */
static const char *find_probed(const char *p, size_t n, const char *text, size_t len, size_t left, size_t right) {
    if (!len) return p;
    if (len > n) return 0;
    if (len == 1) return memchr(p, (unsigned char)*text, n);
    if (MPL_WORD_SEARCH && len <= 64 && n >= len+7) {
        const char *window = p;
        unsigned misses = 0;
        const char *end = p+n;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
        unsigned a = (unsigned char)text[left], b = (unsigned char)text[right];
        while ((size_t)(end-p) >= len+15) {
            size_t span = end-p-len+1;
            size_t i = probe_pair(p+left, p+right, span, a, b);
            if (i == span) { p += span & ~(size_t)15; break; }
            if (len == 2 || !memcmp(p+i, text, len)) return p+i;
            p += i+1;
            if (++misses == 4) {
                if (p-window < 128) break;
                window = p;
                misses = 0;
            }
        }
) "#else\n" MPL_C(
        /* The first marked lane is exact on little endian. */
        uint64_t ones = 0x0101010101010101ULL;
        uint64_t first = ones * (unsigned char)text[left];
        uint64_t last = ones * (unsigned char)text[right];
        const char *limit = p + n - (len+7);
        do {
            uint64_t x, y;
            memcpy(&x, p+left, 8);
            memcpy(&y, p+right, 8);
            uint64_t z = (x ^ first) | (y ^ last);
            uint64_t mask = (z-ones) & ~z & 0x8080808080808080ULL;
            if (mask) {
                unsigned i = __builtin_ctzll(mask) >> 3;
                if (len == 2 || !memcmp(p+i, text, len)) return p+i;
                p += i+1;
                if (++misses == 4) {
                    if (p-window < 128) break;
                    window = p;
                    misses = 0;
                }
            } else p += 8;
        } while (p <= limit);
) "#endif\n" MPL_C(
        n = end-p;
    }
    return memmem(p, n, text, len);
}
static const char *find_bytes(const char *p, size_t n, const char *text, size_t len) {
    return find_probed(p, n, text, len, 0, len ? len-1 : 0);
}
static V substring(Str *s, double offset, double length) {
    /* Truncate fractional byte positions before resolving negative indices. */
    if (offset > -2147483648.0 && offset < 2147483648.0) offset = (int)offset;
    if (length > -2147483648.0 && length < 2147483648.0) length = (int)length;
    double n = s->len;
    double start = offset < 0 ? n + offset : offset;
    double end = length < 0 ? n + length : start + length;
    if (!(start <= n) || !(end >= 0)) return 0;
    if (start < 0) start = 0;
    if (end > n) end = n;
    if (end < start) end = start;
    return copy_bytes(s->ptr + (size_t)start, (size_t)end - (size_t)start);
}
static V find_from(Str *s, Str *t, double from) {
    size_t off = !(from > 0) ? 0 : from >= s->len ? s->len : (size_t)from;
    if (!t->len) return integer(off);
    const char *p = find_bytes(s->ptr+off, s->len-off, t->ptr, t->len);
    return integer(p ? p-s->ptr : -1);
}
static V find_text(Str *s, Str *t) {
    if (!t->len) return integer(0);
    const char *p = find_bytes(s->ptr, s->len, t->ptr, t->len);
    return integer(p ? p-s->ptr : -1);
}
static V cat(V a, V b) {
    Str *x = bytes(a), *y = bytes(b);
    if (x->len > (size_t)-1 - y->len) exit(1);
    Str *s = owned(x->len + y->len);
    char *p = (char *)(s+1);
    memcpy(p, x->ptr, x->len);
    memcpy(p+x->len, y->ptr, y->len);
    return (V)s;
}
static V change(V *p, V delta, int post) {
    V old = *p;
    if (old & 1) {
        V next = (old >> 1) + delta;
        if (next >= -1073741824 && next <= 1073741823) {
            *p = integer(next);
            return post ? old : *p;
        }
    }
    *p = numeric(number(old) + delta);
    return post ? old : *p;
}
static V update(V *p, V x, int op) {
    double a = number(*p), b = number(x);
    if (op == '+') return *p = numeric(a+b);
    if (op == '-') return *p = numeric(a-b);
    if (op == '*') return *p = numeric(a*b);
    if (!b) exit(1);
    return *p = numeric(a/b);
}
static V trim(V *v) {
    Str *s = bytes(*v);
    if (!s->len || s->ptr[s->len-1] != 10) return integer(0);
    *v = view(s->ptr, s->len-1);
    return integer(1);
}
static void output(FILE *out, V v) {
    if (v & 1) fprintf(out, "%lld", (long long)(v >> 1));
    else if (v) {
        Str *s = bytes(v);
        fwrite(s->ptr, 1, s->len, out);
    }
}
);

/* Only the most recent append in this thread can extend the backing
 * store. Publish a new view each time so saved prefixes keep their
 * length, including when another thread is reading one. */
static const char mpl_append[] = MPL_C(
static MPL_TLS Str *append_tail;
static MPL_TLS size_t append_cap;
static V append(V *dest, V v) {
    Str *x = bytes(*dest), *y = bytes(v);
    if (x->len > (size_t)-1 - y->len) exit(1);
    size_t n = x->len + y->len;
    if (x == append_tail && n <= append_cap) {
        memcpy((char *)x->ptr + x->len, y->ptr, y->len);
        append_tail = (Str *)view(x->ptr, n);
    } else {
        size_t cap = n;
        if (x == append_tail && x->len <= ((size_t)-1)/2 && x->len*2 > n)
            cap = x->len*2;
        Str *s = owned(cap);
        memcpy(s+1, x->ptr, x->len);
        memcpy((char *)(s+1) + x->len, y->ptr, y->len);
        s->len = n;
        append_tail = s;
        append_cap = cap;
    }
    return *dest = (V)append_tail;
}
);

static const char mpl_arrays[] = MPL_C(
typedef struct { V *items; V len; V cap; } Array;
static V *element(Array *a, V i, int write) {
    if (i < 0) i += a->len;
    if (i < 0 || i > 0x3ffffff) {
        if (write) exit(1);
        return 0;
    }
    if (i >= a->len) {
        if (!write) return 0;
        if (i >= a->cap) {
            V cap = a->cap ? a->cap : 4;
            while (cap <= i) cap *= 2;
            V *items = take(sizeof(V) * cap);
            if (a->len) memcpy(items, a->items, sizeof(V) * a->len);
            a->items = items;
            a->cap = cap;
        }
        while (a->len <= i) a->items[a->len++] = 0;
    }
    return a->items + i;
}
static V at(Array *a, V i) {
    V *p = element(a, i, 0);
    return p ? *p : 0;
}
static V push(Array *a, V x) {
    *element(a, a->len, 1) = x;
    return integer(a->len);
}
static V copy_array(Array *a, Array *src) {
    if (a != src) {
        a->len = 0;
        for (V i = 0; i < src->len; i++) push(a, src->items[i]);
    }
    return integer(a->len);
}
static V pop(Array *a) { return a->len ? a->items[--a->len] : 0; }
static V shift(Array *a) {
    if (!a->len) return 0;
    V first = a->items[0];
    a->len--;
    memmove(a->items, a->items+1, sizeof(V)*a->len);
    return first;
}
static V unshift(Array *a, V x) {
    push(a, 0);
    memmove(a->items+1, a->items, sizeof(V)*(a->len-1));
    a->items[0] = x;
    return integer(a->len);
}
static V join(V sep, Array *a) {
    Str *delim = bytes(sep);
    size_t n = 0;
    for (V i = 0; i < a->len; i++) {
        V v = a->items[i];
        /* Reserve room for snprintf's longest signed decimal and its NUL.
         * The next piece overwrites that NUL. Keep the input array intact. */
        size_t len = (v & 1) ? 21 : bytes(v)->len;
        if (i) {
            if (n > (size_t)-1 - delim->len) exit(1);
            n += delim->len;
        }
        if (n > (size_t)-1 - len) exit(1);
        n += len;
    }
    Str *s = owned(n);
    char *end = (char *)(s+1);
    for (V i = 0; i < a->len; i++) {
        if (i && delim->len) { memcpy(end, delim->ptr, delim->len); end += delim->len; }
        if (a->items[i] & 1) {
            end += snprintf(end, 21, "%lld", (long long)(a->items[i] >> 1));
            continue;
        }
        Str *part = bytes(a->items[i]);
        memcpy(end, part->ptr, part->len);
        end += part->len;
    }
    s->len = end - (char *)(s+1);
    return (V)s;
}
static Array *sorted(Array *a) {
    Array *r = take(sizeof(Array));
    for (V i = 0; i < a->len; i++) {
        V v = a->items[i], j = i;
        push(r, v);
        while (j && compare(r->items[j-1], v) > 0) {
            r->items[j] = r->items[j-1];
            j--;
        }
        r->items[j] = v;
    }
    return r;
}
);

static const char mpl_hashes[] = MPL_C(
typedef struct Entry { Str *key; V value; unsigned hash; struct Entry *next; } Entry;
typedef struct { Entry **bins; unsigned cap; unsigned len; } Map;
static Entry **bucket(Map *m, V key, int add) {
    Str *s = bytes(key);
    unsigned h = 2166136261u;
    for (size_t i = 0; i < s->len; i++) h = (h ^ (unsigned char)s->ptr[i]) * 16777619u;
    if (!m->cap || (add && m->len >= m->cap)) {
        unsigned cap = m->cap ? 2*m->cap : 8;
        Entry **bins = take(sizeof(Entry *) * cap);
        for (unsigned i = 0; i < m->cap; i++) {
            Entry *e = m->bins[i];
            while (e) {
                unsigned k = e->hash & (cap-1);
                Entry *next = e->next;
                e->next = bins[k];
                bins[k] = e;
                e = next;
            }
        }
        m->cap = cap;
        m->bins = bins;
    }
    Entry **p = &m->bins[h & (m->cap-1)];
    while (*p && !equal((*p)->key, s)) p = &(*p)->next;
    if (!*p && add) {
        Entry *e = take(sizeof(Entry));
        e->hash = h;
        e->key = s;
        *p = e;
        m->len++;
    }
    return p;
}
static V get(Map *m, V key) {
    Entry *e = *bucket(m, key, 0);
    return e ? e->value : 0;
}
static V erase(Map *m, V key) {
    Entry **p = bucket(m, key, 0);
    if (!*p) return 0;
    Entry *e = *p;
    *p = e->next;
    m->len--;
    return e->value;
}
static Array *entries(Map *m, int values) {
    Array *a = take(sizeof(Array));
    for (unsigned i = 0; i < m->cap; i++) {
        for (Entry *e = m->bins[i]; e; e = e->next)
            push(a, values ? e->value : (V)e->key);
    }
    return a;
}
);

static const char mpl_objects[] = MPL_C(
typedef struct { Map fields; V package; } Object;
static V new_object(void) { return (V)take(sizeof(Object)) + 2; }
static Object *object(V v) {
    if ((v & 7) != 2) {
        fputs("Expected a hash reference\n", stderr);
        exit(255);
    }
    return (Object *)(v - 2);
}
static V pair_field(V ref, V key, V value) {
    (*bucket(&object(ref)->fields, key, 1))->value = value;
    return ref;
}
static V bless(V ref, V package) {
    object(ref)->package = package;
    return ref;
}
/* AUDIT[RED] PERL-10 (source): ref($queue) matches (v&3)==2 then aborts in object() on (v&7)!=2 */
static V ref_name(V v) {
    if ((v & 3) != 2) return string("");
    V pkg = object(v)->package;
    return pkg ? pkg : string("HASH");
}
static int named(V v, const char *p, size_t n) {
    Str *s = bytes(v);
    return s->len == n && !memcmp(s->ptr, p, n);
}
static V class_name(V v) {
    return (v & 3) == 2 ? object(v)->package : v;
}
);

static const char mpl_binary_io[] = MPL_C(
static V read_bytes(FILE *fp, V *dest, V count) {
    double size = number(count);
    if (!(size >= 0 && size <= 1073741823)) exit(2);
    size_t n = (size_t)size;
    Str *s = owned(n);
    size_t got = fread(s+1, 1, n, fp);
    s->len = got;
    *dest = (V)s;
    return ferror(fp) ? 0 : integer(got);
}
static V unpack_uint(V data, size_t offset, unsigned width) {
    Str *s = bytes(data);
    const unsigned char *p = (const unsigned char *)s->ptr;
    size_t len = s->len;
    if (offset > len || width > len-offset) return 0;
    uint32_t value = 0;
    for (unsigned i = 0; i < width; i++) value = (value << 8) | p[offset+i];
    return integer(value);
}
);

static const char mpl_lines[] = MPL_C(
static MPL_TLS Str line_view;
static V borrow_line(FILE *fp) {
    V n = getline(&line_buf, &line_cap, fp);
    if (n < 0) return 0;
    line_view.ptr = line_buf;
    line_view.len = n;
    return (V)&line_view;
}
static V read_line(FILE *fp) {
    Str *s = (Str *)borrow_line(fp);
    return s ? copy_bytes(s->ptr, s->len) : 0;
}
);

static const char mpl_shell[] = MPL_C(
extern FILE *popen(const char *, const char *);
extern int pclose(FILE *);
static MPL_TLS V status;
static V run_command(V cmd, int capture) {
    if (!capture) {
        fflush(stdout);
        status = integer(system(cstr(cmd)));
        return status;
    }
    FILE *p = popen(cstr(cmd), "r");
    if (!p) { status = integer(-1); return 0; }
    size_t n = 0, cap = 256;
    char *s = take(cap);
    for (;;) {
        if (n == cap) {
            if (cap > (size_t)-1 / 2) exit(1);
            cap *= 2;
            char *next = take(cap);
            memcpy(next, s, n);
            s = next;
        }
        size_t got = fread(s + n, 1, cap - n, p);
        if (!got) break;
        n += got;
    }
    status = integer(pclose(p));
    return view(s, n);
}
);
/* Expand the compact alphabet in place from the final row backwards. The
 * runtime cache already reserves 256 columns, so the scan needs one load
 * per byte with no increase in memory. Keep constant patterns compact.
 * Only include the pattern compiler for scalar regex operands. A call site
 * retains one compiled pattern, independent of the number of input lines. */
static const char mpl_runtime_regex[] =
    "#include <stdbool.h>\n"
#include "mpl_dfa.inc"
    MPL_C(
typedef struct {
    CfReDfa *d;
    V pattern;
    CfReLiteral lit;
    int literal, mode, record_only;
    unsigned char mask_a, mask_b;
    uint64_t word, mask;
} Pattern;
enum { MATCH_FOLD = 1, MATCH_FIXED = 2 };
static const char *compile_pattern(Pattern *cache, V pattern, int fold, CfReShift *shift) {
    Str *pat = bytes(pattern);
    if (cache->pattern && cache->mode == fold && equal((Str *)cache->pattern, pat)) return 0;
    cache->mode = fold;
    cache->record_only = 0;
    /* A pattern itself can come from the reusable line buffer. */
    if (pat->ptr == line_buf) pat = (Str *)copy_bytes(pat->ptr, pat->len);
    cache->pattern = (V)pat;
    const char *p = pat->ptr;
    size_t len = pat->len;
    if (fold == MATCH_FIXED) {
        cache->literal = 1;
        cache->record_only = memchr(p, 10, len) != 0;
        cache->lit = (CfReLiteral){p, len, 0, 0, 0, 0};
        cf_re_probe((const unsigned char *)p, len, &cache->lit.probe_a, &cache->lit.probe_b);
        return 0;
    }
    /* Each dynamic site has a small TLS descriptor. Allocate its 32 KiB
     * table in the worker arena only if this thread needs a DFA. Plain
     * literals borrow the pattern, even when longer than the table. */
    char *decoded = 0;
    if ((!fold || shift) && memchr(p, '\\', len)) {
        if (len > sizeof(cache->d->next)) decoded = take(len);
        else {
            if (!cache->d) cache->d = take(sizeof(CfReDfa));
            decoded = (char *)cache->d->next;
        }
    }
    cache->literal = (!fold || shift) && cf_re_literal_bytes(&cache->lit, p, len, decoded);
    if (fold && cache->literal) {
        CfReLiteral *lit = &cache->lit;
        const unsigned char *text = (const unsigned char *)lit->text;
        /* ARM64 represents a folded singleton as a byte set. */
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
        if (lit->len == 1) cache->literal = 0;
) "#endif\n" MPL_C(
        if (!lit->len || lit->anchored || lit->end) cache->literal = 0;
        if (cache->literal) {
            /* Only ASCII letters have a case bit. Never fold punctuation
             * (e.g. '[' and '{') or high bytes by clearing bit 5. */
            if (lit->len > 64) lit->probe_b = lit->len-1;
            cache->mask_a = cf_re_ascii_letter(text[lit->probe_a]) ? 0xdf : 0xff;
            cache->mask_b = cf_re_ascii_letter(text[lit->probe_b]) ? 0xdf : 0xff;
            cache->mask = cache->word = 0;
            for (size_t i = 0; i < lit->len && i < 8; i++) {
                uint64_t mask = cf_re_ascii_letter(text[i]) ? 0xdf : 0xff;
                cache->mask |= mask << (8*i);
                cache->word |= (text[i] & mask) << (8*i);
            }
        }
    }
    if (!cache->literal) {
        if (!cache->d) cache->d = take(sizeof(CfReDfa));
        const char *err = cf_re_compile_plan(cache->d, p, len, fold, CF_RE_BYTES, shift);
        if (err) { cache->pattern = 0; return err; }
        cf_re_expand(cache->d);
    }
    return 0;
}
static void prepare_pattern(Pattern *cache, V pattern, int fold, CfReShift *shift) {
    const char *err = compile_pattern(cache, pattern, fold, shift);
    if (err) {
        fprintf(stderr, "invalid regex: %s\n", err);
        exit(2);
    }
}
static int match_span(Pattern *cache, const char *p, const char *end) {
    if (!cache->literal)
        return cf_re_test_span(cache->d, (const unsigned char *)p, (const unsigned char *)end, true);
    CfReLiteral *lit = &cache->lit;
    if (lit->end && end > p && end[-1] == 10) end--;
    size_t n = end-p;
    if (n < lit->len) return 0;
    if (lit->anchored)
        return (!lit->end || n == lit->len) && !memcmp(p, lit->text, lit->len);
    if (lit->end) return !memcmp(end-lit->len, lit->text, lit->len);
    return !lit->len || find_bytes(p, n, lit->text, lit->len) != 0;
}
static int search_pattern(Pattern *cache, V pattern, Str *s, int fold) {
    prepare_pattern(cache, pattern, fold, 0);
    return match_span(cache, s->ptr, s->ptr+s->len);
}
);

/* Position-sensitive searches use an anchored DFA. Keep the earliest
 * start for each live state, in start order, so a failed long prefix
 * never forces a rescan of the entire subject. */
static const char mpl_spans[] = MPL_C(
static int word_byte(unsigned char c) {
    return cf_re_ascii_letter(c) || (c >= '0' && c <= '9') || c == '_';
}
typedef struct {
    Pattern pattern;
    int alternatives;
} SpanPattern;
static int plain_choices(Str *pat) {
    int choices = 0;
    for (size_t i = 0; i < pat->len; i++) {
        unsigned char c = pat->ptr[i];
        if (c == '|') choices = 1;
        else if (!c || strchr("\\.^$*+?()[]{}", c)) return 0;
    }
    return choices;
}
static V match_position(SpanPattern *span, Str *s, V pattern, V from, V flags, V *stop) {
    Pattern *cache = &span->pattern;
    double offset = number(from);
    if (!(offset >= 0 && offset <= s->len)) return integer(-1);
    size_t i = (size_t)offset, n = s->len;
    double options = number(flags);
    if (!(options >= 0 && options <= 6) || options == 3 || options != (int)options)
        return integer(-1);
    int mode = (int)options;
    const char *p = s->ptr;
    Str *pat = bytes(pattern);
    if (!cache->pattern || cache->mode != mode || !equal((Str *)cache->pattern, pat)) {
        if (mode & MATCH_FIXED) {
            prepare_pattern(cache, pattern, MATCH_FIXED, 0);
        } else {
            if (pat->ptr == line_buf) pat = (Str *)copy_bytes(pat->ptr, pat->len);
            cache->literal = !(mode & MATCH_FOLD) && cf_re_literal(&cache->lit, pat->ptr, pat->len);
            if (!cache->literal) {
                span->alternatives = plain_choices(pat);
                if (!cache->d) cache->d = take(sizeof(CfReDfa));
                const char *err = cf_re_compile_plan(cache->d, pat->ptr, pat->len,
                    mode & MATCH_FOLD, CF_RE_BYTES | CF_RE_START | CF_RE_KEEP, 0);
                if (err) { fprintf(stderr, "invalid regex: %s\n", err); exit(2); }
                cf_re_expand(cache->d);
            }
            cache->pattern = (V)pat;
        }
        cache->mode = mode;
    }
    int word = mode & 4;
    if (cache->literal) {
        CfReLiteral *l = &cache->lit;
        if (!l->len || l->len > n-i) return integer(-1);
        if (l->end) i = n-l->len;
        while (i <= n-l->len) {
            if (l->anchored && i) break;
            if (l->anchored || l->end) {
                if (memcmp(p+i,l->text,l->len)) break;
            } else {
                const char *hit = find_probed(p+i,n-i,l->text,l->len,l->probe_a,l->probe_b);
                if (!hit) break;
                i = hit-p;
            }
            size_t end = i+l->len;
            if (!word || ((!i || !word_byte(p[i-1])) && (end == n || !word_byte(p[end])))) {
                *stop = integer(end);
                return integer(i);
            }
            i++;
        }
        return integer(-1);
    }
    CfReDfa *d = cache->d;
    int anchored = pat->len && pat->ptr[0] == '^';
    size_t starts[128], best = n;
    unsigned char states[128], used[128] = {0};
    unsigned active = 0;
    for (; i < n; i++) {
        if (!active && best != n) break;
        if (!active && d->first_byte && !anchored) {
            const char *hit = memchr(p+i,d->first_byte,n-i);
            if (!hit) break;
            i = hit-p;
        }
        if (best == n && (!anchored || !i) && (!word || !i || !word_byte(p[i-1]))) {
            starts[active] = i;
            states[active++] = d->initial & 127;
        }
        unsigned live = 0;
        for (unsigned j = 0; j < active; j++) {
            unsigned next = d->next[(states[j]<<8) + (unsigned char)p[i]];
            if (!next || starts[j] > best) continue;
            if (next >= 128 && (!d->end || i+1 == n) && (!word || i+1 == n || !word_byte(p[i+1]))) {
                best = starts[j];
                *stop = integer(i+1);
            }
            next &= 127;
            if (!next || used[next]) continue;
            used[next] = 1;
            starts[live] = starts[j];
            states[live++] = next;
        }
        active = live;
        for (unsigned j = 0; j < live; j++) used[states[j]] = 0;
        if (!live && anchored) break;
    }
    if (best == n) return integer(-1);
    /* DFA states merge competing branches. For plain alternatives
     * only the earliest start needs a priority check, never the rest
     * of the input. Stop at the first qualifying literal. */
    if (span->alternatives) {
        size_t start = 0;
        for (size_t j = 0; j <= pat->len; j++) {
            if (j < pat->len && pat->ptr[j] != '|') continue;
            size_t len = j-start;
            const char *branch = pat->ptr + start;
            start = j+1;
            if (!len || len > n-best || (word && best+len < n && word_byte(p[best+len]))) continue;
            size_t k = 0;
            while (k < len) {
                unsigned char x = branch[k], y = p[best+k];
                if (x != y && (!(mode & MATCH_FOLD) || !cf_re_ascii_letter(x) || (x^y) != 32)) break;
                k++;
            }
            if (k == len) { *stop = integer(best+len); break; }
        }
    }
    return integer(best);
}
);

/* Only a newly opened, private descriptor can consume its binary probe.
 * Preserve the stream test's behavior on pipes, where pread cannot probe.
 * For small files, EOF during the probe also completes the first block. */
static const char mpl_fd_reader[] =
    "#include <fcntl.h>\n#include <unistd.h>\n"
    MPL_C(
static int read_block(int fd, char *buf, size_t cap, size_t *used, int probe) {
    V got;
    do {
        got = read(fd, buf+*used, cap-*used);
        if (got < 0 && MPL_INTERRUPTED) continue;
        if (got <= 0) break;
        *used += got;
        if (!probe || *used >= 8192) break;
    } while (*used < cap);
    if (probe && memchr(buf, 0, *used < 8192 ? *used : 8192) && lseek(fd, 0, SEEK_CUR) >= 0)
        return -1;
    return got > 0;
}
);

/* Only retained records need storage beyond the current input block. */
static const char mpl_collect_lines[] = MPL_C(
static void save_line(void *array, const char *p, size_t n) {
    push(array, copy_bytes(p, n));
}
);

/* Each worker has one predecessor and one successor. A numbering turn
 * moves on after counting LF, independently of the slower output turn.
 * Only the worker that owns a turn can send it on around the ring. */
static const char mpl_range_turns[] =
    "#include <pthread.h>\n#define MPL_RANGE_OUTPUT 1\n"
    MPL_C(
enum { RANGE_NUMBER, RANGE_PRINT };
/* A turn subtracts two, an empty range adds two. Negative means
 * ready. Bit zero registers a sleeping consumer independently of
 * any earlier empty ranges. Even a maximum-size file has fewer
 * than 2^48 ranges at the minimum width. */
enum { TURN_EMPTY = 0, TURN_WAITING = 1, TURN_SKIP = 2, TURN_READY = -2 };
typedef struct RangeTurn {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct RangeTurn *next;
    int64_t ready[2];
    uint64_t base;
} RangeTurn;
/* Each token has one producer and one consumer. A token cannot
 * return until this worker passes it on. Publish the base with the
 * number token and only enter pthreads when a waiter registers. */
static uint64_t await_turn(RangeTurn *t, int kind) {
    int64_t *slot = &t->ready[kind];
    /* Short gaps can close before a condition wait even starts. */
    for (unsigned i = 0; i < 2048; i++)
        if (__atomic_load_n(slot, 0) < 0) break;
    if (__atomic_load_n(slot, 2) >= 0 &&
        __atomic_fetch_or(slot, TURN_WAITING, 2) >= 0) {
        pthread_mutex_lock(&t->lock);
        while (__atomic_load_n(slot, 2) >= 0)
            if (pthread_cond_wait(&t->changed, &t->lock)) exit(2);
        pthread_mutex_unlock(&t->lock);
    }
    __atomic_store_n(slot, TURN_EMPTY, 0);
    return kind == RANGE_NUMBER ? t->base : 0;
}
static void pass_turn(RangeTurn *t, int kind, uint64_t base) {
    int64_t prev;
    if (kind == RANGE_NUMBER) t->next->base = base;
    /* A worker can already be waiting to print a later range.
     * Bypass its empty ranges without waking it prematurely. */
    do {
        t = t->next;
        prev = __atomic_fetch_sub(&t->ready[kind], TURN_SKIP, 3);
    } while (prev >= TURN_SKIP);
    if (prev == TURN_WAITING) {
        pthread_mutex_lock(&t->lock);
        pthread_cond_signal(&t->changed);
        pthread_mutex_unlock(&t->lock);
    }
}
);

/* A private push/join sequence never exposes individual elements. Keep
 * the growing page outside the arena until its address is stable, then
 * let a joining thread take ownership like any other large string. */
static const char mpl_format_lines[] = MPL_C(
typedef struct {
    Page *page;
    char *data;
    size_t len, cap;
    Str *prefix;
    LineNumber *number;
    int printing;
    V sink;
    size_t limit;
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    RangeTurn *turn;
) "#endif\n" MPL_C(
} LineBuffer;
/* A print loop never exposes its result. Reuse one block across files and
 * bypass it entirely for an oversized record already in the input buffer. */
static MPL_TLS char *print_block;
static void print_bytes(const char *p, size_t n) {
    if (n && fwrite(p, 1, n, stdout) != n) exit(1);
}
static void flush_lines(LineBuffer *b) {
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    /* Also take the turn for an oversized first record or an empty range. */
    if (b->turn) {
        await_turn(b->turn, RANGE_PRINT);
        b->turn = 0;
    }
) "#endif\n" MPL_C(
    if (!b->len) return;
) "#ifdef MPL_QUEUES\n" MPL_C(
    if (b->limit) {
        Str s = {b->data, b->len};
        V v = (V)&s;
        enqueue(b->sink, &v, 1);
    } else
) "#endif\n" MPL_C(
    print_bytes(b->data, b->len);
    b->len = 0;
}
static void format_line(void *state, const char *p, size_t n) {
    LineBuffer *b = state;
    Str *prefix = b->prefix;
    char digits[24];
    size_t width = 0;
    if (b->number) {
        LineNumber *line = b->number;
        line->value += count_lf(line->cursor, p)+1;
        line->cursor = p+n;
        uint64_t value = line->value;
        digits[sizeof(digits)-1] = ':';
        width = 1;
        const char *pairs =
            "00010203040506070809101112131415161718192021222324"
            "25262728293031323334353637383940414243444546474849"
            "50515253545556575859606162636465666768697071727374"
            "75767778798081828384858687888990919293949596979899";
        while (value >= 100) {
            uint64_t next = value / 100;
            width += 2;
            memcpy(digits+sizeof(digits)-width, pairs+2*(value-next*100), 2);
            value = next;
        }
        if (value >= 10) {
            width += 2;
            memcpy(digits+sizeof(digits)-width, pairs+2*value, 2);
        } else digits[sizeof(digits)-++width] = '0'+value;
    }
    size_t header = sizeof(Page) + sizeof(Str);
    size_t plen = prefix->len;
    size_t max = (size_t)-1 - header - width;
    if (b->len > max || plen >= max-b->len || n > max-b->len-plen-1) exit(1);
    int newline = !n || p[n-1] != 10;
    size_t need = b->len+plen+n+width+newline;
) "#ifdef MPL_QUEUES\n" MPL_C(
    Item *message = 0;
    if (b->limit && need >= b->limit) {
        /* Write the crossing record straight into its final message. Only
         * earlier records need to be copied out of the reusable block. */
        if (need > (size_t)-1-sizeof(Item)) exit(1);
        message = malloc(sizeof(Item)+need);
        if (!message) exit(1);
        message->next = 0;
        message->value = (V)&message->str;
        message->str.ptr = (char *)(message+1);
        message->str.len = need;
        if (b->len) memcpy(message+1, b->data, b->len);
        b->data = (char *)(message+1);
    } else
) "#endif\n" MPL_C(
    if (need > b->cap && (b->printing || b->limit)) {
        need -= b->len;
        flush_lines(b);
        if (!b->cap) {
            if (!print_block) print_block = take(65536);
            b->data = print_block;
            b->cap = 65536;
        }
        if (need > b->cap) {
            print_bytes(prefix->ptr, prefix->len);
            print_bytes(digits+sizeof(digits)-width, width);
            print_bytes(p, n);
            if (newline) print_bytes("\n", 1);
            return;
        }
    } else if (need > b->cap) {
        /* Stay small for sparse matches. Grow through a read block and
         * then a MiB before doubling. Include headers in the size class. */
        size_t size = b->cap ? b->cap + header : 4096;
        while (size < need + header) {
            if (size < 1048576) size *= 16;
            else size = size > ((size_t)-1)/2 ? need + header : size*2;
        }
        b->page = realloc(b->page, size);
        if (!b->page) exit(1);
        b->cap = size - header;
        b->data = (char *)(b->page+1)+sizeof(Str);
    }
    char *dest = b->data+b->len;
    /* Fixed head and tail copies can overlap within the destination.
     * Both loads stay inside the source, including for short digits. */
    if (plen >= 16 && plen <= 32) {
        memcpy(dest, prefix->ptr, 16);
        memcpy(dest+plen-16, prefix->ptr+plen-16, 16);
    } else memcpy(dest, prefix->ptr, plen);
    dest += plen;
    if (width) {
        if (width <= 4) {
            memcpy(dest, digits+sizeof(digits)-width, 2);
            memcpy(dest+width-2, digits+sizeof(digits)-2, 2);
        } else if (width <= 8) {
            memcpy(dest, digits+sizeof(digits)-width, 4);
            memcpy(dest+width-4, digits+sizeof(digits)-4, 4);
        } else memcpy(dest, digits+sizeof(digits)-width, width);
        dest += width;
    }
    memcpy(dest, p, n);
    if (newline) dest[n] = 10;
    b->len = need;
) "#ifdef MPL_QUEUES\n" MPL_C(
    if (message) {
        queue_send(queue_ref(b->sink), message, message, 1, 0);
        b->data = print_block;
        b->len = 0;
    }
) "#endif\n" MPL_C(
}
static V finish_buffer(LineBuffer *b) {
    if (!b->page) return view("", 0);
    b->page->prev = pages;
    pages = b->page;
    Str *s = (Str *)(pages+1);
    s->ptr = (char *)(s+1);
    s->len = b->len;
    return (V)s;
}
);

/* One callback per block keeps the pattern-specific matcher inside the
 * record loop. An empty stream never needs a runtime pattern compiled. */
static const char mpl_count_lines[] = MPL_C(
typedef struct { const char *cursor; uint64_t value; } LineNumber;
typedef struct { void *array; void (*save)(void *,const char *,size_t); LineNumber *number; } Collector;
/* Mask before adding so carries cannot cross lanes, even for adjacent
 * LF and VT bytes. Each matching byte contributes just its high bit. */
static uint64_t lf_mask(const char *p) {
    uint64_t x, low = 0x7f7f7f7f7f7f7f7fULL;
    memcpy(&x, p, 8);
    x ^= 0x0a0a0a0a0a0a0a0aULL;
    return ~(((x & low) + low) | x | low);
}
/* Count separators skipped by a block search. */
static size_t count_lf(const char *p, const char *end) {
    size_t count = 0;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    while (end-p >= 64) {
        count += __builtin_cf_count_byte64(p, 10);
        p += 64;
    }
    while (end-p >= 16) {
        count += __builtin_cf_count_byte16(p, 10);
        p += 16;
    }
) "#endif\n" MPL_C(
    while (end-p >= 8) {
        count += __builtin_popcountll(lf_mask(p));
        p += 8;
    }
    while (p < end) count += *p++ == 10;
    return count;
}
/* Return the byte after the last LF in [base,p). The usual subtract-one
 * zero test can mark a higher lane after a borrow, so use an exact mask
 * when searching backwards. Never load across the start of the block. */
static const char *line_start(const char *base, const char *p) {
    if (MPL_WORD_SEARCH) {
        while (p-base >= 8) {
            uint64_t mask = lf_mask(p-8);
            if (mask) return p-(__builtin_clzll(mask) >> 3);
            p -= 8;
        }
    }
    while (p > base && p[-1] != 10) p--;
    return p;
}
/* These matchers cannot consume LF. Find the start only on a hit that
 * needs to be copied, then resume at the next record in either mode. */
static const char *finish_match(Collector *out, const char *base, const char *p, const char *end) {
    const char *nl = memchr(p, 10, end-p);
    const char *next = nl ? nl+1 : end;
    if (out) {
        p = line_start(base, p);
        out->save(out->array, p, next-p);
    }
    return next;
}
/* Each block begins at a line boundary. Search for LF next to the
 * literal's first or last byte and verify only those candidates. Handle
 * the first prefix and the final unterminated suffix separately. */
static V count_anchored(const char *p, const char *end, const char *text, size_t len,
                        int start, int stop, Collector *out) {
    const char *base = p;
    V hits = 0;
    char pair[2];
    if (start) {
        pair[0] = 10;
        pair[1] = text[0];
        while ((size_t)(end-p) >= len) {
            if ((!stop || p+len == end || p[len] == 10) && !memcmp(p, text, len)) {
                hits++;
                if (out) {
                    const char *nl = memchr(p+len, 10, end-p-len);
                    out->save(out->array, p, nl ? nl+1-p : end-p);
                    if (!nl) break;
                    p = nl;
                }
            }
            const char *hit = find_bytes(p, end-p, pair, 2);
            if (!hit) break;
            p = hit+1;
        }
    } else {
        pair[0] = text[len-1];
        pair[1] = 10;
        while (p < end) {
            const char *hit = find_bytes(p, end-p, pair, 2);
            const char *last = hit ? hit+1 : end;
            if ((size_t)(last-p) >= len && !memcmp(last-len, text, len)) {
                hits++;
                if (out) finish_match(out, base, last, end);
            }
            if (!hit) break;
            p = last+1;
        }
    }
    return hits;
}
/* Sparse separators are cheaper to find with memchr. Bound the
 * sample by both bytes and occurrences, once per input block. */
static int dense_separator(const char *p, const char *end, unsigned char key, size_t sample) {
    if ((size_t)(end-p) < sample) return 0;
    end = p+sample;
    for (int i = 0; i < 16; i++) {
        const char *hit = memchr(p, key, end-p);
        if (!hit) return 0;
        p = hit+1;
    }
    return 1;
}
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
/* Each selected bit is the LF of one matching record. Look back
 * outside the window only for its first record. */
static void save_selected(Collector *out, const char *base, const char *p, uint64_t lf, uint64_t selected) {
    for (; selected; selected &= selected-1) {
        uint64_t bit = selected & -selected;
        uint64_t earlier = lf & (bit-1);
        const char *start = earlier ? p+(64-__builtin_clzll(earlier)) : line_start(base, p);
        const char *next = p+__builtin_ctzll(bit)+1;
        out->save(out->array, start, next-start);
    }
}
enum { CLASS_FIRST = 1, CLASS_LAST = 2, CLASS_WHOLE = 4, CLASS_EMPTY = 8 };
/* Add matches to a bit vector with zeroes at record separators.
 * A match starts a carry, more matches keep it set, and the next
 * LF captures and clears it. Bit 63 carries into the next window. */
static V count_class(const char *p, const char *end, unsigned low, unsigned span,
                     const unsigned char *table, unsigned edges, int invert, Collector *out) {
    const char *base = p;
    /* A whole-line repetition searches for a disqualifying byte.
     * Its empty-line rule depends on whether zero repeats are legal. */
    unsigned whole = !!(edges & CLASS_WHOLE), empty = !!(edges & CLASS_EMPTY);
    uint64_t reject = -(uint64_t)whole, flip = -(uint64_t)(invert ^ whole);
    uint64_t adjust_empty = -(uint64_t)(whole ^ empty);
    uint64_t any_left = -(uint64_t)!(edges & CLASS_FIRST);
    uint64_t any_right = -(uint64_t)!(edges & CLASS_LAST);
    uint64_t valid = 0x7fffffffffffffffULL, pending = 0, first = 1;
    V hits = 0;
    while (end-p >= 64) {
        uint64_t lf;
        uint64_t match = table ? __builtin_cf_set_mask64(p, table, &lf)
                               : __builtin_cf_range_mask64(p, low, span, &lf);
        /* Lane 63 supplies lookahead for a trailing $, while the
         * preceding window supplies the first lane's left context. */
        uint64_t starts = (lf << 1) | first;
        match = (match ^ reject) & (starts | any_left) & ((lf >> 1) | any_right);
        lf &= valid;
        first = lf >> 62;
        uint64_t data = valid ^ lf;
        uint64_t sum = data + (match & data) + pending;
        uint64_t selected = (sum ^ flip ^ (starts & adjust_empty)) & lf;
        hits += __builtin_popcountll(selected);
        if (out && selected) save_selected(out, base, p, lf, selected);
        pending = sum >> 63;
        p += 63;
    }
    /* The window always leaves at least one byte to close any
     * pending record, even when the file has no final LF. */
    while (p < end) {
        unsigned c = (unsigned char)*p++;
        if (c != 10) {
            unsigned member = table ? !!(table[c & 15] & table[16+(c >> 4)]) : c-low <= span;
            if (member != whole && (first || any_left) && (any_right || p == end || *p == 10))
                pending = 1;
            first = 0;
            if (p < end) continue;
        }
        if ((first ? empty : pending ^ whole) != (uint64_t)invert) {
            hits++;
            if (out) {
                const char *start = line_start(base, p-1);
                out->save(out->array, start, p-start);
            }
        }
        pending = 0;
        first = 1;
    }
    return hits;
}
) "#endif\n" MPL_C(
static V count_literal(const char *p, const char *end, const char *text, size_t len,
                       unsigned left, unsigned right, Collector *out) {
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
    if (len == 1 && dense_separator(p, end, (unsigned char)*text, 4096))
        return count_class(p, end, (unsigned char)*text, 0, 0, 0, 0, out);
) "#endif\n" MPL_C(
    const char *base = p;
    V hits = 0;
    while (p < end) {
        const char *hit = find_probed(p, end-p, text, len, left, right);
        if (!hit) break;
        hits++;
        p = finish_match(out, base, hit+len, end);
    }
    return hits;
}
static void add_hits(V *counter, V hits) {
    if (!counter) return;
    if (hits && (*counter & 1) && hits <= 1073741823 &&
        (*counter >> 1) <= 1073741823 - hits) *counter = integer((*counter >> 1) + hits);
    else while (hits > 0) { change(counter, 1, 0); hits--; }
}
static void reserve_lines(void) {
    if (line_cap < 65536) {
        line_cap = 65536;
        line_buf = realloc(line_buf, line_cap);
        if (!line_buf) exit(1);
    }
}
static int count_lines_buffered(size_t initial, FILE *fp, int fd, int probe,
                                V (*scan)(void *,const char *,const char *,int,Collector *),
                                void *ctx, int invert, V *counter, Collector *out) {
    size_t cap = line_cap, used = initial;
    char *buf = line_buf;
    V hits = 0;
    for (;;) {
        int more;
) "#ifdef MPL_INTERRUPTED\n" MPL_C(
        if (initial) {
            more = 1;
            initial = 0;
        } else if (!fp) {
            more = read_block(fd, buf, cap, &used, probe);
            if (more < 0) return 1;
            probe = 0;
        } else
) "#endif\n" MPL_C(
        {
            size_t got = fread(buf+used, 1, cap-used, fp);
            used += got;
            more = got != 0;
        }
        if (!used) break;
        char *end = buf + used;
        if (more && end[-1] != 10) end = (char *)line_start(buf, end);
        if (end > buf) {
            LineNumber *line = out ? out->number : 0;
            if (line) line->cursor = buf;
            hits += scan(ctx, buf, end, invert, out);
            if (line && line->cursor < end)
                line->value += count_lf(line->cursor, end) + (end[-1] != 10);
        }
        if (!more) break;
        used -= end-buf;
        if (used && end != buf) memmove(buf, end, used);
        if (used == cap) {
            if (cap > ((size_t)-1)/2) exit(1);
            cap *= 2;
            char *next = realloc(buf, cap);
            if (!next) exit(1);
            line_cap = cap;
            line_buf = next;
            buf = next;
        }
    }
    add_hits(counter, hits);
    return 0;
}
static int count_lines(FILE *fp, int fd, int probe, V (*scan)(void *,const char *,const char *,int,Collector *),
                       void *ctx, int invert, V *counter, Collector *out) {
    reserve_lines();
    return count_lines_buffered(0, fp, fd, probe, scan, ctx, invert, counter, out);
}
);

/* Retain the final LF for both Perl anchors and explicit LF. */
#define MPL_COUNT_RECORDS(test) MPL_C( \
    V hits = 0; \
    while (p < end) { \
        const char *nl = memchr(p, 10, end-p); \
        const char *next = nl ? nl+1 : end; \
        int hit; \
    ) test MPL_C( \
        if (hit != invert) { \
            hits++; \
            if (out) out->save(out->array, p, next-p); \
        } \
        p = next; \
    } \
    return hits; \
})

static const char mpl_count_constant[] = MPL_COUNT_RECORDS("hit=span%u(p,next);");

static const char mpl_count_pattern[] = MPL_C(
typedef struct { Pattern re; CfReShift shift; int fold; } CountPattern;
static int same_pattern(CountPattern *plan, V pattern, int fold) {
    if (!plan || !plan->re.pattern || plan->fold != fold || !pattern || (pattern & 3)) return 0;
    return plan->re.pattern == pattern || equal((Str *)plan->re.pattern, (Str *)pattern);
}
typedef struct {
    CountPattern *cache;
    V pattern;
    int fold, ready;
} Query;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
/* Keep the two streams and four probe bytes invariant across the
 * loop. On a miss return the start of the untested scalar tail. */
static size_t probe_either(const char *p, const char *q, size_t n,
                           unsigned a, unsigned b, unsigned c, unsigned d) {
    size_t off = 0;
    while (n-off >= 64) {
        unsigned i = __builtin_cf_first_pair64(p+off, q+off, a, b, c, d);
        if (i < 64) return off+i;
        off += 64;
    }
    while (n-off >= 16) {
        unsigned i = __builtin_cf_first_pair16(p+off, q+off, a, b, c, d);
        if (i < 16) return off+i;
        off += 16;
    }
    return off;
}
/* Both probes are relative to the beginning of each candidate.
 * The last partial vector goes to the ordinary matcher unchanged. */
static const char *skip_pairs(const char *p, const char *end, size_t left, size_t off,
                              const unsigned char *a, const unsigned char *b, unsigned branches) {
    if (branches == 1) {
        if ((size_t)(end-p) <= off) return p;
        size_t span = end-p-off;
        size_t i = probe_pair(p+left, p+off, span, a[0], b[0]);
        return p+(i == span ? span & ~(size_t)15 : i);
    }
    unsigned a0 = a[0], b0 = b[0], a1 = a[1], b1 = b[1];
    if (branches == 2) {
        if ((size_t)(end-p) <= off) return p;
        return p+probe_either(p+left, p+off, end-p-off, a0, b0, a1, b1);
    }
    unsigned a2 = a[2], b2 = b[2];
    if (branches == 3) {
        while ((size_t)(end-p) >= 64+off) {
            unsigned i = __builtin_cf_first_pair64(p+left, p+off, a0, b0, a1, b1, a2, b2);
            if (i < 64) return p+i;
            p += 64;
        }
        while ((size_t)(end-p) >= 16+off) {
            unsigned i = __builtin_cf_first_pair16(p+left, p+off, a0, b0, a1, b1, a2, b2);
            if (i < 16) return p+i;
            p += 16;
        }
    } else {
        unsigned a3 = a[3], b3 = b[3];
        while ((size_t)(end-p) >= 64+off) {
            unsigned i = __builtin_cf_first_pair64(p+left, p+off, a0, b0, a1, b1, a2, b2, a3, b3);
            if (i < 64) return p+i;
            p += 64;
        }
        while ((size_t)(end-p) >= 16+off) {
            unsigned i = __builtin_cf_first_pair16(p+left, p+off, a0, b0, a1, b1, a2, b2, a3, b3);
            if (i < 16) return p+i;
            p += 16;
        }
    }
    return p;
}
static const char *skip_prefixes(CfReShift *plan, const char *p, const char *end) {
    return skip_pairs(p, end, plan->offset, plan->offset+plan->distance,
                      plan->head, plan->tail, plan->branches);
}
/* Sample each block independently. Never mutate the shared plan. Stop
 * sampling a filter as soon as it cannot beat the current best. */
static const CfReFilter *choose_filter(const CfReShift *plan, const char *p, const char *end) {
    if (end-p < 8192) return 0;
    const char *limit = p+4096;
    unsigned best = 12;
    if (plan->key_len >= 2) {
        const char *s = p;
        for (unsigned n = 0; n < best; n++) {
            s = find_probed(s, limit-s, (const char *)plan->key, plan->key_len,
                            plan->probe_a, plan->probe_b);
            if (!s) return 0;
            s += plan->key_len;
        }
    }
    const CfReFilter *pick = 0;
    for (unsigned i = 0; i < plan->filter_count && best; i++) {
        const CfReFilter *f = &plan->filters[i];
        const char *s = p;
        unsigned n = 0;
        while (n < best && limit-s >= 18) {
            s = skip_pairs(s, limit, 0, f->distance, f->head, f->tail, f->count);
            if (limit-s < 18) break;
            n++;
            s++;
        }
        if (n < best) { best = n; pick = f; }
    }
    return pick;
}
/* A prefix plan is unanchored and nonempty. As soon as the expanded
 * DFA returns to its start state no partial match survives, so resume
 * the vector filter even in the middle of a long record. */
static V count_prefixes(CfReDfa *d, CfReShift *plan, const char *p, const char *end, Collector *out) {
    const char *base = p;
    V hits = 0;
    while (p < end) {
        p = skip_prefixes(plan, p, end);
        if (MPL_WORD_SEARCH && plan->words && !d->end && end-p >= 9) {
            unsigned id = plan->word_id[(unsigned char)p[plan->selector]];
            unsigned len = plan->word_len[id];
            uint64_t word;
            memcpy(&word, p, 8);
            if ((word & plan->word_mask[id]) == plan->word[id] &&
                (plan->last[(unsigned char)p[len]] & (1u << id))) {
                hits++;
                p = finish_match(out, base, p+len, end);
            } else p++;
            continue;
        }
        unsigned state = d->initial;
        do {
            unsigned c = (unsigned char)*p++;
            state = d->next[((state & 127) << 8) + c];
            if (state >= 128 && (!d->end || c == 10 || p == end || *p == 10)) {
                hits++;
                p = finish_match(out, base, p-1, end);
                break;
            }
            if (c == 10) break;
        } while (p < end && state != d->initial);
    }
    return hits;
}
) "#endif\n" MPL_C(
static V count_shift(const char *p, const char *end, const uint32_t *mask,
                     uint32_t starts, uint32_t ends, Collector *out) {
    const char *base = p;
    V hits = 0;
    uint32_t state = 0;
    while (p < end) {
        state = ((state << 1) | starts) & mask[(unsigned char)*p++];
        if (state & ends) {
            hits++;
            p = finish_match(out, base, p, end);
            state = 0;
        }
    }
    return hits;
}
/* The second load starts one byte later. Both must fit in the block. */
static const char *find_pair(CfReShift *plan, const char *p, const char *end) {
    uint64_t a = plan->first[0], b = plan->second[0];
    uint64_t c = plan->first[1], d = plan->second[1];
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    /* Test the choice together with a byte of the required literal.
     * For a prefix this is its first byte, so the returned position
     * is a possible match start, including the untested tail. */
    if (plan->pairs && (plan->pair_offset || plan->pair_tail) && !plan->line_pairs) {
        size_t right = plan->pair_offset+1;
        unsigned first = plan->pair_byte;
        size_t span = right + (plan->pair_tail ? 2 : 0);
        while ((size_t)(end-p) > span) {
            size_t n = end-p-span;
            size_t off = probe_either(p, p+right, n, first, b, first, d);
            p += off;
            if (!plan->pair_tail || n-off < 16) return p;
            if ((plan->last[(unsigned char)p[right+1]] & 1) &&
                (plan->last[(unsigned char)p[right+2]] & 2)) return p;
            p++;
        }
        return 0;
    }
    if (end-p >= 17) {
        size_t n = end-p-1;
        size_t off = probe_either(p, p+1, n, a, b, c, d);
        if (off < (n & ~(size_t)15)) return p+off;
        p += off;
    }
) "#else\n" MPL_C(
    uint64_t ones = 0x0101010101010101ULL;
    while (end-p >= 9) {
        uint64_t x, y;
        memcpy(&x, p, 8);
        memcpy(&y, p+1, 8);
        uint64_t u = ((x^a) | (y^b));
        uint64_t v = ((x^c) | (y^d));
        uint64_t hits = (((u-ones) & ~u) | ((v-ones) & ~v)) & 0x8080808080808080ULL;
        if (hits) return p+(__builtin_ctzll(hits)>>3);
        p += 8;
    }
) "#endif\n" MPL_C(
    while (end-p >= 2) {
        unsigned x = (unsigned char)p[0], y = (unsigned char)p[1];
        if (!(((x^a) | (y^b)) & 255) || !(((x^c) | (y^d)) & 255)) return p;
        p++;
    }
    return 0;
}
static V count_suffix(CfReDfa *d, CfReShift *plan, const char *p, const char *end, int invert, Collector *out) {
) MPL_COUNT_RECORDS("hit=cf_re_test_record(d,plan,(const unsigned char *)p,(const unsigned char *)next);") MPL_C(
static V count_records(Pattern *cache, const char *p, const char *end, int invert, Collector *out) {
) MPL_COUNT_RECORDS("hit=match_span(cache,p,next);") MPL_C(
/* The first record has no preceding LF. Later probes include the LF
 * that terminated the previous candidate, so adjacent hits survive. */
static V count_line_pairs(CfReDfa *d, CfReShift *plan, const char *p, const char *end, Collector *out) {
    V hits = 0;
    const char *base = p;
    unsigned candidates = 0;
    while (p < end) {
        const char *nl = memchr(p, 10, end-p);
        const char *next = nl ? nl+1 : end;
        if (cf_re_test_record(d, plan, (const unsigned char *)p, (const unsigned char *)next)) {
            hits++;
            if (out) out->save(out->array, p, next-p);
        }
        if (!nl) break;
        if (++candidates == 8 && next-base < 1024)
            return hits+count_suffix(d, plan, next, end, 0, out);
        const char *pair = find_pair(plan, nl, end);
        if (!pair) break;
        p = pair+1;
    }
    return hits;
}
/* A failed flank only rules out this occurrence. Keep overlapping
 * keys and later matches on the same line in play. */
static V count_flanked(CfReShift *plan, const char *p, const char *end, Collector *out) {
    const char *base = p;
    size_t len = plan->key_len;
    size_t left = plan->flanks & 1, right = plan->flanks >> 1;
    size_t overlap = left+right;
    /* A missing flank accepts every lane, including the boundary. */
    uint64_t ignore_left = left-1, ignore_right = right-1;
    V hits = 0;
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
    if (plan->high) {
        unsigned key = plan->key[0], low = plan->low, span = plan->high-low;
        /* Sparse hits need only the first matching lane. Switch to
         * counting all selected records once skipping to LF gets costly. */
        unsigned step = 64-overlap;
        while (end-p >= 64) {
            uint64_t mask = __builtin_cf_flanked_mask64(p, key, low, span, ignore_left, ignore_right);
            if (!mask) { p += step; continue; }
            hits++;
            p = finish_match(out, base, p+__builtin_ctzll(mask)+1+right, end);
            if (hits == 8 && p-base < 4096) break;
        }
        /* Only the center lanes own LF bits. Context lanes are
         * tested as centers in the neighboring window. */
        uint64_t valid = (1ULL << step)-1, pending = 0;
        while (end-p >= 64) {
            uint64_t lf;
            uint64_t mask = __builtin_cf_flanked_mask64(p, key, low, span, ignore_left, ignore_right, &lf);
            lf = (lf >> left) & valid;
            uint64_t sum = (valid ^ lf) + (mask >> left) + pending;
            hits += __builtin_popcountll(sum & lf);
            if (out && (sum & lf)) save_selected(out, base, p+left, lf, sum & lf);
            pending = sum >> step;
            p += step;
        }
        if (pending) {
            hits++;
            p = finish_match(out, base, p+left, end);
        }
    }
) "#else\n" MPL_C(
    if (MPL_WORD_SEARCH && plan->high && dense_separator(p, end, plan->key[0], 1536)) {
        uint64_t ones = 0x0101010101010101ULL;
        uint64_t low = 0x7f7f7f7f7f7f7f7fULL;
        uint64_t lower = ones * (128-plan->low), upper = ones * (127-plan->high);
        uint64_t key = ones * plan->key[0];
        while (end-p >= 8) {
            uint64_t x;
            memcpy(&x, p, 8);
            /* Mask before adding so no carry can cross byte lanes.
             * Outside bytes supply context for the tested centers. */
            uint64_t a = x & low, z = x ^ key;
            uint64_t in = (a+lower) & ~(a+upper) & ~x;
            uint64_t eq = ~(((z & low) + low) | z | low);
            uint64_t mask = ((in << 8) | ignore_left) & eq & ((in >> 8) | ignore_right);
            if (mask) {
                hits++;
                p = finish_match(out, base, p+(__builtin_ctzll(mask) >> 3)+1+right, end);
            } else p += 8-overlap;
        }
    }
) "#endif\n" MPL_C(
    while ((size_t)(end-p) >= len+overlap) {
        const char *hit = len == 1 ? memchr(p+left, plan->key[0], end-p-overlap) :
            find_probed(p+left, end-p-overlap, (const char *)plan->key, len, plan->probe_a, plan->probe_b);
        if (!hit) break;
        if ((!left || (plan->last[(unsigned char)hit[-1]] & 1)) &&
            (!right || (plan->last[(unsigned char)hit[len]] & 2))) {
            hits++;
            p = finish_match(out, base, hit+len+right, end);
        } else p = hit+(1-left);
    }
    return hits;
}
/* Only complete records enter this matcher. The gap cannot cross LF.
 * Resume the DFA after the first literal, retaining overlapping retries. */
static int match_gap(CfReDfa *d, CfReShift *plan, const char *p, const char *end, unsigned state) {
    while (p < end && state && state < 128) {
        if (plan->loop[state]) {
            p = find_probed(p, end-p, (const char *)plan->gap_key, plan->gap_len,
                            plan->gap_a, plan->gap_b);
            if (!p) return 0;
            state = plan->gap_after;
            p += plan->gap_len;
        } else state = d->next[(state << 8) + (unsigned char)*p++];
    }
    return state >= 128;
}
/* Start after a fully verified prefix. No atom consumes LF, so a
 * mismatch that resets the DFA also permits another vector probe.
 * A miss needs neither a delimiter search nor a backwards walk. */
static V count_verified(CfReDfa *d, CfReShift *plan, const char *p, const char *end, Collector *out) {
    const char *base = p;
    size_t len = plan->key_len;
    V hits = 0;
    while ((size_t)(end-p) >= len) {
        p = find_probed(p, end-p, (const char *)plan->key, len, plan->probe_a, plan->probe_b);
        if (!p) break;
        p += len;
        unsigned state = plan->key_after;
        while (state > 1 && state < 128 && p < end)
            state = d->next[(state << 8) + (unsigned char)*p++];
        if (state >= 128) {
            hits++;
            p = finish_match(out, base, p, end);
        }
    }
    return hits;
}
/* A leading class can reject a key, while a live wildcard can skip
 * straight to its suffix. Keep these tests out of plain prefix scans. */
static V count_extended(CfReDfa *d, CfReShift *plan, const char *p, const char *end, Collector *out) {
    const char *base = p;
    size_t len = plan->key_len;
    V hits = 0;
    unsigned lead = plan->key_back != 0;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    /* The key occupies at most eight bytes. Hoist its mask and
     * both lane probes out of the scan, including across hits. */
    unsigned left = plan->probe_a, right = plan->probe_b;
    unsigned a = plan->key[left], b = plan->key[right];
    uint64_t word = 0, mask = UINT64_MAX >> (8*(8-len));
    memcpy(&word, plan->key, len);
) "#endif\n" MPL_C(
    while ((size_t)(end-p) >= len+lead) {
        p += lead;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
        if (MPL_WORD_SEARCH && end-p >= 23) {
            /* All 16 lanes must permit a full word load. On a
             * miss retain the last incomplete vector for memmem. */
            size_t span = end-p-7;
            size_t i = probe_pair(p+left, p+right, span, a, b);
            if (i < span) {
                uint64_t value;
                p += i;
                memcpy(&value, p, 8);
                if ((value & mask) != word) {
                    p += 1-lead;
                    continue;
                }
            } else {
                p += span & ~(size_t)15;
                p = memmem(p, end-p, plan->key, len);
            }
        } else
) "#endif\n" MPL_C(
        p = find_probed(p, end-p, (const char *)plan->key, len, plan->probe_a, plan->probe_b);
        if (!p) break;
        /* A rejected class leaves p on the key, so the next search
         * advances just one byte and preserves overlapping keys. */
        if (lead && d->next[256+(unsigned char)p[-1]] == 1) continue;
        p += len;
        unsigned state = plan->key_after;
        if (plan->gap_len) {
            /* Reject failed continuations before searching for LF. Only
             * a live wildcard loop needs the rest of the record. */
            while (state > 1 && state < 128 && p < end && !plan->loop[state])
                state = d->next[(state << 8) + (unsigned char)*p++];
            if (state > 1 && state < 128 && p < end) {
                const char *nl = memchr(p, 10, end-p);
                const char *next = nl ? nl+1 : end;
                if (match_gap(d, plan, p, next, state)) {
                    hits++;
                    if (out) {
                        const char *start = line_start(base, p);
                        out->save(out->array, start, next-start);
                    }
                }
                p = next;
                continue;
            }
        } else {
            while (state > 1 && state < 128 && p < end)
                state = d->next[(state << 8) + (unsigned char)*p++];
        }
        if (state >= 128) {
            hits++;
            p = finish_match(out, base, p, end);
        }
    }
    return hits;
}
/* Search complete blocks for mandatory bytes, then verify the candidate
 * record with the full matcher. No key contains a record separator. */
static V count_candidates(Pattern *cache, CfReShift *plan, const char *p, const char *end,
                          Collector *out, const CfReFilter *filter) {
    V hits = 0;
    const char *base = p;
    unsigned candidates = 0;
    size_t len = plan->key_len;
    int prefix = filter ? filter->offset != 255 && !cache->d->anchored : plan->key_prefix;
    size_t off = filter && prefix ? filter->offset : 0;
    size_t back = filter ? 0 : plan->key_back;
) "#ifndef MPL_VECTOR_SEARCH\n" MPL_C(
    if (plan->pairs) prefix = back = 0;
) "#endif\n" MPL_C(
    while (p < end) {
        const char *hit =
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
            filter ? skip_pairs(p, end, off, off+filter->distance, filter->head, filter->tail, filter->count) :
) "#endif\n" MPL_C(
            MPL_WORD_SEARCH && plan->pairs ? find_pair(plan, p, end) :
            find_probed(p, end-p, (const char *)plan->key, len, plan->probe_a, plan->probe_b);
        if (!hit) break;
        const char *nl = memchr(hit, 10, end-hit);
        const char *next = nl ? nl+1 : end;
        /* An unanchored match of a minimal window around a required key
         * is already a match of the surrounding record. This avoids the
         * full DFA scan for patterns such as [a-z]+->[a-z]+. */
        if (!filter && plan->local && nl && hit > p && hit[-1] != 10 && (size_t)(nl-hit) > len) {
            unsigned char window[10];
            memcpy(window, hit-1, len+2);
            if (cf_re_test_span(cache->d, window, window+len+2, false)) {
                hits++;
                if (out) {
                    const char *ls = line_start(p, hit);
                    out->save(out->array, ls, next-ls);
                }
                p = next;
                if (++candidates == 128 && p-base < 128*64)
                    return hits+count_records(cache, p, end, 0, out);
                continue;
            }
        }
        /* No match can start before the first mandatory prefix.
         * Recover the full record only if it will be printed. */
        const char *start = hit;
        if (back) start = (size_t)(hit-p) < back ? p : hit-back;
        else if (!prefix) start = line_start(p, hit);
        if (plan->gap_len ? match_gap(cache->d, plan, start, next, cache->d->initial)
                          : cf_re_test_record(cache->d, plan, (const unsigned char *)start,
                                              (const unsigned char *)next)) {
            hits++;
            if (out) {
                const char *record = prefix || back ? line_start(p, hit) : start;
                out->save(out->array, record, next-record);
            }
        }
        p = next;
        /* Dense keys (for example a field present on every log line)
         * cost extra searches and backwards walks. Finish this block
         * directly if candidates are less than 64 bytes apart on average.
         * Sample enough hits that one compact cluster cannot trigger it. */
        if (!prefix && ++candidates == 128 && p-base < 128*64)
            return hits+count_records(cache, p, end, 0, out);
    }
    return hits;
}
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
static size_t probe_masked(const char *p, const char *q, size_t n,
                           unsigned a, unsigned b, unsigned x, unsigned y) {
    size_t off = 0;
    while (n-off >= 64) {
        unsigned i = __builtin_cf_masked_pair64(p+off, q+off, a, b, x, y);
        if (i < 64) return off+i;
        off += 64;
    }
    return off;
}
) "#endif\n" MPL_C(
/* A folded literal keeps the input untouched. Reject 64 candidate
 * starts at once, then verify short words with a single masked load.
 * The scalar tail also handles unaligned matches near the block end. */
static V count_folded(Pattern *cache, const char *p, const char *end, Collector *out) {
    CfReLiteral *lit = &cache->lit;
    const unsigned char *text = (const unsigned char *)lit->text;
    size_t len = lit->len;
    uint64_t mask = cache->mask, expected = cache->word;
    if ((size_t)(end-p) < len) return 0;
    const char *limit = end-len+1;
    const char *base = p;
    V hits = 0;
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    unsigned left = lit->probe_a, right = lit->probe_b;
    unsigned x = cache->mask_a, y = cache->mask_b;
    unsigned a = text[left] & x, b = text[right] & y;
) "#endif\n" MPL_C(
    while (p < limit) {
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
        p += probe_masked(p+left, p+right, limit-p, a, b, x, y);
        if (p == limit) break;
) "#endif\n" MPL_C(
        if (MPL_WORD_SEARCH && len <= 8 && end-p >= 8) {
            uint64_t word;
            memcpy(&word, p, 8);
            if ((word & mask) != expected) { p++; continue; }
        } else {
            size_t i = 0;
            while (i < len) {
                unsigned c = (unsigned char)p[i];
                if (c != text[i] && (!cf_re_ascii_letter(c) || (c ^ text[i]) != 32)) break;
                i++;
            }
            if (i != len) { p++; continue; }
        }
        hits++;
        p = finish_match(out, base, p+len, end);
    }
    return hits;
}

/* The positive scanner reports selected records in order. Forward the
 * gaps to the original collector, without building a list of offsets. */
typedef struct { Collector *out; const char *cursor; V hits; } Gaps;
static void save_gap(void *ctx, const char *p, size_t n) {
    Gaps *gap = ctx;
    const char *s = gap->cursor;
    while (s < p) {
        const char *lf = memchr(s, 10, p-s);
        const char *next = lf ? lf+1 : p;
        gap->out->save(gap->out->array, s, next-s);
        gap->hits++;
        s = next;
    }
    gap->cursor = p+n;
}
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
/* Intersect shifted copies to double the tested run at each step.
 * For an odd length the two shorter runs overlap by one byte. */
static uint64_t run_starts(uint64_t mask, unsigned len) {
    while (len > 1) {
        unsigned half = len >> 1;
        mask &= mask >> half;
        len -= half;
    }
    return mask;
}
static V count_runs(CfReDfa *d, CfReShift *plan, const char *p, const char *end,
                    int invert, Collector *out) {
    const char *base = p;
    unsigned len = d->min_len, left = plan->run_len, step = 64-len;
    uint64_t valid = UINT64_MAX >> len, first = 1, pending = 0, flip = -(uint64_t)invert;
    uint64_t any_left = -(uint64_t)!d->anchored, any_right = -(uint64_t)!d->end;
    V hits = 0;
    while (end-p >= 64) {
        uint64_t lf, a, b;
        uint64_t matches;
        if (left == len) {
            a = __builtin_cf_set_mask64(p, plan->nibbles, &lf);
            matches = len == 2 ? a & (a >> 1) : run_starts(a, len);
        } else {
            a = __builtin_cf_sets_mask64(p, plan->nibbles, &b, &lf);
            matches = len == 2 ? a & (b >> 1) :
                run_starts(a, left) & (run_starts(b, len-left) >> left);
        }
        /* The overlap includes the byte after the last candidate for $. */
        matches &= ((lf << 1) | first | any_left) & ((lf >> len) | any_right);
        lf &= valid;
        first = lf >> (step-1);
        uint64_t sum = (valid ^ lf) + (matches & valid) + pending;
        uint64_t selected = (sum ^ flip) & lf;
        hits += __builtin_popcountll(selected);
        if (out && selected) save_selected(out, base, p, lf, selected);
        pending = sum >> step;
        p += step;
    }
    /* Only the first tail record can have an earlier match or start
     * outside the tail. Preserve its full extent for numbered output. */
    while (p < end) {
        const char *nl = memchr(p, 10, end-p);
        const char *next = nl ? nl+1 : end;
        int hit = pending || ((first || !d->anchored) &&
            cf_re_test_span(d, (const unsigned char *)p, (const unsigned char *)next, true));
        if (hit != invert) {
            hits++;
            if (out) {
                const char *start = first ? p : line_start(base, p);
                out->save(out->array, start, next-start);
            }
        }
        pending = 0;
        first = 1;
        p = next;
    }
    return hits;
}
/* For alternatives made entirely of byte pairs, the pair mask
 * is the complete match set. No candidate verification is needed. */
static V count_choices(CfReDfa *d, CfReShift *plan, const char *p, const char *end, int invert) {
    unsigned n = plan->branches;
    const unsigned char *a = plan->head, *b = plan->tail;
    uint64_t valid = UINT64_MAX >> 1, pending = 0, flip = -(uint64_t)invert;
    V hits = 0;
    while (end-p >= 65) {
        uint64_t lf, matches;
        if (n == 2)
            matches = __builtin_cf_choices_lines64(p, p+1, &lf, a[0], b[0], a[1], b[1]);
        else if (n == 3)
            matches = __builtin_cf_choices_lines64(p, p+1, &lf, a[0], b[0], a[1], b[1], a[2], b[2]);
        else
            matches = __builtin_cf_choices_lines64(p, p+1, &lf, a[0], b[0], a[1], b[1], a[2], b[2], a[3], b[3]);
        lf &= valid;
        uint64_t sum = (valid ^ lf) + (matches & valid) + pending;
        hits += __builtin_popcountll(lf & (sum ^ flip));
        pending = sum >> 63;
        p += 63;
    }
    if (pending) {
        hits += !invert;
        p = finish_match(0, p, p, end);
    }
    V tail = count_prefixes(d, plan, p, end, 0);
    if (invert) tail = count_lf(p, end) + (p < end && end[-1] != 10) - tail;
    return hits + tail;
}
/* An anchor permits at most one start per record. Count verified
 * starts directly, keeping len bytes of lookahead for a trailing LF. */
static V count_short_anchored(const char *p, const char *end, CfReLiteral *lit, int invert) {
    size_t len = lit->len, step = 64-len;
    unsigned a = (unsigned char)lit->text[0], b = (unsigned char)lit->text[len-1];
    uint64_t expected = 0, mask = UINT64_MAX >> (64-8*len);
    memcpy(&expected, lit->text, len);
    uint64_t valid = UINT64_MAX >> len, first = 1;
    uint64_t any_left = -(uint64_t)!lit->anchored, any_right = -(uint64_t)!lit->end;
    V hits = 0, lines = 0;
    while (end-p >= 71) {
        uint64_t lf;
        uint64_t pairs = __builtin_cf_pair_lines64(p, p+len-1, a, b, &lf);
        uint64_t candidates = pairs & valid & ((lf << 1) | first | any_left)
                              & ((lf >> len) | any_right);
        if (len == 2) hits += __builtin_popcountll(candidates);
        else while (candidates) {
            uint64_t word;
            memcpy(&word, p+__builtin_ctzll(candidates), 8);
            hits += (word & mask) == expected;
            candidates &= candidates-1;
        }
        if (invert) lines += __builtin_popcountll(lf & valid);
        first = (lf >> (step-1)) & 1;
        p += step;
    }
    if (invert) lines += count_lf(p, end) + (p < end && end[-1] != 10);
    /* A partial first record can still contain a suffix. */
    if (lit->anchored && !first) p = finish_match(0, p, p, end);
    hits += count_anchored(p, end, lit->text, len, lit->anchored, lit->end, 0);
    return invert ? lines-hits : hits;
}
/* Save only blocks with candidate starts. Storing before advancing
 * avoids a branch on each mask. Keep this pass free of calls so the
 * compiler can hoist the NEON keys out of both loops. */
typedef struct { const char *base; uint64_t bits; } WordBlock;
enum { WORD_BLOCKS = 128 };
static __attribute__((noinline)) size_t word_masks(const char *p, const char *stop,
        WordBlock *blocks, Pattern *cache, int fold) {
    CfReLiteral *lit = &cache->lit;
    size_t left = lit->probe_a, right = lit->probe_b;
    unsigned x = fold ? cache->mask_a : 255, y = fold ? cache->mask_b : 255;
    unsigned a = (unsigned char)lit->text[left] & x;
    unsigned b = (unsigned char)lit->text[right] & y;
    size_t used = 0;
    if (fold) {
        for (; p < stop; p += 64) {
            uint64_t bits = __builtin_cf_pair_mask64(p+left, p+right, a, b, x, y);
            blocks[used].bits = bits;
            blocks[used].base = p;
            used += bits != 0;
        }
    } else {
        for (; p < stop; p += 64) {
            uint64_t bits = __builtin_cf_pair_mask64(p+left, p+right, a, b);
            blocks[used].bits = bits;
            blocks[used].base = p;
            used += bits != 0;
        }
    }
    return used;
}
/* One vector mask covers the next 64 bytes on typical source lines.
 * Only longer records and short tails need a call to memchr. */
static const char *after_word(const char *p, const char *end) {
    if (end-p >= 64) {
        uint64_t lf = __builtin_cf_range_mask64(p, 10, 0);
        if (lf) return p + __builtin_ctzll(lf) + 1;
        p += 64;
    }
    const char *sep = memchr(p, 10, end-p);
    return sep ? sep+1 : end;
}
static V count_short(const char *p, const char *end, Pattern *cache, int invert) {
    CfReLiteral *lit = &cache->lit;
    int fold = cache->mode == MATCH_FOLD;
    size_t len = lit->len, right = lit->probe_b;
    unsigned a = (unsigned char)lit->text[0], b = (unsigned char)lit->text[right];
    uint64_t expected = 0, mask = UINT64_MAX >> (64-8*len);
    unsigned x = 255, y = 255;
    if (fold) {
        /* The line mask needs the first stream at offset zero, even
         * when the ordinary search would probe two interior bytes. */
        x = cf_re_ascii_letter(a) ? 0xdf : 0xff;
        y = cache->mask_b;
        a &= x;
        b &= y;
        mask = cache->mask;
        expected = cache->word;
    } else memcpy(&expected, lit->text, len);
    uint64_t valid = UINT64_MAX >> 1, pending = 0, flip = -(uint64_t)invert;
    V hits = 0;
    /* The masks represent possible starts. Seven bytes of lookahead
     * make the final 8-byte verification load safe even in lane 63. */
    if (!invert && len > 2) {
        WordBlock blocks[WORD_BLOCKS];
        size_t width = WORD_BLOCKS * 64;
        while (end-p >= 71) {
            size_t bytes = (end-p-7) & ~(size_t)63;
            if (bytes > width) bytes = width;
            const char *stop = p+bytes;
            size_t used = word_masks(p, stop, blocks, cache, fold);
            const char *after = p;
            V before = hits;
            for (size_t i = 0; i < used; i++) {
                const char *cur = blocks[i].base;
                if (cur+64 <= after) continue;
                uint64_t bits = blocks[i].bits;
                while (bits) {
                    const char *hit = cur + __builtin_ctzll(bits);
                    bits &= bits-1;
                    uint64_t word;
                    memcpy(&word, hit, 8);
                    if (hit < after || (word & mask) != expected) continue;
                    hits++;
                    after = after_word(hit+len, end);
                    if (bits && after >= cur+64) break;
                }
            }
            p = stop > after ? stop : after;
            /* Dense hits favor the line-mask loop below. Many candidate
             * blocks per matching line favor skipping ahead on each hit. */
            size_t found = hits-before, scanned = bytes/64;
            if (found >= 8 && found > scanned) break;
            width = found && used > scanned/2 && after > stop ? 64 : WORD_BLOCKS * 64;
        }
    }
    while (end-p >= 71) {
        uint64_t lf;
        uint64_t candidates = fold ? __builtin_cf_masked_pair_lines64(p, p+right, a, b, x, y, &lf)
                                   : __builtin_cf_pair_lines64(p, p+right, a, b, &lf);
        candidates &= valid;
        lf &= valid;
        uint64_t matches = candidates;
        if (len > 2 && candidates) {
            matches = 0;
            /* A confirmed hit suppresses all candidates through its LF.
             * With no LF, a pending hit owns the entire window. */
            if (pending) candidates &= -(lf & -lf);
            while (candidates) {
                uint64_t word, bit = candidates & -candidates;
                memcpy(&word, p+__builtin_ctzll(candidates), 8);
                candidates &= candidates-1;
                if ((word & mask) != expected) continue;
                matches |= bit;
                if (candidates) {
                    uint64_t later = lf & -bit;
                    candidates &= -(later & -later);
                }
            }
        }
        uint64_t sum = (valid ^ lf) + matches + pending;
        hits += __builtin_popcountll(lf & (sum ^ flip));
        pending = sum >> 63;
        p += 63;
    }
    if (pending) {
        hits += !invert;
        p = finish_match(0, p, p, end);
    }
    V tail = fold ? count_folded(cache, p, end, 0)
                  : count_literal(p, end, lit->text, len, lit->probe_a, right, 0);
    if (invert) tail = count_lf(p, end) + (p < end && end[-1] != 10) - tail;
    return hits + tail;
}
) "#endif\n" MPL_C(
static void prepare_query(Query *q) {
    CountPattern *shared = inherited_pattern;
    if (same_pattern(shared, q->pattern, q->fold))
        q->cache = shared;
    else prepare_pattern(&q->cache->re, q->pattern, q->fold, &q->cache->shift);
    q->ready = 1;
}
static V count_pattern(void *ctx, const char *p, const char *end, int invert, Collector *out) {
    Query *q = ctx;
    if (!q->ready) prepare_query(q);
    Pattern *cache = &q->cache->re;
    CfReShift *shift = &q->cache->shift;
    CfReLiteral *lit = &cache->lit;
    if (cache->record_only)
        return count_records(cache, p, end, invert, out);
    /* Invert the selected LF bits directly when the plan has a
     * per-byte mask. Other count-only plans can subtract their
     * normal result from the number of records in this block. */
) "#if defined(MPL_VECTOR_SEARCH) && defined(__aarch64__)\n" MPL_C(
    if (!cache->literal && shift->run_len)
        return count_runs(cache->d, shift, p, end, invert, out);
    if (!out && !cache->literal && shift->exact_pairs && !cache->d->end)
        return count_choices(cache->d, shift, p, end, invert);
    if (!cache->literal && (shift->interval || shift->byte_set)) {
        CfReDfa *d = cache->d;
        unsigned edges = shift->repeat_class ? CLASS_WHOLE :
            (d->anchored ? CLASS_FIRST : 0) | (d->end ? CLASS_LAST : 0);
        if (!d->min_len) edges |= CLASS_EMPTY;
        if (shift->interval)
            return count_class(p, end, shift->low, shift->high-shift->low, 0, edges, invert, out);
        return count_class(p, end, 0, 0, shift->nibbles, edges, invert, out);
    }
    if (cache->literal && (lit->anchored || lit->end)) {
        /* Sparse prefixes can skip directly to LF + first byte.
         * Dense indentation benefits from masking many starts at once. */
        if (!invert && !lit->end && lit->len && lit->len <= 8 &&
            !dense_separator(p, end, (unsigned char)*lit->text, 256))
            return count_anchored(p, end, lit->text, lit->len, 1, 0, out);
        if (lit->len == 1) {
            unsigned edges = (lit->anchored ? CLASS_FIRST : 0) | (lit->end ? CLASS_LAST : 0);
            return count_class(p, end, (unsigned char)*lit->text, 0, 0, edges, invert, out);
        }
        if (!out && lit->len >= 2 && lit->len <= 8)
            return count_short_anchored(p, end, lit, invert);
        if (!lit->len && lit->anchored && lit->end)
            return count_class(p, end, 0, 255, 0, 0, !invert, out);
    }
    if (cache->literal && !lit->anchored && !lit->end) {
        if (invert && lit->len == 1) return count_class(p, end, (unsigned char)*lit->text, 0, 0, 0, 1, out);
        if (!out && lit->len >= 2 && lit->len <= 8)
            return count_short(p, end, cache, invert);
    }
) "#endif\n" MPL_C(
    if (invert && !out)
        return count_lf(p, end) + (p < end && end[-1] != 10) - count_pattern(ctx, p, end, 0, 0);
    if (invert && cache->literal && lit->len) {
        Gaps gap = {out, p, 0};
        Collector positive = {&gap, save_gap, 0};
        count_pattern(ctx, p, end, 0, &positive);
        save_gap(&gap, end, 0);
        return gap.hits;
    }
    if (!invert && cache->literal && lit->len) {
        if (cache->mode == MATCH_FOLD) return count_folded(cache, p, end, out);
        if (lit->anchored || lit->end)
            return count_anchored(p, end, lit->text, lit->len, lit->anchored, lit->end, out);
        return count_literal(p, end, lit->text, lit->len, lit->probe_a, lit->probe_b, out);
    }
    CfReDfa *d = cache->d;
    if (!invert && !cache->literal && shift->flanks)
        return count_flanked(shift, p, end, out);
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    if (!invert && !cache->literal && shift->filter_count) {
        const CfReFilter *filter = choose_filter(shift, p, end);
        if (filter) return count_candidates(cache, shift, p, end, out, filter);
    }
) "#endif\n" MPL_C(
    if (!invert && !cache->literal && shift->key_after) {
        /* Retain the cheaper pair scan when the class is selective. */
        if (MPL_WORD_SEARCH && shift->pairs) {
            const char *limit = end-p > 4096 ? p+4096 : end;
            const char *s = p;
            for (unsigned i = 0; i < 10; i++) {
                s = find_pair(shift, s, limit);
                if (!s || limit-s < 16)
                    return count_candidates(cache, shift, p, end, out, 0);
                s++;
            }
        }
        if (shift->key_back || shift->gap_len)
            return count_extended(d, shift, p, end, out);
        return count_verified(d, shift, p, end, out);
    }
    if (MPL_WORD_SEARCH && !invert && !cache->literal && shift->line_pairs)
        return count_line_pairs(d, shift, p, end, out);
    if (!cache->literal && shift->skip_middle)
        return count_suffix(d, shift, p, end, invert, out);
) "#ifdef MPL_VECTOR_SEARCH\n" MPL_C(
    if (!invert && !cache->literal && shift->distance)
        return count_prefixes(d, shift, p, end, out);
) "#endif\n" MPL_C(
    if (!invert && !cache->literal && (!d->anchored || !d->first_byte) &&
        (shift->key_len >= 2 || (MPL_WORD_SEARCH && shift->pairs) ||
         (shift->key_len && (d->first_byte || (d->anchored && !d->end)))))
        return count_candidates(cache, shift, p, end, out, 0);
    /* LF must reset the state. Explicit LF requires record bounds. */
    if (!invert && !cache->literal && shift->starts && !shift->mask[10])
        return count_shift(p, end, shift->mask, shift->starts, shift->ends, out);
    return count_records(cache, p, end, invert, out);
}
);
#undef MPL_COUNT_RECORDS

/* Printing uses cyclic ranges for ordered handoffs. Count workers claim
 * the next available range after scanning their initial assignments. */
static const char mpl_parallel_lines[] =
    "#include <pthread.h>\n#include <sys/stat.h>\n#include <sys/mman.h>\n#define CF_RECORD_INTERRUPTED MPL_INTERRUPTED\n"
#include "mpl_record_ranges.inc"
    MPL_C(
typedef struct {
    int fd, invert, workers;
    int64_t size;
    size_t width;
    V (*scan)(void *,const char *,const char *,int,Collector *);
    void *ctx;
    Collector *out;
    uint64_t next;
    const char *map;
    size_t span;
    unsigned char *parts;
} RangeScan;
) "#ifdef MPL_RANGE_QUERY\n" MPL_C(
/* Assign each record to the range containing its LF (or final byte).
 * Only the bounded suffix can influence the answer. No worker walks
 * across an arbitrarily long record to find the next range boundary. */
static V count_tails(Query *q, const char *base, const char *p, const char *end,
                     int final, size_t width, int invert) {
    V hits = 0;
    /* Only the first suffix can reach into the preceding range.
     * Every later record starts exactly where the last one ended. */
    const char *start = line_start(base, p);
    while (p < end) {
        const char *nl = memchr(p, 10, end-p);
        if (!nl && !final) break;
        const char *next = nl ? nl+1 : end;
        if ((size_t)(next-start) > width) start = next-width;
        hits += match_span(&q->cache->re, start, next) != invert;
        start = p = next;
    }
    return hits;
}
/* A range owns its interior records. Save only three bits for the
 * two edges: a hit before the first LF, whether there was an LF,
 * and a hit after the last LF. Include enough of the preceding
 * range to see a match crossing the cut, but never cross LF. */
static V count_parts(RangeScan *job, CfRecordBuffer *buf, int64_t pos) {
    size_t n = job->size-pos < job->width ? job->size-pos : job->width;
    size_t overlap = pos ? job->span-1 : 0;
    const char *base;
    if (job->map == MAP_FAILED) {
        if (!buf->data) buf->data = malloc(job->width+job->span);
        if (!buf->data || !cf_read_at(job->fd, buf->data, n+overlap, pos-overlap)) exit(1);
        base = buf->data;
    } else base = job->map+pos-overlap;
    const char *p = base+overlap, *end = p+n;
    if (!job->parts)
        return count_tails(job->ctx, base, p, end, pos+n == job->size, job->span, job->invert);
    const char *nl = memchr(p, 10, n);
    const char *first = line_start(base, p);
    unsigned bits = job->scan(job->ctx, first, nl ? nl+1 : end, 0, 0) != 0;
    V hits = 0;
    if (nl) {
        bits |= 2;
        const char *last = line_start(nl+1, end);
        if (last < end && job->scan(job->ctx, last, end, 0, 0)) bits |= 4;
        if (nl+1 < last) hits = job->scan(job->ctx, nl+1, last, 0, 0);
    }
    job->parts[pos/job->width] = bits;
    return hits;
}
) "#endif\n" MPL_C(
typedef struct {
    RangeScan *job;
    pthread_t tid;
    int index;
    V hits;
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    RangeTurn turn;
    uint64_t lines;
    LineBuffer block;
    LineNumber number;
    Collector dest;
) "#endif\n" MPL_C(
} RangeWorker;
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
static void init_writer(RangeWorker *w, RangeWorker *next, Collector *out) {
    RangeTurn *t = &w->turn;
    t->next = &next->turn;
    if (!w->index) t->ready[RANGE_NUMBER] = t->ready[RANGE_PRINT] = TURN_READY;
    if (pthread_mutex_init(&t->lock, 0) || pthread_cond_init(&t->changed, 0)) exit(2);
    LineBuffer *source = out->array;
    w->block.prefix = source->prefix;
    w->block.printing = 1;
    w->block.cap = 2097152;
    w->block.data = malloc(w->block.cap);
    if (!w->block.data) exit(1);
    w->dest.array = &w->block;
    w->dest.save = format_line;
    if (source->number) w->block.number = w->dest.number = &w->number;
}
static void finish_range(RangeWorker *w) {
    flush_lines(&w->block);
    pass_turn(&w->turn, RANGE_PRINT, 0);
}
static V print_range(RangeWorker *w, const char *p, const char *end) {
    RangeScan *job = w->job;
    if (w->block.number) {
        uint64_t lines = count_lf(p, end) + (p < end && end[-1] != 10);
        w->lines += lines;
        w->number.cursor = p;
        /* Finish the previous range before taking another number
         * token. Its formatted bytes no longer borrow the input. */
        if (w->block.turn) finish_range(w);
        w->number.value = await_turn(&w->turn, RANGE_NUMBER);
        pass_turn(&w->turn, RANGE_NUMBER, w->number.value + lines);
    } else if (w->block.turn) finish_range(w);
    w->block.turn = &w->turn;
    V hits = p < end ? job->scan(job->ctx, p, end, job->invert, &w->dest) : 0;
    /* When an earlier writer is busy, overlap the wait with the
     * next read and LF count. A partial flush already owns the turn. */
    int64_t *slot = &w->turn.ready[RANGE_PRINT];
    if (!hits) {
        w->block.turn = 0;
        if (__atomic_fetch_add(slot, TURN_SKIP, 4) < 0)
            pass_turn(&w->turn, RANGE_PRINT, 0);
    } else if (!w->block.turn || __atomic_load_n(slot, 2) < 0) finish_range(w);
    return hits;
}
) "#endif\n" MPL_C(
static void *scan_ranges(void *arg) {
    RangeWorker *w = arg;
    RangeScan *job = w->job;
    CfRecordBuffer buf = {0};
    int64_t step = (int64_t)job->workers * job->width;
    V hits = 0;
) "#ifdef MPL_RANGE_QUERY\n" MPL_C(
    /* Bounded work cannot extend past the cut. Stripe these chunks
     * directly across workers, without a shared range counter. */
    if (job->span) {
        for (int64_t pos = (int64_t)w->index * job->width; pos < job->size; pos += step)
            hits += count_parts(job, &buf, pos);
    } else
) "#endif\n" MPL_C(
    for (int64_t pos = (int64_t)w->index * job->width; pos < job->size;) {
        const char *p, *end;
        if (job->map != MAP_FAILED) {
            const char *limit = job->map + job->size;
            p = job->map + pos;
            end = job->size-pos > job->width ? p+job->width : limit;
            if (pos && p[-1] != 10) {
                const char *lf = memchr(p, 10, end-p);
                p = lf ? lf+1 : end;
            }
            if (p < end && end < limit && end[-1] != 10) {
                const char *lf = memchr(end, 10, limit-end);
                end = lf ? lf+1 : limit;
            }
        } else if (!cf_record_range(&buf, job->fd, pos, job->size, job->width, &p, &end)) {
            fprintf(stderr, "cannot read file range\n");
            exit(1);
        }
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
        if (job->out) hits += print_range(w, p, end);
        else
) "#endif\n" MPL_C(
        if (p < end) hits += job->scan(job->ctx, p, end, job->invert, 0);
        if (job->out) {
            if (job->size - pos <= step) break;
            pos += step;
        } else {
            /* Only uniqueness matters. The job is published by pthread_create. */
            uint64_t next = __atomic_fetch_add(&job->next, job->width, 0);
            if (next >= (uint64_t)job->size) break;
            pos = next;
        }
    }
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    if (w->block.turn) finish_range(w);
) "#endif\n" MPL_C(
    w->hits = hits;
    if (!MPL_NO_FREE) free(buf.data);
    return 0;
}
static int parallel_lines(V limit, int fd, int probe,
                          V (*scan)(void *,const char *,const char *,int,Collector *),
                          void *ctx, int invert, V *counter, Collector *out) {
    struct stat st;
    double requested = number(limit);
    int serial = !(requested >= 2);
    if (serial) {
        if (!probe || out) return count_lines(0, fd, probe, scan, ctx, invert, counter, out);
        /* A worker counting one file at a time only needs file metadata
         * for wide records. Reuse its first read for the binary test and
         * consume it exactly once, including on non-seekable streams. */
        reserve_lines();
        size_t used = 0;
        int more = read_block(fd, line_buf, line_cap, &used, 1);
        if (more < 0) return 1;
        if (!more) {
            if (used) add_hits(counter, scan(ctx, line_buf, line_buf+used, invert, 0));
            return 0;
        }
        if (memchr(line_buf, 10, 512) || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
            st.st_size < 2097152 || lseek(fd, 0, SEEK_SET) < 0)
            return count_lines_buffered(used, 0, fd, 0, scan, ctx, invert, counter, 0);
    } else if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 2097152)
        return count_lines(0, fd, probe, scan, ctx, invert, counter, out);
    /* Share read-only pages across workers. Keep the buffered path for
     * filesystems that cannot map regular files. */
    const char *mode = getenv("CFPERL_MMAP");
    void *map = MAP_FAILED;
) "#ifdef __APPLE__\n" MPL_C(
    /* Mapping and faulting a file for a single pass costs more on
     * Darwin than reusing a bounded pread buffer per worker. */
    int use_map = 0;
) "#else\n" MPL_C(
    int use_map = !serial;
) "#endif\n" MPL_C(
    if (mode && (mode[0] == '0' || mode[0] == '1') && !mode[1]) use_map = mode[0] == '1';
    if (use_map) map = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    size_t span = 0;
    int suffix = 0;
    int long_line = 0, wide = 0;
    char sample[8192];
    const char *head = map == MAP_FAILED ? sample : map;
    if (probe) {
        if (map == MAP_FAILED && !cf_read_at(fd, sample, sizeof(sample), 0))
            return count_lines(0, fd, probe, scan, ctx, invert, counter, out);
        if (memchr(head, 0, sizeof(sample))) {
            if (map != MAP_FAILED) munmap(map, st.st_size);
            return 1;
        }
        const char *lf = memchr(head, 10, sizeof(sample));
        long_line = !lf;
        wide = !lf || lf-head >= 512;
    }
    /* Leave binary and empty input before compiling a dynamic pattern. */
) "#ifdef MPL_RANGE_QUERY\n" MPL_C(
    if (ctx) {
        Query *q = ctx;
        prepare_query(q);
        if (!out && wide) {
            Pattern *re = &q->cache->re;
            if (!re->literal) {
                span = q->cache->shift.span_width;
                suffix = re->d->end;
            } else if (!re->record_only && !re->lit.anchored && re->lit.len <= 63 &&
                       (re->lit.len || re->lit.end)) {
                span = re->lit.len+1;
                suffix = re->lit.end;
            }
            if (!suffix && (!long_line || invert || serial)) span = 0;
        }
    }
) "#endif\n" MPL_C(
    /* Bounded scans use fixed-size reads even for very long records.
     * Other plans still benefit from sharing pages across boundaries. */
    if (!span && !use_map && !mode && long_line)
        map = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (serial && !span) {
        if (map == MAP_FAILED)
            return count_lines(0, fd, 0, scan, ctx, invert, counter, out);
        add_hits(counter, scan(ctx, map, (const char *)map + st.st_size, invert, 0));
        munmap(map, st.st_size);
        return 0;
    }
    int n = serial ? 1 : requested > 32 ? 32 : (int)requested;
    if (n > st.st_size / 1048576) n = st.st_size / 1048576;
    /* Larger output ranges amortize ordered handoffs. */
    size_t width = out ? 1048576 : 524288;
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    /* Reuse the binary probe to estimate prefix expansion. A worker
     * that fills its buffer mid-range must hold the print turn while
     * formatting the rest, serializing dense short records. */
    if (out && probe) {
        LineBuffer *source = out->array;
        size_t extra = source->prefix->len;
        if (extra > sizeof(sample)) extra = sizeof(sample);
        if (source->number) {
            extra++;
            for (uint64_t size = st.st_size; size; size /= 10) extra++;
        }
        if (extra * count_lf(head, head+sizeof(sample)) > sizeof(sample)) {
            size_t hits = scan(ctx, head, head+sizeof(sample), invert, 0);
            size_t estimate = sizeof(sample) + extra * hits;
            while (width > 65536 && estimate * width > 2097152ULL * sizeof(sample))
                width >>= 1;
        }
    }
) "#endif\n" MPL_C(
) "#ifdef __APPLE__\n" MPL_C(
    /* Amortize buffered reads on large files, retaining at least
     * four count ranges per worker for dynamic load balancing. */
    if (!out && map == MAP_FAILED && st.st_size >= (int64_t)n * 4194304)
        width = 1048576;
) "#endif\n" MPL_C(
    size_t ranges = 1 + (st.st_size-1)/width;
    unsigned char *parts = span && !suffix ? malloc(ranges) : 0;
    if (!suffix && !parts) span = 0;
    RangeScan job = {fd, invert, n, st.st_size, width, scan, ctx, out, n * width, map, span, parts};
    RangeWorker *workers = calloc(n, sizeof(RangeWorker));
    if (!workers) exit(1);
    for (int i = 0; i < n; i++) {
        workers[i].job = &job;
        workers[i].index = i;
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
        if (out) init_writer(&workers[i], &workers[i+1 == n ? 0 : i+1], out);
) "#endif\n" MPL_C(
    }
    for (int i = 1; i < n; i++) {
        if (pthread_create(&workers[i].tid, 0, scan_ranges, &workers[i])) {
            fprintf(stderr, "cannot create range worker\n");
            exit(2);
        }
    }
    scan_ranges(workers);
    for (int i = 0; i < n; i++) {
        if (i && pthread_join(workers[i].tid, 0)) exit(2);
        add_hits(counter, workers[i].hits);
    }
) "#ifdef MPL_RANGE_OUTPUT\n" MPL_C(
    /* The final range may still pass its turns to an already joined worker. */
    if (out) {
        for (int i = 0; i < n; i++) {
            RangeTurn *t = &workers[i].turn;
            pthread_cond_destroy(&t->changed);
            pthread_mutex_destroy(&t->lock);
            if (!MPL_NO_FREE) free(workers[i].block.data);
            if (out->number) out->number->value += workers[i].lines;
        }
    }
) "#endif\n" MPL_C(
    if (map != MAP_FAILED) munmap(map, st.st_size);
    if (parts) {
        /* Only the join publishes the edge flags. No per-range waits. */
        V hits = 0;
        unsigned carry = 0;
        for (size_t i = 0; i < ranges; i++) {
            unsigned bits = parts[i];
            carry |= bits & 1;
            if (bits & 2) { hits += carry; carry = bits >> 2; }
        }
        add_hits(counter, hits+carry);
        if (!MPL_NO_FREE) free(parts);
    }
    if (!MPL_NO_FREE) free(workers);
    return 0;
}
);

/* Thread::Queue owns a FIFO of copied scalars. Each entry is a page:
 * after removal it belongs to the consumer, independent of both the
 * producer's lifetime and the queue. Link batches under a single lock. */
static const char mpl_queues[] =
    "#include <pthread.h>\n"
    MPL_C(
typedef struct Item { Page page; struct Item *next; V value; Str str; } Item;
typedef struct Queue {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    size_t count, waiters, request;
    int ended;
    V limit;
    void *owner;
    Item *head, *tail;
    Page *retained;
    struct Queue *next;
} Queue;
static MPL_TLS Queue *queues;
static V new_queue(void) {
    Queue *q = take(sizeof(Queue));
    if (pthread_mutex_init(&q->lock, 0) || pthread_cond_init(&q->changed, 0)) exit(2);
    q->owner = &queues;
    q->next = queues;
    queues = q;
    return (V)q + 6;
}
static Queue *queue_ref(V v) {
    if ((v & 7) != 6) { fprintf(stderr,"expected a Thread::Queue object\n"); exit(2); }
    return (Queue *)(v-6);
}
static void queue_wait(Queue *q, size_t n) {
    if (!q->waiters) q->request = n;
    else if (q->request != n) q->request = 0;
    q->waiters++;
    if (pthread_cond_wait(&q->changed, &q->lock)) exit(2);
    q->waiters--;
}
static void queue_unlock(Queue *q) {
    if (q->waiters) pthread_cond_broadcast(&q->changed);
    pthread_mutex_unlock(&q->lock);
}
static V queue_end(V id) {
    Queue *q = queue_ref(id);
    pthread_mutex_lock(&q->lock);
    q->ended = 1;
    queue_unlock(q);
    return 0;
}
static V queue_limit(V id, V value, int set) {
    Queue *q = queue_ref(id);
    pthread_mutex_lock(&q->lock);
    if (set) {
        double n = number(value);
        if (!(n >= 0 && n <= 1073741823) || n != (int)n) exit(2);
        q->limit = value ? integer((V)n) : 0;
    }
    V result = q->limit;
    queue_unlock(q);
    return result;
}
static void queue_send(Queue *q, Item *first, Item *last, size_t n, Page *owned) {
    pthread_mutex_lock(&q->lock);
    /* A batch admitted below the limit enters atomically, even when it
     * crosses the limit. Waiting never holds up a consumer. */
    while (!q->ended && q->limit > 1 && q->count >= (size_t)(q->limit >> 1)) queue_wait(q, 0);
    if (q->ended) { fprintf(stderr, "cannot enqueue after end\n"); exit(2); }
    while (owned) {
        Page *page = owned;
        owned = page->prev;
        page->prev = q->retained;
        q->retained = page;
    }
    if (q->tail) q->tail->next = first;
    else q->head = first;
    q->tail = last;
    q->count += n;
    /* A single job can satisfy one of several identical readers. Avoid
     * waking the entire pool on each handoff. Mixed waits need a broadcast. */
    if (q->waiters && q->request == n) {
        pthread_cond_signal(&q->changed);
        pthread_mutex_unlock(&q->lock);
    } else queue_unlock(q);
}
static V enqueue(V id, V *values, size_t n) {
    Queue *q = queue_ref(id);
    Item *first = 0, *last = 0;
    Page *owned = 0;
    for (size_t i = 0; i < n; i++) {
        V v = values[i];
        /* A reply queue is safe only when both handles have the same
         * lifetime. A worker cannot publish its own queue to its parent. */
        if ((v & 3) == 2 && ((v & 7) != 6 || queue_ref(v)->owner != q->owner)) {
            fprintf(stderr,"queues require scalars or queues with the same owner\n"); exit(2);
        }
        Str *s = v && !(v & 3) ? (Str *)v : 0;
        /* A standalone string can keep its backing page. Queue
         * references flow only from parent to child, so the creator
         * outlives every producer and consumer, including saved views. */
        if (s && pages && pages != active && s == (Str *)(pages+1) && s->ptr == (char *)(s+1)) {
            Page *page = pages;
            pages = page->prev;
            page->prev = owned;
            owned = page;
            s = 0;
        }
        size_t len = s ? s->len : 0;
        if (len > (size_t)-1-sizeof(Item)) exit(1);
        Item *item = malloc(sizeof(Item)+len);
        if (!item) exit(1);
        item->next = 0;
        item->value = v;
        if (s) {
            item->str.ptr = (char *)(item+1);
            item->str.len = len;
            memcpy(item+1, s->ptr, len);
            item->value = (V)&item->str;
        }
        if (last) last->next = item;
        else first = item;
        last = item;
    }
    if (first) queue_send(q, first, last, n, owned);
    return 0;
}
static Item *queue_pop(V id, size_t n, int wait) {
    Queue *q = queue_ref(id);
    pthread_mutex_lock(&q->lock);
    while (wait) {
        if (q->limit > 1 && n > (size_t)(q->limit >> 1)) {
            fprintf(stderr, "dequeue count exceeds queue limit\n");
            exit(2);
        }
        /* An ended queue yields a final partial batch, then undef. */
        if (q->count >= n || q->ended) break;
        queue_wait(q, n);
    }
    Item *first = q->head, *last = 0;
    while (n && q->head) {
        last = q->head;
        q->head = last->next;
        q->count--;
        n--;
    }
    if (!q->head) q->tail = 0;
    if (last) last->next = 0;
    if (q->limit > 1) queue_unlock(q);
    else pthread_mutex_unlock(&q->lock);
    return first;
}
static V dequeue(V id, V *dest, size_t n, int wait) {
    Item *item = queue_pop(id, n, wait);
    V first = item ? item->value : 0;
    for (size_t i = 0; i < n; i++) {
        if (dest) dest[i] = item ? item->value : 0;
        if (item) {
            item->page.prev = pages;
            pages = &item->page;
            item = item->next;
        }
    }
    return first;
}
/* Only a lexical consumed by print alone may bypass the consumer arena. */
static int print_queued(V id) {
    Item *item = queue_pop(id, 1, 1);
    if (!item) return 0;
    int more = truth(item->value);
    if (more) output(stdout, item->value);
    if (!MPL_NO_FREE) free(item);
    return more;
}
static void finish_queues(void) {
    while (queues) {
        Queue *q = queues;
        queues = q->next;
        pthread_cond_destroy(&q->changed);
        pthread_mutex_destroy(&q->lock);
        while (q->retained) {
            Page *page = q->retained;
            q->retained = page->prev;
            page->prev = pages;
            pages = page;
        }
        while (q->head && !MPL_NO_FREE) {
            Item *item = q->head;
            q->head = item->next;
            free(item);
        }
    }
}
);

/* Each worker owns a value arena, regex caches and a line buffer. Calls copy
 * the argument vector before launch. Immutable strings remain valid until
 * the parent joins its children, including during normal program shutdown. */
static const char mpl_threads[] =
    "#include <pthread.h>\n"
    MPL_C(
typedef struct Job {
    struct Job *next;
    pthread_t tid;
    V (*fn)(V, V *);
    V id, n, result;
    V *args;
    void *pattern;
    Page *owned;
} Job;
static MPL_TLS Job *pending;
static MPL_TLS V sequence;
static void finish_jobs(void);
static void *worker_main(void *arg) {
    Job *job = arg;
    inherited_pattern = job->pattern;
    job->result = job->fn(job->n, job->args);
    finish_jobs();
    if (MPL_NO_FREE) return 0;
    free(line_buf);
    job->owned = pages;
    return 0;
}
static V start_job(V (*fn)(V, V *), V n, V *args, Array *tail, void *pattern) {
    Job *job = take(sizeof(Job));
    job->fn = fn;
    job->pattern = pattern;
    job->n = n + (tail ? tail->len : 0);
    job->args = take((job->n+1)*sizeof(V));
    for (V i = 0; i < job->n; i++) {
        V v = i < n ? args[i] : tail->items[i-n];
        if ((v & 7) == 2) { fprintf(stderr,"threads require scalar arguments\n"); exit(2); }
        job->args[i] = v;
    }
    job->id = integer(++sequence);
    job->next = pending;
    if (pthread_create(&job->tid, 0, worker_main, job)) {
        fprintf(stderr, "cannot create thread\n");
        exit(2);
    }
    pending = job;
    return job->id;
}
static V join_job(V id) {
    Job **slot = &pending;
    while (*slot && (*slot)->id != id) slot = &(*slot)->next;
    if (!*slot) { fprintf(stderr,"invalid or already joined thread\n"); exit(2); }
    Job *job = *slot;
    if (pthread_join(job->tid, 0)) exit(2);
    *slot = job->next;
    V result = job->result;
    if ((result & 3) == 2) { fprintf(stderr,"threads require scalar results\n"); exit(2); }
    if (MPL_NO_FREE) return result;
    Page *page = job->owned;
    /* A large final join usually owns the newest page. Detach it from
     * the worker instead of copying the entire string into the parent.
     * Other strings can share a page or belong to an argument. */
    Str *s = (Str *)result;
    if (page && result == (V)(page + 1) && s->ptr == (char *)(s+1)) {
        job->owned = page->prev;
        page->prev = pages;
        pages = page;
        page = job->owned;
    } else if (result && !(result & 1)) {
        result = copy_bytes(s->ptr, s->len);
    }
    while (page) {
        Page *prev = page->prev;
        free(page);
        page = prev;
    }
    return result;
}
static void finish_jobs(void) {
    while (pending) join_job(pending->id);
    MPL_FINISH_QUEUES();
}
);

/* The parent's arena outlives every child. Leave its compiled plan
 * immutable until all outstanding jobs have joined. Different arguments
 * use the ordinary worker cache. Defer invalid-pattern errors until an
 * actual input record reaches the match, as with a non-threaded loop. */
static const char mpl_job_pattern[] = MPL_C(
static MPL_TLS CountPattern *offered;
static CountPattern *job_pattern(V pattern, int fold) {
    if (!pattern || (pattern & 3)) return 0;
    if (same_pattern(offered, pattern, fold)) return offered;
    if (offered && pending) return 0;
    if (!offered) offered = take(sizeof(CountPattern));
    if (offered->fold != fold) offered->re.pattern = 0;
    offered->fold = fold;
    if (compile_pattern(&offered->re, pattern, fold, &offered->shift)) return 0;
    return offered;
}
);

static const char mpl_file_tests[] =
    "#include <sys/stat.h>\n#include <unistd.h>\n"
    MPL_C(
static V binary_stream(FILE *fp) {
    char buf[8192];
    long pos = ftell(fp);
    if (pos < 0) return 0;
    V n = pread(fileno(fp), buf, sizeof(buf), pos);
    if (n < 0) return 0;
    return integer(memchr(buf, 0, n) != 0);
}
static MPL_TLS unsigned last_mode;
static V mode_test(int test) {
    if (test == 'p') return integer(S_ISFIFO(last_mode));
    if (test == 'l') return integer(S_ISLNK(last_mode));
    return integer(test == 'f' ? S_ISREG(last_mode) : S_ISDIR(last_mode));
}
static V stdin_test(int test) {
    struct stat st;
    last_mode = 0;
    if (fstat(fileno(stdin), &st)) return 0;
    last_mode = st.st_mode;
    return mode_test(test);
}
static V file_test(V path, int test) {
    struct stat st;
    const char *p = cstr(path);
    last_mode = 0;
    if (test == 'B') {
        FILE *fp = fopen(p, "rb");
        if (!fp) return 0;
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf), fp);
        fclose(fp);
        return integer(memchr(buf, 0, n) != 0);
    }
    if (test == 'l' ? lstat(p, &st) : stat(p, &st)) return test == 's' ? 0 : integer(0);
    last_mode = st.st_mode;
    if (test == 's') return numeric(st.st_size);
    return mode_test(test);
}
);

/* The Linux and Darwin dirent ABIs place d_type immediately before
 * d_name. Only use it for an exact match of parent and basename, and
 * preserve lstat's non-following result for subsequent -d _ or -f _. */
static const char mpl_entry_link[] = MPL_C(
static V entry_link(Directory *dir, V path) {
    Str *root = dir->root, *file = bytes(path);
    size_t n = root->len, start = 0;
    if (file->len > n && !memcmp(file->ptr, root->ptr, n) && file->ptr[n] == '/') start = n+1;
    else if (n != 1 || root->ptr[0] != '.') return file_test(path, 'l');
    if (file->len-start != dir->name_len || memcmp(file->ptr+start, dir->name, dir->name_len))
        return file_test(path, 'l');
    unsigned type = (unsigned char)dir->name[-1];
    if (type == 4) last_mode = S_IFDIR;
    else if (type == 8) last_mode = S_IFREG;
    else if (type == 10) last_mode = S_IFLNK;
    else return file_test(path, 'l');
    return mode_test('l');
}
);

static const char mpl_command_lines[] = MPL_C(
static Array *command_lines(V command) {
    Array *a = take(sizeof(Array));
    FILE *p = popen(cstr(command), "r");
    if (!p) { status = integer(-1); return a; }
    V line;
    while ((line = read_line(p)) != 0) push(a, line);
    status = integer(pclose(p));
    return a;
}
);
#undef MPL_C
