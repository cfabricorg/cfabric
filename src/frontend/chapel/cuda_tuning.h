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

typedef struct {
    uint64_t ns[2][3][CH_CUDA_TRIALS]; /* thread/warp, block size, trial */
} ChCudaVectorTimes;

typedef struct {
    bool warp;
    unsigned threads;
} ChCudaVectorChoice;

static inline ChCudaVectorChoice ch_cuda_choose_vector(const ChCudaVectorTimes *times,
                                                       unsigned cols, bool packed, bool paired) {
    int block[2] = {0, 0};
    for (int s = 0; s < 2; s++) {
        const uint64_t (*samples)[CH_CUDA_TRIALS] = times->ns[s];
        uint64_t best = ch_cuda_median(samples[0]);
        for (int b = 1; b < 3; b++) {
            uint64_t median = ch_cuda_median(samples[b]);
            /* Both challengers face 128 threads, independent of visit order. */
            if (median < best && (!paired || ch_cuda_paired_wins(samples[b], samples[0]))) {
                best = median;
                block[s] = b;
            }
        }
    }
    int base = paired && cols > ch_cuda_thread_cutoff(packed);
    const uint64_t *baseline = times->ns[base][block[base]];
    const uint64_t *other = times->ns[!base][block[!base]];
    if (ch_cuda_median(other) < ch_cuda_median(baseline) &&
        (!paired || ch_cuda_paired_wins(other, baseline))) base = !base;
    return (ChCudaVectorChoice){base, ch_cuda_threads[block[base]]};
}

#endif
