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
