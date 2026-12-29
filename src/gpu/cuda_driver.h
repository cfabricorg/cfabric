#ifndef CF_CUDA_DRIVER_H
#define CF_CUDA_DRIVER_H

/* CUDA driver subset shared by native package launches and compiler tuning.
 * Callers close *library even if a required symbol is unavailable. */
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>

typedef uint64_t CfCudaPtr;
typedef struct {
    int (*init)(unsigned);
    int (*device)(int *, int);
    int (*name)(char *, int, int);
    int (*uuid)(void *, int);
    int (*capability)(int *, int *, int);
    int (*version)(int *);
    int (*retain)(void **, int);
    int (*release)(int);
    int (*push)(void *);
    int (*pop)(void **);
    int (*alloc)(CfCudaPtr *, size_t);
    int (*free)(CfCudaPtr);
    int (*upload)(CfCudaPtr, const void *, size_t);
    int (*download)(void *, CfCudaPtr, size_t);
    int (*load)(void **, const void *);
    int (*function)(void **, void *, const char *);
    int (*unload)(void *);
    int (*launch)(void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                  unsigned, void *, void **, void **);
    int (*sync)(void *);
} CfCudaDriver;

static inline const char *cf_cuda_driver_open(CfCudaDriver *cu, void **library) {
    *library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!*library) *library = dlopen("libcuda.so", RTLD_NOW | RTLD_LOCAL);
    if (!*library) return "cannot load CUDA driver";
#define LOAD(member, symbol) do { \
    cu->member = dlsym(*library, symbol); \
    if (!cu->member) return "missing CUDA driver function " symbol; \
} while (0)
    LOAD(init, "cuInit");
    LOAD(device, "cuDeviceGet");
    LOAD(name, "cuDeviceGetName");
    cu->uuid = dlsym(*library, "cuDeviceGetUuid_v2");
    if (!cu->uuid) LOAD(uuid, "cuDeviceGetUuid");
    LOAD(capability, "cuDeviceComputeCapability");
    LOAD(version, "cuDriverGetVersion");
    LOAD(retain, "cuDevicePrimaryCtxRetain");
    cu->release = dlsym(*library, "cuDevicePrimaryCtxRelease_v2");
    if (!cu->release) LOAD(release, "cuDevicePrimaryCtxRelease");
    LOAD(push, "cuCtxPushCurrent_v2");
    LOAD(pop, "cuCtxPopCurrent_v2");
    LOAD(alloc, "cuMemAlloc_v2");
    LOAD(free, "cuMemFree_v2");
    LOAD(upload, "cuMemcpyHtoD_v2");
    LOAD(download, "cuMemcpyDtoH_v2");
    LOAD(load, "cuModuleLoadData");
    LOAD(function, "cuModuleGetFunction");
    LOAD(unload, "cuModuleUnload");
    LOAD(launch, "cuLaunchKernel");
    LOAD(sync, "cuStreamSynchronize");
#undef LOAD
    return NULL;
}

#endif
