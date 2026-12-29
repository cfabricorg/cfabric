/* Shared CFabric dynamic buffer / byte-string core.
 *
 * One CORE runtime implementation of a growable contiguous buffer.
 * Elements are opaque fixed-size byte cells (elem_size = 1 gives a byte
 * vector / UTF-8 String backing store). Native-only by construction:
 * never emitted for --verilog. */

typedef struct CfRtBuf {
    unsigned char *data;
    size_t len;
    size_t cap;
    size_t elem_size;
} CfRtBuf;

static void cf_buf_ensure(CfRtBuf *buf, size_t need) {
    if (need <= buf->cap) return;
    size_t ncap = buf->cap ? buf->cap : 4u;
    while (ncap < need) {
        if (ncap > ((size_t)-1) / 2u) abort();
        ncap *= 2u;
    }
    if (buf->elem_size && ncap > ((size_t)-1) / buf->elem_size) abort();
    unsigned char *p = (unsigned char *)realloc(buf->data, ncap * buf->elem_size);
    if (!p) abort();
    buf->data = p;
    buf->cap = ncap;
}

void *cfrt_buf_new(size_t elem_size, size_t cap) {
    if (elem_size == 0) abort();
    CfRtBuf *buf = (CfRtBuf *)calloc(1u, sizeof(CfRtBuf));
    if (!buf) abort();
    buf->elem_size = elem_size;
    if (cap > 0) cf_buf_ensure(buf, cap);
    return buf;
}

void cfrt_buf_free(void *handle) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (!buf) return;
    free(buf->data);
    free(buf);
}

size_t cfrt_buf_len(const void *handle) {
    const CfRtBuf *buf = (const CfRtBuf *)handle;
    return buf ? buf->len : 0u;
}

size_t cfrt_buf_cap(const void *handle) {
    const CfRtBuf *buf = (const CfRtBuf *)handle;
    return buf ? buf->cap : 0u;
}

void *cfrt_buf_data(void *handle) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    return buf ? buf->data : 0;
}

void cfrt_buf_clear(void *handle) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (buf) buf->len = 0u;
}

void cfrt_buf_push(void *handle, const void *elem) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (!buf || !elem) abort();
    cf_buf_ensure(buf, buf->len + 1u);
    unsigned char *dst = buf->data + buf->len * buf->elem_size;
    const unsigned char *src = (const unsigned char *)elem;
    for (size_t i = 0; i < buf->elem_size; i++) dst[i] = src[i];
    buf->len += 1u;
}

int cfrt_buf_pop(void *handle, void *out) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (!buf || buf->len == 0u) return 0;
    buf->len -= 1u;
    if (out) {
        const unsigned char *src = buf->data + buf->len * buf->elem_size;
        unsigned char *dst = (unsigned char *)out;
        for (size_t i = 0; i < buf->elem_size; i++) dst[i] = src[i];
    }
    return 1;
}

void *cfrt_buf_get(void *handle, size_t idx) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (!buf || idx >= buf->len) return 0;
    return buf->data + idx * buf->elem_size;
}

void cfrt_buf_push_bytes(void *handle, const void *bytes, size_t count) {
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (!buf || count == 0u) return;
    if (!bytes || buf->elem_size != 1u) abort();
    cf_buf_ensure(buf, buf->len + count);
    unsigned char *dst = buf->data + buf->len;
    const unsigned char *src = (const unsigned char *)bytes;
    for (size_t i = 0; i < count; i++) dst[i] = src[i];
    buf->len += count;
}

/* Vec-shaped helpers: the synthetic Rust Vec is a single handle field that
 * points at a CfRtBuf. These functions keep the lowered IR small. */
void *cf_vec_handle(void *field, size_t elem_size) {
    if (!field) return 0;
    void **slot = (void **)field;
    if (!*slot) *slot = cfrt_buf_new(elem_size ? elem_size : 1u, 0u);
    return *slot;
}

void cf_vec_init(void *field, size_t elem_size, size_t cap) {
    if (!field) return;
    void **slot = (void **)field;
    if (*slot) cfrt_buf_free(*slot);
    *slot = cfrt_buf_new(elem_size ? elem_size : 1u, cap);
}

size_t cf_vec_len(const void *field) {
    if (!field) return 0u;
    const void *handle = *(const void *const *)field;
    return handle ? cfrt_buf_len(handle) : 0u;
}

size_t cf_vec_cap(const void *field) {
    if (!field) return 0u;
    const void *handle = *(const void *const *)field;
    return handle ? cfrt_buf_cap(handle) : 0u;
}

void *cf_vec_data(const void *field) {
    if (!field) return 0;
    void *handle = *(void *const *)field;
    return handle ? cfrt_buf_data(handle) : 0;
}

void cf_vec_clear(void *field) {
    if (!field) return;
    void *handle = *(void **)field;
    if (handle) cfrt_buf_clear(handle);
}

void cf_vec_push(void *field, size_t elem_size, const void *elem) {
    void *handle = cf_vec_handle(field, elem_size);
    if (handle) cfrt_buf_push(handle, elem);
}

int cf_vec_pop(void *field, void *out) {
    if (!field) return 0;
    void *handle = *(void **)field;
    if (!handle) return 0;
    return cfrt_buf_pop(handle, out);
}

void *cf_vec_get(const void *field, size_t idx) {
    if (!field) return 0;
    void *handle = *(void *const *)field;
    if (!handle) return 0;
    return cfrt_buf_get(handle, idx);
}

void cf_vec_truncate(void *field, size_t n) {
    if (!field) return;
    CfRtBuf *buf = (CfRtBuf *)(*(void **)field);
    if (buf && n < buf->len) buf->len = n;
}

void cf_vec_resize(void *field, size_t elem_size, size_t n, const void *val) {
    void *handle = cf_vec_handle(field, elem_size);
    if (!handle) return;
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (n < buf->len) {
        buf->len = n;
        return;
    }
    while (buf->len < n) cfrt_buf_push(handle, val);
}

void cf_vec_extend_slice(void *field, size_t elem_size,
                           const void *src, size_t count) {
    void *handle = cf_vec_handle(field, elem_size);
    if (!handle || !src || count == 0u) return;
    CfRtBuf *buf = (CfRtBuf *)handle;
    cf_buf_ensure(buf, buf->len + count);
    unsigned char *dst = buf->data + buf->len * buf->elem_size;
    const unsigned char *in = (const unsigned char *)src;
    size_t bytes = count * buf->elem_size;
    for (size_t i = 0; i < bytes; i++) dst[i] = in[i];
    buf->len += count;
}

void cf_vec_append(void *dst_field, void *src_field, size_t elem_size) {
    if (!dst_field || !src_field || dst_field == src_field) return;
    void *src_handle = cf_vec_handle(src_field, elem_size);
    CfRtBuf *src = (CfRtBuf *)src_handle;
    if (!src || src->len == 0u) return;
    cf_vec_extend_slice(dst_field, elem_size, src->data, src->len);
    src->len = 0u;
}

void cf_vec_clone(void *dst_field, void *src_field, size_t elem_size) {
    if (!dst_field) return;
    *(void **)dst_field = NULL; /* destination slot may be uninitialized */
    size_t n = cf_vec_len(src_field);
    void *src_data = cf_vec_data(src_field);
    cf_vec_init(dst_field, elem_size, n);
    if (n && src_data)
        cf_vec_extend_slice(dst_field, elem_size, src_data, n);
}

void cf_vec_insert(void *field, size_t elem_size, size_t idx,
                     const void *val) {
    void *handle = cf_vec_handle(field, elem_size);
    if (!handle) return;
    CfRtBuf *buf = (CfRtBuf *)handle;
    if (idx > buf->len) idx = buf->len;
    cf_buf_ensure(buf, buf->len + 1u);
    unsigned char *data = buf->data;
    for (size_t i = buf->len; i > idx; i--) {
        unsigned char *dst = data + i * buf->elem_size;
        const unsigned char *src = data + (i - 1u) * buf->elem_size;
        for (size_t k = 0; k < buf->elem_size; k++) dst[k] = src[k];
    }
    unsigned char *dst = data + idx * buf->elem_size;
    const unsigned char *in = (const unsigned char *)val;
    for (size_t k = 0; k < buf->elem_size; k++) dst[k] = in[k];
    buf->len += 1u;
}

int cf_vec_remove(void *field, size_t elem_size, size_t idx,
                    void *out, int swap) {
    if (!field) return 0;
    CfRtBuf *buf = (CfRtBuf *)(*(void **)field);
    if (!buf || idx >= buf->len) return 0;
    unsigned char *data = buf->data;
    unsigned char *slot = data + idx * buf->elem_size;
    if (out) {
        unsigned char *dst = (unsigned char *)out;
        for (size_t k = 0; k < elem_size; k++) dst[k] = slot[k];
    }
    if (swap) {
        if (idx != buf->len - 1u) {
            unsigned char *last = data + (buf->len - 1u) * elem_size;
            for (size_t k = 0; k < elem_size; k++) slot[k] = last[k];
        }
    } else {
        for (size_t i = idx; i + 1u < buf->len; i++) {
            unsigned char *dst = data + i * elem_size;
            const unsigned char *src = data + (i + 1u) * elem_size;
            for (size_t k = 0; k < elem_size; k++) dst[k] = src[k];
        }
    }
    buf->len -= 1u;
    return 1;
}

void cf_vec_reverse(void *field, size_t elem_size) {
    if (!field) return;
    CfRtBuf *buf = (CfRtBuf *)(*(void **)field);
    if (!buf || buf->len < 2u) return;
    unsigned char *data = buf->data;
    for (size_t i = 0; i < buf->len / 2u; i++) {
        unsigned char *a = data + i * elem_size;
        unsigned char *b = data + (buf->len - 1u - i) * elem_size;
        for (size_t k = 0; k < elem_size; k++) {
            unsigned char tmp = a[k]; a[k] = b[k]; b[k] = tmp;
        }
    }
}

int cf_vec_contains(const void *field, size_t elem_size, const void *needle) {
    if (!field || !needle) return 0;
    const CfRtBuf *buf = (const CfRtBuf *)(*(void *const *)field);
    if (!buf) return 0;
    const unsigned char *need = (const unsigned char *)needle;
    for (size_t i = 0; i < buf->len; i++) {
        const unsigned char *p = buf->data + i * elem_size;
        bool same = true;
        for (size_t k = 0; k < elem_size; k++) {
            if (p[k] != need[k]) { same = false; break; }
        }
        if (same) return 1;
    }
    return 0;
}

void *cf_vec_into_boxed_slice(void *field) {
    if (!field) return 0;
    void **slot = (void **)field;
    CfRtBuf *buf = (CfRtBuf *)(*slot);
    if (!buf) return 0;
    unsigned char **pair = (unsigned char **)calloc(1u, sizeof(unsigned char *) + sizeof(size_t));
    if (!pair) abort();
    pair[0] = buf->data;
    *(size_t *)(pair + 1) = buf->len;
    buf->data = 0;
    cfrt_buf_free(buf);
    *slot = 0;
    return pair;
}

void *cf_box_clone_slice(const void *pair_ptr, size_t elem_size) {
    if (!pair_ptr) return 0;
    unsigned char *const *pair = (unsigned char *const *)pair_ptr;
    const unsigned char *data = pair[0];
    size_t len = *(const size_t *)(pair + 1);
    unsigned char **out =
        (unsigned char **)calloc(1u, sizeof(unsigned char *) + sizeof(size_t));
    if (!out) abort();
    size_t bytes = len * (elem_size ? elem_size : 1u);
    unsigned char *copy = (unsigned char *)calloc(1u, bytes ? bytes : 1u);
    if (!copy) abort();
    if (bytes && data)
        for (size_t i = 0; i < bytes; i++) copy[i] = data[i];
    out[0] = copy;
    *(size_t *)(out + 1) = len;
    return out;
}

void cf_vec_push_bits(void *field, size_t elem_size,
                        unsigned long long bits) {
    cf_vec_push(field, elem_size, &bits);
}

/* Repeat-initialize a freshly zeroed Vec field (same ownership contract as
 * cf_vec_init, but one allocation plus a tight fill loop instead of a
 * per-element call through cf_vec_push). */
void cf_vec_repeat_bits(void *field, size_t elem_size, size_t count,
                        unsigned long long bits) {
    if (!field) return;
    size_t esz = elem_size ? elem_size : 1u;
    CfRtBuf *buf = (CfRtBuf *)cfrt_buf_new(esz, count);
    *(void **)field = buf;
    buf->len = count;
    unsigned char *dst = buf->data;
    if (!dst || count == 0u) return;
    if (esz == 1u) {
        unsigned char v = (unsigned char)bits;
        for (size_t i = 0; i < count; i++) dst[i] = v;
    } else if (esz == 2u) {
        unsigned short v = (unsigned short)bits;
        for (size_t i = 0; i < count; i++) ((unsigned short *)dst)[i] = v;
    } else if (esz == 4u) {
        unsigned int v = (unsigned int)bits;
        for (size_t i = 0; i < count; i++) ((unsigned int *)dst)[i] = v;
    } else if (esz == 8u) {
        unsigned long long v = bits;
        for (size_t i = 0; i < count; i++) ((unsigned long long *)dst)[i] = v;
    } else {
        for (size_t i = 0; i < count; i++) {
            unsigned char *out = dst + i * esz;
            for (size_t k = 0; k < esz; k++)
                out[k] = k < 8u ? (unsigned char)(bits >> (8u * k)) : 0;
        }
    }
}

void cf_vec_repeat(void *field, size_t elem_size, size_t count,
                   const void *elem) {
    if (!field) return;
    size_t esz = elem_size ? elem_size : 1u;
    CfRtBuf *buf = (CfRtBuf *)cfrt_buf_new(esz, count);
    *(void **)field = buf;
    buf->len = count;
    unsigned char *dst = buf->data;
    if (!dst || !elem || count == 0u) return;
    const unsigned char *src = (const unsigned char *)elem;
    if (esz == 1u) {
        unsigned char v = src[0];
        for (size_t i = 0; i < count; i++) dst[i] = v;
    } else if (esz == 2u) {
        unsigned short v = *(const unsigned short *)src;
        for (size_t i = 0; i < count; i++) ((unsigned short *)dst)[i] = v;
    } else if (esz == 4u) {
        unsigned int v = *(const unsigned int *)src;
        for (size_t i = 0; i < count; i++) ((unsigned int *)dst)[i] = v;
    } else if (esz == 8u) {
        unsigned long long v = *(const unsigned long long *)src;
        for (size_t i = 0; i < count; i++) ((unsigned long long *)dst)[i] = v;
    } else {
        for (size_t i = 0; i < count; i++) {
            unsigned char *out = dst + i * esz;
            for (size_t k = 0; k < esz; k++) out[k] = src[k];
        }
    }
}

/* HashMap core: open-addressing table of heap-copied key/value byte
 * blobs. Keys are compared by content (length + bytes), so &str keys
 * hash equal across distinct buffers with the same text. */
typedef struct {
    unsigned char *key;
    size_t klen;
    unsigned char *val;
    unsigned char state; /* 0 empty, 1 occupied, 2 tombstone */
} CfMapEntry;

typedef struct {
    CfMapEntry *entries;
    size_t cap; /* power of two */
    size_t len;
    size_t vsz;
    int order_kind; /* 0 unordered; >0 deterministic key ordering mode */
    int order_field_count;
    struct { size_t off; size_t sz; int kind; } order_fields[8];
    int (*cmp_fn)(const void *, const void *);
} CfMap;

static unsigned long long cf_map_hash(const unsigned char *p, size_t n) {
    unsigned long long h = 1469598103934665603ull ^ (unsigned long long)n;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned long long)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void cf_map_bytes_copy(unsigned char *dst, const unsigned char *src,
                              size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = src[i];
}

static int cf_map_bytes_cmp(const unsigned char *a, size_t an,
                            const unsigned char *b, size_t bn) {
    size_t n = an < bn ? an : bn;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return an < bn ? -1 : an > bn ? 1 : 0;
}

/* Compare two map keys according to the compile-time ordering mode selected
 * by the frontend. Modes 2..5 are unsigned 8/16/32/64-bit scalars and 6..9
 * are the corresponding signed values; all other ordered modes sort raw key
 * bytes lexicographically (strings and tuple/byte keys). */
static int cf_map_scalar_cmp(const unsigned char *ap, size_t an,
                             const unsigned char *bp, size_t bn, int kind) {
    if (!(kind >= 2 && kind <= 9 && an == bn && an <= 8))
        return cf_map_bytes_cmp(ap, an, bp, bn);
    if (kind >= 2 && kind <= 5) {
        uint64_t av = 0, bv = 0;
        for (size_t i = 0; i < an; i++) {
            av |= (uint64_t)ap[i] << (i * 8);
            bv |= (uint64_t)bp[i] << (i * 8);
        }
        return av < bv ? -1 : av > bv ? 1 : 0;
    }
    uint64_t au = 0, bu = 0;
    for (size_t i = 0; i < an; i++) {
        au |= (uint64_t)ap[i] << (i * 8);
        bu |= (uint64_t)bp[i] << (i * 8);
    }
    if (an > 0 && an < 8) {
        uint64_t sign = (uint64_t)1 << (an * 8 - 1);
        uint64_t mask = ~(((uint64_t)1 << (an * 8)) - 1);
        if (au & sign) au |= mask;
        if (bu & sign) bu |= mask;
    }
    uint64_t sign64 = (uint64_t)1 << 63;
    uint64_t ka = au ^ sign64, kb = bu ^ sign64;
    return ka < kb ? -1 : ka > kb ? 1 : 0;
}

static int cf_map_key_cmp(const CfMap *m, const CfMapEntry *a,
                          const CfMapEntry *b, int kind) {
    if (m && m->cmp_fn) {
        int r = m->cmp_fn(a->key, b->key);
        return r < 1 ? -1 : r > 1 ? 1 : 0;
    }
    if (kind == 100 && m && m->order_field_count > 0) {
        for (int fi = 0; fi < m->order_field_count; fi++) {
            size_t off = m->order_fields[fi].off;
            size_t sz = m->order_fields[fi].sz;
            const unsigned char *ap = off <= a->klen ? a->key + off : a->key;
            const unsigned char *bp = off <= b->klen ? b->key + off : b->key;
            size_t an = off + sz <= a->klen ? sz : 0;
            size_t bn = off + sz <= b->klen ? sz : 0;
            int c = cf_map_scalar_cmp(ap, an, bp, bn,
                                      m->order_fields[fi].kind);
            if (c) return c;
        }
        return 0;
    }
    return cf_map_scalar_cmp(a->key, a->klen, b->key, b->klen, kind);
}

static int cf_map_key_eq(const CfMapEntry *e, const unsigned char *k,
                         size_t klen) {
    if (e->klen != klen) return 0;
    for (size_t i = 0; i < klen; i++)
        if (e->key[i] != k[i]) return 0;
    return 1;
}

static CfMapEntry *cf_map_find_slot(CfMap *m, const unsigned char *k,
                                    size_t klen, int for_insert) {
    if (!m || !m->cap) return 0;
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)cf_map_hash(k, klen) & mask;
    CfMapEntry *tomb = 0;
    for (size_t probe = 0; probe < m->cap; probe++) {
        CfMapEntry *e = &m->entries[idx];
        if (e->state == 0) return for_insert && tomb ? tomb : e;
        if (e->state == 2 && !tomb) tomb = e;
        if (e->state == 1 && cf_map_key_eq(e, k, klen)) return e;
        idx = (idx + 1u) & mask;
    }
    return tomb;
}

static void cf_map_grow(CfMap *m) {
    size_t ncap = m->cap ? m->cap * 2u : 16u;
    CfMapEntry *old = m->entries;
    size_t ocap = m->cap;
    CfMapEntry *ne =
        (CfMapEntry *)calloc(ncap, sizeof(CfMapEntry));
    if (!ne) abort();
    m->entries = ne;
    m->cap = ncap;
    for (size_t i = 0; i < ocap; i++) {
        if (old[i].state != 1) continue;
        CfMapEntry *slot = cf_map_find_slot(m, old[i].key, old[i].klen, 1);
        *slot = old[i];
    }
    free(old);
}

void *cf_map_new(size_t ksz, size_t vsz) {
    (void)ksz;
    CfMap *m = (CfMap *)calloc(1u, sizeof(CfMap));
    if (!m) abort();
    m->vsz = vsz ? vsz : 8u;
    m->cap = 16u;
    m->entries = (CfMapEntry *)calloc(m->cap, sizeof(CfMapEntry));
    if (!m->entries) abort();
    return m;
}

static unsigned char *cf_map_dup(const unsigned char *src, size_t n) {
    unsigned char *p =
        (unsigned char *)calloc(1u, n ? n : 1u);
    if (!p) abort();
    if (n) cf_map_bytes_copy(p, src, n);
    return p;
}

int cf_map_insert(void *map, const void *kdata, size_t klen,
                  const void *vptr, void *old_out) {
    CfMap *m = (CfMap *)map;
    if (!m || !kdata) abort();
    if ((m->len + 1u) * 10u > m->cap * 7u) cf_map_grow(m);
    CfMapEntry *slot =
        cf_map_find_slot(m, (const unsigned char *)kdata, klen, 1);
    if (!slot) abort();
    if (slot->state == 1) {
        if (old_out)
            cf_map_bytes_copy((unsigned char *)old_out, slot->val, m->vsz);
        cf_map_bytes_copy(slot->val, (const unsigned char *)vptr, m->vsz);
        return 1;
    }
    slot->key = cf_map_dup((const unsigned char *)kdata, klen);
    slot->klen = klen;
    slot->val = cf_map_dup((const unsigned char *)vptr, m->vsz);
    slot->state = 1;
    m->len++;
    return 0;
}

void *cf_map_get(void *map, const void *kdata, size_t klen) {
    CfMap *m = (CfMap *)map;
    if (!m || !kdata) return 0;
    CfMapEntry *slot =
        cf_map_find_slot(m, (const unsigned char *)kdata, klen, 0);
    if (!slot || slot->state != 1) return 0;
    return slot->val;
}

int cf_map_remove(void *map, const void *kdata, size_t klen, void *out) {
    CfMap *m = (CfMap *)map;
    if (!m || !kdata) return 0;
    CfMapEntry *slot =
        cf_map_find_slot(m, (const unsigned char *)kdata, klen, 0);
    if (!slot || slot->state != 1) return 0;
    if (out) cf_map_bytes_copy((unsigned char *)out, slot->val, m->vsz);
    free(slot->key);
    free(slot->val);
    slot->key = 0;
    slot->val = 0;
    slot->klen = 0;
    slot->state = 2;
    m->len--;
    return 1;
}

size_t cf_map_len(void *map) {
    CfMap *m = (CfMap *)map;
    return m ? m->len : 0u;
}

static CfMapEntry *cf_map_entry_at(CfMap *m, size_t ordinal) {
    if (!m || ordinal >= m->len) return 0;
    if (m->order_kind == 0) {
        size_t seen = 0;
        for (size_t i = 0; i < m->cap; i++) {
            if (m->entries[i].state != 1) continue;
            if (seen++ == ordinal) return &m->entries[i];
        }
        return 0;
    }
    for (size_t i = 0; i < m->cap; i++) {
        if (m->entries[i].state != 1) continue;
        size_t rank = 0;
        for (size_t j = 0; j < m->cap; j++) {
            if (i == j || m->entries[j].state != 1) continue;
            if (cf_map_key_cmp(m, &m->entries[j], &m->entries[i],
                               m->order_kind) < 0)
                rank++;
        }
        if (rank == ordinal) return &m->entries[i];
    }
    return 0;
}

void cf_map_set_order(void *map, int kind) {
    CfMap *m = (CfMap *)map;
    if (m) {
        m->order_kind = kind;
        m->order_field_count = 0;
    }
}

void cf_map_set_cmp(void *map, int (*fn)(const void *, const void *)) {
    CfMap *m = (CfMap *)map;
    if (m) m->cmp_fn = fn;
}

void cf_map_add_order_field(void *map, int off, int size, int kind) {
    CfMap *m = (CfMap *)map;
    if (!m || m->order_kind != 100 || m->order_field_count >= 8) return;
    int fi = m->order_field_count++;
    m->order_fields[fi].off = (size_t)off;
    m->order_fields[fi].sz = (size_t)size;
    m->order_fields[fi].kind = kind;
}

void *cf_map_key_at(void *map, size_t ordinal, size_t *klen_out) {
    CfMapEntry *e = cf_map_entry_at((CfMap *)map, ordinal);
    if (!e) return 0;
    if (klen_out) *klen_out = e->klen;
    return e->key;
}

void *cf_map_val_at(void *map, size_t ordinal) {
    CfMapEntry *e = cf_map_entry_at((CfMap *)map, ordinal);
    return e ? e->val : 0;
}

size_t cf_map_bound(void *map, const void *kdata, size_t klen,
                    int include_equal) {
    CfMap *m = (CfMap *)map;
    if (!m || !m->entries) return 0;
    CfMapEntry tmp;
    tmp.key = (unsigned char *)kdata;
    tmp.klen = klen;
    tmp.val = 0;
    tmp.state = 0;
    size_t cnt = 0;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->entries[i].state != 1) continue;
        int c = cf_map_key_cmp(m, &m->entries[i], &tmp, m->order_kind);
        if (c < 0 || (include_equal && c == 0)) cnt++;
    }
    return cnt;
}

void cf_map_clear(void *map) {
    CfMap *m = (CfMap *)map;
    if (!m) return;
    for (size_t i = 0; i < m->cap; i++) {
        free(m->entries[i].key);
        free(m->entries[i].val);
    }
    for (size_t i = 0; i < m->cap; i++) {
        m->entries[i].key = 0;
        m->entries[i].val = 0;
        m->entries[i].klen = 0;
        m->entries[i].state = 0;
    }
    m->len = 0;
}
