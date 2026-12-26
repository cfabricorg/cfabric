/* One-word integer ABI. The lowest 2^32 signed values encode indices into
 * a per-program table, never pointers. Those integers themselves are boxed.
 * Immutable results can be shared by locals, containers and function calls. */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

typedef struct {
    uint32_t length, negative;
    uint32_t hash, next;
    uint64_t born;
    uint32_t marked;
    size_t bytes;
    /* A Python numeric slot can change type during a loop or a call. */
    uint32_t floating;
    double real;
    uint32_t words[];
} CfBigInt;

static CfBigInt *bi_new(size_t words) {
    if (words > 0x7ffffff) abort();
    size_t bytes = sizeof(CfBigInt) + words * sizeof(uint32_t);
    CfBigInt *b = malloc(bytes);
    if (!b) abort();
    memset(b, 0, bytes);
    b->bytes = bytes;
    return b;
}

static void bi_drop(CfBigInt *b) { free(b); }
#include "bigint.h"

static CfBigInt **bi_table;
static size_t bi_used, bi_capacity, bi_next_free;
static uint64_t bi_clock, bi_bytes, bi_threshold;
/* Intern normalized integers so dictionaries and sets can continue to
 * compare one-word keys directly. Bucket links are one-based indices. */
static uint32_t *bi_buckets;

static uint32_t bi_hash(const CfBigInt *b) {
    uint32_t hash = 2166136261u ^ b->negative;
    for (uint32_t i = 0; i < b->length; i++)
        hash = (hash ^ b->words[i]) * 16777619u;
    return hash;
}

static void bi_link(uint32_t index) {
    CfBigInt *b = bi_table[index];
    uint32_t slot = b->hash & (bi_capacity - 1);
    b->next = bi_buckets[slot];
    bi_buckets[slot] = index + 1;
}

static int bi_handle(long long x) {
    return ((uint64_t)x >> 32) == 0x80000000u;
}

static CfBigInt *bi_unpack(long long x) {
    if (!bi_handle(x)) return bi_small(x < 0 ? 0ull - (uint64_t)x : (uint64_t)x, x < 0);
    if ((uint32_t)x >= bi_used || !bi_table[(uint32_t)x]) abort();
    return bi_table[(uint32_t)x];
}

static long long bi_pack(CfBigInt *b) {
    if (!b) abort();
    if (!b->floating && b->length <= 2) {
        uint64_t mag = bi_word(b);
        if (mag <= 0x7fffffffffffffffull) {
            long long x = (long long)mag;
            if (b->negative) x = -x;
            if (!bi_handle(x)) {
                bi_drop(b);
                return x;
            }
        }
    }
    b->hash = bi_hash(b);
    if (bi_capacity) {
        uint32_t link = bi_buckets[b->hash & (bi_capacity - 1)];
        while (link) {
            CfBigInt *other = bi_table[link - 1];
            if (other->hash == b->hash && other->floating == b->floating && !bi_compare(other, b)) {
                bi_drop(b);
                return (long long)(0x8000000000000000ull + (link - 1));
            }
            link = other->next;
        }
    }
    while (bi_next_free < bi_used && bi_table[bi_next_free]) bi_next_free++;
    if (bi_next_free == bi_capacity) {
        if (bi_capacity >= 0x10000000u) abort();
        bi_capacity = bi_capacity ? bi_capacity * 2 : 32;
        CfBigInt **table = malloc(bi_capacity * sizeof(CfBigInt *));
        if (!table) abort();
        if (bi_used) memcpy(table, bi_table, bi_used * sizeof(CfBigInt *));
        free(bi_table);
        bi_table = table;
        free(bi_buckets);
        bi_buckets = malloc(bi_capacity * sizeof(uint32_t));
        if (!bi_buckets) abort();
        memset(bi_buckets, 0, bi_capacity * sizeof(uint32_t));
        for (uint32_t i = 0; i < bi_used; i++) bi_link(i);
    }
    uint32_t index = bi_next_free++;
    if (index == bi_used) bi_used++;
    b->born = ++bi_clock;
    bi_bytes += b->bytes;
    bi_table[index] = b;
    bi_link(index);
    return (long long)(0x8000000000000000ull + index);
}

static int bi_real(long long x) {
    return bi_handle(x) && bi_unpack(x)->floating;
}

long long cfrt_bigint_box_float(double v) {
    CfBigInt *b = bi_new(2);
    b->floating = 1;
    b->real = v;
    b->length = 2;
    memcpy(b->words, &v, sizeof(double));
    return bi_pack(b);
}

#include "bigint_gc.h"

long long cfrt_bigint_clear(void) {
    bi_forget_containers();
    bi_next_free = 0;
    bi_clock = bi_bytes = bi_threshold = bi_last_sweep = 0;
    while (bi_used) bi_drop(bi_table[--bi_used]);
    free(bi_table);
    bi_table = 0;
    free(bi_buckets);
    bi_buckets = 0;
    bi_capacity = 0;
    return 0;
}

long long cfrt_bigint_parse(const char *s) {
    size_t n = 0;
    unsigned neg, radix;
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    neg = *s == '-';
    if (neg || *s == '+') s++;
    radix = *s == '0' ? bi_prefix(s[1]) : 0;
    if (radix) s += 2;
    else radix = 10;
    while (s[n]) n++;
    CfBigInt *b = bi_new((n + 7) / 8);
    while (*s) {
        unsigned c = *s++;
        if (c == '_') continue;
        unsigned d = bi_digit(c);
        if (d >= radix) break;
        bi_append(b, radix, d);
    }
    b->negative = neg && b->length;
    return bi_pack(b);
}

char *cfrt_bigint_text(long long x) {
    CfBigInt *a = bi_unpack(x);
    if (a->floating) {
        char *buf = malloc(64);
        if (!buf) abort();
        for (int digits = 1; digits <= 17; digits++) {
            snprintf(buf, 64, "%.*g", digits, a->real);
            if (strtod(buf, 0) == a->real) break;
        }
        if (a->real > -1e16 && a->real < 1e16 && a->real == floor(a->real))
            snprintf(buf, 64, "%.1f", a->real);
        return buf;
    }
    CfBigInt *b = bi_handle(x) ? bi_copy(a) : a;
    char *s = malloc((size_t)b->length * 10 + 3);
    if (!s) abort();
    size_t n = 0;
    if (b->negative) s[n++] = '-';
    size_t i = n;
    do {
        s[n++] = '0' + bi_div_small(b->words, b->length, 10);
        bi_normalize(b);
    } while (b->length);
    bi_drop(b);
    s[n] = 0;
    while (i < --n) {
        char c = s[i];
        s[i++] = s[n];
        s[n] = c;
    }
    return s;
}

double cfrt_bigint_float(long long x) {
    if (!bi_handle(x)) return (double)x;
    if (bi_real(x)) return bi_unpack(x)->real;
    if (bi_unpack(x)->length > 32) return bi_unpack(x)->negative ? -1.0 / 0.0 : 1.0 / 0.0;
    char *text = cfrt_bigint_text(x);
    double v = strtod(text, 0);
    free(text);
    return v;
}

/* Scale by exact powers of two before truncation, so out-of-range floats
 * never reach a signed integer cast or accidentally become table indices. */
static CfBigInt *bi_truncate(double v) {
    unsigned neg = v < 0;
    if (neg) v = -v;
    if (!(v <= 1.7976931348623157e308)) abort();
    if (v < 4611686018427387904.0) return bi_small((long long)v, neg);
    unsigned shift = 0;
    while (v >= 4611686018427387904.0) {
        v *= 0.5;
        shift++;
    }
    CfBigInt *a = bi_small((long long)v, neg);
    CfBigInt *b = bi_small(shift, 0);
    CfBigInt *r = bi_shift(a, b, 1);
    bi_drop(a);
    bi_drop(b);
    return r;
}

long long cfrt_bigint_from_float(double v) {
    return bi_pack(bi_truncate(v));
}

/* Compare to the exact integral part, then break ties with the fraction.
 * Binary64 has no fractional bits left at magnitudes of 2^52 or more. */
long long cfrt_bigint_compare_float(long long x, double y, long long op) {
    int cmp;
    if (y != y) return op == '!';
    if (bi_real(x)) {
        double v = bi_unpack(x)->real;
        if (v != v) return op == '!';
        cmp = (v > y) - (v < y);
    } else if (y > 1.7976931348623157e308) cmp = -1;
    else if (y < -1.7976931348623157e308) cmp = 1;
    else {
        CfBigInt *a = bi_unpack(x);
        CfBigInt *b = bi_truncate(y);
        cmp = bi_compare(a, b);
        bi_drop(b);
        if (!bi_handle(x)) bi_drop(a);
        if (!cmp && y > -4503599627370496.0 && y < 4503599627370496.0) {
            double whole = (double)(long long)y;
            cmp = (whole > y) - (whole < y);
        }
    }
    if (op == '=') return cmp == 0;
    if (op == '!') return cmp != 0;
    if (op == '<') return cmp < 0;
    if (op == '>') return cmp > 0;
    if (op == 'l') return cmp <= 0;
    return cmp >= 0;
}

static long long bi_bits(const CfBigInt *b) {
    long long n = (long long)(b->length - 1) * 32;
    uint32_t high = b->words[b->length - 1];
    while (high) {
        high >>= 1;
        n++;
    }
    return n;
}

/* Retain one or two guard bits and use the exact remainder for ties.
 * At the subnormal boundary round directly to multiples of 2^-1074. */
static double bi_ratio(const CfBigInt *a, const CfBigInt *b) {
    if (!a->length) return 0.0;
    long long exponent = bi_bits(a) - bi_bits(b);
    if (exponent > 1024) return 1.0 / 0.0;
    if (exponent < -1075) return 0.0;
    int scale = exponent - 54;
    if (scale < -1075) scale = -1075;
    CfBigInt *shift = bi_small(scale < 0 ? -scale : scale, 0);
    CfBigInt *scaled = bi_shift(scale < 0 ? a : b, shift, 1);
    bi_drop(shift);
    const CfBigInt *num = scale < 0 ? scaled : a;
    const CfBigInt *den = scale < 0 ? b : scaled;
    CfBigInt *q = bi_divide(num, den, 0);
    uint64_t bits = bi_word(q);
    bi_drop(q);
    unsigned discard = bits >= (1ull << 54) ? 2 : 1;
    unsigned half = 1u << (discard - 1);
    unsigned tail = bits & (2 * half - 1);
    bits >>= discard;
    if (tail == half) {
        CfBigInt *rem = bi_divide(num, den, 1);
        if (rem->length || (bits & 1)) bits++;
        bi_drop(rem);
    } else if (tail > half) bits++;
    bi_drop(scaled);
    return ldexp((double)(long long)bits, scale + (int)discard);
}

double cfrt_bigint_ratio(long long x, long long y) {
    if (bi_real(x) || bi_real(y)) return cfrt_bigint_float(x) / cfrt_bigint_float(y);
    if (x > -9007199254740992ll && x < 9007199254740992ll &&
        y > -9007199254740992ll && y < 9007199254740992ll)
        return (double)x / (double)y;
    CfBigInt *a = bi_unpack(x);
    CfBigInt *b = bi_unpack(y);
    double v = bi_ratio(a, b);
    if (a->negative != b->negative) v = -v;
    if (!bi_handle(x)) bi_drop(a);
    if (!bi_handle(y)) bi_drop(b);
    return v;
}

/* Signed floor quotient and divisor-signed remainder. The shared primitive
 * truncates toward zero, as required by the TypeScript adapter. */
static CfBigInt *bi_floor(const CfBigInt *a, const CfBigInt *b, int mod) {
    CfBigInt *r = bi_divide(a, b, 1);
    if (!r) return 0;
    int adjust = r->length && a->negative != b->negative;
    if (mod && !adjust) return r;
    CfBigInt *out;
    if (mod) out = bi_add(r, b, 0);
    else {
        out = bi_divide(a, b, 0);
        if (adjust) {
            CfBigInt *one = bi_small(1, 0);
            CfBigInt *q = bi_add(out, one, 1);
            bi_drop(one);
            bi_drop(out);
            out = q;
        }
    }
    bi_drop(r);
    return out;
}

long long cfrt_bigint_op(long long op, long long x, long long y) {
    if (op == 'B') return bi_real(x) ? bi_unpack(x)->real != 0.0 : x != 0;
    if (op == 'P' && !bi_real(y) && (bi_handle(y) ? bi_unpack(y)->negative : y < 0))
        return cfrt_bigint_box_float(pow(cfrt_bigint_float(x), cfrt_bigint_float(y)));
    if (op == 'T') return bi_real(x);
    if (op == 'I') return bi_real(x) ? cfrt_bigint_from_float(bi_unpack(x)->real) : x;
    if (bi_real(x) || bi_real(y)) {
        if (op == 'C') {
            int reverse = bi_real(x);
            long long integer = reverse ? y : x;
            double real = bi_unpack(reverse ? x : y)->real;
            int cmp = cfrt_bigint_compare_float(integer, real, '>') -
                      cfrt_bigint_compare_float(integer, real, '<');
            return reverse ? -cmp : cmp;
        }
        double a = cfrt_bigint_float(x), b = cfrt_bigint_float(y);
        if (op == '+') return cfrt_bigint_box_float(a + b);
        if (op == '-') return cfrt_bigint_box_float(a - b);
        if (op == '*') return cfrt_bigint_box_float(a * b);
        if (op == '/') return cfrt_bigint_box_float(floor(a / b));
        if (op == '%') {
            double r = fmod(a, b);
            if (r != 0.0 && (r < 0) != (b < 0)) r += b;
            return cfrt_bigint_box_float(r);
        }
        if (op == 'P') return cfrt_bigint_box_float(pow(a, b));
        if (op == 'A') return cfrt_bigint_box_float(a < 0 ? -a : a);
        abort();
    }
    if (!bi_handle(x) && !bi_handle(y)) {
        if (op == 'R' && y >= 0) return x >> (y > 63 ? 63 : y);
        if (op == 'L' && y >= 0 && y < 64) {
            long long v = (long long)((uint64_t)x << y);
            if ((v >> y) == x && !bi_handle(v)) return v;
        }
        if (op == 'C') return (x > y) - (x < y);
        if (op == 'A' && x >= 0) return x;
        if ((op == '/' || op == '%') && y) {
            long long rem = x % y;
            int adjust = rem && ((x < 0) != (y < 0));
            long long v = op == '/' ? x / y - adjust : (adjust ? rem + y : rem);
            if (!bi_handle(v)) return v;
        }
    }
    CfBigInt *a = bi_unpack(x);
    CfBigInt *b = bi_unpack(y);
    long long value;
    if (op == 'C') value = bi_compare(a, b);
    else {
        CfBigInt *r;
        if (op == '/' || op == '%') r = bi_floor(a, b, op == '%');
        else if (op == 'A') {
            r = bi_copy(a);
            r->negative = 0;
        } else if ((op == 'L' || op == 'R') && b->negative) r = 0;
        else r = bi_calc(op, a, b);
        value = bi_pack(r);
    }
    if (!bi_handle(x)) bi_drop(a);
    if (!bi_handle(y)) bi_drop(b);
    return value;
}
