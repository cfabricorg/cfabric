#ifndef CF_CHAPEL_H
#define CF_CHAPEL_H

#include <stdbool.h>

enum { CH_MAX_SETTINGS = 64, CH_MAX_DIRS = 64 };
enum { CH_TUNE_AXES = 6, CH_TUNE_VARIANTS = 16, CH_TUNE_SETTING = 64 };
typedef struct {
    unsigned count;
    char axes[CH_TUNE_AXES][CH_TUNE_VARIANTS * CH_TUNE_SETTING];
} ChapelTuneSpace;
typedef enum { CH_SCHEDULE_DEFAULT, CH_SCHEDULE_AUTO, CH_SCHEDULE_THREAD, CH_SCHEDULE_WARP } ChapelSchedule;
typedef struct {
    const char *settings[CH_MAX_SETTINGS];
    int count;
    const char *dirs[CH_MAX_DIRS];
    int dir_count;
    ChapelSchedule schedule;
    unsigned row_lanes, token_tile;
    const char *cache_dir;
    const char *profile_path;
    unsigned profile_threads;
    const char *profile_ptx;
    /* Check the buffer ABI before executing a tuning candidate. */
    bool tuning, tuning_batch, packed_features, packed_weights;
    bool mma_scalar_loads, wmma, async_tiles;
    int argc;
    char **argv;
} ChapelOptions;

extern ChapelOptions chapel_options;
void chapel_tune_space(const char *source, const char *path, const ChapelOptions *options, ChapelTuneSpace *space);
int chapel_run_resident(const char *source, const char *path, const ChapelOptions *options);
void chapel_compile_pipeline(const char *source, const char *path, const ChapelOptions *options);

#endif
