/* ============================================================================
 * CFabric — Quad-target (ARM64, x86-64, RV64 & wasm32) C99 Micro-JIT Header
 * Link with: -L. -lcfabric  (macOS: libcfabric.dylib, Linux: libcfabric.so)
 * ============================================================================ */
#ifndef CFABRIC_H
#define CFABRIC_H

#include <stdint.h>
#include <stddef.h>

/* Compiler/library version. Keep in sync with the VERSION file; the release
 * workflow asserts that the built binary matches the tag. */
#define CFABRIC_VERSION "1.6.0"

#ifdef __cplusplus
extern "C" {
#endif

/* Thread safety: libcfabric maintains shared global compiler state.
 * Callers must externally serialize calls to cf_compile(), cf_link_files(),
 * cf_add_symbol(), cf_reset_globals(), and other state-mutating functions. */

/* Each session owns its host bindings, settings, diagnostics and images.
 * Separate sessions can submit C builds from different threads. Compiler
 * builds on the same worker queue internally. Serialize use of one session
 * and keep legacy API calls separate from session operations. Callbacks must
 * not reenter the compiler. */
typedef struct CfSession CfSession;
/* Optional. Register a trusted, distinct copy of this exact library build
 * using an absolute path. The default worker plus up to seven added workers
 * stay loaded until process exit. New sessions use the worker with fewest
 * live sessions. Returns 0 on success, -1 for a duplicate, full pool or error. */
int cf_session_add_worker(const char *absolute_library_path);
CfSession *cf_session_create(void);
/* Stop using all session code and data on every thread before destruction.
 * Destroy releases all session images and invalidates their pointers.
 * The legacy compiler and other sessions remain live. NULL is accepted. */
void cf_session_destroy(CfSession *session);
int cf_session_add_symbol(CfSession *session, const char *name, void *address);
void cf_session_set_buffer_growth(CfSession *session, int enabled);

/* Safe-compile policy for untrusted sources (see docs/safe-compile.md).
 * When enabled for a session, compilation never runs generated code or
 * global initializers, spawns no host tool, loads no library and reads
 * nothing outside `roots` (directories; each input's own directory and
 * the include directories of a link are added automatically). Returns
 * 0 on success. */
typedef struct {
    int enabled;
    const char *const *roots;
    int n_roots;
} CfSafePolicy;
int cf_session_set_safe_policy(CfSession *session, const CfSafePolicy *policy);
int cf_set_safe_policy(const CfSafePolicy *policy);
/* Run the global initializer core of the most recent JIT compile.
 * Refused (see cf_last_error()) while safe mode is on. */
void cf_run_global_initializers(void);
/* Disable safe mode on this session after trusting its image. Returns -1
 * if safety is still enabled or the last build failed. */
int cf_session_run_global_initializers(CfSession *session);
int cf_session_compile(CfSession *session, const char *source);
int cf_session_link_files(CfSession *session, const char *const *paths, int n,
                          const char *const *inc_dirs, int n_inc,
                          const char *const *defs, int n_defs, int emit_only);
/* Most recent successful build in this session, or NULL after failure.
 * For links this includes exported objects, as with cf_link_get_fn. */
void *cf_session_get_fn(CfSession *session, const char *name);
const char *cf_session_last_error(const CfSession *session);

/* Synchronous build errors. Strings are borrowed for the callback only.
 * path may be NULL, line is one-based or zero when unknown. Do not call
 * back into the compiler. Pass NULL as the handler to stop delivery. */
typedef enum { CF_DIAG_COMPILE, CF_DIAG_LINK } CfDiagnosticStage;
typedef struct {
    CfDiagnosticStage stage;
    const char *path;
    int line;
    const char *message;
} CfDiagnostic;
typedef void (*CfDiagnosticHandler)(const CfDiagnostic *diagnostic, void *user);
void cf_set_diagnostic_handler(CfDiagnosticHandler handler, void *user);
void cf_session_set_diagnostic_handler(CfSession *session, CfDiagnosticHandler handler, void *user);

/* Compile C99 source directly into live executable JIT memory.
 * Previously compiled function pointers remain valid across calls.
 * Returns 0 on success, -1 on error (inspect cf_last_error()). */
int cf_compile(const char *c_src);
int cf_compile_fab(const char *fab_src);
int cf_compile_typed_forth(const char *source);
/* Allow raw TForth extern declarations for this compilation only. The caller
 * must trust the source and verify the ABI and effects of its imports. */
int cf_compile_typed_forth_unsafe(const char *source);
/* Trusted input only. HolyC #exe blocks run native code during compilation. */
int cf_compile_holyc(const char *source);
int cf_compile_lua(const char *source);
int cf_compile_ruby(const char *source);
int cf_compile_ts(const char *ts_src);
int cf_compile_vala(const char *vala_src);
typedef enum {
    CF_VALA_PROFILE_GOBJECT = 0,
    CF_VALA_PROFILE_POSIX
} CfValaProfile;
int cf_compile_vala_with_profile(const char *vala_src, CfValaProfile profile);

/* Look up a compiled function by name and return a native C-ABI function
 * pointer (zero wrapper overhead: AAPCS64 on ARM64, SysV AMD64 on x86-64).
 * Returns NULL if not found. */
void *cf_get_fn(const char *name);

/* Convenience macro for calling a JIT-compiled function without manual casts:
 *   int r = cf_fn(int, even_sum, int)(10); */
#define cf_fn(ret, name, ...) ((ret (*)(__VA_ARGS__))cf_get_fn(#name))

/* Register a host C/C++/Rust function or data symbol for JIT-compiled code
 * to use via `extern` declarations (checked before dlsym fallback).
 * Returns 0 on success, -1 if table is full. */
int cf_add_symbol(const char *name, void *addr);

/* Enable CFabric's automatic --parallel loop partitioning for subsequent
 * cf_compile() calls (0 disables it). */
void cf_set_parallel_threads(int n);

/* Nanoseconds spent compiling the last cf_compile() call. */
int64_t cf_compile_ns(void);

/* Machine-code bytes emitted by the last cf_compile() call. */
int64_t cf_code_bytes(void);

/* NUL-terminated diagnostic string from the last failed cf_compile() call. */
const char *cf_last_error(void);

/* Zero-reset user globals for the current compilation between independent
 * runs. Compiler-owned runtime metadata stays live. */
void cf_reset_globals(void);

/* Read-only view of the data arena after the most recent cf_compile()/link,
 * including values written by global initializer cores.  Used by GPU probes to
 * give the device the same initial global state as the host. */
void *cf_data_arena_ptr(void);
uint32_t cf_data_size(void);

/* Byte offset of a global/static variable (exported objects for links), or
 * 0xFFFFFFFFu when not found. Offsets are stable across CPU and GPU runs. */
uint32_t cf_global_offset(const char *name);

/* Source and preprocessor text use static buffers by default (zero malloc in
 * the compiler). Call with 1 to let them grow on the heap when compiling
 * oversized sources or headers; 0 restores the static policy. The setting
 * persists across cf_compile()/cf_reset_globals() calls. */
void cf_set_buffer_growth(int enabled);

/* Compile `n` C files as separate translation units and link them in process
 * -- the same machinery as the CLI's `cfabric --link`.  `inc_dirs` are
 * searched for #include "..." after the including file's own directory;
 * `defs` are preprocessor defines ("NAME" or "NAME=VALUE").  The linked
 * program's initializer cores are run unless `emit_only` is nonzero.
 * Returns 0 on success, -1 on error (cf_last_error()).  ARM64 and x86-64 hosts. */
int cf_link_files(const char *const *paths, int n,
                  const char *const *inc_dirs, int n_include_dirs,
                  const char *const *defs, int n_defines,
                  int emit_only);

/* Link results survive ordinary compilations. A new link attempt retires
 * the previous linked image, including its global data and entry points. */
/* Address of the linked program's main(), or NULL if no TU defined one. */
void *cf_link_entry(void);

/* Any linked symbol (function or object) by name, or NULL. Ordinary objects
 * live in the data arena. TLS addresses belong to the calling thread. */
void *cf_link_get_fn(const char *name);

/* Launch a generated GPU kernel in-process. `source` is PTX (--gpu=cuda) or
 * HIP C (--gpu=hip) produced by the compiler; `args` is a uint64_t array whose
 * [255] slot receives the return value; `globals` maps the data arena. Driver
 * libraries are loaded lazily with dlopen; returns -1 with cf_last_error() if
 * the vendor runtime/device is unavailable. */
int cf_gpu_launch(const char *source, uint64_t *args, unsigned nargs,
                  unsigned char *globals, size_t globals_bytes,
                  unsigned blocks, unsigned threads);

/* Compile a C or Fab kernel without a CUDA SDK or device. Select the entry
 * with cf_gpu_set_kernel_filter(), or clear it with NULL for the first core.
 * The optional include directory is scoped to this compilation. Returned PTX
 * is compiler-owned until the next GPU compilation. NULL means failure. */
const char *cf_compile_ptx(const char *source, const char *include_dir);
const char *cf_compile_fab_ptx(const char *source, const char *include_dir);

/* CUDA driver interop. Zero-initialize before loading. Keep the same CUDA
 * context current through unload. The caller owns all buffers and the
 * stream and must finish outstanding launches before unloading. */
typedef struct {
    void *module;
    void *function;
    void *context;
} CfCudaKernel;
int cf_cuda_load(CfCudaKernel *kernel, const char *ptx);
/* Asynchronous, no allocation or copies. device_args points to 256 uint64_t
 * device slots. Use raw IEEE bits for FP arguments, device addresses for
 * pointers. device_globals can be zero for kernels without globals. */
int cf_cuda_launch_device(const CfCudaKernel *kernel, uint64_t device_args,
                          uint64_t device_globals, unsigned blocks,
                          unsigned threads, void *stream);
int cf_cuda_unload(CfCudaKernel *kernel);

/* Explicit AMD HIP launcher: compiles the --gpu=hip C source in-process with
 * hiprtc and launches it. The vendor libraries are loaded lazily with dlopen;
 * returns -1 with cf_last_error() on failure. CF_HIP_ARCH can override the
 * compiler's native gfx target, CF_ROCM_LIB_DIR the library search path. */
int cf_hip_launch(const char *source, uint64_t *args, unsigned nargs,
                  unsigned char *globals, size_t globals_bytes,
                  unsigned blocks, unsigned threads);
void *cf_hip_args_ptr(void);
void *cf_hip_globals_ptr(void);
int cf_hip_launch_batch(const char *source, const void *calls, int ncalls,
                        unsigned blocks, unsigned threads);
int cf_hip_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                            size_t globals_bytes);
int cf_hip_persistent_submit(int job, const uint64_t *args,
                             const unsigned char *globals, size_t globals_bytes);
int cf_hip_persistent_wait(int job, uint64_t *args,
                           unsigned char *globals, size_t globals_bytes);
void cf_hip_persistent_stop(void);

/* Explicit Apple Metal launcher (pure C: the Objective-C runtime and
 * Metal.framework are loaded with dlopen). Sources the compiler emits with
 * --gpu=metal are accepted; returns -1 with cf_last_error() on failure. */
int cf_metal_launch(const char *source, uint64_t *args, unsigned nargs,
                    unsigned char *globals, size_t globals_bytes,
                    unsigned blocks, unsigned threads);

/* One call in a batched Metal submission. */
typedef struct {
    uint64_t      *args;         /* uint64_t[256] slot array; [255] is the result */
    unsigned       nargs;
    unsigned char *globals;      /* NULL: use the resident device buffer as-is */
    size_t         globals_bytes;
} CfGpuCall;

/* Submit up to 64 launches and synchronize. The program (MSL source on Metal,
 * HIP C on AMD) is compiled once and reused, as with the single-launch APIs. */
int cf_gpu_launch_batch(const char *source, const void *calls, int ncalls,
                        unsigned blocks, unsigned threads);  /* calls: CfGpuCall[] */

/* Direct pointers into the cached device buffers. Write data there once and
 * pass NULL for globals in a launch to avoid per-call host/device copies. */
void *cf_gpu_args_ptr(void);
void *cf_gpu_globals_ptr(void);

/* Emit only the named kernel function from a source that also defines host
 * code (e.g. main); the filtered-out cores are not compiled to the device. */
void cf_gpu_set_kernel_filter(const char *name);

/* Persistent kernel: one dispatch, many jobs. The device spins on an atomic
 * generation counter; submit/wait use matching atomic operations on host. */
int cf_gpu_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                            size_t globals_bytes);
int cf_gpu_persistent_submit(int job, const uint64_t *args,
                             const unsigned char *globals, size_t globals_bytes);
int cf_gpu_persistent_wait(int job, uint64_t *args,
                           unsigned char *globals, size_t globals_bytes);
void cf_gpu_persistent_stop(void);

/* Re-run the linked program's global initializer cores. */
void cf_link_run_initializers(void);

/* Sizes of the most recent link. */
uint32_t cf_link_code_size(void);
uint32_t cf_link_data_size(void);
uint32_t cf_link_relocation_count(void);

#ifdef __cplusplus
}
#endif

#endif /* CFABRIC_H */
