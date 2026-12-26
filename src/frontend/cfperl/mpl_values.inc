/* C source compiled by CFabric for programs with dynamic values. Small
 * integers are immediate. Zero means undef. Aligned pointers name owned text.
 * A pointer tagged with bit 1 holds a reference to a hash object.
 * The program owns a pool so values survive collection growth and getline. */
#define MPL_C(...) #__VA_ARGS__ "\n"
static const char mpl_values[] =
    "#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
    MPL_C(
typedef intptr_t V;
typedef struct Page { struct Page *prev; size_t left; } Page;
static MPL_TLS Page *pages;
static MPL_TLS char *line_buf;
static MPL_TLS size_t line_cap;
static void *take(size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (!pages || pages->left < n) {
        size_t size = n < 4096 ? 4096 : n;
        Page *p = calloc(1, sizeof(Page) + size);
        if (!p) exit(1);
        p->prev = pages;
        p->left = size;
        pages = p;
    }
    pages->left -= n;
    return (char *)(pages + 1) + pages->left;
}
static void release(void) {
    MPL_FINISH();
    if (MPL_NO_FREE) return;
    free(line_buf);
    line_buf = 0;
    line_cap = 0;
    while (pages) {
        Page *prev = pages->prev;
        free(pages);
        pages = prev;
    }
}
static V integer(V n) { return (V)(((uintptr_t)n << 1) | 1); }
static V string(const char *s) {
    size_t n = strlen(s) + 1;
    return (V)memcpy(take(n), s, n);
}
static char *text(V v) {
    if (!v) return "";
    if ((v & 3) == 2) return "HASH";
    if (!(v & 1)) return (char *)v;
    char *buf = take(32);
    snprintf(buf, 32, "%lld", (long long)(v >> 1));
    return buf;
}
static V environment(V name) {
    const char *s = getenv(text(name));
    return s ? string(s) : 0;
}
static size_t byte_length(V v) {
    if ((v & 7) == 4) return ((uint32_t *)v)[-1];
    return strlen(text(v));
}
static double number(V v) {
    if (v & 1) return v >> 1;
    if (!v) return 0;
    if ((v & 3) == 2) return v;
    return strtod((char *)v, 0);
}
static V numeric(double x) {
    if (x >= -1073741824 && x <= 1073741823 && x == (int)x) return integer((int)x);
    char *buf = take(48);
    snprintf(buf, 48, "%.15g", x);
    return (V)buf;
}
static int truth(V v) {
    if (!v || v == 1) return 0;
    if (v & 3) return 1;
    char *s = (char *)v;
    return *s && !(s[0] == '0' && !s[1]);
}
static V find_text(V haystack, V needle) {
    const char *s = text(haystack);
    const char *p = strstr(s, text(needle));
    return integer(p ? p-s : -1);
}
static V cat(V a, V b) {
    char *x = text(a), *y = text(b);
    size_t n = strlen(x), m = strlen(y);
    char *s = take(n + m + 1);
    memcpy(s, x, n);
    memcpy(s + n, y, m + 1);
    return (V)s;
}
static V change(V *p, V delta, int post) {
    V old = *p;
    *p = numeric(number(old) + delta);
    return post ? old : *p;
}
static V update(V *p, V x, int op) {
    if (op == '.') return *p = cat(*p, x);
    double a = number(*p), b = number(x);
    if (op == '+') return *p = numeric(a+b);
    if (op == '-') return *p = numeric(a-b);
    if (op == '*') return *p = numeric(a*b);
    if (!b) exit(1);
    return *p = numeric(a/b);
}
static V trim(V *v) {
    char *s = text(*v);
    size_t n = strlen(s);
    if (!n || s[n-1] != '\n') return integer(0);
    *v = string(s);
    ((char *)*v)[n-1] = 0;
    return integer(1);
}
static void output(FILE *out, V v) {
    if (v & 1) fprintf(out, "%lld", (long long)(v >> 1));
    else if (v) fputs(text(v), out);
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
    char *delim = text(sep);
    size_t d = strlen(delim), n = 1;
    for (V i = 0; i < a->len; i++) n += strlen(text(a->items[i])) + d;
    char *buf = take(n), *end = buf;
    for (V i = 0; i < a->len; i++) {
        if (i) { memcpy(end, delim, d); end += d; }
        char *part = text(a->items[i]);
        size_t len = strlen(part);
        memcpy(end, part, len);
        end += len;
    }
    *end = 0;
    return (V)buf;
}
static Array *sorted(Array *a) {
    Array *r = take(sizeof(Array));
    for (V i = 0; i < a->len; i++) {
        V v = a->items[i], j = i;
        push(r, v);
        while (j && strcmp(text(r->items[j-1]), text(v)) > 0) {
            r->items[j] = r->items[j-1];
            j--;
        }
        r->items[j] = v;
    }
    return r;
}
);

static const char mpl_hashes[] = MPL_C(
typedef struct Entry { char *key; V value; unsigned hash; struct Entry *next; } Entry;
typedef struct { Entry **bins; unsigned cap; unsigned len; } Map;
static Entry **bucket(Map *m, V key, int add) {
    char *s = text(key);
    unsigned h = 2166136261u;
    for (unsigned char *p = (unsigned char *)s; *p; p++) h = (h ^ *p) * 16777619u;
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
    while (*p && strcmp((*p)->key, s)) p = &(*p)->next;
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
    if ((v & 3) != 2) {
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
static V ref_name(V v) {
    if ((v & 3) != 2) return string("");
    V pkg = object(v)->package;
    return pkg ? pkg : string("HASH");
}
static char *class_name(V v) {
    if ((v & 3) == 2) return text(object(v)->package);
    return text(v);
}
);

/* read() buffers have an explicit length before the bytes. Arena payloads
 * start on eight-byte boundaries, leaving bit 2 to identify these strings. */
static const char mpl_binary_io[] = MPL_C(
static V read_bytes(FILE *fp, V *dest, V count) {
    double size = number(count);
    if (!(size >= 0 && size <= 1073741823)) exit(2);
    size_t n = (size_t)size;
    uint32_t *len = take(n + 5);
    char *buf = (char *)(len + 1);
    size_t got = fread(buf, 1, n, fp);
    buf[got] = 0;
    *len = got;
    *dest = (V)buf;
    return ferror(fp) ? 0 : integer(got);
}
static V unpack_uint(V data, size_t offset, unsigned width) {
    const unsigned char *p = (const unsigned char *)text(data);
    size_t len = byte_length(data);
    if (offset > len || width > len-offset) return 0;
    uint32_t value = 0;
    for (unsigned i = 0; i < width; i++) value = (value << 8) | p[offset+i];
    return integer(value);
}
);

static const char mpl_lines[] = MPL_C(
static V read_line(FILE *fp) {
    V n = getline(&line_buf, &line_cap, fp);
    if (n < 0) return 0;
    return (V)memcpy(take(n+1), line_buf, n+1);
}
);

static const char mpl_shell[] = MPL_C(
extern FILE *popen(const char *, const char *);
extern int pclose(FILE *);
static MPL_TLS V status;
static V run_command(V cmd, int capture) {
    if (!capture) {
        fflush(stdout);
        status = integer(system(text(cmd)));
        return status;
    }
    FILE *p = popen(text(cmd), "r");
    if (!p) { status = integer(-1); return 0; }
    size_t n = 0, cap = 256;
    char *s = take(cap);
    for (;;) {
        if (n + 1 == cap) {
            cap *= 2;
            char *next = take(cap);
            memcpy(next, s, n);
            s = next;
        }
        size_t got = fread(s + n, 1, cap - n - 1, p);
        if (!got) break;
        n += got;
    }
    s[n] = 0;
    status = integer(pclose(p));
    return (V)s;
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
    CfReDfa d;
    V pattern;
    CfReLiteral lit;
    int literal;
} Pattern;
static void prepare_pattern(Pattern *cache, V pattern, int fold, CfReShift *shift) {
    const char *p = text(pattern);
    if (cache->pattern && !strcmp(text(cache->pattern), p)) return;
    cache->pattern = string(p);
    p = text(cache->pattern);
    size_t len = strlen(p);
    /* A literal does not need the transition table. */
    char *scratch = len < sizeof(cache->d.next) ? (char *)cache->d.next : take(len+1);
    cache->literal = !fold && cf_re_literal_bytes(&cache->lit, p, len, scratch);
    if (!cache->literal) {
        const char *err = cf_re_compile_plan(&cache->d, p, len, fold, 0, shift);
        if (err) {
            fprintf(stderr, "invalid regex: %s\n", err);
            exit(2);
        }
        cf_re_expand(&cache->d);
    }
}
static int match_text(Pattern *cache, const char *subject) {
    if (cache->literal) {
        CfReLiteral *lit = &cache->lit;
        if (!lit->anchored && !lit->end) return strstr(subject, lit->text) != 0;
        if (!lit->end) return !strncmp(subject, lit->text, lit->len);
        size_t n = strlen(subject);
        if (n && subject[n-1] == 10) n--;
        if (n < lit->len || (lit->anchored && n != lit->len)) return 0;
        return !strncmp(subject+(n-lit->len), lit->text, lit->len);
    }
    const unsigned char *s = (const unsigned char *)subject;
    CfReDfa *d = &cache->d;
    if (d->first_byte && *s != d->first_byte) {
        if (d->anchored) return 0;
        s = (const unsigned char *)strchr(subject, d->first_byte);
        if (!s) return 0;
    }
    unsigned state = d->initial;
    while (state) {
        unsigned c = *s;
        if (state >= 128 && (!d->end || !c || (c == 10 && !s[1]))) return 1;
        if (!c) break;
        state = d->next[((state & 127) << 8) + c];
        s++;
    }
    return 0;
}
static V search_pattern(Pattern *cache, V pattern, V subject, int fold) {
    prepare_pattern(cache, pattern, fold, 0);
    return integer(match_text(cache, text(subject)));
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

/* One callback per block keeps the pattern-specific matcher inside the
 * record loop. An empty stream never needs a runtime pattern compiled. */
static const char mpl_count_lines[] = MPL_C(
static V count_literal(const char *p, const char *end, const char *text, size_t len) {
    V hits = 0;
    /* Check eight possible starts at once. A zero byte in z means both
     * endpoints agree. Verify the whole needle before counting the line.
     * memcpy allows unaligned input. Both loads stay inside the block. */
    if (len >= 2 && len <= 64) {
        uint64_t ones = 0x0101010101010101ULL;
        uint64_t first = ones * (unsigned char)text[0];
        uint64_t last = ones * (unsigned char)text[len-1];
        unsigned misses = 0;
        while ((size_t)(end-p) >= len+7) {
            uint64_t x, y;
            memcpy(&x, p, 8);
            memcpy(&y, p+len-1, 8);
            uint64_t z = (x ^ first) | (y ^ last);
            if (!((z-ones) & ~z & 0x8080808080808080ULL)) {
                p += 8;
                misses = 0;
                continue;
            }
            const char *hit = memmem(p, len+7, text, len);
            if (!hit) {
                p += 8;
                if (++misses == 4) break;
                continue;
            }
            hits++;
            p = hit+len;
            const char *nl = memchr(p, 10, end-p);
            if (!nl) return hits;
            p = nl+1;
            misses = 0;
        }
    }
    while (p < end) {
        const char *hit = memmem(p, end-p, text, len);
        if (!hit) break;
        hits++;
        p = hit+len;
        const char *nl = memchr(p, 10, end-p);
        if (!nl) break;
        p = nl+1;
    }
    return hits;
}
static int count_lines(FILE *fp, int fd, int probe, V (*scan)(void *,const char *,const char *,int),
                       void *ctx, int invert, V *counter) {
    if (line_cap < 65537) {
        line_cap = 65537;
        line_buf = realloc(line_buf, line_cap);
        if (!line_buf) exit(1);
    }
    size_t cap = line_cap-1, used = 0;
    char *buf = line_buf;
    V hits = 0;
    for (;;) {
        int more;
) "#ifdef MPL_INTERRUPTED\n" MPL_C(
        if (!fp) {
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
        if (more) while (end > buf && end[-1] != 10) end--;
        if (end > buf) hits += scan(ctx, buf, end, invert);
        if (!more) break;
        used -= end-buf;
        if (used && end != buf) memmove(buf, end, used);
        if (used == cap) {
            if (cap > ((size_t)-1)/2) exit(1);
            cap *= 2;
            char *next = realloc(buf, cap+1);
            if (!next) exit(1);
            line_cap = cap+1;
            line_buf = next;
            buf = next;
        }
    }
    if (hits && (*counter & 1) && hits <= 1073741823 &&
        (*counter >> 1) <= 1073741823 - hits) *counter = integer((*counter >> 1) + hits);
    else while (hits > 0) { change(counter, 1, 0); hits--; }
    return 0;
}
);

/* Retain the final LF for both Perl anchors and explicit LF. Embedded
 * NULs stop matching, but the next record still begins after the LF. */
#define MPL_COUNT_RECORDS(test) MPL_C( \
    V hits = 0; \
    while (p < end) { \
        const char *nl = memchr(p, 10, end-p); \
        const char *next = nl ? nl+1 : end; \
        const char *stop = zeros ? memchr(p, 0, next-p) : 0; \
        if (!stop) stop = next; \
        int hit; \
    ) test MPL_C( \
        if (hit != invert) hits++; \
        p = next; \
    } \
    return hits; \
})

static const char mpl_count_constant[] = MPL_COUNT_RECORDS("hit=span%u(p,stop);");

static const char mpl_count_pattern[] = MPL_C(
typedef struct { Pattern re; CfReShift shift; } CountPattern;
typedef struct {
    CountPattern *cache;
    V pattern;
    int fold, ready;
} Query;
static V count_shift(const char *p, const char *end, const uint32_t *mask,
                     uint32_t starts, uint32_t ends) {
    V hits = 0;
    uint32_t state = 0;
    while (p < end) {
        state = ((state << 1) | starts) & mask[(unsigned char)*p++];
        if (state & ends) {
            hits++;
            const char *nl = memchr(p, 10, end-p);
            if (!nl) break;
            p = nl+1;
            state = 0;
        }
    }
    return hits;
}
static V count_pattern(void *ctx, const char *p, const char *end, int invert) {
    Query *q = ctx;
    Pattern *cache = &q->cache->re;
    CfReShift *shift = &q->cache->shift;
    if (!q->ready) {
        prepare_pattern(cache, q->pattern, q->fold, shift);
        q->ready = 1;
    }
    CfReLiteral *lit = &cache->lit;
    int zeros = memchr(p, 0, end-p) != 0;
    if (!zeros && !invert && cache->literal && lit->len && !lit->anchored && !lit->end)
        return count_literal(p, end, lit->text, lit->len);
    /* LF must reset the state. Explicit LF and NUL require record bounds. */
    if (!zeros && !invert && !cache->literal && shift->starts && !shift->mask[10])
        return count_shift(p, end, shift->mask, shift->starts, shift->ends);
) MPL_COUNT_RECORDS(MPL_C(
        if (cache->literal) {
            if (stop > p && stop[-1] == 10) stop--;
            size_t n = stop-p;
            if (n < lit->len) hit = 0;
            else if (lit->anchored)
                hit = (!lit->end || n == lit->len) && !memcmp(p, lit->text, lit->len);
            else if (lit->end) hit = !memcmp(stop-lit->len, lit->text, lit->len);
            else hit = !lit->len || memmem(p, n, lit->text, lit->len) != 0;
        } else {
            hit = cf_re_test_span(&cache->d, (const unsigned char *)p,
                                 (const unsigned char *)stop, true);
        }
));
#undef MPL_COUNT_RECORDS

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
    Page *owned;
} Job;
static MPL_TLS Job *pending;
static MPL_TLS V sequence;
static void finish_jobs(void);
static void *worker_main(void *arg) {
    Job *job = arg;
    job->result = job->fn(job->n, job->args);
    finish_jobs();
    if (MPL_NO_FREE) return 0;
    free(line_buf);
    job->owned = pages;
    return 0;
}
static V start_job(V (*fn)(V, V *), V n, V *args, Array *tail) {
    Job *job = take(sizeof(Job));
    job->fn = fn;
    job->n = n + (tail ? tail->len : 0);
    job->args = take((job->n+1)*sizeof(V));
    for (V i = 0; i < job->n; i++) {
        V v = i < n ? args[i] : tail->items[i-n];
        if ((v & 3) == 2) { fprintf(stderr,"threads require scalar arguments\n"); exit(2); }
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
    if (result && !(result & 1)) result = string((char *)result);
    if (MPL_NO_FREE) return result;
    Page *page = job->owned;
    while (page) {
        Page *prev = page->prev;
        free(page);
        page = prev;
    }
    return result;
}
static void finish_jobs(void) {
    while (pending) join_job(pending->id);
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
    if (test == 'l') return integer(S_ISLNK(last_mode));
    return integer(test == 'f' ? S_ISREG(last_mode) : S_ISDIR(last_mode));
}
static V file_test(V path, int test) {
    struct stat st;
    const char *p = text(path);
    last_mode = 0;
    if (test == 'B') {
        FILE *fp = fopen(p, "rb");
        if (!fp) return 0;
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf), fp);
        fclose(fp);
        return integer(memchr(buf, 0, n) != 0);
    }
    if (test == 'l' ? lstat(p, &st) : stat(p, &st)) return integer(0);
    last_mode = st.st_mode;
    return mode_test(test);
}
);

/* The Linux and Darwin dirent ABIs place d_type immediately before
 * d_name. Only use it for an exact match of parent and basename, and
 * preserve lstat's non-following result for subsequent -d _ or -f _. */
static const char mpl_entry_link[] = MPL_C(
static V entry_link(Directory *dir, V path) {
    const char *root = dir->root, *p = text(path);
    size_t n = strlen(root);
    if (!strncmp(p, root, n) && p[n] == '/') p += n+1;
    else if (n != 1 || root[0] != '.') return file_test(path, 'l');
    if (strcmp(p, dir->name)) return file_test(path, 'l');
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
    FILE *p = popen(text(command), "r");
    if (!p) { status = integer(-1); return a; }
    V line;
    while ((line = read_line(p)) != 0) push(a, line);
    status = integer(pclose(p));
    return a;
}
);
#undef MPL_C
