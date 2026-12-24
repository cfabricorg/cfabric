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
