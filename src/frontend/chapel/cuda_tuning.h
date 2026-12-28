#ifndef CH_CUDA_TUNING_H
#define CH_CUDA_TUNING_H

/* Shared by the offline profile reader and the standalone CUDA package
 * loader. All samples are integer batch times in the original trial order. */
#include <stdbool.h>
#include <stdint.h>

enum { CH_CUDA_TRIALS = 7, CH_CUDA_REQUIRED_WINS = CH_CUDA_TRIALS - 1 };

static inline unsigned ch_cuda_thread_cutoff(bool packed) {
    return packed ? 32 : 16;
}

static inline uint64_t ch_cuda_nth(const uint64_t *samples, int count, int index) {
    uint64_t sorted[CH_CUDA_TRIALS];
    for (int i = 0; i < count; i++) {
        int k = i;
        while (k && sorted[k-1] > samples[i]) { sorted[k] = sorted[k-1]; k--; }
        sorted[k] = samples[i];
    }
    return sorted[index];
}

static inline uint64_t ch_cuda_median(const uint64_t *samples) {
    return ch_cuda_nth(samples, CH_CUDA_TRIALS, CH_CUDA_TRIALS / 2);
}

static inline bool ch_cuda_paired_wins(const uint64_t *candidate, const uint64_t *baseline) {
    int wins = 0;
    for (int i = 0; i < CH_CUDA_TRIALS; i++) wins += candidate[i] < baseline[i];
    return wins >= CH_CUDA_REQUIRED_WINS;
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

typedef struct {
    uint64_t ns[CH_CUDA_KERNELS][3][CH_CUDA_TRIALS]; /* kernel, block size, trial */
} ChCudaVectorTimes;

typedef struct {
    int kernel;
    unsigned threads;
    bool warp;
} ChCudaVectorChoice;

static inline int ch_cuda_mapping(const uint64_t *const *samples, int first, bool warp, bool paired) {
    int base = first + warp, other = first + !warp;
    if (ch_cuda_median(samples[other]) < ch_cuda_median(samples[base]) &&
        (!paired || ch_cuda_paired_wins(samples[other], samples[base]))) return other;
    return base;
}

static inline ChCudaVectorChoice ch_cuda_choose_vector(const ChCudaVectorTimes *times, int count,
                                                       unsigned cols, bool packed, bool paired) {
    const uint64_t *selected[CH_CUDA_KERNELS];
    unsigned threads[CH_CUDA_KERNELS];
    for (int s = 0; s < count; s++) {
        const uint64_t (*samples)[CH_CUDA_TRIALS] = times->ns[s];
        int block = 0;
        for (int b = 1; b < 3; b++) {
            /* Both challengers face 128 threads, independent of visit order. */
            if (ch_cuda_median(samples[b]) < ch_cuda_median(samples[block]) &&
                (!paired || ch_cuda_paired_wins(samples[b], samples[0]))) block = b;
        }
        selected[s] = samples[block];
        threads[s] = ch_cuda_threads[block];
    }
    bool warp = paired && cols > ch_cuda_thread_cutoff(packed);
    int dynamic = ch_cuda_mapping(selected, CH_CUDA_THREAD, warp, paired);
    int best = dynamic;
    if (count > 2) {
        /* Compare both specializations to the same tuned dynamic launch. */
        int fixed = ch_cuda_mapping(selected, CH_CUDA_FIXED_THREAD, warp, paired);
        if (ch_cuda_median(selected[fixed]) < ch_cuda_median(selected[dynamic]) &&
            ch_cuda_paired_wins(selected[fixed], selected[dynamic])) best = fixed;
        if (count > CH_CUDA_UNROLLED &&
            ch_cuda_median(selected[CH_CUDA_UNROLLED]) < ch_cuda_median(selected[best]) &&
            ch_cuda_paired_wins(selected[CH_CUDA_UNROLLED], selected[dynamic])) best = CH_CUDA_UNROLLED;
    }
    bool use_warp = best == CH_CUDA_WARP || best == CH_CUDA_FIXED_WARP;
    return (ChCudaVectorChoice){best, threads[best], use_warp};
}

#endif
