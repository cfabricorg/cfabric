#ifndef CF_GPU_AUTOTUNE_H
#define CF_GPU_AUTOTUNE_H

/* Backend-independent parameter enumeration and paired timing. The caller
 * owns the values, builds legal variants, and checks each measured result. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name;
    const char *const *values;
    size_t count;
} CfTuneAxis;

/* Last axis varies fastest. Bound the work before compiling any variant. */
static inline size_t cf_tune_count(const CfTuneAxis *axes, size_t n, size_t limit) {
    size_t count = 1;
    for (size_t i = 0; i < n; i++) {
        if (!axes[i].count || axes[i].count > limit / count) return 0;
        count *= axes[i].count;
    }
    return count <= limit ? count : 0;
}

static inline void cf_tune_point(const CfTuneAxis *axes, size_t n, size_t index,
                                 const char **values) {
    while (n) {
        const CfTuneAxis *axis = &axes[--n];
        values[n] = axis->values[index % axis->count];
        index /= axis->count;
    }
}

enum { CF_TUNE_TRIALS = 7, CF_TUNE_REQUIRED_WINS = CF_TUNE_TRIALS - 1 };
typedef uint64_t CfTuneSamples[CF_TUNE_TRIALS];
typedef uint64_t (*CfTuneMeasure)(void *context, size_t variant);

/* Rotate the start of each round to spread startup costs. Zero indicates
 * a failed measurement. Never select from a partial set of samples. */
static inline bool cf_tune_trials(size_t count, uint64_t **samples,
                                  CfTuneMeasure measure, void *context) {
    if (!count) return false;
    for (size_t trial = 0; trial < CF_TUNE_TRIALS; trial++) {
        size_t shift = count > CF_TUNE_TRIALS ? trial * count / CF_TUNE_TRIALS : trial;
        for (size_t i = 0; i < count; i++) {
            size_t k = (i + shift) % count;
            uint64_t ns = measure(context, k);
            if (!ns) return false;
            samples[k][trial] = ns;
        }
    }
    return true;
}

static inline uint64_t cf_tune_nth(const uint64_t *samples, int count, int index) {
    uint64_t sorted[CF_TUNE_TRIALS];
    for (int i = 0; i < count; i++) {
        int k = i;
        while (k && sorted[k-1] > samples[i]) { sorted[k] = sorted[k-1]; k--; }
        sorted[k] = samples[i];
    }
    return sorted[index];
}

static inline uint64_t cf_tune_median(const uint64_t *samples) {
    return cf_tune_nth(samples, CF_TUNE_TRIALS, CF_TUNE_TRIALS / 2);
}

static inline bool cf_tune_paired_wins(const uint64_t *candidate, const uint64_t *baseline) {
    int wins = 0;
    for (int i = 0; i < CF_TUNE_TRIALS; i++) wins += candidate[i] < baseline[i];
    return wins >= CF_TUNE_REQUIRED_WINS;
}

/* Compare every challenger against the same baseline. Keep the first
 * eligible variant on a tie, including the baseline itself. */
static inline size_t cf_tune_best(const CfTuneSamples *samples, size_t count, bool paired) {
    size_t best = 0;
    for (size_t i = 1; i < count; i++) {
        if (cf_tune_median(samples[i]) < cf_tune_median(samples[best]) &&
            (!paired || cf_tune_paired_wins(samples[i], samples[0]))) best = i;
    }
    return best;
}
#endif
