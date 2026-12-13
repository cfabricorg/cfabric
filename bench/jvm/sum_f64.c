/* JVM benchmark corpus — binary64 array sum.
 *
 * A loop-carried reduction over 8-byte elements: 64-bit loads dominate and
 * no vectorizer can help, which isolates the load path. */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

#define N 1048576
#define PASSES 4

static double d[N];

long sum_f64(int n) {
    for (int i = 0; i < n; i++) d[i] = (double)i * 0.5 + 1.0;
    double s = 0.0;
    for (int k = 0; k < PASSES; k++) {
        for (int i = 0; i < n; i++) s += d[i] * 0.25;
    }
    return (long)(s / 1000.0);
}

long bench(long n) { return sum_f64((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(N + (argc - 1) + cf_zero)), 1, 5)
#else
int main(void) { return (int)bench(N); }
#endif
