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
static Page *pages;
static char *line_buf;
static size_t line_cap;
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
static V status;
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
static void prepare_pattern(Pattern *cache, V pattern, int fold) {
    const char *p = text(pattern);
    if (cache->pattern && !strcmp(text(cache->pattern), p)) return;
    cache->pattern = string(p);
    p = text(cache->pattern);
    cache->literal = !fold && !strchr(p, '\n') && cf_re_literal(&cache->lit, p, strlen(p));
    if (!cache->literal) {
        const char *err = cf_re_compile(&cache->d, p, strlen(p), fold);
        if (err) {
            fprintf(stderr, "invalid regex: %s\n", err);
            exit(2);
        }
        CfReDfa *d = &cache->d;
        unsigned char row[256];
        for (unsigned i = d->count; i > 0; i--) {
            unsigned base = (i-1)*d->width;
            for (unsigned c = 0; c < 256; c++) row[c] = d->next[base+d->classes[c]];
            memcpy(d->next + (i-1)*256, row, 256);
        }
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
    prepare_pattern(cache, pattern, fold);
    return integer(match_text(cache, text(subject)));
}
);

/* Regex-only counting consumes the entire stream. Carry incomplete records
 * across blocks. Preserve the newline for Perl anchors and explicit LF. */
static const char mpl_count_lines[] = MPL_C(
static V scan_stream(FILE *fp, Pattern *cache, V pattern, int fold, int invert,
                     char **buffer, size_t *capacity, char *scratch) {
    size_t cap = *capacity-1, used = 0;
    char *buf = *buffer;
    V hits = 0;
    int first = 1;
    for (;;) {
        size_t got = fread(buf+used, 1, cap-used, fp);
        used += got;
        if (!used) break;
        if (first) {
            if (scratch) {
                if (memchr(buf, 0, used < 8192 ? used : 8192)) return 0;
            } else prepare_pattern(cache, pattern, fold);
            first = 0;
        }
        buf[used] = 0;
        char *p = buf, *end = buf + used;
        while (p < end) {
            char *nl = memchr(p, 10, end-p);
            if (!nl && got) break;
            char *next = nl ? nl+1 : end;
            char save = *next;
            *next = 0;
            if (match_text(cache, p) != invert) hits++;
            *next = save;
            p = next;
        }
        if (!got) break;
        used = end-p;
        if (used && p != buf) memmove(buf, p, used);
        if (used == cap) {
            if (cap > ((size_t)-1)/2) exit(1);
            cap *= 2;
            char *next = buf == scratch ? malloc(cap+1) : realloc(buf, cap+1);
            if (!next) exit(1);
            if (buf == scratch) memcpy(next, buf, used);
            *capacity = cap+1;
            *buffer = next;
            buf = next;
        }
    }
    return hits;
}
static void count_lines(FILE *fp, Pattern *cache, V pattern, int fold, int invert, V *counter) {
    if (line_cap < 65537) {
        line_cap = 65537;
        line_buf = realloc(line_buf, line_cap);
        if (!line_buf) exit(1);
    }
    V hits = scan_stream(fp, cache, pattern, fold, invert, &line_buf, &line_cap, 0);
    while (hits > 0) { change(counter, 1, 0); hits--; }
}
);

/* Workers borrow immutable paths and a prepared pattern. Only the caller
 * touches the MiniPerl value pool. Stripes own disjoint result slots. */
static const char mpl_parallel_counts[] =
    "#include <pthread.h>\n#include <unistd.h>\n"
    MPL_C(
typedef struct {
    Pattern *pattern;
    char **paths;
    V *counts;
    V start, stride, n;
    char *scratch;
    pthread_t tid;
    int started;
} ScanJob;
static void *scan_worker(void *arg) {
    ScanJob *job = arg;
    char *buf = job->scratch;
    size_t cap = 65537;
    for (V i = job->start; i < job->n; i += job->stride) {
        FILE *fp = fopen(job->paths[i], "rb");
        V hits = -1;
        if (fp) {
            hits = scan_stream(fp, job->pattern, 0, 0, 0, &buf, &cap, job->scratch);
            if (ferror(fp)) hits = -1;
            fclose(fp);
        }
        job->counts[i] = integer(hits);
    }
    if (buf != job->scratch) free(buf);
    return 0;
}
static Array *count_matches(V pattern, V jobs, Array *files) {
    V n = files->len;
    V workers = (V)number(jobs);
    if (!workers) {
        workers = sysconf(_SC_NPROCESSORS_ONLN);
        if (workers < 1) workers = 1;
        if (workers > 32) workers = 32;
    }
    if (workers < 1 || workers > 32) {
        fprintf(stderr, "expected 0 to 32 workers\n");
        exit(2);
    }
    Pattern compiled = {0};
    prepare_pattern(&compiled, pattern, 0);
    Array *out = take(sizeof(Array));
    if (!n) return out;
    if (workers > n) workers = n;
    out->len = n;
    out->cap = n;
    out->items = take(n*sizeof(V));
    char **paths = take(n*sizeof(char *));
    for (V i = 0; i < n; i++) paths[i] = text(files->items[i]);
    ScanJob *pool = calloc(workers, sizeof(ScanJob) + 65537);
    if (!pool) exit(1);
    for (V i = 0; i < workers; i++) {
        ScanJob *job = &pool[i];
        job->pattern = &compiled;
        job->paths = paths;
        job->counts = out->items;
        job->start = i;
        job->stride = workers;
        job->n = n;
        job->scratch = (char *)(pool + workers) + i*65537;
        if (i+1 < workers && !pthread_create(&job->tid, 0, scan_worker, job)) job->started = 1;
        else scan_worker(job);
    }
    for (V i = 0; i < workers; i++)
        if (pool[i].started && pthread_join(pool[i].tid, 0)) exit(1);
    free(pool);
    return out;
}
);

static const char mpl_file_tests[] =
    "#include <sys/stat.h>\n"
    MPL_C(
static unsigned last_mode;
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
