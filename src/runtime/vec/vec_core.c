/* Shared CFabric dynamic 64-bit value vector core.
 *
 * Language-agnostic growable array for Python lists, JS arrays, Lua tables,
 * Ruby arrays, or any frontend storing 64-bit tagged values or pointers. */

typedef struct CfRtVec {
    uint64_t *items;
    uint64_t len;
    uint64_t cap;
} CfRtVec;

static void cf_vec_reserve(CfRtVec *v, uint64_t need) {
    if (need <= v->cap) return;
    uint64_t ncap = v->cap ? v->cap : 8u;
    while (ncap < need) {
        if (ncap > (~(uint64_t)0) / 2u) abort();
        ncap *= 2u;
    }
    uint64_t *grown = (uint64_t *)realloc(v->items, (size_t)ncap * sizeof(uint64_t));
    if (!grown) abort();
    v->items = grown;
    v->cap = ncap;
}

void *cfrt_vec_create(uint64_t init_cap) {
    CfRtVec *v = (CfRtVec *)calloc(1, sizeof(CfRtVec));
    if (!v) abort();
    if (init_cap > 0) cf_vec_reserve(v, init_cap);
    return v;
}

void cfrt_vec_free(void *vec) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v) return;
    free(v->items);
    free(v);
}

uint64_t cfrt_vec_len(void *vec) {
    CfRtVec *v = (CfRtVec *)vec;
    return v ? v->len : 0u;
}

uint64_t cfrt_vec_get(void *vec, uint64_t index) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v || index >= v->len) return 0u;
    return v->items[index];
}

void cfrt_vec_set(void *vec, uint64_t index, uint64_t value) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v || index >= v->len) return;
    v->items[index] = value;
}

void cfrt_vec_push(void *vec, uint64_t value) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v) abort();
    cf_vec_reserve(v, v->len + 1u);
    v->items[v->len++] = value;
}

uint64_t cfrt_vec_pop(void *vec) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v || v->len == 0u) return 0u;
    return v->items[--v->len];
}

void cfrt_vec_clear(void *vec) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v) return;
    v->len = 0u;
}

void cfrt_vec_reverse(void *vec) {
    CfRtVec *v = (CfRtVec *)vec;
    if (!v || v->len < 2u) return;
    uint64_t i = 0u, j = v->len - 1u;
    while (i < j) {
        uint64_t tmp = v->items[i];
        v->items[i] = v->items[j];
        v->items[j] = tmp;
        i++;
        j--;
    }
}

void cfrt_vec_extend(void *vec, void *other) {
    CfRtVec *dst = (CfRtVec *)vec;
    CfRtVec *src = (CfRtVec *)other;
    if (!dst || !src || src->len == 0u) return;
    cf_vec_reserve(dst, dst->len + src->len);
    memcpy(dst->items + dst->len, src->items, (size_t)src->len * sizeof(uint64_t));
    dst->len += src->len;
}

void *cfrt_vec_slice(void *vec, uint64_t start_raw, uint64_t stop_raw, uint64_t step_raw) {
    CfRtVec *src = (CfRtVec *)vec;
    CfRtVec *dst = (CfRtVec *)cfrt_vec_create(0);
    if (!src || src->len == 0u) return dst;
    long long len = (long long)src->len;
    long long step = (long long)step_raw;
    if (step == 0) return dst;
    long long start = (long long)start_raw;
    long long stop = (long long)stop_raw;
    if (start < 0) start += len;
    if (stop < 0) stop += len;
    if (step > 0) {
        if (start < 0) start = 0;
        if (start > len) start = len;
        if (stop < 0) stop = 0;
        if (stop > len) stop = len;
        for (long long i = start; i < stop; i += step)
            cfrt_vec_push(dst, src->items[(uint64_t)i]);
    } else {
        if (start < -1) start = -1;
        if (start >= len) start = len - 1;
        if (stop < -1) stop = -1;
        if (stop >= len) stop = len - 1;
        for (long long i = start; i > stop; i += step)
            cfrt_vec_push(dst, src->items[(uint64_t)i]);
    }
    return dst;
}
