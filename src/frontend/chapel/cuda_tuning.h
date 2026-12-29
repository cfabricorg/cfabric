#ifndef CH_CUDA_TUNING_H
#define CH_CUDA_TUNING_H

/* Shared by the offline profile reader and the standalone CUDA package
 * loader. All samples are integer batch times in the original trial order. */
#include "gpu/autotune.h"

static inline unsigned ch_cuda_thread_cutoff(bool packed) {
    return packed ? 32 : 16;
}

/* Lexical order preserves the original tie break for median-only packages. */
static const unsigned ch_cuda_threads[] = {128, 256, 64};

enum {
    CH_CUDA_THREAD, CH_CUDA_WARP, CH_CUDA_FIXED_THREAD, CH_CUDA_FIXED_WARP,
    CH_CUDA_UNROLLED, CH_CUDA_KERNELS
};
static const char *const ch_cuda_vector_names[] = {
    "thread", "warp", "fixed-thread", "fixed-warp", "unrolled-thread"
};

static inline int ch_cuda_vector_count(unsigned version, unsigned cols) {
    if (version == 1) return 2;
    return cols <= 32 ? 5 : 4;
}

typedef CfTuneSamples ChCudaBlocks[3]; /* block size, trial */

typedef struct {
    int kernel;
    unsigned threads;
    bool warp;
} ChCudaVectorChoice;

static inline int ch_cuda_mapping(const uint64_t *const *samples, int first, bool warp, bool paired) {
    int base = first + warp, other = first + !warp;
    if (cf_tune_median(samples[other]) < cf_tune_median(samples[base]) &&
        (!paired || cf_tune_paired_wins(samples[other], samples[base]))) return other;
    return base;
}

static inline ChCudaVectorChoice ch_cuda_choose_vector(const ChCudaBlocks *times, int count,
                                                       unsigned cols, bool packed, bool paired,
                                                       const unsigned *required) {
    const uint64_t *selected[CH_CUDA_KERNELS] = {0};
    unsigned threads[CH_CUDA_KERNELS];
    for (int s = 0; s < count; s++) {
        const uint64_t (*samples)[CF_TUNE_TRIALS] = times[s];
        size_t block = required ? 0 : cf_tune_best(samples, 3, paired);
        selected[s] = samples[block];
        threads[s] = required ? required[s] : ch_cuda_threads[block];
    }
    bool warp = paired && cols > ch_cuda_thread_cutoff(packed);
    int dynamic = ch_cuda_mapping(selected, CH_CUDA_THREAD, warp, paired);
    int best = dynamic;
    if (count > 2) {
        /* Compare both specializations to the same tuned dynamic launch. */
        int fixed = ch_cuda_mapping(selected, CH_CUDA_FIXED_THREAD, warp, paired);
        if (cf_tune_median(selected[fixed]) < cf_tune_median(selected[dynamic]) &&
            cf_tune_paired_wins(selected[fixed], selected[dynamic])) best = fixed;
        if (count > CH_CUDA_UNROLLED &&
            cf_tune_median(selected[CH_CUDA_UNROLLED]) < cf_tune_median(selected[best]) &&
            cf_tune_paired_wins(selected[CH_CUDA_UNROLLED], selected[dynamic])) best = CH_CUDA_UNROLLED;
    }
    bool use_warp = best == CH_CUDA_WARP || best == CH_CUDA_FIXED_WARP;
    return (ChCudaVectorChoice){best, threads[best], use_warp};
}

#endif
