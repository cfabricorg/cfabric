/* JVM benchmark corpus — Eratosthenes sieve over a static array.
 *
 * Exercises the shadow-heap memory model: every `composite[i]` becomes a
 * little-endian byte access helper call on the JVM target. */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

#define SIEVE_N 2000000

static unsigned char composite[SIEVE_N];

long sieve(int n) {
    long count = 0;
    for (int i = 0; i < n; i++) composite[i] = 0;
    for (int i = 2; i < n; i++) {
        if (!composite[i]) {
            count++;
            for (int j = i * 2; j < n; j += i) composite[j] = 1;
        }
    }
    return count;
}

long bench(long n) { return sieve((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(SIEVE_N + (argc - 1) + cf_zero)), 1, 5)
#else
int main(void) { return (int)bench(SIEVE_N); }
#endif
