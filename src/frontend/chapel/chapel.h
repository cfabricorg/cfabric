#ifndef CF_CHAPEL_H
#define CF_CHAPEL_H

#include <stdbool.h>

enum { CH_MAX_SETTINGS = 64, CH_MAX_DIRS = 64 };
typedef enum { CH_SCHEDULE_DEFAULT, CH_SCHEDULE_AUTO, CH_SCHEDULE_THREAD, CH_SCHEDULE_WARP } ChapelSchedule;
typedef struct {
    const char *settings[CH_MAX_SETTINGS];
    int count;
    const char *dirs[CH_MAX_DIRS];
    int dir_count;
    ChapelSchedule schedule;
    const char *cache_dir;
    const char *profile_path;
    const char *profile_ptx;
    /* Check the buffer ABI before executing a tuning candidate. */
    bool tuning, packed_features, packed_weights;
    int argc;
    char **argv;
} ChapelOptions;

extern ChapelOptions chapel_options;
void chapel_compile_pipeline(const char *source, const char *path, const ChapelOptions *options);

#endif
