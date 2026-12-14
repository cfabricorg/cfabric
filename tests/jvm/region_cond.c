/* Conditional branches whose target label is absorbed into the same split
 * part.  With region-aware parts a branch and its target can share a method,
 * so the emitter has to branch on the 0/1 flag the comparison produced rather
 * than on the -1/0/1 result a monolithic method sees.
 *
 * The loop bodies are deliberately tiny: at the tiny split budget the test
 * driver uses, two adjacent blocks still fit in one part, so the if/else
 * branches below stay inside it. */

static long loop_ints(long n) {
    long a = 0, b = 0;
    for (long i = 0; i < n; i++) {
        if ((i & 3) == 0) a += i;               /* CC_EQ, forward */
        else b -= i;
        if ((i & 7) == 3) b += 2;               /* CC_EQ, forward */
        if (i == 37) a ^= 15;                   /* CC_EQ, forward */
        if ((i & 15) != 9) b -= 1;              /* CC_NE, forward */
    }
    return a + b * 1000;
}

static long loop_double(double x, int n) {
    double acc = 0.0;
    for (int i = 0; i < n; i++) {
        if (x == 0.0) acc += 1.0;               /* CC_EQ on doubles */
        else if (x > 1.0) acc += x * 0.5;       /* CC_GT on doubles */
        else acc -= x * 0.25;
        x = x * 0.9 + 0.1;
    }
    return (long)(acc * 1000000.0);
}

static long loop_unsigned(long n) {
    unsigned long u = 0;
    for (unsigned long i = 0; i < (unsigned long)n; i++) {
        u = u * 31 + i;
        if (u > 0x12345678UL) u -= 5;           /* CC_HI */
        if (u < 0x80000000UL) u += 3;           /* CC_LO */
    }
    return (long)(u & 0x7FFFFFFF);
}

static long back_edge(long n) {
    long s = 0;
    do {
        s += n;
        n--;
        if (s > 100) s -= 7;                    /* branch before the back edge */
    } while (n > 0);                            /* backward conditional branch */
    return s;
}

long run(void) {
    long a = loop_ints(200);
    long b = loop_double(1.7, 12);
    long c = loop_unsigned(300);
    long d = back_edge(97);
    return ((a ^ (b * 3) ^ (c * 7) ^ (d * 13)) & 0x7FFFFFFF);
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
