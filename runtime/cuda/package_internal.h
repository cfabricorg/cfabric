#ifndef CF_CUDA_PACKAGE_INTERNAL_H
#define CF_CUDA_PACKAGE_INTERNAL_H
#include "cf_cuda_package.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    char digest[65];
    char *ptx;
    bool used;
} CfPackageCode;

typedef struct {
    CfCudaPlan info;
    CfPackageCode *project, *apply, *pack;
    unsigned buffers[5]; /* Graph argument IDs in first-use order. */
} CfPackagePlan;

struct CfCudaPackage {
    char name[256], uuid[33];
    unsigned sm, driver;
    size_t count, ncode;
    CfPackagePlan *plans;
    CfPackageCode *code;
    uint64_t passes, min_uses;
};

static inline unsigned cf_package_blocks(uint64_t items, unsigned threads) {
    return (unsigned)((items + threads - 1) / threads);
}

static inline uint64_t cf_package_nth(const uint64_t *samples, int count, int index) {
    uint64_t sorted[CF_CUDA_GRAPH_TRIALS];
    for (int i = 0; i < count; i++) {
        int k = i;
        while (k && sorted[k-1] > samples[i]) { sorted[k] = sorted[k-1]; k--; }
        sorted[k] = samples[i];
    }
    return sorted[index];
}

static inline uint64_t cf_package_median(const uint64_t *samples) {
    return cf_package_nth(samples, CF_CUDA_GRAPH_TRIALS, CF_CUDA_GRAPH_TRIALS / 2);
}

/* Each time fits in int64_t. Charge capture once and prefer direct on ties. */
static inline uint64_t cf_package_break_even(uint64_t direct, uint64_t replay,
                                             uint64_t first, uint64_t capture) {
    if (direct <= replay) return 0;
    uint64_t setup = capture + (first > replay ? first - replay : 0);
    return setup / (direct - replay) + 1;
}

/* Match Python AutoGraph. Keep each trial's four observations together and
 * require a strict saving both at the medians and in all but one trial. */
static inline uint64_t cf_package_graph_threshold(const CfCudaGraphTimings *t) {
    uint64_t median = cf_package_break_even(cf_package_median(t->direct), cf_package_median(t->graph),
                                            cf_package_median(t->first), cf_package_median(t->capture));
    if (!median) return 0;
    uint64_t limits[CF_CUDA_GRAPH_TRIALS];
    int count = 0;
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) {
        uint64_t n = cf_package_break_even(t->direct[i], t->graph[i], t->first[i], t->capture[i]);
        if (n) limits[count++] = n;
    }
    const int required = CF_CUDA_GRAPH_TRIALS - 1;
    if (count < required) return 0;
    uint64_t paired = cf_package_nth(limits, count, required - 1);
    return median > paired ? median : paired;
}
#endif
