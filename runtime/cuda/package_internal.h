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

static inline uint64_t cf_package_median(const uint64_t *samples) {
    uint64_t sorted[CF_CUDA_GRAPH_TRIALS];
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) {
        int k = i;
        while (k && sorted[k-1] > samples[i]) { sorted[k] = sorted[k-1]; k--; }
        sorted[k] = samples[i];
    }
    return sorted[CF_CUDA_GRAPH_TRIALS / 2];
}

/* Each time fits in int64_t. Charge capture once and prefer direct on ties. */
static inline uint64_t cf_package_graph_threshold(uint64_t direct, uint64_t replay,
                                                  uint64_t first, uint64_t capture) {
    if (direct <= replay) return 0;
    uint64_t setup = capture + (first > replay ? first - replay : 0);
    return setup / (direct - replay) + 1;
}
#endif
