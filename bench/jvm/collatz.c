/* JVM benchmark corpus — Collatz total stopping times, pure integer control
 * flow (branch-heavy, no memory traffic). */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

long collatz(int n) {
    long total = 0;
    for (int i = 1; i <= n; i++) {
        unsigned long x = (unsigned long)i;
        while (x != 1) {
            x = (x & 1) ? 3 * x + 1 : x >> 1;
            total++;
        }
    }
    return total;
}

long bench(long n) { return collatz((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(2000000 + (argc - 1) + cf_zero)), 1, 3)
#else
int main(void) { return (int)bench(2000000); }
#endif
