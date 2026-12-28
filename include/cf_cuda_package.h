#ifndef CF_CUDA_PACKAGE_H
#define CF_CUDA_PACKAGE_H
/* Standalone reader and synchronous executor for cfabric-chapel-cuda-v1.
 * Packages contain executable PTX. Load only trusted files. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CfCudaPackage CfCudaPackage;
typedef struct CfCudaRun CfCudaRun;
typedef enum { CF_CUDA_FP32 = 1, CF_CUDA_BF16, CF_CUDA_FP16 } CfCudaFormat;
typedef enum { CF_CUDA_NONE, CF_CUDA_RELU, CF_CUDA_SILU } CfCudaActivation;

typedef struct {
    unsigned rows, cols, batch, blocks, threads;
    CfCudaFormat features, weights;
    CfCudaActivation activation;
    bool warp, batched, packed, separate, bias, residual;
    bool fixed_cols, unrolled; /* Specialized vectors still take cols as their row stride. */
} CfCudaPlan;

typedef struct {
    const void *data;
    size_t bytes;
} CfCudaInput;

enum { CF_CUDA_SKIP_EXTERNAL = -2, CF_CUDA_SKIP_INPUT = -1 };
typedef struct {
    CfCudaInput weights; /* Row-major, raw uint16_t bits for FP16 and BF16. */
    CfCudaInput bias;    /* FP32, or {0} if disabled. */
    int skip_from;       /* Earlier zero-based plan or CF_CUDA_SKIP_*. Ignored without residual. */
} CfCudaBinding;

/* Reading metadata and verifying the package requires no CUDA installation. */
CfCudaPackage *cf_cuda_package_load(const char *path, char *error, size_t capacity);
void cf_cuda_package_free(CfCudaPackage *package);
size_t cf_cuda_package_count(const CfCudaPackage *package);
/* Borrowed until package_free. Out-of-range indices return NULL. */
const CfCudaPlan *cf_cuda_package_plan(const CfCudaPackage *package, size_t index);
/* Zero means no recorded pass count or no supported graph reuse threshold.
 * Replay must save time at the medians and in at least six of seven trials. */
uint64_t cf_cuda_package_passes(const CfCudaPackage *package);
uint64_t cf_cuda_package_min_uses(const CfCudaPackage *package);

/* Bind all plans in order. The returned run owns its resources independently
 * of the package and host arrays. uses is the expected number of synchronous
 * calls. Zero selects direct launches. Capture failure falls back to direct. */
CfCudaRun *cf_cuda_package_bind(const CfCudaPackage *package, unsigned device,
        const CfCudaBinding *layers, size_t count, uint64_t uses, char *error, size_t capacity);
bool cf_cuda_run_graph(const CfCudaRun *run);

enum { CF_CUDA_GRAPH_TRIALS = 7 };
typedef struct {
    /* Nanoseconds per group of passes, except capture (once per binding). */
    uint64_t direct[CF_CUDA_GRAPH_TRIALS], graph[CF_CUDA_GRAPH_TRIALS];
    uint64_t capture[CF_CUDA_GRAPH_TRIALS], first[CF_CUDA_GRAPH_TRIALS];
    uint64_t min_uses; /* First call count meeting both tests, or zero. */
} CfCudaGraphTimings;

/* Explicitly benchmark native launches on one representative request. On
 * success select the mode for uses expected calls and fix the pass count.
 * Zero uses keeps direct launches. Timings may be NULL. A failed calibration
 * reports an error and leaves the previous launch mode in place. */
int cf_cuda_run_calibrate(CfCudaRun *run, CfCudaInput input, const CfCudaInput *skips,
        size_t skip_count, uint64_t passes, uint64_t uses, CfCudaGraphTimings *timings,
        char *error, size_t capacity);

/* Supply external residuals in plan order. passes must match the package
 * or calibration when recorded. Returns zero on success or -1 with a diagnostic in error.
 * Use each run from one thread at a time. */
int cf_cuda_run(CfCudaRun *run, CfCudaInput input, const CfCudaInput *skips, size_t skip_count,
        uint64_t passes, float *output, size_t output_count, char *error, size_t capacity);
void cf_cuda_run_free(CfCudaRun *run);

#ifdef __cplusplus
}
#endif
#endif
