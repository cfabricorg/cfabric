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
#endif
