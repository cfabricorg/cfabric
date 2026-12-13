/* JVM benchmark corpus — 32-bit array transform.
 *
 * Every element is a 4-byte load plus a 4-byte store, so this is the
 * memory-access path itself: the byte-at-a-time shadow heap needs eight
 * `baload`/`bastore` plus shifts per element, the ByteBuffer view one
 * intrinsic each. */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

#define N 1048576
#define PASSES 9

static int a[N];

long scale_i32(int n) {
    for (int i = 0; i < n; i++) a[i] = i + 1;
    for (int k = 0; k < PASSES; k++) {
        for (int i = 0; i < n; i++) a[i] = (int)((unsigned)a[i] * 3u + 1u);
    }
    long sum = 0;
    for (int i = 0; i < n; i += 64) sum += a[i];
    return sum & 0x7FFFFFFF;
}

long bench(long n) { return scale_i32((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(N + (argc - 1) + cf_zero)), 1, 5)
#else
int main(void) { return (int)bench(N); }
#endif
