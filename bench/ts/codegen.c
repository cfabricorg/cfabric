/* Host for codegen.ts. See docs/typescript-codegen.md for the build commands. */
#define _POSIX_C_SOURCE 200809L
#include "cfabric-ts.h"
#include "frontend/ts/ts_runtime.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern bool equal(double, double);
extern double truth(double), choice(double, double), branch(double, double);
extern double textLength(CfTsString *);
extern double sumFor(double), sumWhile(double), sumClosure(double);
extern double sumArray(CfTsAny *, double), sumDynamic(CfTsAny *);

enum { N = 100000, SAMPLES = 9 };

static uint64_t now_ns(void) {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) abort();
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The first run warms up. Each timed expression contributes to a checked sum. */
#define MEASURE(name, runs, units, expr, expected) do {                     \
    double samples[SAMPLES];                                                \
    for (int round = 0; round <= SAMPLES; round++) {                        \
        double result = 0;                                                  \
        uint64_t start = now_ns();                                          \
        for (int i = 0; i < (runs); i++) result += (expr);                  \
        uint64_t elapsed = now_ns() - start;                                \
        if (result != (expected)) {                                         \
            fprintf(stderr, "%s returned %.17g\n", #name, result);          \
            exit(1);                                                        \
        }                                                                   \
        if (round) samples[round - 1] = (double)elapsed / (units);          \
    }                                                                       \
    qsort(samples, SAMPLES, sizeof(double), compare);                       \
    printf("%-12s %8.2f ns\n", #name, samples[SAMPLES / 2]);                \
} while (0)

int main(void) {
    cf_ts_init();
    /* Build the boxed array once, outside the measurements. */
    CfTsAny *array = __cf_ts_any_array();
    for (int i = 0; i < N; i++) {
        CfTsAny *value = __cf_ts_any_from_number(i);
        __cf_ts_array_push(array, value);
        __cf_ts_any_release(value);
    }
    const char bytes[] = "X\0\xf0\x9f\x8d\x95";
    CfTsString *text = cf_ts_string_from_utf8(bytes, sizeof(bytes) - 1);
    assert(text && textLength(text) == 4);
    assert(!truth(NAN) && !truth(-0.0) && truth(-INFINITY));
    assert(!equal(NAN, NAN) && equal(-0.0, 0.0));
    assert(choice(NAN, 1) == 1 && signbit(choice(0.0, -0.0)));
    assert(sumFor(NAN) == 0 && sumFor(3.2) == 6);

    const double sum = (double)N * (N - 1) / 2;
    puts("Median per call");
    MEASURE(choice, N, N, choice(i, i + 1), sum);
    MEASURE(branch, N, N, branch(i, i + 1), sum);
    MEASURE(truth, N, N, truth(i), N - 1);
    MEASURE(textLength, N, N, textLength(text), 4 * N);
    puts("Median per iteration");
    MEASURE(sumFor, 16, 16 * N, sumFor(N), 16 * sum);
    MEASURE(sumWhile, 16, 16 * N, sumWhile(N), 16 * sum);
    MEASURE(sumClosure, 1, N, sumClosure(N), sum);
    MEASURE(sumArray, 1, N, sumArray(array, N), sum);
    MEASURE(sumDynamic, 1, N, sumDynamic(array), sum);

    cf_ts_string_release(text);
    __cf_ts_any_release(array);
    cf_ts_fini();
    return 0;
}
