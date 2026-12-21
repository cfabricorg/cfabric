#ifndef CF_RT_HTTP_CORE_H
#define CF_RT_HTTP_CORE_H

#include <stdint.h>

typedef struct CfHttpRoute {
    const char *method;
    const char *path;
    void *handler;
} CfHttpRoute;

typedef struct CfHttpApp {
    CfHttpRoute *routes;
    uint64_t count;
    uint64_t cap;
} CfHttpApp;

#endif
