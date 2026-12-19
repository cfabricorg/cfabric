#ifndef CF_V_CCACHE_H
#define CF_V_CCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct {
    pid_t pid;
    struct VCacheEntry *entry;
} VCCJob;

/* args contains the driver and flags, with room for ten more pointers. */
bool v_start_cc(VCCJob *job, char **args, size_t argc, const char *source, const char *object, bool generated);
bool v_finish_cc(VCCJob *job);

#endif
