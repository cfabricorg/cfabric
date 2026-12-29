#include "gpu/autotune.h"
#include <assert.h>

static uint64_t measure(void *data, size_t index) {
    unsigned *calls = data;
    unsigned trial = *calls / 3;
    assert(index == (*calls + trial) % 3);
    (*calls)++;
    /* Variant 1 has a better median but only five wins. */
    return trial + (index == 0 ? 100 : index == 2 ? 80 : trial < 5 ? 10 : 120);
}

static uint64_t fail(void *data, size_t index) {
    return measure(data, index) && index != 2;
}

int main(void) {
    const char *tile[] = {"16", "32"}, *unroll[] = {"1", "2", "4"}, *values[2];
    CfTuneAxis axes[] = {{"tile", tile, 2}, {"unroll", unroll, 3}};
    assert(cf_tune_count(axes, 2, 6) == 6);
    assert(!cf_tune_count(axes, 2, 5));
    for (size_t i = 0; i < 6; i++) {
        cf_tune_point(axes, 2, i, values);
        assert(values[0] == tile[i / 3] && values[1] == unroll[i % 3]);
    }
    axes[1].count = SIZE_MAX;
    assert(!cf_tune_count(axes, 2, SIZE_MAX));
    CfTuneSamples times[3];
    uint64_t *samples[] = {times[0], times[1], times[2]};
    unsigned calls = 0;
    assert(cf_tune_trials(3, samples, measure, &calls));
    assert(calls == 3 * CF_TUNE_TRIALS);
    assert(cf_tune_best(times, 3, true) == 2);
    assert(cf_tune_best(times, 3, false) == 1);
    calls = 0;
    assert(!cf_tune_trials(3, samples, fail, &calls) && calls == 3);
}
