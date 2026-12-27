/* ============================================================================
 * RV64 differential-test bodies
 *
 * Included by both drivers in this directory:
 *   rv64_bm_main.c    -> bare-metal RV64 kernel, output via the NS16550A UART
 *   rv64_host_main.c  -> host build with clang, output via printf
 *
 * Every check function is a pure checksum over deterministic inputs, so the
 * exact same source compiled by CFabric (RV64) and by clang -O2 (host) must
 * print identical hex. tests/backends/rv64/test_rv64_qemu.py boots the former under
 * qemu-system-riscv64 and diffs it against the latter.
 *
 * Two pre-existing CFabric deviations are deliberately avoided here (they
 * reproduce on ARM64 and x86-64 as well, so they are not RV64 backend bugs):
 *   1. sizeof("string literal") evaluates to 8 instead of the array length.
 *   2. `goto` to a label at the tail of a `for` body miscompiles; backward
 *      `goto` is fine.
 * 2-D array decay (mat[0] / &mat[0][0]) is also unsupported, hence the flat
 * arrays below.
 * ==========================================================================*/
#ifndef RV64_BODIES_H
#define RV64_BODIES_H

#include <stdint.h>
#include <stdarg.h>
#ifndef __CFABRIC__
#include <math.h>
#endif

/* ---- 0. arithmetic & shifts (signed/unsigned, 32 and 64 bit) ---- */
static uint64_t t_arith(void) {
    uint64_t h = 0xcbf29ce484222325ULL;
    int64_t  a = 1234567;
    uint64_t b = 0xDEADBEEFCAFEBABEULL;
    for (int i = 0; i < 40; i++) {
        a = a * 6364136223846793005LL + 1442695040888963407LL;
        b = (b << 7) ^ (b >> 3) ^ (uint64_t)a;
        h ^= (uint64_t)a + b;
        h *= 0x100000001b3ULL;
        h ^= (uint64_t)(a >> (i & 31));
    }
    return h;
}

/* ---- 1. div / rem / high-half multiply (M extension) ---- */
static uint64_t t_divmod(void) {
    uint64_t h = 0;
    int64_t  s = -987654321;
    uint64_t u = 0x123456789ABCDEF0ULL;
    for (int i = 1; i <= 30; i++) {
        h += (uint64_t)(s / i) ^ (uint64_t)(s % i);
        h ^= (u / (uint64_t)(i * 7 + 1));
        h += (u % (uint64_t)(i * 13 + 3)) * 3;
        h += (uint64_t)((u * (uint64_t)i) >> 32);   /* unsigned: no signed-overflow UB */
        s = s * 3 + 7;
        h = (h << 1) | (h >> 63);
    }
    return h;
}

/* ---- 2. mux / ternary / branchless select ---- */
static int64_t pick(int64_t c, int64_t a, int64_t b) { return c > 0 ? a : b; }
static uint64_t t_mux(void) {
    uint64_t h = 0;
    for (int i = -20; i < 20; i++) {
        h += (uint64_t)pick(i, (int64_t)i * 7, (int64_t)i * 3 - 5);
        h ^= ((i & 1) ? 0xAAAA5555AAAA5555ULL : 0x5555AAAA5555AAAAULL);
        h += (uint64_t)((i > 3) ? (i * 2) : (i * 4));
    }
    return h;
}

/* ---- 3. loops, nested loops, break/continue ---- */
static uint64_t t_loops(void) {
    uint64_t h = 0;
    for (int i = 0; i < 30; i++) {
        for (int j = 0; j < 30; j++) {
            if ((i + j) % 7 == 0) continue;
            if (i * j == 143) break;
            h += (uint64_t)(i * j + i - j);
        }
        while (h > 1000000000ULL) h /= 3;
    }
    return h;
}

/* ---- 4. recursion + self tail call ---- */
static uint64_t fib(int n) { return n < 2 ? (uint64_t)n : fib(n - 1) + fib(n - 2); }
static uint64_t tco_sum(int n, uint64_t acc) { return n == 0 ? acc : tco_sum(n - 1, acc + (uint64_t)n); }
static uint64_t t_rec(void) {
    uint64_t h = 0;
    for (int i = 0; i < 20; i++) h = h * 31 + fib(i);
    h ^= tco_sum(1000, 0);
    return h;
}

/* ---- 5. &local, structs, unions, arrays ---- */
struct pt { int x, y; int64_t z; };
union uu { uint64_t u; int64_t s; uint32_t w[2]; };

static uint64_t t_mem(void) {
    uint64_t h = 0;
    struct pt p = { 3, -7, 1234567890123LL };
    struct pt *pp = &p;
    pp->x += (int)pp->y;
    pp->z *= 3;
    h ^= (uint64_t)p.x + (uint64_t)p.z;
    union uu u;
    u.u = 0x0102030405060708ULL;
    h += (uint64_t)u.w[0] + (uint64_t)u.w[1];
    u.s = -1;
    h ^= u.u;
    int64_t arr[8];
    for (int i = 0; i < 8; i++) arr[i] = (int64_t)i * i - 11;
    for (int i = 0; i < 8; i++) h += (uint64_t)arr[7 - i];
    return h;
}

/* ---- 6. floating point: f64 + f32, fma, min/max, sqrt, floor ---- */
static uint64_t t_fp(void) {
    double  d = 1.0;
    float   f = 0.5f;
    double  acc = 0.0;
    for (int i = 1; i <= 25; i++) {
        d = d * 1.5 + (double)i / 7.0;
        f = f * 1.25f + (float)i / 3.0f;
        acc += d - (double)f;
    }
    uint64_t h = (uint64_t)(int64_t)acc;
    h ^= (uint64_t)(int64_t)(d * 1000000.0);
    h ^= (uint64_t)(int64_t)((double)f * 1000000.0);
    double mm = d > 1e6 ? d : 1e6;
    double mn = d < 1e6 ? d : 1e6;
    h += (uint64_t)(int64_t)(mm + mn);
    h ^= (uint64_t)(int64_t)(sqrt(d) * 1000.0);
    h ^= (uint64_t)(int64_t)(floor(d * 1.37));
    h ^= (d > 1e300) ? 1 : 0;
    h ^= (d == d) ? 0 : 0xFEED;
    return h;
}

/* ---- 7. popcnt / ctz ---- */
static uint64_t t_bits(void) {
    uint64_t h = 0;
    for (int i = 0; i < 40; i++) {
        uint64_t v = 0x0123456789ABCDEFULL >> (i & 31);
        v |= (uint64_t)i << 40;
        h += (uint64_t)__builtin_popcountll(v);
        h += (uint64_t)__builtin_ctzll(v | (1ULL << 45));
        h ^= (uint64_t)__builtin_popcount((uint32_t)v);
    }
    return h;
}

/* ---- 8. globals with initializers ---- */
static uint64_t g_a = 0x1122334455667788ULL;
static int64_t  g_b = -12345;
static double   g_d = 2.5;
static int64_t  g_arr[5] = { 1, -2, 3, -4, 5 };

static uint64_t t_globals(void) {
    g_a = g_a * 3 + 7;
    g_b = g_b * 5 - 11;
    g_d = g_d * g_d;
    uint64_t h = g_a + (uint64_t)g_b;
    for (int i = 0; i < 5; i++) h += (uint64_t)g_arr[i] * (uint64_t)(i + 1);
    h ^= (uint64_t)(int64_t)(g_d * 100.0);
    return h;
}

/* ---- 9. function pointers ---- */
static int64_t addf(int64_t a, int64_t b) { return a + b; }
static int64_t subf(int64_t a, int64_t b) { return a - b; }
static int64_t mulf(int64_t a, int64_t b) { return a * b; }

static uint64_t t_fnptr(void) {
    int64_t (*ops[3])(int64_t, int64_t) = { addf, subf, mulf };
    uint64_t h = 0;
    int64_t acc = 1;
    for (int i = 0; i < 24; i++) {
        acc = ops[i % 3](acc, (int64_t)(i + 1));
        h += (uint64_t)acc;
        if (acc > 1000000 || acc < -1000000) acc = acc / 7;
    }
    return h;
}

/* ---- 10. mandelbrot-ish integer workload ---- */
static uint64_t t_mandel(void) {
    uint64_t h = 0;
    for (int py = -12; py < 12; py++) {
        for (int px = -24; px < 24; px++) {
            int64_t x0 = (px * 40) / 24;
            int64_t y0 = (py * 40) / 12;
            int64_t x = 0, y = 0;
            int it = 0;
            while (it < 40 && x * x + y * y <= 1600) {
                int64_t xt = (x * x - y * y) / 32 + x0;
                y = (2 * x * y) / 32 + y0;
                x = xt;
                it++;
            }
            h = h * 31 + (uint64_t)it;
        }
    }
    return h;
}

/* ---- 11. prime sieve ---- */
static uint64_t t_sieve(void) {
    static uint8_t comp[512];
    uint64_t h = 0;
    for (int i = 0; i < 512; i++) comp[i] = 0;
    for (int i = 2; i < 512; i++) {
        if (comp[i]) continue;
        h += (uint64_t)i;
        for (int j = i * i; j < 512; j += i) comp[j] = 1;
    }
    return h;
}

/* ---- 12. merge sort ---- */
static void msort(int64_t *a, int64_t *tmp, int n) {
    if (n < 2) return;
    int m = n / 2;
    msort(a, tmp, m);
    msort(a + m, tmp, n - m);
    int i = 0, j = m, k = 0;
    while (i < m && j < n) tmp[k++] = (a[i] <= a[j]) ? a[i++] : a[j++];
    while (i < m) tmp[k++] = a[i++];
    while (j < n) tmp[k++] = a[j++];
    for (int t = 0; t < n; t++) a[t] = tmp[t];
}

static uint64_t t_merge(void) {
    int64_t a[40], tmp[40];
    uint64_t s = 12345;
    for (int i = 0; i < 40; i++) {
        s = s * 1103515245 + 12345;
        a[i] = (int64_t)((s >> 16) % 2001) - 1000;
    }
    msort(a, tmp, 40);
    uint64_t h = 0;
    for (int i = 0; i < 40; i++) h = h * 131 + (uint64_t)a[i];
    return h;
}

/* ---- 13. 10 integer args: 2 spill to the stack under LP64D ---- */
static int64_t sum10(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                     int64_t f, int64_t g, int64_t h, int64_t i, int64_t j) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10;
}
static uint64_t t_args(void) {
    uint64_t h = 0;
    for (int i = 0; i < 10; i++)
        h += (uint64_t)sum10(i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7, i + 8, i + 9);
    return h;
}

/* ---- 14. interleaved int/FP args (a0..a7 + fa0..fa7) ---- */
static double mix(int64_t a, double b, int64_t c, double d, int64_t e, double f,
                  int64_t g, double h, int64_t i, double j) {
    return (double)a + b * 2.0 + (double)c * 3.0 + d * 4.0 + (double)e * 5.0 +
           f * 6.0 + (double)g * 7.0 + h * 8.0 + (double)i * 9.0 + j * 10.0;
}
static uint64_t t_fpargs(void) {
    uint64_t h = 0;
    for (int i = 0; i < 6; i++)
        h ^= (uint64_t)(int64_t)(mix(i, i * 0.5, i + 1, i * 1.5, i + 2, i * 2.5,
                                    i + 3, i * 3.5, i + 4, i * 4.5) * 1000.0);
    return h;
}

/* ---- 15. signed division by constants (SMULH magic-number path) ---- */
static uint64_t t_divconst(void) {
    uint64_t h = 0;
    int64_t  s = -1234567890123LL;
    uint32_t u = 0x89ABCDEFu;
    for (int i = 0; i < 40; i++) {
        s = s * 7 + 1013;
        int64_t v = (int64_t)((uint64_t)s ^ 0x9E3779B97F4A7C15ULL);
        h += (uint64_t)(v / 3);
        h ^= (uint64_t)(v / 5);
        h += (uint64_t)(v / 7);
        h ^= (uint64_t)(v / -13);
        h += (uint64_t)(v / 1000);
        h ^= (uint64_t)(v / 65536);
        h += (uint64_t)(v % 11);
        h ^= (uint64_t)((int32_t)v / 7);
        h += (uint64_t)((int32_t)v % 9);
        h ^= (uint64_t)(u / 3u);
        h += (uint64_t)((int32_t)u / -7);
        h ^= (uint64_t)(v / 9223372036854775807LL);
    }
    return h;
}

/* ---- 16. switch: dense, sparse, fallthrough, default ---- */
static int64_t sw_dense(int k) {
    switch (k) {
    case 0: return 11;
    case 1: return -22;
    case 2: return 33;
    case 3: return -44;
    case 4: return 55;
    default: return 99;
    }
}
static int64_t sw_sparse(int64_t k) {
    switch (k) {
    case -1000000: return 1;
    case 7:        return 2;
    case 42:       return 4;
    case 1000000:  return 8;
    default:       return 16;
    }
}
static uint64_t t_switch(void) {
    uint64_t h = 0;
    for (int i = -6; i < 12; i++) h = h * 17 + (uint64_t)sw_dense(i);
    int64_t keys[6] = { -1000000, 7, 42, 1000000, 0, 999 };
    for (int i = 0; i < 6; i++) h = h * 17 + (uint64_t)sw_sparse(keys[i]);

    int64_t acc = 0;
    for (int i = 0; i < 6; i++) {
        switch (i) {
        case 0: acc += 1;
        case 1: acc += 10;
        case 2: acc += 100; break;
        case 3: acc += 1000;
        case 4: acc += 10000;
        default: acc += 100000;
        }
        h ^= (uint64_t)acc;
    }
    return h;
}

/* ---- 17. string literals, char arrays, signed-char extension ---- */
static uint64_t t_strings(void) {
    const char *s = "CFabric RV64 checksum: the quick brown fox jumps!";
    uint64_t h = 0;
    char buf[16];
    for (int i = 0; i < 16; i++) buf[i] = (char)('a' + i);
    for (int i = 0; s[i]; i++) h = h * 131 + (uint64_t)(uint8_t)s[i];
    for (int i = 0; i < 16; i++) h = h * 131 + (uint64_t)(int64_t)(signed char)buf[i];
    h ^= (uint64_t)(sizeof(buf) * 3 + sizeof(h) / 8);
    return h;
}

/* ---- 18. width extension / truncation / 32-bit wraparound ---- */
static uint64_t t_widths(void) {
    uint64_t h = 0;
    int8_t   b = -120;
    uint8_t  ub = 200;
    int16_t  s16 = -30000;
    uint16_t us = 60000;
    int32_t  i32 = -2000000000;
    uint32_t u32 = 4000000000u;
    for (int i = 0; i < 20; i++) {
        h += (uint64_t)(int64_t)b;
        h ^= (uint64_t)ub;
        h += (uint64_t)(int64_t)s16;
        h ^= (uint64_t)us;
        h += (uint64_t)(int64_t)i32;
        h ^= (uint64_t)u32;
        b = (int8_t)(b + 11);
        ub = (uint8_t)(ub * 3u);
        s16 = (int16_t)(s16 - 1234);
        us = (uint16_t)(us + 7777u);
        i32 = (int32_t)(i32 + 123456789);
        u32 = u32 * 1103515245u + 12345u;
    }
    return h;
}

/* ---- 19. compound assignment, pre/post inc/dec, unary ops ---- */
static uint64_t t_compound(void) {
    int64_t x = 5, y = -3;
    uint64_t h = 0;
    for (int i = 0; i < 20; i++) {
        x += i; x -= 2; x *= 3; x /= 2; x %= 100000;
        y ^= i; y |= 7; y &= 0xFFFF; y <<= 1; y >>= 1;
        h = h * 31 + (uint64_t)x + (uint64_t)(x + ++y);
        x++;
        h = h * 31 + (uint64_t)(x - --y);
        x--;
        h += (uint64_t)(-x) ^ (uint64_t)(~y);
        h ^= (uint64_t)(x | y) + (uint64_t)(x & y);
    }
    return h;
}

/* ---- 20. pointer arithmetic, arrays of structs, flat index math ---- */
struct rec { int32_t id; int64_t v; };
static uint64_t t_ptrs(void) {
    struct rec rs[6];
    for (int i = 0; i < 6; i++) { rs[i].id = i * 3 - 7; rs[i].v = (int64_t)i * i * i; }
    struct rec *p = rs, *e = rs + 6;
    uint64_t h = 0;
    while (p < e) { h = h * 37 + (uint64_t)p->id + (uint64_t)p->v; p++; }
    int64_t flat[20];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 5; j++) flat[i * 5 + j] = (int64_t)(i * 10 + j) * (i - j);
    for (int i = 0; i < 20; i++) h = h * 37 + (uint64_t)flat[i];
    for (int i = 0; i < 20; i += 3) h += (uint64_t)*(flat + i) * 2;
    return h;
}

/* ---- 21. static locals & backward goto ---- */
static int64_t counter(void) { static int64_t c = 1000; c += 7; return c; }
static uint64_t t_static(void) {
    uint64_t h = 0;
    for (int i = 0; i < 10; i++) h = h * 13 + (uint64_t)counter();
    int n = 0;
again:
    n += 3;
    if (n < 30) goto again;
    h ^= (uint64_t)n;
    for (int i = 0; i < 10; i++) {
        if (i != 2) h += (uint64_t)i;   /* no forward goto into the latch: pre-existing CFabric bug */
        h ^= (uint64_t)i << 8;
    }
    return h;
}

/* ---- 22. register pressure: 10 live chains + rotate ---- */
static uint64_t t_pressure(void) {
    uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, i = 8, j = 9, k = 10;
    uint64_t h = 0;
    for (int t = 0; t < 24; t++) {
        uint64_t r = a * 3 + b * 5 + c * 7 + d * 11 + e * 13 + f * 17 +
                     g * 19 + i * 23 + j * 29 + k * 31;
        h ^= r;
        a = b + 1; b = c + 2; c = d + 3; d = e + 4; e = f + 5;
        f = g + 6; g = i + 7; i = j + 8; j = k + 9; k = r;
        h = (h << 3) | (h >> 61);
    }
    return h;
}

/* ---- 23. FP conversions both ways, f32 narrowing, fneg/fabs, compares ---- */
static uint64_t t_fpconv(void) {
    uint64_t h = 0;
    double dd = 1234.5678;
    float  ff = 12.75f;
    for (int i = 0; i < 16; i++) {
        dd = dd * 1.1 - 3.25;
        ff = ff * 0.9f + 1.5f;
        h += (uint64_t)(int64_t)dd;
        h ^= (uint64_t)(uint32_t)(uint64_t)(int64_t)ff;
        double back = (double)ff + dd;
        float narrow = (float)back;
        h ^= (uint64_t)(int64_t)(narrow * 100.0f);
        h += (uint64_t)(int64_t)fabs(dd - back);
        h ^= (dd < back) ? 1 : 2;
        h ^= (dd != back) ? 3 : 4;
        h += (uint64_t)(int64_t)fmin(dd, back) + (uint64_t)(int64_t)fmax(dd, back);
        if (i & 1) h += (uint64_t)(int64_t)(-dd);
    }
    return h;
}

/* ---- 24. large aggregate copies (the MEM_BLOCK register loop) ---- */
static uint64_t t_bulkcopy(void) {
    typedef struct { uint64_t w[16]; } Big;
    Big a, b;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) a.w[i] = (uint64_t)i * 0x9E3779B97F4A7C15ULL + 7u;
    for (int r = 0; r < 12; r++) {
        b = a;                              /* one 128-byte block copy */
        a.w[r & 15] ^= b.w[15 - (r & 15)];
        h += b.w[r & 15] ^ b.w[15 - (r & 15)];
        h = (h << 3) | (h >> 61);
    }
    for (int i = 0; i < 16; i++) h += b.w[i];
    return h;
}

static uint64_t t_atomics(void) {
    unsigned char bytes[4] = {23, 254, 10, 34};
    unsigned char expected = 0;
    uint64_t h = __atomic_fetch_add(bytes + 1, 5, 5);
    h = h * 31 + __atomic_compare_exchange_n(bytes + 1, &expected, 6, 0, 5, 5);
    h = h * 31 + expected;
    h = h * 31 + __atomic_compare_exchange_n(bytes + 1, &expected, 6, 0, 5, 5);
    for (int i = 0; i < 4; i++) h = h * 31 + bytes[i];
    unsigned short half[2] = {0x1234, 0x9876};
    h = h * 31 + __atomic_fetch_xor(half + 1, 0xabcd, 5);
    h = h * 31 + half[0] + half[1];
    unsigned word = 0xf0000000;
    h ^= __atomic_exchange_n(&word, 5, 5);
    uint64_t wide = 0xffffffffffffffffULL;
    h ^= __atomic_fetch_sub(&wide, word, 5);
    return h + __atomic_load_n(&wide, 5);
}

static uint64_t variable_args(int n, ...) {
    va_list ap;
    va_start(ap, n);
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum = sum * 31 + va_arg(ap, int);
    sum += (uint64_t)va_arg(ap, double);
    va_end(ap);
    return sum;
}

static uint64_t t_variadic(void) {
    return variable_args(9, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11.5);
}

static uint64_t (*const rv64_tests[])(void) = {
    t_arith,  t_divmod, t_mux,    t_loops,  t_rec,    t_mem,
    t_fp,     t_bits,   t_globals, t_fnptr, t_mandel, t_sieve,
    t_merge,  t_args,   t_fpargs, t_divconst, t_switch, t_strings,
    t_widths, t_compound, t_ptrs, t_static, t_pressure, t_fpconv, t_bulkcopy,
    t_atomics, t_variadic
};
#define RV64_N_TESTS ((int)(sizeof(rv64_tests) / sizeof(rv64_tests[0])))

#endif /* RV64_BODIES_H */
