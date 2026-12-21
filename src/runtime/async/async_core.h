#ifndef CF_RT_ASYNC_CORE_H
#define CF_RT_ASYNC_CORE_H

#include <stdint.h>

typedef struct CfAsyncTask {
    void *fiber;
    void *entry;
    void *arg;
    uint64_t result;
    uint64_t wake_ns;
    int32_t wait_fd;
    int32_t wait_events;
    uint32_t done;
    uint32_t started;
} CfAsyncTask;

#endif
