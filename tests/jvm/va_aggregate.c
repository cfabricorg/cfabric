/* ORACLE: clang
 *
 * `va_arg` of an aggregate.  The JVM passes a variadic argument in one 8-byte
 * slot and a struct value is an address, so the slot holds the address of the
 * caller's object and the callee copies it out.  The host targets have no
 * aggregate variadic ABI, so the reference value comes from clang. */
#include <stdarg.h>

typedef struct { long a, b; } Pair;
typedef struct { int x, y, z; } Triple;
typedef struct { double d; long k; } Mixed;

static long sum_pairs(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = 0;
    for (int i = 0; i < n; i++) {
        Pair p = va_arg(ap, Pair);          /* 16 bytes */
        s += p.a * 3 + p.b;
        p.a = 99;                           /* must not touch the caller's copy */
    }
    va_end(ap);
    return s;
}

static long sum_triples(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = 0;
    for (int i = 0; i < n; i++) {
        Triple t = va_arg(ap, Triple);       /* 12 bytes */
        s += t.x + t.y * 2 + t.z * 3;
    }
    va_end(ap);
    return s;
}

static long sum_mixed(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = 0;
    for (int i = 0; i < n; i++) {
        Mixed m = va_arg(ap, Mixed);         /* 16 bytes, f64 first */
        s += (long)(m.d * 10.0) * 7 + m.k;
    }
    va_end(ap);
    return s;
}

/* Scalar and aggregate arguments interleaved, so the cursor stride matters. */
static long interleaved(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = 0;
    for (int i = 0; i < n; i++) {
        long k = va_arg(ap, long);
        Pair p = va_arg(ap, Pair);
        s += k * 100 + p.a - p.b;
    }
    va_end(ap);
    return s;
}

long run(void) {
    Pair p = { 4, 5 }, q = { 6, 7 };
    Triple t = { 1, 2, 3 }, u = { -4, 5, -6 };
    Mixed m = { 2.5, 8 }, n2 = { -1.5, 3 };

    long a = sum_pairs(2, p, q);
    long b = sum_triples(2, t, u);
    long c = sum_mixed(2, m, n2);
    long d = interleaved(2, 1L, p, 2L, q);
    long e = p.a + q.a;                     /* the copies above did not leak */

    return ((a * 7919) ^ (b * 104729) ^ (c * 1299709) ^ (d * 15485863) ^ (e * 31))
           & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
