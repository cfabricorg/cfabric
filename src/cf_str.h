#ifndef CF_STR_H
#define CF_STR_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Borrowed text. The backing buffer must outlive the view. */
typedef struct {
    const char *ptr;
    size_t len;
} CfStr;

#define CF_STR_INIT(s) { ("" s), sizeof("" s) - 1 }
#define CF_STR_LIT(s) ((CfStr)CF_STR_INIT(s))
#define CF_STR_FMT(s) (int)(s).len, ((s).ptr ? (s).ptr : "")

static inline CfStr cf_str(const char *ptr, size_t len) {
    return (CfStr){ ptr, len };
}

static inline CfStr cf_str_between(const char *start, const char *end) {
    return cf_str(start, (size_t)(end - start));
}

static inline CfStr cf_str_cstr(const char *s) {
    return cf_str(s, strlen(s));
}

static inline CfStr cf_str_clip(CfStr s, size_t max_len) {
    if (s.len > max_len) s.len = max_len;
    return s;
}

static inline bool cf_str_eq(CfStr a, CfStr b) {
    return a.len == b.len && (!a.len || memcmp(a.ptr, b.ptr, a.len) == 0);
}

static inline bool cf_str_eq_n(const char *s, size_t len,
                               const char *lit, size_t lit_len) {
    return len == lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}

static inline bool cf_str_prefix_n(const char *s, size_t len,
                                   const char *lit, size_t lit_len) {
    return len >= lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}

static inline bool cf_str_prefix_gt_n(const char *s, size_t len,
                                      const char *lit, size_t lit_len) {
    return len > lit_len && (lit_len == 0 || memcmp(s, lit, lit_len) == 0);
}

static inline bool cf_str_suffix_n(const char *s, size_t len,
                                   const char *lit, size_t lit_len) {
    return len >= lit_len &&
           (lit_len == 0 || memcmp(s + (len - lit_len), lit, lit_len) == 0);
}

static inline bool cf_cstr_prefix_n(const char *s,
                                    const char *lit, size_t lit_len) {
    return lit_len == 0 || strncmp(s, lit, lit_len) == 0;
}

#define CF_STR_EQ_LIT(s, len, lit) \
    cf_str_eq_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define CF_STR_PREFIX_LIT(s, len, lit) \
    cf_str_prefix_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define CF_STR_PREFIX_GT_LIT(s, len, lit) \
    cf_str_prefix_gt_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define CF_STR_SUFFIX_LIT(s, len, lit) \
    cf_str_suffix_n((s), (len), ("" lit), sizeof("" lit) - 1)
#define CF_CSTR_PREFIX(s, lit) \
    cf_cstr_prefix_n((s), ("" lit), sizeof("" lit) - 1)

static inline uint64_t cf_str_hash_mix(uint64_t a, uint64_t b) {
    uint64_t product = (a ^ ((b << 40) | (b >> 24))) * (b ^ ((a << 39) | (a >> 25)));
    return product ^ (product >> 11);
}

/* Like SDB's short-string hash, mix the first and last words of the tail.
 * memcpy permits unaligned loads and never reads past a borrowed slice. */
static inline uint32_t cf_str_hash(CfStr s) {
    const uint64_t salt = UINT64_C(0x9e3779b97f4a7c15);
    uint64_t state = UINT64_C(0xc2b2ae3d27d4eb4f) ^ s.len;
    const char *ptr = s.ptr;
    size_t len = s.len;
    while (len > 16) {
        uint64_t first, second;
        memcpy(&first, ptr, sizeof(first));
        memcpy(&second, ptr + 8, sizeof(second));
        state = cf_str_hash_mix(first ^ salt, second ^ state);
        ptr += 16;
        len -= 16;
    }
    uint64_t a = 0, b = 0;
    if (len >= 8) {
        memcpy(&a, ptr, sizeof(a));
        memcpy(&b, ptr + len - 8, sizeof(b));
    } else if (len >= 4) {
        uint32_t first, last;
        memcpy(&first, ptr, sizeof(first));
        memcpy(&last, ptr + len - 4, sizeof(last));
        a = first;
        b = last;
    } else if (len) {
        a = ((uint32_t)(uint8_t)ptr[0] << 16) |
            ((uint32_t)(uint8_t)ptr[len / 2] << 8) | (uint8_t)ptr[len - 1];
    }
    uint64_t hash = cf_str_hash_mix(a ^ salt, b ^ state);
    return (uint32_t)(hash ^ (hash >> 32));
}

/* Copy to a C-string boundary. The caller provides room for len + 1 bytes. */
static inline CfStr cf_str_terminate(char *dst, CfStr s) {
    if (s.len) memcpy(dst, s.ptr, s.len);
    dst[s.len] = '\0';
    return cf_str(dst, s.len);
}

/* Copy at most cap - 1 bytes and return the number copied, excluding the NUL. */
static inline size_t cf_str_copy(char *dst, size_t cap, const char *src) {
    if (!cap) return 0;
    return cf_str_terminate(dst, cf_str_clip(cf_str_cstr(src), cap - 1)).len;
}

static inline void cf_str_concat(char *dst, size_t cap, const char *a, const char *b) {
    size_t n = cf_str_copy(dst, cap, a);
    cf_str_copy(dst + n, cap - n, b);
}

/* O(1) open-addressed index over a static table whose first field is CfStr.
 * slots[] must have power-of-2 length >= 2 * count (0 = empty, idx + 1 = entry). */
static inline void cf_str_index_build(uint8_t *slots, size_t slot_mask,
                                      const void *entries, size_t stride,
                                      size_t count) {
    const unsigned char *base = (const unsigned char *)entries;
    for (size_t i = 0; i < count; i++) {
        CfStr key;
        memcpy(&key, base + i * stride, sizeof(key));
        size_t pos = cf_str_hash(key) & slot_mask;
        while (slots[pos]) pos = (pos + 1) & slot_mask;
        slots[pos] = (uint8_t)(i + 1);
    }
}

static inline int cf_str_index_find(const uint8_t *slots, size_t slot_mask,
                                    const void *entries, size_t stride,
                                    CfStr needle) {
    const unsigned char *base = (const unsigned char *)entries;
    size_t pos = cf_str_hash(needle) & slot_mask;
    while (slots[pos]) {
        size_t idx = (size_t)slots[pos] - 1;
        CfStr key;
        memcpy(&key, base + idx * stride, sizeof(key));
        if (cf_str_eq(needle, key)) return (int)idx;
        pos = (pos + 1) & slot_mask;
    }
    return -1;
}

#endif
