/* JVM benchmark corpus — 64-bit array copy.
 *
 * Two independent arrays, no aliasing, one 8-byte load and store per element:
 * the widest gap between byte assembly and a single intrinsic access. */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

#define N 262144
#define PASSES 8

static long src[N];
static long dst[N];

long copy_i64(int n) {
    for (int i = 0; i < n; i++) src[i] = (long)i * 1000003L + 7;
    for (int k = 0; k < PASSES; k++) {
        for (int i = 0; i < n; i++) dst[i] = src[i] + k;
        for (int i = 0; i < n; i++) src[i] = dst[i] ^ (long)k;
    }
    long mix = 0;
    for (int i = 0; i < n; i += 32) mix ^= dst[i];
    return mix & 0x7FFFFFFF;
}

long bench(long n) { return copy_i64((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(N + (argc - 1) + cf_zero)), 1, 5)
#else
int main(void) { return (int)bench(N); }
#endif
