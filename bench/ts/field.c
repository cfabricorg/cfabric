/* Time complete calls to field.ts without process startup. */
#define _POSIX_C_SOURCE 200809L
#include "cfabric-ts.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern double sum(double);

static uint64_t now_ns(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) abort();
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(void) {
    cf_ts_init();
    for (int n = 4000000; n <= 40000000; n *= 10) {
        double samples[9];
        int calls = 1;
        /* Warm up and pick a batch size even for older, linear implementations. */
        for (int round = 0; round <= 9; ) {
            uint64_t start = now_ns();
            for (int i = 0; i < calls; i++) {
                double count = n + (i & 15);
                if (sum(count) != 2 * count) abort();
            }
            uint64_t elapsed = now_ns() - start;
            if (!round && elapsed < 3000000 && calls < (1 << 20)) {
                calls *= 2;
                continue;
            }
            if (round) samples[round - 1] = (double)elapsed / calls;
            round++;
        }
        qsort(samples, 9, sizeof(double), compare);
        printf("n=%d  %.2f ns/call\n", n, samples[4]);
    }
    cf_ts_fini();
    return 0;
}
