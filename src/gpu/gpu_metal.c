/* ============================================================================
 * CFabric — Apple Metal launcher, in pure C (no Objective-C source, no link flags)
 *
 * Metal is an Objective-C API. Everything here is reached with dlopen + dlsym:
 * libobjc supplies objc_getClass/objc_msgSend and the autorelease pool helpers,
 * Metal.framework supplies MTLCreateSystemDefaultDevice/MTLSizeMake. Kernel
 * source (MSL) is compiled in-process with newLibraryWithSource, so the model
 * matches the CUDA/HIP launchers. All object handles are void * and every
 * message is a typed cast of objc_msgSend -- no struct-returning messages.
 *
 * Missing frameworks or a missing device produce a clear cf_last_error().
 * ============================================================================ */
#include "cfabric.h"
#include "cfabric_ir.h"

#ifdef _WIN32
#include <stdio.h>

static int metal_unavailable(void) {
    snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: Metal is only available on macOS");
    return -1;
}

int cf_metal_launch(const char *source, uint64_t *args, unsigned nargs,
                    unsigned char *globals, size_t globals_bytes,
                    unsigned blocks, unsigned threads) {
    (void)source; (void)args; (void)nargs; (void)globals; (void)globals_bytes;
    (void)blocks; (void)threads;
    return metal_unavailable();
}

int cf_metal_launch_profile(const char *source, uint64_t *args, unsigned nargs,
                            unsigned char *globals, size_t globals_bytes,
                            unsigned blocks, unsigned threads,
                            double *compile_ms, double *launch_ms) {
    (void)source; (void)args; (void)nargs; (void)globals; (void)globals_bytes;
    (void)blocks; (void)threads; (void)compile_ms; (void)launch_ms;
    return metal_unavailable();
}

void *cf_metal_args_ptr(void) { return NULL; }
void *cf_metal_globals_ptr(void) { return NULL; }

int cf_metal_launch_batch(const char *source, const void *calls_v, int ncalls,
                          unsigned blocks, unsigned threads) {
    (void)source; (void)calls_v; (void)ncalls; (void)blocks; (void)threads;
    return metal_unavailable();
}

int cf_metal_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                              size_t globals_bytes) {
    (void)source; (void)njobs; (void)threads_per_job; (void)globals_bytes;
    return metal_unavailable();
}

int cf_metal_persistent_submit(int job, const uint64_t *args,
                               const unsigned char *globals, size_t globals_bytes) {
    (void)job; (void)args; (void)globals; (void)globals_bytes;
    return metal_unavailable();
}

int cf_metal_persistent_wait(int job, uint64_t *args,
                             unsigned char *globals, size_t globals_bytes) {
    (void)job; (void)args; (void)globals; (void)globals_bytes;
    return metal_unavailable();
}

void cf_metal_persistent_stop(void) {}
#else
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>
#include <time.h>

typedef void  *(*objc_get_class_fn)(const char *);
typedef void  *(*objc_get_sel_fn)(const char *);
typedef void  *(*objc_msg_fn)(void *, void *, ...);
typedef void  *(*objc_pool_push_fn)(void);
typedef void   (*objc_pool_pop_fn)(void *);
typedef void  *(*mtl_create_device_fn)(void);
typedef struct { unsigned long long width, height, depth; } MTLSize;
typedef void *(*msg_dispatch_fn)(void *, void *, MTLSize, MTLSize);


/* Command queue and device buffers are reused across launches of the same
 * shape; allocating them each time cost ~0.7 ms per kernel call. */
static struct {
    void  *queue;
    void  *args_buf;
    size_t args_bytes;
    void  *globals_buf;
    size_t globals_bytes;
} s_res_cache;

static uint64_t metal_hash(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

static struct {
    void *objc_lib;
    void *metal_lib;
    objc_get_class_fn get_class;
    objc_get_sel_fn   get_sel;
    objc_msg_fn       msg;
    objc_pool_push_fn pool_push;
    objc_pool_pop_fn  pool_pop;
    mtl_create_device_fn create_device;
    void *device;
} s_metal;

#define OBJC(type) ((type)(void *)s_metal.msg)

#define MLOAD(sym, type, lib, name) do { \
    (sym) = (type)dlsym((lib), #name); \
    if (!(sym)) { \
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), \
                 "GPU/Metal: %s not found", #name); \
        return -1; \
    } \
} while (0)

static MTLSize metal_size(unsigned long long w, unsigned long long h,
                          unsigned long long d) {
    MTLSize s;
    s.width = w; s.height = h; s.depth = d;
    return s;
}

static int metal_init(void) {
    if (s_metal.device) return 0;
    s_metal.objc_lib = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY);
    if (!s_metal.objc_lib) s_metal.objc_lib = dlopen("libobjc", RTLD_LAZY);
    if (!s_metal.objc_lib) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/Metal: Objective-C runtime not available");
        return -1;
    }
    s_metal.metal_lib = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
    if (!s_metal.metal_lib) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/Metal: Metal.framework not available");
        return -1;
    }
    MLOAD(s_metal.get_class, objc_get_class_fn, s_metal.objc_lib, objc_getClass);
    MLOAD(s_metal.get_sel, objc_get_sel_fn, s_metal.objc_lib, sel_registerName);
    MLOAD(s_metal.msg, objc_msg_fn, s_metal.objc_lib, objc_msgSend);
    MLOAD(s_metal.pool_push, objc_pool_push_fn, s_metal.objc_lib, objc_autoreleasePoolPush);
    MLOAD(s_metal.pool_pop, objc_pool_pop_fn, s_metal.objc_lib, objc_autoreleasePoolPop);
    MLOAD(s_metal.create_device, mtl_create_device_fn, s_metal.metal_lib, MTLCreateSystemDefaultDevice);
    s_metal.device = s_metal.create_device();
    if (!s_metal.device) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: no Metal device");
        return -1;
    }
    return 0;
}

static void metal_error(void *err, const char *what) {
    const char *text = "unknown error";
    if (err) {
        void *desc = OBJC(void *(*)(void *, void *))(err, s_metal.get_sel("localizedDescription"));
        if (desc) {
            const char *utf8 = (const char *)OBJC(void *(*)(void *, void *))(
                desc, s_metal.get_sel("UTF8String"));
            if (utf8) text = utf8;
        }
    }
    snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: %s: %s", what, text);
}

static void *metal_stdout_buffer(void) {
    void *buffer = OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
        s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
        sizeof(uint32_t) + CF_METAL_STDOUT_CAPACITY, 0ULL);
    if (!buffer) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: stdout buffer allocation failed");
        return NULL;
    }
    uint32_t *used = OBJC(void *(*)(void *, void *))(buffer, s_metal.get_sel("contents"));
    *used = 0;
    return buffer;
}

static void metal_bind_stdout(void *enc, void *buffer) {
    OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
        enc, s_metal.get_sel("setBuffer:offset:atIndex:"), buffer, 0ULL, 2ULL);
}

static int metal_write_stdout(void *buffer) {
    const uint32_t *used = OBJC(void *(*)(void *, void *))(buffer, s_metal.get_sel("contents"));
    if (*used > CF_METAL_STDOUT_CAPACITY || fwrite(used + 1, 1, *used, stdout) != *used) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: cannot write kernel stdout");
        return -1;
    }
    return 0;
}

static int metal_launch_status(void *command_buffer) {
    void *err = OBJC(void *(*)(void *, void *))(command_buffer, s_metal.get_sel("error"));
    if (!err) return 0;
    metal_error(err, "kernel launch failed");
    return -1;
}

static void *metal_global_init_pipeline(void *library) {
    void *name = OBJC(void *(*)(void *, void *, const char *))(
        s_metal.get_class("NSString"), s_metal.get_sel("stringWithUTF8String:"), "cf_init_globals");
    void *function = OBJC(void *(*)(void *, void *, void *))(
        library, s_metal.get_sel("newFunctionWithName:"), name);
    void *err = NULL;
    void *pipeline = function ? OBJC(void *(*)(void *, void *, void *, void **))(
        s_metal.device, s_metal.get_sel("newComputePipelineStateWithFunction:error:"),
        function, &err) : NULL;
    if (function) OBJC(void (*)(void *, void *))(function, s_metal.get_sel("release"));
    if (!pipeline) metal_error(err, "global initializer pipeline creation failed");
    return pipeline;
}

/* LRU over compiled MSL pipelines, shared by the single, batched and
 * persistent launch paths. Compiling MSL costs ~1 ms, so alternating two
 * kernels through a single-slot cache recompiled both on every call; with
 * several entries each kernel compiles once. */
#define CF_METAL_CACHE_SLOTS 4
static struct {
    uint64_t hash;
    size_t   len;
    uint32_t stamp;
    void    *library;
    void    *function;
    void    *pipeline;
} s_cache[CF_METAL_CACHE_SLOTS];
static uint32_t s_cache_stamp;

/* Returns the cached pipeline (owned by the cache; do not release), or -1. */
static int metal_pipeline_for(const char *source, void **library_out,
                              void **function_out, void **pipeline_out) {
    uint64_t hash = metal_hash(source);
    size_t slen = strlen(source);
    int slot = -1, oldest = 0;
    for (int i = 0; i < CF_METAL_CACHE_SLOTS; i++) {
        if (!s_cache[i].pipeline) { if (slot < 0) slot = i; continue; }
        if (s_cache[i].hash == hash && s_cache[i].len == slen) {
            s_cache[i].stamp = ++s_cache_stamp;
            *library_out  = s_cache[i].library;
            *function_out = s_cache[i].function;
            *pipeline_out = s_cache[i].pipeline;
            return 0;
        }
        if (s_cache[i].stamp < s_cache[oldest].stamp) oldest = i;
    }

    void *nsstring = s_metal.get_class("NSString");
    if (!nsstring) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                              "GPU/Metal: NSString class missing"); return -1; }
    void *src_str = OBJC(void *(*)(void *, void *, const char *))(
        nsstring, s_metal.get_sel("stringWithUTF8String:"), source);
    void *name_str = OBJC(void *(*)(void *, void *, const char *))(
        nsstring, s_metal.get_sel("stringWithUTF8String:"), "cf_k_0");
    if (!src_str || !name_str) return -1;

    /* Explicit no fast math: FMA contraction changes escape-time boundary
     * pixels in Mandelbrot and breaks CPU/GPU bit equality. */
    void *opts_cls = s_metal.get_class("MTLCompileOptions");
    void *opts = OBJC(void *(*)(void *, void *))(opts_cls, s_metal.get_sel("alloc"));
    if (opts) {
        opts = OBJC(void *(*)(void *, void *))(opts, s_metal.get_sel("init"));
        OBJC(void (*)(void *, void *, bool))(opts, s_metal.get_sel("setFastMathEnabled:"), false);
    }
    void *err = NULL;
    void *library = OBJC(void *(*)(void *, void *, void *, void *, void **))(
        s_metal.device, s_metal.get_sel("newLibraryWithSource:options:error:"),
        src_str, opts, &err);
    if (opts) OBJC(void (*)(void *, void *))(opts, s_metal.get_sel("release"));
    if (!library || err) { metal_error(err, "MSL compilation failed"); return -1; }

    void *function = OBJC(void *(*)(void *, void *, void *))(
        library, s_metal.get_sel("newFunctionWithName:"), name_str);
    if (!function) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                              "GPU/Metal: kernel cf_k_0 not found"); return -1; }
    err = NULL;
    void *pipeline = OBJC(void *(*)(void *, void *, void *, void **))(
        s_metal.device, s_metal.get_sel("newComputePipelineStateWithFunction:error:"),
        function, &err);
    if (!pipeline || err) { metal_error(err, "pipeline creation failed"); return -1; }

    if (slot < 0) {
        /* Evict the least recently used entry (ownership transfers to us). */
        slot = oldest;
        OBJC(void (*)(void *, void *))(s_cache[slot].pipeline, s_metal.get_sel("release"));
        OBJC(void (*)(void *, void *))(s_cache[slot].function, s_metal.get_sel("release"));
        OBJC(void (*)(void *, void *))(s_cache[slot].library, s_metal.get_sel("release"));
    }
    s_cache[slot].hash = hash;
    s_cache[slot].len = slen;
    s_cache[slot].stamp = ++s_cache_stamp;
    s_cache[slot].library = library;
    s_cache[slot].function = function;
    s_cache[slot].pipeline = pipeline;
    *library_out  = library;
    *function_out = function;
    *pipeline_out = pipeline;
    return 0;
}

static int64_t metal_command_interval(void *command, const char *begin, const char *end) {
    double a = OBJC(double (*)(void *, void *))(command, s_metal.get_sel(begin));
    double b = OBJC(double (*)(void *, void *))(command, s_metal.get_sel(end));
    return a > 0 && b > a ? (int64_t)((b - a) * 1e9) : 0;
}

static int metal_launch(const char *source, uint64_t *args, unsigned nargs,
                        unsigned char *globals, size_t globals_bytes,
                        unsigned total, unsigned group_size, CfMetalLaunchProfile *profile) {
    int64_t start = profile ? cf_now_ns() : 0;
    int64_t copy_in = 0, encode = 0, submit = 0, completed = 0, copy_out = 0;
    if (profile) *profile = (CfMetalLaunchProfile){0};
    if (metal_init() != 0) return -1;
    if (!source) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: null kernel source");
        return -1;
    }
    void *pool = s_metal.pool_push();
    int rc = -1;
    void *library = NULL, *function = NULL, *pipeline = NULL, *init_pipeline = NULL;
    void *args_buf = NULL, *globals_buf = NULL, *stdout_buf = NULL, *queue = NULL;

    if (metal_pipeline_for(source, &library, &function, &pipeline) != 0) goto done;

    if (profile) {
        profile->simd_width = (unsigned)OBJC(unsigned long long (*)(void *, void *))(
            pipeline, s_metal.get_sel("threadExecutionWidth"));
        profile->max_group_size = (unsigned)OBJC(unsigned long long (*)(void *, void *))(
            pipeline, s_metal.get_sel("maxTotalThreadsPerThreadgroup"));
        profile->max_buffer_bytes = OBJC(unsigned long long (*)(void *, void *))(
            s_metal.device, s_metal.get_sel("maxBufferLength"));
        profile->recommended_working_set_bytes = OBJC(uint64_t (*)(void *, void *))(
            s_metal.device, s_metal.get_sel("recommendedMaxWorkingSetSize"));
        if (group_size > profile->max_group_size) {
            snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                     "GPU/Metal: threadgroup size %u exceeds pipeline limit %u",
                     group_size, profile->max_group_size);
            goto done;
        }
    }

    size_t arg_bytes = (size_t)(nargs ? nargs : 256u) * 8u;
    if (!s_res_cache.args_buf || s_res_cache.args_bytes != arg_bytes) {
        if (s_res_cache.args_buf)
            OBJC(void (*)(void *, void *))(s_res_cache.args_buf, s_metal.get_sel("release"));
        s_res_cache.args_buf = OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
            s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
            (unsigned long long)arg_bytes, 0ULL);
        s_res_cache.args_bytes = arg_bytes;
    }
    args_buf = s_res_cache.args_buf;
    if (!args_buf) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                              "GPU/Metal: argument buffer allocation failed"); goto done; }
    /* Bind a buffer for every kernel argument, even when the program has no
     * globals: Metal requires all device arguments to be bound at encode time. */
    size_t gbytes = globals_bytes ? globals_bytes : 1u;
    if (!s_res_cache.globals_buf || s_res_cache.globals_bytes != gbytes) {
        if (s_res_cache.globals_buf)
            OBJC(void (*)(void *, void *))(s_res_cache.globals_buf, s_metal.get_sel("release"));
        s_res_cache.globals_buf = OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
            s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
            (unsigned long long)gbytes, 0ULL);
        s_res_cache.globals_bytes = gbytes;
    }
    globals_buf = s_res_cache.globals_buf;
    if (!globals_buf) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                                 "GPU/Metal: globals buffer allocation failed"); goto done; }
    if (strstr(source, CF_METAL_STDOUT_PARAM)) {
        stdout_buf = metal_stdout_buffer();
        if (!stdout_buf) goto done;
    }

    void *ap = OBJC(void *(*)(void *, void *))(args_buf, s_metal.get_sel("contents"));
    if (profile) copy_in = cf_now_ns();
    if (args) memcpy(ap, args, arg_bytes);  /* NULL args: use resident device buffer */
    if (g_cf.cli_flags & CLI_GPU_RUN) {
        void *gp = OBJC(void *(*)(void *, void *))(globals_buf, s_metal.get_sel("contents"));
        memset(gp, 0, (((size_t)g_cf.data_used + 7u) & ~(size_t)7u) + 8u);
    }
    if (globals_buf && globals) {
        void *gp = OBJC(void *(*)(void *, void *))(globals_buf, s_metal.get_sel("contents"));
        memcpy(gp, globals, globals_bytes);
    }

    if (profile) encode = cf_now_ns();
    if (!s_res_cache.queue)
        s_res_cache.queue = OBJC(void *(*)(void *, void *))(
            s_metal.device, s_metal.get_sel("newCommandQueue"));
    queue = s_res_cache.queue;
    if (!queue) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                           "GPU/Metal: command queue creation failed"); goto done; }
    void *cb = OBJC(void *(*)(void *, void *))(queue, s_metal.get_sel("commandBuffer"));
    if ((g_cf.cli_flags & CLI_GPU_RUN) && strstr(source, "kernel void cf_init_globals(")) {
        init_pipeline = metal_global_init_pipeline(library);
        if (!init_pipeline) goto done;
        void *init_enc = OBJC(void *(*)(void *, void *))(cb, s_metal.get_sel("computeCommandEncoder"));
        if (!init_enc) { metal_error(NULL, "cannot create global initializer encoder"); goto done; }
        OBJC(void (*)(void *, void *, void *))(
            init_enc, s_metal.get_sel("setComputePipelineState:"), init_pipeline);
        OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
            init_enc, s_metal.get_sel("setBuffer:offset:atIndex:"), globals_buf, 0ULL, 0ULL);
        MTLSize one = metal_size(1, 1, 1);
        OBJC(msg_dispatch_fn)(init_enc, s_metal.get_sel("dispatchThreads:threadsPerThreadgroup:"), one, one);
        OBJC(void (*)(void *, void *))(init_enc, s_metal.get_sel("endEncoding"));
    }
    void *enc = OBJC(void *(*)(void *, void *))(cb, s_metal.get_sel("computeCommandEncoder"));
    if (!enc) { metal_error(NULL, "cannot create compute command encoder"); goto done; }
    OBJC(void (*)(void *, void *, void *))(enc, s_metal.get_sel("setComputePipelineState:"), pipeline);
    OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
        enc, s_metal.get_sel("setBuffer:offset:atIndex:"), args_buf, 0ULL, 0ULL);
    OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
        enc, s_metal.get_sel("setBuffer:offset:atIndex:"), globals_buf, 0ULL, 1ULL);
    if (stdout_buf) metal_bind_stdout(enc, stdout_buf);

    /* Scalar [[thread_position_in_grid]] reads the X dimension only, so put
     * all workers there; a Y/Z grid would make every thread see tid == 0. */
    if (total == 0) total = 1u;
    /* dispatchThreads supports a partial final threadgroup. */
    unsigned tg = group_size ? group_size : (total < 256u ? total : 256u);
    MTLSize group = metal_size(tg, 1, 1);
    MTLSize count = metal_size(total, 1, 1);
    OBJC(msg_dispatch_fn)(enc, s_metal.get_sel("dispatchThreads:threadsPerThreadgroup:"),
                           count, group);
    OBJC(void (*)(void *, void *))(enc, s_metal.get_sel("endEncoding"));
    if (profile) submit = cf_now_ns();
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("commit"));
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("waitUntilCompleted"));
    if (profile) completed = cf_now_ns();
    if (metal_launch_status(cb) != 0) goto done;

    if (profile) copy_out = cf_now_ns();
    if (args) memcpy(args, ap, arg_bytes);
    if (globals_buf && globals) {
        void *gp = OBJC(void *(*)(void *, void *))(globals_buf, s_metal.get_sel("contents"));
        memcpy(globals, gp, globals_bytes);
    }
    if (profile) {
        profile->copy_out_ns = cf_now_ns() - copy_out;
        profile->setup_ns = copy_in - start;
        profile->copy_in_ns = encode - copy_in;
        profile->encode_ns = submit - encode;
        profile->submit_wait_ns = completed - submit;
        profile->driver_ns = metal_command_interval(cb, "kernelStartTime", "kernelEndTime");
        profile->gpu_ns = metal_command_interval(cb, "GPUStartTime", "GPUEndTime");
    }
    rc = stdout_buf ? metal_write_stdout(stdout_buf) : 0;

done:
    /* The queue and argument and globals buffers are reused across launches. */
    if (init_pipeline) OBJC(void (*)(void *, void *))(init_pipeline, s_metal.get_sel("release"));
    if (stdout_buf) OBJC(void (*)(void *, void *))(stdout_buf, s_metal.get_sel("release"));
    s_metal.pool_pop(pool);
    return rc;
}

int cf_metal_launch(const char *source, uint64_t *args, unsigned nargs,
                    unsigned char *globals, size_t globals_bytes,
                    unsigned blocks, unsigned threads) {
    return metal_launch(source, args, nargs, globals, globals_bytes, blocks * threads, 0, NULL);
}

int cf_metal_launch_profile(const char *source, uint64_t *args, unsigned nargs,
                            unsigned char *globals, size_t globals_bytes,
                            unsigned grid, unsigned group_size, CfMetalLaunchProfile *profile) {
    if (!profile) return -1;
    return metal_launch(source, args, nargs, globals, globals_bytes, grid, group_size, profile);
}

void *cf_metal_args_ptr(void) {
    if (!s_res_cache.args_buf) return NULL;
    return OBJC(void *(*)(void *, void *))(
        s_res_cache.args_buf, s_metal.get_sel("contents"));
}

void *cf_metal_globals_ptr(void) {
    if (!s_res_cache.globals_buf) return NULL;
    return OBJC(void *(*)(void *, void *))(
        s_res_cache.globals_buf, s_metal.get_sel("contents"));
}

/* Batched submission: one command buffer, one wait, up to 64 kernels.
 * Buffers are created per call (static array, no allocator) and released after
 * the copy-back; the compiled pipeline and queue remain cached. */
int cf_metal_launch_batch(const char *source, const void *calls_v, int ncalls,
                        unsigned blocks, unsigned threads) {
    const CfGpuCall *calls = (const CfGpuCall *)calls_v;
#define CF_METAL_MAX_BATCH 64
    if (metal_init() != 0) return -1;
    if (!source || !calls || ncalls < 1 || ncalls > CF_METAL_MAX_BATCH) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "GPU/Metal: invalid batch (max %d calls)", CF_METAL_MAX_BATCH);
        return -1;
    }
    void *pool = s_metal.pool_push();
    int rc = -1;
    void *library = NULL, *function = NULL, *pipeline = NULL;
    void *args_buf[CF_METAL_MAX_BATCH] = {0};
    void *globals_buf[CF_METAL_MAX_BATCH] = {0};
    void *stdout_buf[CF_METAL_MAX_BATCH] = {0};
    bool has_stdout = strstr(source, CF_METAL_STDOUT_PARAM) != NULL;

    if (metal_pipeline_for(source, &library, &function, &pipeline) != 0) goto done;

    if (!s_res_cache.queue)
        s_res_cache.queue = OBJC(void *(*)(void *, void *))(
            s_metal.device, s_metal.get_sel("newCommandQueue"));
    if (!s_res_cache.queue) { metal_error(NULL, "command queue creation failed"); goto done; }
    void *cb = OBJC(void *(*)(void *, void *))(s_res_cache.queue,
                                               s_metal.get_sel("commandBuffer"));
    void *enc = OBJC(void *(*)(void *, void *))(cb, s_metal.get_sel("computeCommandEncoder"));
    if (!enc) { metal_error(NULL, "cannot create compute command encoder"); goto done; }
    OBJC(void (*)(void *, void *, void *))(enc, s_metal.get_sel("setComputePipelineState:"), pipeline);

    unsigned total = blocks * threads;
    if (total == 0) total = 1u;
    /* dispatchThreads: handles a partial last threadgroup, so cap the group
     * at 256 instead of dropping to one thread per group when the grid is
     * not a multiple of 256 (which destroyed occupancy). */
    unsigned tg = total < 256u ? total : 256u;
    MTLSize group = metal_size(tg, 1, 1);
    MTLSize count = metal_size(total, 1, 1);

    for (int i = 0; i < ncalls; i++) {
        size_t abytes = (size_t)(calls[i].nargs ? calls[i].nargs : 256u) * 8u;
        args_buf[i] = OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
            s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
            (unsigned long long)abytes, 0ULL);
        if (!args_buf[i]) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                                     "GPU/Metal: batch argument buffer failed"); goto done; }
        size_t gbytes = calls[i].globals_bytes ? calls[i].globals_bytes : 1u;
        globals_buf[i] = OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
            s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
            (unsigned long long)gbytes, 0ULL);
        if (!globals_buf[i]) { snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                                        "GPU/Metal: batch globals buffer failed"); goto done; }
        if (has_stdout) {
            stdout_buf[i] = metal_stdout_buffer();
            if (!stdout_buf[i]) goto done;
            metal_bind_stdout(enc, stdout_buf[i]);
        }
        void *ap = OBJC(void *(*)(void *, void *))(args_buf[i], s_metal.get_sel("contents"));
        memcpy(ap, calls[i].args, abytes);
        if (calls[i].globals) {
            void *gp = OBJC(void *(*)(void *, void *))(globals_buf[i], s_metal.get_sel("contents"));
            memcpy(gp, calls[i].globals, calls[i].globals_bytes);
        }
        OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
            enc, s_metal.get_sel("setBuffer:offset:atIndex:"), args_buf[i], 0ULL, 0ULL);
        OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
            enc, s_metal.get_sel("setBuffer:offset:atIndex:"), globals_buf[i], 0ULL, 1ULL);
        OBJC(msg_dispatch_fn)(enc, s_metal.get_sel("dispatchThreads:threadsPerThreadgroup:"),
                              count, group);
    }
    OBJC(void (*)(void *, void *))(enc, s_metal.get_sel("endEncoding"));
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("commit"));
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("waitUntilCompleted"));
    if (metal_launch_status(cb) != 0) goto done;
    for (int i = 0; i < ncalls; i++) {
        void *ap = OBJC(void *(*)(void *, void *))(args_buf[i], s_metal.get_sel("contents"));
        memcpy(calls[i].args, ap, (size_t)(calls[i].nargs ? calls[i].nargs : 256u) * 8u);
        if (calls[i].globals) {
            void *gp = OBJC(void *(*)(void *, void *))(globals_buf[i], s_metal.get_sel("contents"));
            memcpy(calls[i].globals, gp, calls[i].globals_bytes);
        }
    }
    rc = 0;
    for (int i = 0; has_stdout && i < ncalls; i++)
        if (metal_write_stdout(stdout_buf[i]) != 0) { rc = -1; break; }

done:
    for (int i = 0; i < ncalls; i++) {
        if (stdout_buf[i]) OBJC(void (*)(void *, void *))(stdout_buf[i], s_metal.get_sel("release"));
        if (globals_buf[i]) OBJC(void (*)(void *, void *))(globals_buf[i], s_metal.get_sel("release"));
        if (args_buf[i]) OBJC(void (*)(void *, void *))(args_buf[i], s_metal.get_sel("release"));
    }
    s_metal.pool_pop(pool);
    return rc;
#undef CF_METAL_MAX_BATCH
}


/* --- Persistent kernel: one dispatch, many jobs ---------------------------
 * Host and device use atomic acquire/release on the generation/flag buffers. */
static struct {
    void *library, *function, *pipeline, *command_buffer;
    void *args_pool, *globals_pool, *job_count, *jobs_done, *control;
    uint64_t *h_args;
    uint8_t  *h_globals;
    volatile uint32_t *h_job_count, *h_jobs_done, *h_control;
    int njobs;
    size_t gbytes;
    uint32_t gen;
    bool active;
} s_pers;

static void *pers_buffer(size_t bytes) {
    return OBJC(void *(*)(void *, void *, unsigned long long, unsigned long long))(
        s_metal.device, s_metal.get_sel("newBufferWithLength:options:"),
        (unsigned long long)bytes, 0ULL);
}

int cf_metal_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                            size_t globals_bytes) {
    if (metal_init() != 0) return -1;
    if (s_pers.active || !source || njobs < 1 || njobs > 64 || !globals_bytes) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: invalid persistent start");
        return -1;
    }
    void *pool = s_metal.pool_push();
    void *nsstring = s_metal.get_class("NSString");
    void *src_str = OBJC(void *(*)(void *, void *, const char *))(
        nsstring, s_metal.get_sel("stringWithUTF8String:"), source);
    void *name_str = OBJC(void *(*)(void *, void *, const char *))(
        nsstring, s_metal.get_sel("stringWithUTF8String:"), "cf_k_0");
    void *opts_cls = s_metal.get_class("MTLCompileOptions");
    void *opts = OBJC(void *(*)(void *, void *))(opts_cls, s_metal.get_sel("alloc"));
    if (opts) {
        opts = OBJC(void *(*)(void *, void *))(opts, s_metal.get_sel("init"));
        OBJC(void (*)(void *, void *, bool))(opts, s_metal.get_sel("setFastMathEnabled:"), false);
    }
    void *err = NULL;
    s_pers.library = OBJC(void *(*)(void *, void *, void *, void *, void **))(
        s_metal.device, s_metal.get_sel("newLibraryWithSource:options:error:"),
        src_str, opts, &err);
    if (opts) OBJC(void (*)(void *, void *))(opts, s_metal.get_sel("release"));
    if (!s_pers.library || err) { metal_error(err, "persistent MSL compilation failed"); goto fail; }
    s_pers.function = OBJC(void *(*)(void *, void *, void *))(
        s_pers.library, s_metal.get_sel("newFunctionWithName:"), name_str);
    if (!s_pers.function) goto fail;
    err = NULL;
    s_pers.pipeline = OBJC(void *(*)(void *, void *, void *, void **))(
        s_metal.device, s_metal.get_sel("newComputePipelineStateWithFunction:error:"),
        s_pers.function, &err);
    if (!s_pers.pipeline || err) { metal_error(err, "persistent pipeline failed"); goto fail; }

    s_pers.args_pool = pers_buffer((size_t)njobs * 256u * 8u);
    s_pers.globals_pool = pers_buffer((size_t)njobs * globals_bytes);
    s_pers.job_count = pers_buffer(sizeof(uint32_t));
    s_pers.jobs_done = pers_buffer((size_t)njobs * sizeof(uint32_t));
    s_pers.control = pers_buffer(2u * sizeof(uint32_t));
    if (!s_pers.args_pool || !s_pers.globals_pool || !s_pers.job_count ||
        !s_pers.jobs_done || !s_pers.control) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: persistent buffers failed");
        goto fail;
    }
    s_pers.h_args = (uint64_t *)OBJC(void *(*)(void *, void *))(
        s_pers.args_pool, s_metal.get_sel("contents"));
    s_pers.h_globals = (uint8_t *)OBJC(void *(*)(void *, void *))(
        s_pers.globals_pool, s_metal.get_sel("contents"));
    s_pers.h_job_count = (volatile uint32_t *)OBJC(void *(*)(void *, void *))(
        s_pers.job_count, s_metal.get_sel("contents"));
    s_pers.h_jobs_done = (volatile uint32_t *)OBJC(void *(*)(void *, void *))(
        s_pers.jobs_done, s_metal.get_sel("contents"));
    s_pers.h_control = (volatile uint32_t *)OBJC(void *(*)(void *, void *))(
        s_pers.control, s_metal.get_sel("contents"));
    memset((void *)s_pers.h_args, 0, (size_t)njobs * 256u * 8u);
    memset((void *)s_pers.h_globals, 0, (size_t)njobs * globals_bytes);
    memset((void *)s_pers.h_jobs_done, 0, (size_t)njobs * sizeof(uint32_t));
    __atomic_store_n(&s_pers.h_control[1], (uint32_t)globals_bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&s_pers.h_job_count[0], (uint32_t)njobs, __ATOMIC_RELAXED);
    __atomic_store_n(&s_pers.h_control[0], 1u, __ATOMIC_RELEASE);

    if (!s_res_cache.queue)
        s_res_cache.queue = OBJC(void *(*)(void *, void *))(
            s_metal.device, s_metal.get_sel("newCommandQueue"));
    void *cb = OBJC(void *(*)(void *, void *))(s_res_cache.queue,
                                               s_metal.get_sel("commandBuffer"));
    void *enc = OBJC(void *(*)(void *, void *))(cb, s_metal.get_sel("computeCommandEncoder"));
    OBJC(void (*)(void *, void *, void *))(enc, s_metal.get_sel("setComputePipelineState:"),
                                           s_pers.pipeline);
    void *bufs[5] = {s_pers.args_pool, s_pers.globals_pool, s_pers.job_count,
                     s_pers.jobs_done, s_pers.control};
    for (unsigned i = 0; i < 5; i++)
        OBJC(void (*)(void *, void *, void *, unsigned long long, unsigned long long))(
            enc, s_metal.get_sel("setBuffer:offset:atIndex:"), bufs[i], 0ULL, i);
    MTLSize group = metal_size(threads_per_job, 1, 1);
    MTLSize grid = metal_size((unsigned)njobs, 1, 1);
    OBJC(msg_dispatch_fn)(enc, s_metal.get_sel("dispatchThreads:threadsPerThreadgroup:"),
                          grid, group);
    OBJC(void (*)(void *, void *))(enc, s_metal.get_sel("endEncoding"));
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("commit"));
    s_pers.command_buffer = cb;
    OBJC(void (*)(void *, void *))(cb, s_metal.get_sel("retain"));
    s_pers.njobs = njobs;
    s_pers.gbytes = globals_bytes;
    s_pers.gen = 1u;
    s_pers.active = true;
    s_metal.pool_pop(pool);
    return 0;
fail:
    s_metal.pool_pop(pool);
    return -1;
}

int cf_metal_persistent_submit(int job, const uint64_t *args,
                             const unsigned char *globals, size_t globals_bytes) {
    if (!s_pers.active || job < 0 || job >= s_pers.njobs) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "GPU/Metal: invalid persistent job");
        return -1;
    }
    if (args) memcpy(s_pers.h_args + (size_t)job * 256u, args, 256u * 8u);
    if (globals && globals_bytes)
        memcpy(s_pers.h_globals + (size_t)job * s_pers.gbytes, globals,
               globals_bytes > s_pers.gbytes ? s_pers.gbytes : globals_bytes);
    s_pers.gen++;
    __atomic_store_n(&s_pers.h_control[0], s_pers.gen, __ATOMIC_RELEASE);
    return 0;
}

int cf_metal_persistent_wait(int job, uint64_t *args,
                           unsigned char *globals, size_t globals_bytes) {
    if (!s_pers.active || job < 0 || job >= s_pers.njobs) return -1;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned spins = 0;
    for (;;) {
        if (__atomic_load_n(&s_pers.h_jobs_done[job], __ATOMIC_ACQUIRE) >= s_pers.gen) break;
        /* Re-publish the generation periodically: a worker that sampled the
         * counter mid-update can otherwise miss a job. */
        if (++spins == 1000000u) {
            __atomic_store_n(&s_pers.h_control[0], s_pers.gen, __ATOMIC_RELEASE);
            spins = 0;
        }
        /* Check the 5 s deadline every 2^16 spins, not every iteration: the
         * clock call in the hot loop competes with the device-side writer. */
        if ((spins & 0xFFFFu) == 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if ((now.tv_sec - t0.tv_sec) * 1000000000LL + now.tv_nsec - t0.tv_nsec > 5000000000LL) {
            snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                     "GPU/Metal: persistent job timed out (done=%u gen=%u)",
                     __atomic_load_n(&s_pers.h_jobs_done[job], __ATOMIC_RELAXED), s_pers.gen);
                return -1;
            }
        }
        /* tight poll: GPU writes are visible within a few iterations */
    }
    if (args) memcpy(args, s_pers.h_args + (size_t)job * 256u, 256u * 8u);
    if (globals && globals_bytes)
        memcpy(globals, s_pers.h_globals + (size_t)job * s_pers.gbytes,
               globals_bytes > s_pers.gbytes ? s_pers.gbytes : globals_bytes);
    return 0;
}

void cf_metal_persistent_stop(void) {
    if (!s_pers.active) return;
    __atomic_store_n(&s_pers.h_control[0], 0u, __ATOMIC_RELEASE);
    OBJC(void (*)(void *, void *))(s_pers.command_buffer, s_metal.get_sel("waitUntilCompleted"));
    OBJC(void (*)(void *, void *))(s_pers.command_buffer, s_metal.get_sel("release"));
    void *objs[7] = {s_pers.globals_pool, s_pers.args_pool, s_pers.jobs_done,
                     s_pers.job_count, s_pers.control, s_pers.pipeline, s_pers.function};
    for (unsigned i = 0; i < 7; i++)
        OBJC(void (*)(void *, void *))(objs[i], s_metal.get_sel("release"));
    OBJC(void (*)(void *, void *))(s_pers.library, s_metal.get_sel("release"));
    memset(&s_pers, 0, sizeof(s_pers));
}
#endif /* !_WIN32 */

