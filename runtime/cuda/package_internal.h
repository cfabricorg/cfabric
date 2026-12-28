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

enum { CF_PACKAGE_REQUIRED_WINS = CF_CUDA_GRAPH_TRIALS - 1 };

/* Each time fits in int64_t. Divide instead of multiplying by the use count. */
static inline uint64_t cf_package_break_even(uint64_t baseline, uint64_t candidate,
                                             uint64_t setup, uint64_t first) {
    if (baseline <= candidate) return 0;
    if (first > candidate) setup += first - candidate;
    return setup / (baseline - candidate) + 1;
}

/* Packing and replay both charge setup once. Only graphs have a cold replay.
 * Old packages can require a median-only choice to match their selected PTX. */
static inline uint64_t cf_package_reuse_threshold(const uint64_t *baseline, const uint64_t *candidate,
                                                  const uint64_t *setup, const uint64_t *first,
                                                  bool paired) {
    uint64_t median = cf_package_break_even(cf_package_median(baseline), cf_package_median(candidate),
                                            cf_package_median(setup), first ? cf_package_median(first) : 0);
    if (!median || !paired) return median;
    uint64_t limits[CF_CUDA_GRAPH_TRIALS];
    int count = 0;
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) {
        uint64_t n = cf_package_break_even(baseline[i], candidate[i], setup[i], first ? first[i] : 0);
        if (n) limits[count++] = n;
    }
    if (count < CF_PACKAGE_REQUIRED_WINS) return 0;
    uint64_t limit = cf_package_nth(limits, count, CF_PACKAGE_REQUIRED_WINS - 1);
    return median > limit ? median : limit;
}

static inline uint64_t cf_package_graph_threshold(const CfCudaGraphTimings *t) {
    return cf_package_reuse_threshold(t->direct, t->graph, t->capture, t->first, true);
}
#endif
