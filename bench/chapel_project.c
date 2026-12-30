/* Compile the host path with CFabric. Define PROJECT_CUDA or PROJECT_HIP
 * for the device probe. See docs/chapel.md for build and launch commands. */
#include <stdio.h>
#include <time.h>

#ifdef PROJECT_FIXED_COLS
enum { max_rows = 1024, max_cols = PROJECT_FIXED_COLS };
#else
enum { max_rows = 1024, max_cols = 1024 };
#endif
static float x[max_cols + 1], y[max_rows + 2];
#if defined(PROJECT_BF16) || defined(PROJECT_FP16)
typedef unsigned short Weight;
#else
typedef float Weight;
#endif
static Weight w[max_rows * max_cols + 1];
static int weight(int i) { return i % 13 - 6; }

#if defined(PROJECT_CUDA) || defined(PROJECT_HIP)
#include "cfabric.h"
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

static char code[1 << 20];
static uint64_t args[256], dx, dw, dy;
#define CHECK(call) do { int rc = (call); if (rc) { \
    fprintf(stderr, "%s failed (%d) %s\n", #call, rc, cf_last_error()); exit(1); } } while (0)
#define LOAD(fn, name) do { *(void **)(&fn) = dlsym(lib, name); \
    if (!fn) { fprintf(stderr, "Missing %s\n", name); exit(1); } } while (0)

#ifdef PROJECT_CUDA
static int (*allocate)(uint64_t *, size_t);
static int (*release)(uint64_t);
static CfCudaKernel kernel;
static uint64_t da;
static int (*upload)(uint64_t, const void *, size_t);
static int (*download)(void *, uint64_t, size_t);
static int (*sync_device)(void);
#else
static int (*hip_malloc)(void **, size_t);
static int (*hip_free)(void *);
static int allocate(uint64_t *dst, size_t n) {
    void *p = NULL;
    int rc = hip_malloc(&p, n);
    *dst = (uintptr_t)p;
    return rc;
}
static int release(uint64_t p) { return hip_free((void *)(uintptr_t)p); }
static int (*hip_copy)(void *, const void *, size_t, int);
static int upload(uint64_t dst, const void *src, size_t n) { return hip_copy((void *)dst, src, n, 1); }
static int download(void *dst, uint64_t src, size_t n) { return hip_copy(dst, (void *)src, n, 2); }
#endif

static void *init_device(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f || fread(code, 1, sizeof(code), f) == sizeof(code) || ferror(f)) exit(2);
    fclose(f);
#ifdef PROJECT_CUDA
    void *lib = dlopen("libcuda.so.1", RTLD_NOW);
    if (!lib) { fprintf(stderr, "%s\n", dlerror()); exit(1); }
    LOAD(allocate, "cuMemAlloc_v2");
    LOAD(release, "cuMemFree_v2");
    LOAD(upload, "cuMemcpyHtoD_v2");
    LOAD(download, "cuMemcpyDtoH_v2");
    LOAD(sync_device, "cuCtxSynchronize");
    CHECK(cf_cuda_load(&kernel, code));
    CHECK(allocate(&da, sizeof(args)));
#else
    void *lib = dlopen("libamdhip64.so", RTLD_NOW);
    if (!lib) { fprintf(stderr, "%s\n", dlerror()); exit(1); }
    LOAD(hip_malloc, "hipMalloc");
    LOAD(hip_free, "hipFree");
    LOAD(hip_copy, "hipMemcpy");
#endif
    CHECK(allocate(&dx, sizeof(x)));
    CHECK(allocate(&dw, sizeof(w)));
    CHECK(allocate(&dy, sizeof(y)));
    CHECK(upload(dx, x, sizeof(x)));
    CHECK(upload(dw, w, sizeof(w)));
    return lib;
}
#else
extern void project(const float *, const Weight *, float *, int, int);
#endif

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1000.0;
}

static int measure(int m, int n, int blocks, int threads, int repeats) {
    if (m < 0 || m > max_rows || n < 0 || n > max_cols) return 1;
    for (int i = 0; i < max_rows + 2; i++) y[i] = 1234567;
#if defined(PROJECT_CUDA) || defined(PROJECT_HIP)
    args[0] = dx + sizeof(float);
    args[1] = dw + sizeof(Weight);
    args[2] = dy + sizeof(float);
    args[3] = m;
    args[4] = n;
    CHECK(upload(dy, y, sizeof(y)));
#ifdef PROJECT_CUDA
    CHECK(upload(da, args, sizeof(args)));
#endif
#endif
    double samples[7];
    for (int t = -1; t < (repeats ? 7 : 0); ++t) {
        double start = now();
        int calls = t < 0 ? 1 : repeats;
        for (int j = 0; j < calls; j++) {
#ifdef PROJECT_CUDA
            CHECK(cf_cuda_launch_device(&kernel, da, 0, blocks, threads, NULL));
#elif defined(PROJECT_HIP)
            CHECK(cf_hip_launch(code, args, 256, NULL, 0, blocks, threads));
#else
            project(x + 1, w + 1, y + 1, m, n);
#endif
        }
#ifdef PROJECT_CUDA
        CHECK(sync_device());
#endif
        double us = (now() - start) / calls;
        if (t >= 0) {
            int i = t;
            while (i && samples[i-1] > us) {
                samples[i] = samples[i-1];
                --i;
            }
            samples[i] = us;
        }
    }
#if defined(PROJECT_CUDA) || defined(PROJECT_HIP)
    CHECK(download(y, dy, sizeof(y)));
#endif
    for (int r = 0; r < m; ++r) {
        int want = 0;
        for (int j = 0; j < n; ++j) want += (int)x[1+j] * weight(1+r*n+j);
        if (y[r+1] != want) {
            printf("%dx%d row %d got %g expected %d\n", m, n, r, (double)y[r+1], want);
            return 1;
        }
    }
    if (y[0] != 1234567 || y[m+1] != 1234567) return 1;
    if (repeats) printf("%d x %d   %.3f us\n", m, n, samples[3]);
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 0; i < max_cols + 1; ++i) x[i] = i%7 - 3;
    for (int i = 0; i < max_rows*max_cols + 1; ++i) {
#ifdef PROJECT_BF16
        union { float f; unsigned u; } bits;
        bits.f = (float)weight(i);
        w[i] = bits.u >> 16;
#elif defined(PROJECT_FP16)
        union { _Float16 f; unsigned short u; } bits;
        bits.f = (_Float16)weight(i);
        w[i] = bits.u;
#else
        w[i] = weight(i);
#endif
    }
#if defined(PROJECT_CUDA) || defined(PROJECT_HIP)
    if (argc != 2) return 2;
    void *lib = init_device(argv[1]);
#endif
#ifdef PROJECT_FIXED_COLS
    /* Keep the runtime row stride equal to the compiled reduction bound. */
    int failed = measure(7, max_cols, 1, 13, 0) || measure(65, max_cols, 1, 64, 0) ||
                 measure(1024, max_cols, 512, 64, 24);
#else
    int failed = measure(0, 7, 1, 32, 0) || measure(7, 0, 1, 32, 0) ||
                 measure(67, 33, 2, 13, 0) || measure(257, 65, 1, 64, 0) ||
                 measure(64, 64, 32, 64, 256) || measure(257, 513, 129, 64, 64) ||
                 measure(1024, 1024, 512, 64, 24);
#endif
#if defined(PROJECT_TAILS) && !defined(PROJECT_FIXED_COLS)
    for (int n = 0; n <= 65 && !failed; n++)
        failed = measure(1024, n, 512, 64, 128);
#endif
#if defined(PROJECT_CUDA) || defined(PROJECT_HIP)
    CHECK(release(dx));
    CHECK(release(dw));
    CHECK(release(dy));
#ifdef PROJECT_CUDA
    CHECK(release(da));
    CHECK(cf_cuda_unload(&kernel));
#endif
    dlclose(lib);
#endif
    return failed;
}
