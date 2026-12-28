#ifndef CF_CUDA_GRAPH_H
#define CF_CUDA_GRAPH_H

/* Optional CUDA driver interop for both standalone hosts and libcfabric.
 * The caller owns the dlopen handle, context, stream and executable graphs. */
#include <dlfcn.h>
#include <stddef.h>

typedef struct {
    int (*begin)(void *, int);
    int (*end)(void *, void **);
    int (*instantiate)(void **, void *, unsigned long long);
    int (*destroy)(void *);
    int (*launch)(void *, void *);
    int (*release)(void *);
} CfCudaGraphApi;

/* A nonzero result leaves the regular launch path available. */
static inline int cf_cuda_graph_init(CfCudaGraphApi *api, void *driver) {
    if (!api || !driver) return -1;
    CfCudaGraphApi a;
    a.begin = (int (*)(void *, int))dlsym(driver, "cuStreamBeginCapture_v2");
    a.end = (int (*)(void *, void **))dlsym(driver, "cuStreamEndCapture");
    a.instantiate = (int (*)(void **, void *, unsigned long long))
        dlsym(driver, "cuGraphInstantiateWithFlags");
    a.destroy = (int (*)(void *))dlsym(driver, "cuGraphDestroy");
    a.launch = (int (*)(void *, void *))dlsym(driver, "cuGraphLaunch");
    a.release = (int (*)(void *))dlsym(driver, "cuGraphExecDestroy");
    if (!a.begin || !a.end || !a.instantiate || !a.destroy || !a.launch || !a.release)
        return -1;
    *api = a;
    return 0;
}

/* Record asynchronous launches on a non-legacy stream. A successful capture
 * produces an executable but does not execute it. The callback must leave
 * the context current and return zero on success. Always end capture, even
 * after a rejected launch, so the caller can continue using its stream. */
static inline int cf_cuda_graph_capture(const CfCudaGraphApi *api, void **exec,
                                        void *stream, int (*record)(void *, void *),
                                        void *data) {
    if (!api || !api->begin || !stream || !record || !exec || *exec) return -1;
    int rc = api->begin(stream, 1); /* CU_STREAM_CAPTURE_MODE_THREAD_LOCAL */
    if (rc) return rc;
    void *graph = NULL, *instance = NULL;
    rc = record(stream, data);
    int end = api->end(stream, &graph);
    if (!rc) rc = end;
    if (!graph) return rc ? rc : -1;
    if (!rc) rc = api->instantiate(&instance, graph, 0);
    int destroy = api->destroy(graph);
    if (rc) return rc;
    if (destroy) {
        api->release(instance);
        return destroy;
    }
    *exec = instance;
    return 0;
}

#endif
