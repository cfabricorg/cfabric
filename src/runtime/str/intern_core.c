/* Shared CFabric string interning table core.
 *
 * Returns canonical NUL-terminated heap strings so identifiers, attribute
 * names, and map keys can use O(1) pointer equality across dynamic frontends. */

typedef struct CfInternEntry {
    char *str;
    uint64_t len;
    uint64_t hash;
    uint32_t used;
} CfInternEntry;

typedef struct CfInternTable {
    CfInternEntry *entries;
    uint64_t cap;
    uint64_t count;
} CfInternTable;

static uint64_t cf_intern_hash(const unsigned char *s, uint64_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (uint64_t i = 0; i < n; i++) {
        h ^= (uint64_t)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1u;
}

static int cf_intern_eq(const char *a, uint64_t alen, const unsigned char *b, uint64_t blen) {
    if (alen != blen) return 0;
    for (uint64_t i = 0; i < alen; i++) {
        if ((unsigned char)a[i] != b[i]) return 0;
    }
    return 1;
}

static void cf_intern_grow(CfInternTable *t) {
    uint64_t ncap = t->cap ? t->cap * 2u : 32u;
    CfInternEntry *ne = (CfInternEntry *)calloc((size_t)ncap, sizeof(CfInternEntry));
    if (!ne) abort();
    uint64_t mask = ncap - 1u;
    for (uint64_t i = 0; i < t->cap; i++) {
        if (!t->entries[i].used) continue;
        uint64_t slot = t->entries[i].hash & mask;
        while (ne[slot].used) slot = (slot + 1u) & mask;
        ne[slot] = t->entries[i];
    }
    free(t->entries);
    t->entries = ne;
    t->cap = ncap;
}

void *cfrt_intern_create(void) {
    CfInternTable *t = (CfInternTable *)calloc(1, sizeof(CfInternTable));
    if (!t) abort();
    return t;
}

void cfrt_intern_free(void *tbl) {
    CfInternTable *t = (CfInternTable *)tbl;
    if (!t) return;
    for (uint64_t i = 0; i < t->cap; i++) {
        if (t->entries[i].used) free(t->entries[i].str);
    }
    free(t->entries);
    free(t);
}

void *cfrt_intern_get(void *tbl, const void *ptr, uint64_t len) {
    CfInternTable *t = (CfInternTable *)tbl;
    if (!t) abort();
    const unsigned char *bytes = (const unsigned char *)ptr;
    uint64_t hash = cf_intern_hash(bytes, len);
    if ((t->count + 1u) * 10u >= t->cap * 7u) cf_intern_grow(t);
    uint64_t mask = t->cap - 1u;
    uint64_t slot = hash & mask;
    while (t->entries[slot].used) {
        if (t->entries[slot].hash == hash &&
            cf_intern_eq(t->entries[slot].str, t->entries[slot].len, bytes, len)) {
            return t->entries[slot].str;
        }
        slot = (slot + 1u) & mask;
    }
    char *copy = (char *)malloc((size_t)len + 1u);
    if (!copy) abort();
    for (uint64_t i = 0; i < len; i++) copy[i] = (char)bytes[i];
    copy[len] = '\0';
    t->entries[slot].str = copy;
    t->entries[slot].len = len;
    t->entries[slot].hash = hash;
    t->entries[slot].used = 1u;
    t->count++;
    return copy;
}
