/* ============================================================================
 * CFabric — In-process GPU launcher (CUDA driver / HIP runtime compilation)
 *
 * The vendor libraries are loaded with dlopen at run time: the compiler keeps
 * no build-time GPU SDK dependency and stays zero-malloc. NVIDIA kernels are
 * PTX text handed straight to cuModuleLoadData(); AMD kernels are HIP C
 * compiled in-process with hiprtc and the resulting code object is handed to
 * hipModuleLoadData(). Missing libraries or devices produce a clear error.
 *
 * The HIP path mirrors the Apple Metal launcher: compiled modules and device
 * buffers are cached by source hash / shape, the argument and globals buffers
 * are host-mapped so cf_gpu_args_ptr()/cf_gpu_globals_ptr() work, and batch and
 * persistent submissions share the same API surface.
 * ============================================================================ */
#include "cfabric.h"
#include "policy.h"
#include "cfabric_ir.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int  (*cuInit_fn)(unsigned);
typedef int  (*cuDeviceGet_fn)(int *, int);
typedef int  (*cuCtxGetCurrent_fn)(void **);
typedef int  (*cuCtxCreate_fn)(void **, unsigned, int);
typedef int  (*cuModuleLoadData_fn)(void **, const void *);
typedef int  (*cuModuleUnload_fn)(void *);
typedef int  (*cuModuleGetFunction_fn)(void **, void *, const char *);
typedef int  (*cuMemAlloc_fn)(uint64_t *, size_t);
typedef int  (*cuMemFree_fn)(uint64_t);
typedef int  (*cuMemcpyHtoD_fn)(uint64_t, const void *, size_t);
typedef int  (*cuMemcpyDtoH_fn)(void *, uint64_t, size_t);
typedef int  (*cuLaunchKernel_fn)(void *, unsigned, unsigned, unsigned, unsigned,
                                  unsigned, unsigned, unsigned, void *, void **, void **);
typedef int  (*cuCtxSynchronize_fn)(void);

typedef struct {
    void *lib;
    cuInit_fn init;
    cuDeviceGet_fn device_get;
    cuCtxGetCurrent_fn current;
    cuCtxCreate_fn ctx_create;
    cuModuleLoadData_fn module_load;
    cuModuleUnload_fn module_unload;
    cuModuleGetFunction_fn module_fn;
    cuMemAlloc_fn mem_alloc;
    cuMemFree_fn mem_free;
    cuMemcpyHtoD_fn h2d;
    cuMemcpyDtoH_fn d2h;
    cuLaunchKernel_fn launch;
    cuCtxSynchronize_fn sync;
    void *ctx;
} CuApi;

typedef int  (*hiprtcCreateProgram_fn)(void **, const char *, const char *, int,
                                       const char *const *, const char *const *);
typedef int  (*hiprtcCompileProgram_fn)(void *, int, const char *const *);
typedef int  (*hiprtcGetCodeSize_fn)(void *, size_t *);
typedef int  (*hiprtcGetCode_fn)(void *, char *);
typedef int  (*hiprtcDestroyProgram_fn)(void **);
typedef int  (*hiprtcGetLogSize_fn)(void *, size_t *);
typedef int  (*hiprtcGetLog_fn)(void *, char *);
typedef const char *(*hiprtcGetErrorString_fn)(int);
typedef const char *(*hipGetErrorString_fn)(int);
typedef int  (*hipInit_fn)(unsigned);
typedef int  (*hipModuleLoadData_fn)(void **, const void *);
typedef int  (*hipModuleUnload_fn)(void *);
typedef int  (*hipModuleGetFunction_fn)(void **, void *, const char *);
typedef int  (*hipMalloc_fn)(void **, size_t);
typedef int  (*hipFree_fn)(void *);
typedef int  (*hipHostMalloc_fn)(void **, size_t, unsigned);
typedef int  (*hipHostFree_fn)(void *);
typedef int  (*hipMemcpy_fn)(void *, const void *, size_t, int);
typedef int  (*hipModuleLaunchKernel_fn)(void *, unsigned, unsigned, unsigned,
                                         unsigned, unsigned, unsigned, unsigned,
                                         void *, void **, void *);
typedef int  (*hipDeviceSynchronize_fn)(void);

typedef struct {
    void *rtc_lib;
    void *runtime_lib;
    hiprtcCreateProgram_fn create;
    hiprtcCompileProgram_fn compile;
    hiprtcGetCodeSize_fn code_size;
    hiprtcGetCode_fn get_code;
    hiprtcDestroyProgram_fn destroy;
    hiprtcGetLogSize_fn log_size;
    hiprtcGetLog_fn get_log;
    hiprtcGetErrorString_fn err_str;
    hipGetErrorString_fn rt_err_str;
    hipInit_fn init;
    hipModuleLoadData_fn module_load;
    hipModuleUnload_fn module_unload;
    hipModuleGetFunction_fn module_fn;
    hipMalloc_fn mem_alloc;
    hipFree_fn mem_free;
    hipHostMalloc_fn host_alloc;
    hipHostFree_fn host_free;
    hipMemcpy_fn mem_copy;
    hipModuleLaunchKernel_fn launch;
    hipDeviceSynchronize_fn sync;
} HipApi;

static CuApi s_cu;
static HipApi s_hip;

#define CULOAD(field, type, name) do { \
    cu.field = (type)dlsym(cu.lib, #name); \
    if (!cu.field) { snprintf(g_cf.last_err, sizeof(g_cf.last_err), \
                     "GPU/CUDA: %s not found in driver library", #name); goto fail; } \
} while (0)

#define HLOAD(sym, type, lib, name) do { \
    (sym) = (type)dlsym((lib), (name)); \
    if (!(sym)) { snprintf(g_cf.last_err, sizeof(g_cf.last_err), \
                  "GPU/HIP: %s not found in vendor library", (name)); return -1; } \
} while (0)

static int gpu_cuda_init(void) {
    if (s_cu.lib) return 0;
    CuApi cu = {0};
    cu.lib = dlopen("libcuda.so.1", RTLD_LAZY);
    if (!cu.lib) cu.lib = dlopen("libcuda.so", RTLD_LAZY);
    if (!cu.lib) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU: libcuda.so not available (CUDA driver not installed)");
        return -1;
    }
    CULOAD(init, cuInit_fn, cuInit);
    CULOAD(device_get, cuDeviceGet_fn, cuDeviceGet);
    CULOAD(current, cuCtxGetCurrent_fn, cuCtxGetCurrent);
    CULOAD(ctx_create, cuCtxCreate_fn, cuCtxCreate_v2);
    CULOAD(module_load, cuModuleLoadData_fn, cuModuleLoadData);
    CULOAD(module_unload, cuModuleUnload_fn, cuModuleUnload);
    CULOAD(module_fn, cuModuleGetFunction_fn, cuModuleGetFunction);
    CULOAD(mem_alloc, cuMemAlloc_fn, cuMemAlloc_v2);
    CULOAD(mem_free, cuMemFree_fn, cuMemFree_v2);
    CULOAD(h2d, cuMemcpyHtoD_fn, cuMemcpyHtoD_v2);
    CULOAD(d2h, cuMemcpyDtoH_fn, cuMemcpyDtoH_v2);
    CULOAD(launch, cuLaunchKernel_fn, cuLaunchKernel);
    CULOAD(sync, cuCtxSynchronize_fn, cuCtxSynchronize);
    int dev = 0;
    if (cu.init(0) != 0 || cu.current(&cu.ctx) != 0 ||
        (!cu.ctx && (cu.device_get(&dev, 0) != 0 || cu.ctx_create(&cu.ctx, 0, dev) != 0))) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU: no usable CUDA device");
        goto fail;
    }
    s_cu = cu;
    return 0;

fail:
    dlclose(cu.lib);
    return -1;
}

/* Debian's hiprtc* symbols live inside libamdhip64.so.5; other installs ship
 * a separate libhiprtc.so and versioned sonames. Try all of them, and take
 * each symbol group from the first handle that exports it. */
static void *hip_try_open(const char *name) {
    const char *dir = cf_safe_getenv("CF_ROCM_LIB_DIR");
    char path[512];
    if (dir && *dir) {
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        void *h = dlopen(path, RTLD_LAZY);
        if (h) return h;
    }
    return dlopen(name, RTLD_LAZY);
}

static int gpu_hip_init(void) {
    if (s_hip.rtc_lib && s_hip.runtime_lib) return 0;
    static const char *const names[] = {
        "libamdhip64.so", "libamdhip64.so.7", "libamdhip64.so.6",
        "libamdhip64.so.5", "libamdhip64.so.4",
        "libhiprtc.so", "libhiprtc.so.7", "libhiprtc.so.6",
        "libhiprtc.so.5", "libhiprtc.so.4"
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        void *h = hip_try_open(names[i]);
        if (!h) continue;
        if (!s_hip.runtime_lib && dlsym(h, "hipInit")) s_hip.runtime_lib = h;
        if (!s_hip.rtc_lib && dlsym(h, "hiprtcCreateProgram")) s_hip.rtc_lib = h;
        if (s_hip.runtime_lib && s_hip.rtc_lib) break;
    }
    if (!s_hip.runtime_lib || !s_hip.rtc_lib) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/HIP: ROCm libraries not available (set CF_ROCM_LIB_DIR if needed)");
        return -1;
    }
    HLOAD(s_hip.create, hiprtcCreateProgram_fn, s_hip.rtc_lib, "hiprtcCreateProgram");
    HLOAD(s_hip.compile, hiprtcCompileProgram_fn, s_hip.rtc_lib, "hiprtcCompileProgram");
    HLOAD(s_hip.code_size, hiprtcGetCodeSize_fn, s_hip.rtc_lib, "hiprtcGetCodeSize");
    HLOAD(s_hip.get_code, hiprtcGetCode_fn, s_hip.rtc_lib, "hiprtcGetCode");
    HLOAD(s_hip.destroy, hiprtcDestroyProgram_fn, s_hip.rtc_lib, "hiprtcDestroyProgram");
    HLOAD(s_hip.log_size, hiprtcGetLogSize_fn, s_hip.rtc_lib, "hiprtcGetProgramLogSize");
    HLOAD(s_hip.get_log, hiprtcGetLog_fn, s_hip.rtc_lib, "hiprtcGetProgramLog");
    HLOAD(s_hip.err_str, hiprtcGetErrorString_fn, s_hip.rtc_lib, "hiprtcGetErrorString");
    HLOAD(s_hip.rt_err_str, hipGetErrorString_fn, s_hip.runtime_lib, "hipGetErrorString");
    HLOAD(s_hip.init, hipInit_fn, s_hip.runtime_lib, "hipInit");
    HLOAD(s_hip.module_load, hipModuleLoadData_fn, s_hip.runtime_lib, "hipModuleLoadData");
    HLOAD(s_hip.module_unload, hipModuleUnload_fn, s_hip.runtime_lib, "hipModuleUnload");
    HLOAD(s_hip.module_fn, hipModuleGetFunction_fn, s_hip.runtime_lib, "hipModuleGetFunction");
    HLOAD(s_hip.mem_alloc, hipMalloc_fn, s_hip.runtime_lib, "hipMalloc");
    HLOAD(s_hip.mem_free, hipFree_fn, s_hip.runtime_lib, "hipFree");
    HLOAD(s_hip.host_alloc, hipHostMalloc_fn, s_hip.runtime_lib, "hipHostMalloc");
    HLOAD(s_hip.host_free, hipHostFree_fn, s_hip.runtime_lib, "hipHostFree");
    HLOAD(s_hip.mem_copy, hipMemcpy_fn, s_hip.runtime_lib, "hipMemcpy");
    HLOAD(s_hip.launch, hipModuleLaunchKernel_fn, s_hip.runtime_lib, "hipModuleLaunchKernel");
    HLOAD(s_hip.sync, hipDeviceSynchronize_fn, s_hip.runtime_lib, "hipDeviceSynchronize");
    if (s_hip.init(0) != 0) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: hipInit failed");
        return -1;
    }
    return 0;
}

static int hip_error(int rc, const char *what) {
    const char *text = s_hip.rt_err_str ? s_hip.rt_err_str(rc) : NULL;
    snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: %s failed (%d: %s)",
             what, rc, text ? text : "unknown error");
    return -1;
}

/* Compiled module/function cache, keyed by source text (like gpu_metal.c). */
static struct {
    uint64_t hash;
    size_t   len;
    char     kname[32];
    void    *module;
    void    *function;
} s_hip_cache;

/* Reusable host-mapped argument/globals buffers. */
static struct {
    void  *args, *globals;
    size_t args_bytes, globals_bytes;
} s_hip_res;

/* Sources emitted in another process carry the kernel name in the text; parse
 * it when cf_gpu_entry_core() is unavailable (or disagrees). */
static void kernel_name_from_source(const char *source, char *out, size_t cap) {
    const char *p = strstr(source, "cf_k_");
    if (p) {
        p += 5;
        size_t i = 0;
        while (p[i] >= '0' && p[i] <= '9' && i + 6u < cap) i++;
        if (i) {
            memcpy(out, "cf_k_", 5);
            memcpy(out + 5, p, i);
            out[5 + i] = '\0';
            return;
        }
    }
    snprintf(out, cap, "cf_k_0");
}

static uint64_t hip_hash(const char *s, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int hip_compile(const char *source, char **code, size_t *code_len) {
    void *program = NULL;
    int rc = s_hip.create(&program, source, "cf_kernel.hip", 0, NULL, NULL);
    if (rc != 0) return hip_error(rc, "hiprtcCreateProgram");

    char arch_opt[96];
    const char *opts[2];
    int nopts = 1;
    opts[0] = "-O2";
    const char *arch = cf_safe_getenv("CF_HIP_ARCH");
    if (arch && *arch) {
        snprintf(arch_opt, sizeof(arch_opt), "--offload-arch=%s", arch);
        opts[nopts++] = arch_opt;
    }
    rc = s_hip.compile(program, nopts, opts);
    if (rc != 0) {
        size_t loglen = 0;
        char *log = NULL;
        if (s_hip.log_size(program, &loglen) == 0 && loglen && loglen < 65536) {
            log = (char *)malloc(loglen + 1);
            if (log) {
                s_hip.get_log(program, log);
                log[loglen] = '\0';
            }
        }
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/HIP: hiprtc compilation failed (%s)%s%s",
                 s_hip.err_str ? s_hip.err_str(rc) : "unknown error",
                 log ? ":\n" : "", log ? log : "");
        if (log) free(log);
        s_hip.destroy(&program);
        return -1;
    }
    size_t len = 0;
    if (s_hip.code_size(program, &len) != 0 || len == 0) {
        s_hip.destroy(&program);
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: empty code object");
        return -1;
    }
    char *object = (char *)malloc(len);
    if (!object || s_hip.get_code(program, object) != 0) {
        if (object) free(object);
        s_hip.destroy(&program);
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: cannot read code object");
        return -1;
    }
    s_hip.destroy(&program);
    *code = object;
    *code_len = len;
    return 0;
}

static void hip_kernel_name(char *out, size_t cap) {
    snprintf(out, cap, "cf_k_%u", cf_gpu_entry_core());
}

static int hip_module(const char *source) {
    size_t len = strlen(source);
    uint64_t hash = hip_hash(source, len);
    if (s_hip_cache.module && s_hip_cache.hash == hash && s_hip_cache.len == len)
        return 0;

    char *code = NULL;
    size_t code_len = 0;
    if (hip_compile(source, &code, &code_len) != 0) return -1;
    void *module = NULL;
    int rc = s_hip.module_load(&module, code);
    free(code);  /* hipModuleLoadData copies the object */
    if (rc != 0) return hip_error(rc, "hipModuleLoadData");

    char kname[32];
    hip_kernel_name(kname, sizeof(kname));
    void *function = NULL;
    rc = s_hip.module_fn(&function, module, kname);
    if (rc != 0) {
        kernel_name_from_source(source, kname, sizeof(kname));
        rc = s_hip.module_fn(&function, module, kname);
    }
    if (rc != 0) {
        s_hip.module_unload(module);
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/HIP: kernel '%s' not found in code object", kname);
        return -1;
    }
    if (s_hip_cache.module) s_hip.module_unload(s_hip_cache.module);
    s_hip_cache.hash = hash;
    s_hip_cache.len = len;
    snprintf(s_hip_cache.kname, sizeof(s_hip_cache.kname), "%s", kname);
    s_hip_cache.module = module;
    s_hip_cache.function = function;
    return 0;
}

/* HIP blockDim.x is capped at 1024. Treat blocks*threads as the total thread
 * count (the Metal-style API) and spread it over as many blocks as needed. */
static void hip_geometry(unsigned blocks, unsigned threads,
                         unsigned *grid, unsigned *block) {
    unsigned long long total = (unsigned long long)(blocks ? blocks : 1u) *
                               (unsigned long long)(threads ? threads : 1u);
    unsigned b = threads ? threads : 1u;
    if (b > 1024u) b = 1024u;
    unsigned long long g = (total + b - 1u) / b;
    if (g == 0) g = 1;
    *grid = (unsigned)g;
    *block = b;
}

static int hip_reserve(size_t arg_bytes, size_t globals_bytes) {
    if (!s_hip_res.args || s_hip_res.args_bytes != arg_bytes) {
        if (s_hip_res.args) s_hip.host_free(s_hip_res.args);
        s_hip_res.args = NULL;
        int rc = s_hip.host_alloc(&s_hip_res.args, arg_bytes, 0);
        if (rc != 0) return hip_error(rc, "hipHostMalloc(args)");
        s_hip_res.args_bytes = arg_bytes;
    }
    /* A resident launch passes globals == NULL and size 0: keep the existing
     * buffer instead of shrinking it to one byte. */
    if (globals_bytes == 0 && s_hip_res.globals) return 0;
    size_t gbytes = globals_bytes ? globals_bytes : 1u;
    if (!s_hip_res.globals || s_hip_res.globals_bytes != gbytes) {
        if (s_hip_res.globals) s_hip.host_free(s_hip_res.globals);
        s_hip_res.globals = NULL;
        int rc = s_hip.host_alloc(&s_hip_res.globals, gbytes, 0);
        if (rc != 0) return hip_error(rc, "hipHostMalloc(globals)");
        s_hip_res.globals_bytes = gbytes;
    }
    return 0;
}

int cf_hip_launch(const char *source, uint64_t *args, unsigned nargs,
                  unsigned char *globals, size_t globals_bytes,
                  unsigned blocks, unsigned threads) {
    if (!source) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: null kernel source");
        return -1;
    }
    if (gpu_hip_init() != 0 || hip_module(source) != 0) return -1;
    size_t arg_bytes = (size_t)(nargs ? nargs : 256u) * 8u;
    if (hip_reserve(arg_bytes, globals_bytes) != 0) return -1;
    if (args) memcpy(s_hip_res.args, args, arg_bytes);
    if (globals && globals_bytes) memcpy(s_hip_res.globals, globals, globals_bytes);

    void *a = s_hip_res.args, *g = s_hip_res.globals;
    void *params[2] = {&a, &g};
    unsigned grid, block;
    hip_geometry(blocks, threads, &grid, &block);
    int rc = s_hip.launch(s_hip_cache.function, grid, 1, 1,
                          block, 1, 1, 0, NULL, params, NULL);
    if (rc == 0) rc = s_hip.sync();
    if (rc != 0) return hip_error(rc, "kernel launch");
    if (args) memcpy(args, s_hip_res.args, arg_bytes);
    if (globals && globals_bytes) memcpy(globals, s_hip_res.globals, globals_bytes);
    return 0;
}

void *cf_hip_args_ptr(void) {
    if (gpu_hip_init() != 0) return NULL;
    return s_hip_res.args;
}

void *cf_hip_globals_ptr(void) {
    if (gpu_hip_init() != 0) return NULL;
    return s_hip_res.globals;
}

/* Sequential launches through one cached module; the API matches Metal's
 * batched submission (up to 64 calls, one synchronization per call). */
int cf_hip_launch_batch(const char *source, const void *calls_v, int ncalls,
                        unsigned blocks, unsigned threads) {
    const CfGpuCall *calls = (const CfGpuCall *)calls_v;
#define CF_HIP_MAX_BATCH 64
    if (!source || !calls || ncalls < 1 || ncalls > CF_HIP_MAX_BATCH) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/HIP: invalid batch (max %d calls)", CF_HIP_MAX_BATCH);
        return -1;
    }
    if (gpu_hip_init() != 0 || hip_module(source) != 0) return -1;
    for (int i = 0; i < ncalls; i++) {
        size_t abytes = (size_t)(calls[i].nargs ? calls[i].nargs : 256u) * 8u;
        if (hip_reserve(abytes, calls[i].globals_bytes) != 0) return -1;
        if (!calls[i].args) {
            snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: null batch argument buffer");
            return -1;
        }
        memcpy(s_hip_res.args, calls[i].args, abytes);
        if (calls[i].globals && calls[i].globals_bytes)
            memcpy(s_hip_res.globals, calls[i].globals, calls[i].globals_bytes);
        void *a = s_hip_res.args, *g = s_hip_res.globals;
        void *params[2] = {&a, &g};
        unsigned grid, block;
        hip_geometry(blocks, threads, &grid, &block);
        int rc = s_hip.launch(s_hip_cache.function, grid, 1, 1,
                              block, 1, 1, 0, NULL, params, NULL);
        if (rc == 0) rc = s_hip.sync();
        if (rc != 0) return hip_error(rc, "batch kernel launch");
        memcpy(calls[i].args, s_hip_res.args, abytes);
        if (calls[i].globals && calls[i].globals_bytes)
            memcpy(calls[i].globals, s_hip_res.globals, calls[i].globals_bytes);
    }
    return 0;
#undef CF_HIP_MAX_BATCH
}

/* --- Persistent kernel: one dispatch, many jobs --------------------------- */
static struct {
    void *module, *function;
    void *args_pool, *globals_pool, *job_count, *jobs_done, *control;
    uint64_t *h_args;
    unsigned char *h_globals;
    volatile uint32_t *h_job_count, *h_jobs_done, *h_control;
    int njobs;
    size_t gbytes;
    uint32_t gen;
    bool active;
} s_hip_pers;

int cf_hip_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                            size_t globals_bytes) {
    if (gpu_hip_init() != 0) return -1;
    if (s_hip_pers.active || !source || njobs < 1 || njobs > 64 || !globals_bytes) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: invalid persistent start");
        return -1;
    }
    char *code = NULL;
    size_t code_len = 0;
    if (hip_compile(source, &code, &code_len) != 0) return -1;
    void *module = NULL;
    int rc = s_hip.module_load(&module, code);
    free(code);
    if (rc != 0) return hip_error(rc, "persistent hipModuleLoadData");
    char kname[32];
    hip_kernel_name(kname, sizeof(kname));
    void *function = NULL;
    rc = s_hip.module_fn(&function, module, kname);
    if (rc != 0) { s_hip.module_unload(module); return hip_error(rc, "persistent kernel lookup"); }

    size_t asize = (size_t)njobs * 256u * 8u;
    size_t gsize = (size_t)njobs * globals_bytes;
    void *buf[5] = {NULL, NULL, NULL, NULL, NULL};
    size_t sizes[5] = {asize, gsize, sizeof(uint32_t),
                       (size_t)njobs * sizeof(uint32_t), 2u * sizeof(uint32_t)};
    for (unsigned i = 0; i < 5; i++) {
        rc = s_hip.host_alloc(&buf[i], sizes[i], 0);
        if (rc != 0) {
            for (unsigned j = 0; j < 5; j++) if (buf[j]) s_hip.host_free(buf[j]);
            s_hip.module_unload(module);
            return hip_error(rc, "persistent hipHostMalloc");
        }
        memset(buf[i], 0, sizes[i]);
    }
    s_hip_pers.args_pool = buf[0];
    s_hip_pers.globals_pool = buf[1];
    s_hip_pers.job_count = buf[2];
    s_hip_pers.jobs_done = buf[3];
    s_hip_pers.control = buf[4];
    s_hip_pers.h_args = (uint64_t *)buf[0];
    s_hip_pers.h_globals = (unsigned char *)buf[1];
    s_hip_pers.h_job_count = (volatile uint32_t *)buf[2];
    s_hip_pers.h_jobs_done = (volatile uint32_t *)buf[3];
    s_hip_pers.h_control = (volatile uint32_t *)buf[4];
    __atomic_store_n(&s_hip_pers.h_control[1], (uint32_t)globals_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&s_hip_pers.h_job_count[0], (uint32_t)njobs, __ATOMIC_RELAXED);
    __atomic_store_n(&s_hip_pers.h_control[0], 1u, __ATOMIC_RELEASE);

    void *a = s_hip_pers.args_pool, *g = s_hip_pers.globals_pool;
    void *jc = s_hip_pers.job_count, *jd = s_hip_pers.jobs_done, *ctl = s_hip_pers.control;
    void *params[5] = {&a, &g, &jc, &jd, &ctl};
    rc = s_hip.launch(function, (unsigned)njobs, 1, 1,
                      1, 1, threads_per_job ? threads_per_job : 1u,
                      0, NULL, params, NULL);
    if (rc != 0) {
        __atomic_store_n(&s_hip_pers.h_control[0], 0u, __ATOMIC_RELEASE);
        s_hip.sync();
        for (unsigned i = 0; i < 5; i++) s_hip.host_free(buf[i]);
        s_hip.module_unload(module);
        return hip_error(rc, "persistent kernel launch");
    }
    s_hip_pers.module = module;
    s_hip_pers.function = function;
    s_hip_pers.njobs = njobs;
    s_hip_pers.gbytes = globals_bytes;
    s_hip_pers.gen = 1u;
    s_hip_pers.active = true;
    return 0;
}

int cf_hip_persistent_submit(int job, const uint64_t *args,
                             const unsigned char *globals, size_t globals_bytes) {
    if (!s_hip_pers.active || job < 0 || job >= s_hip_pers.njobs) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: invalid persistent job");
        return -1;
    }
    if (args) memcpy(s_hip_pers.h_args + (size_t)job * 256u, args, 256u * 8u);
    if (globals && globals_bytes)
        memcpy(s_hip_pers.h_globals + (size_t)job * s_hip_pers.gbytes, globals,
               globals_bytes > s_hip_pers.gbytes ? s_hip_pers.gbytes : globals_bytes);
    s_hip_pers.gen++;
    __atomic_store_n(&s_hip_pers.h_control[0], s_hip_pers.gen, __ATOMIC_RELEASE);
    return 0;
}

int cf_hip_persistent_wait(int job, uint64_t *args,
                           unsigned char *globals, size_t globals_bytes) {
    if (!s_hip_pers.active || job < 0 || job >= s_hip_pers.njobs) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/HIP: invalid persistent job");
        return -1;
    }
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned spins = 0;
    for (;;) {
        if (__atomic_load_n(&s_hip_pers.h_jobs_done[job], __ATOMIC_ACQUIRE) >= s_hip_pers.gen)
            break;
        if (++spins == 1000000u) {
            __atomic_store_n(&s_hip_pers.h_control[0], s_hip_pers.gen, __ATOMIC_RELEASE);
            spins = 0;
        }
        /* Check the 5 s deadline every 2^16 spins: clock_gettime in the hot
         * loop costs a vDSO call per iteration and competes for the same
         * cachelines the device-side writers are publishing. */
        if ((spins & 0xFFFFu) == 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if ((now.tv_sec - t0.tv_sec) * 1000000000LL + now.tv_nsec - t0.tv_nsec > 5000000000LL) {
                snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                         "GPU/HIP: persistent job timed out (done=%u gen=%u)",
                         __atomic_load_n(&s_hip_pers.h_jobs_done[job], __ATOMIC_RELAXED),
                         s_hip_pers.gen);
                return -1;
            }
        }
    }
    if (args) memcpy(args, s_hip_pers.h_args + (size_t)job * 256u, 256u * 8u);
    if (globals && globals_bytes)
        memcpy(globals, s_hip_pers.h_globals + (size_t)job * s_hip_pers.gbytes,
               globals_bytes > s_hip_pers.gbytes ? s_hip_pers.gbytes : globals_bytes);
    return 0;
}

void cf_hip_persistent_stop(void) {
    if (!s_hip_pers.active) return;
    __atomic_store_n(&s_hip_pers.h_control[0], 0u, __ATOMIC_RELEASE);
    s_hip.sync();
    void *buf[5] = {s_hip_pers.args_pool, s_hip_pers.globals_pool,
                    s_hip_pers.job_count, s_hip_pers.jobs_done, s_hip_pers.control};
    for (unsigned i = 0; i < 5; i++) if (buf[i]) s_hip.host_free(buf[i]);
    s_hip.module_unload(s_hip_pers.module);
    memset(&s_hip_pers, 0, sizeof(s_hip_pers));
}

static int cuda_error(const char *step, int rc) {
    snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/CUDA: %s (%d)", step, rc);
    return -1;
}

static int cuda_check_context(const CfCudaKernel *kernel) {
    void *current = NULL;
    if (!kernel || !kernel->module || !kernel->function || !s_cu.current)
        return cuda_error("kernel is not loaded", -1);
    int rc = s_cu.current(&current);
    if (rc || !current || current != kernel->context)
        return cuda_error("kernel needs its original CUDA context", rc);
    return 0;
}

int cf_cuda_load(CfCudaKernel *kernel, const char *ptx) {
    if (!kernel || kernel->module || !ptx || !*ptx)
        return cuda_error("expected PTX and an empty kernel handle", -1);
    if (gpu_cuda_init() != 0) return -1;
    CfCudaKernel k = {0};
    int rc = s_cu.current(&k.context);
    if (rc || !k.context) return cuda_error("no current CUDA context", rc);
    rc = s_cu.module_load(&k.module, ptx);
    if (rc) return cuda_error("cannot load PTX module", rc);
    char name[32];
    kernel_name_from_source(ptx, name, sizeof(name));
    rc = s_cu.module_fn(&k.function, k.module, name);
    if (rc) {
        s_cu.module_unload(k.module);
        return cuda_error("cannot find PTX entry", rc);
    }
    *kernel = k;
    return 0;
}

int cf_cuda_launch_device(const CfCudaKernel *kernel, uint64_t device_args,
                          uint64_t device_globals, unsigned blocks,
                          unsigned threads, void *stream) {
    if (!device_args || !blocks || !threads || threads > 1024)
        return cuda_error("invalid argument buffer or launch dimensions", -1);
    if (cuda_check_context(kernel)) return -1;
    void *params[] = {&device_args, &device_globals};
    int rc = s_cu.launch(kernel->function, blocks, 1, 1, threads, 1, 1,
                         0, stream, params, NULL);
    return rc ? cuda_error("cannot launch PTX kernel", rc) : 0;
}

int cf_cuda_unload(CfCudaKernel *kernel) {
    if (!kernel) return cuda_error("null kernel handle", -1);
    if (!kernel->module) return 0;
    if (cuda_check_context(kernel)) return -1;
    int rc = s_cu.module_unload(kernel->module);
    if (rc) return cuda_error("cannot unload PTX module", rc);
    memset(kernel, 0, sizeof(*kernel));
    return 0;
}

static int gpu_cuda_batch(const char *source, const CfGpuCall *calls, int count,
                          unsigned blocks, unsigned threads) {
    if (!source || !calls || count < 1 || count > 64 || !blocks || !threads || threads > 1024)
        return cuda_error("invalid kernel batch or launch dimensions", -1);
    size_t globals_bytes = 0;
    for (int i = 0; i < count; i++) {
        if (!calls[i].args || calls[i].nargs > 256u)
            return cuda_error("invalid argument buffer or count", -1);
        if (calls[i].globals_bytes > globals_bytes) globals_bytes = calls[i].globals_bytes;
    }
    CfCudaKernel kernel = {0};
    if (cf_cuda_load(&kernel, source)) return -1;
    uint64_t d_args = 0, d_globals = 0;
    const char *step = "allocate device buffers";
    /* Even a short argument list needs storage for the return at slot 255. */
    int rc = s_cu.mem_alloc(&d_args, 256u * 8u);
    if (rc == 0 && globals_bytes) rc = s_cu.mem_alloc(&d_globals, globals_bytes);
    if (rc != 0) goto cleanup;
    for (int i = 0; i < count; i++) {
        const CfGpuCall *call = &calls[i];
        size_t bytes = call->globals_bytes;
        uint64_t slots[256] = {0};
        size_t arg_bytes = (call->nargs ? call->nargs : 256u) * sizeof(*slots);
        memcpy(slots, call->args, arg_bytes);
        step = "copy inputs to device";
        rc = s_cu.h2d(d_args, slots, sizeof(slots));
        if (!rc && call->globals && bytes) rc = s_cu.h2d(d_globals, call->globals, bytes);
        if (rc) break;
        rc = cf_cuda_launch_device(&kernel, d_args, d_globals, blocks, threads, NULL);
        if (rc) break;
        step = "synchronize kernel";
        rc = s_cu.sync();
        if (rc) break;
        step = "copy results from device";
        if (call->globals && bytes) rc = s_cu.d2h(call->globals, d_globals, bytes);
        if (!rc) rc = s_cu.d2h(call->args, d_args, arg_bytes);
        if (rc) break;
    }

cleanup:
    if (d_globals) s_cu.mem_free(d_globals);
    if (d_args) s_cu.mem_free(d_args);
    if (cf_cuda_unload(&kernel)) return -1;
    if (rc == -1) return -1; /* launch already reported its error */
    return rc ? cuda_error(step, rc) : 0;
}

/* Returns 0 on success, -1 with g_cf.last_err set on failure. */
int cf_gpu_launch(const char *source, uint64_t *args, unsigned nargs,
                   unsigned char *globals, size_t globals_bytes,
                   unsigned blocks, unsigned threads) {
    if (!source || !args) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU: null kernel or argument buffer");
        return -1;
    }

    if (g_cf.target_arch == ARCH_CUDA) {
        CfGpuCall call = {args, nargs, globals, globals_bytes};
        return gpu_cuda_batch(source, &call, 1, blocks, threads);
    }

    if (g_cf.target_arch == ARCH_HIP)
        return cf_hip_launch(source, args, nargs, globals, globals_bytes, blocks, threads);

    if (g_cf.target_arch == ARCH_METAL)
        return cf_metal_launch(source, args, nargs, globals, globals_bytes, blocks, threads);

    snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU: no CUDA/HIP/Metal target selected");
    return -1;
}

/* These entry points predate HIP and were Metal-only. Keep Metal as the
 * default so existing callers (bench/probe programs that never set a compiler
 * target) keep working; HIP is selected by ARCH_HIP. */
int cf_gpu_launch_batch(const char *source, const void *calls, int ncalls,
                         unsigned blocks, unsigned threads) {
    if (g_cf.target_arch == ARCH_CUDA) return gpu_cuda_batch(source, calls, ncalls, blocks, threads);
    if (g_cf.target_arch == ARCH_HIP)
        return cf_hip_launch_batch(source, calls, ncalls, blocks, threads);
    return cf_metal_launch_batch(source, calls, ncalls, blocks, threads);
}

void *cf_gpu_args_ptr(void) {
    if (g_cf.target_arch == ARCH_CUDA) return NULL;
    if (g_cf.target_arch == ARCH_HIP) return cf_hip_args_ptr();
    return cf_metal_args_ptr();
}

void *cf_gpu_globals_ptr(void) {
    if (g_cf.target_arch == ARCH_CUDA) return NULL;
    if (g_cf.target_arch == ARCH_HIP) return cf_hip_globals_ptr();
    return cf_metal_globals_ptr();
}

int cf_gpu_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                             size_t globals_bytes) {
    if (g_cf.target_arch == ARCH_CUDA) return cuda_error("persistent dispatch is unavailable", -1);
    if (g_cf.target_arch == ARCH_HIP)
        return cf_hip_persistent_start(source, njobs, threads_per_job, globals_bytes);
    return cf_metal_persistent_start(source, njobs, threads_per_job, globals_bytes);
}

int cf_gpu_persistent_submit(int job, const uint64_t *args,
                              const unsigned char *globals, size_t globals_bytes) {
    if (g_cf.target_arch == ARCH_CUDA) return cuda_error("persistent dispatch is unavailable", -1);
    if (g_cf.target_arch == ARCH_HIP)
        return cf_hip_persistent_submit(job, args, globals, globals_bytes);
    return cf_metal_persistent_submit(job, args, globals, globals_bytes);
}

int cf_gpu_persistent_wait(int job, uint64_t *args,
                            unsigned char *globals, size_t globals_bytes) {
    if (g_cf.target_arch == ARCH_CUDA) return cuda_error("persistent dispatch is unavailable", -1);
    if (g_cf.target_arch == ARCH_HIP)
        return cf_hip_persistent_wait(job, args, globals, globals_bytes);
    return cf_metal_persistent_wait(job, args, globals, globals_bytes);
}

void cf_gpu_persistent_stop(void) {
    if (g_cf.target_arch == ARCH_CUDA) return;
    if (g_cf.target_arch == ARCH_HIP) cf_hip_persistent_stop();
    else cf_metal_persistent_stop();
}
