/* Offline hiprtc compiler probe for tests/backends/gpu/test_gpu_targets.py.
 *
 *   hiprtc_compile <kernel.hip> [gfx-target]
 *
 * Loads the ROCm libraries at run time (CF_ROCM_LIB_DIR is honoured), compiles
 * the emitted HIP source exactly as the in-process launcher does, and prints
 * "OK code=<bytes>" or the compiler log. No hipcc/ROCm headers are needed. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

typedef int (*create_fn)(void **, const char *, const char *, int,
                         const char *const *, const char *const *);
typedef int (*compile_fn)(void *, int, const char *const *);
typedef int (*codesize_fn)(void *, size_t *);
typedef int (*getcode_fn)(void *, char *);
typedef int (*logsize_fn)(void *, size_t *);
typedef int (*getlog_fn)(void *, char *);
typedef const char *(*errstr_fn)(int);

#define L(s, t, h, n) do { s = (t)dlsym(h, n); \
    if (!s) { fprintf(stderr, "missing %s\n", n); return 2; } } while (0)

static void *open_lib(const char *name) {
    const char *dir = getenv("CF_ROCM_LIB_DIR");
    char path[512];
    if (dir && *dir) {
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        void *h = dlopen(path, RTLD_LAZY);
        if (h) return h;
    }
    return dlopen(name, RTLD_LAZY);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s FILE.hip [ARCH]\n", argv[0]); return 2; }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) { perror("fopen"); return 2; }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char *src = malloc((size_t)n + 1);
    if (!src || fread(src, 1, (size_t)n, fp) != (size_t)n) return 2;
    src[n] = '\0';
    fclose(fp);

    static const char *const names[] = {
        "libamdhip64.so", "libamdhip64.so.7", "libamdhip64.so.6",
        "libamdhip64.so.5", "libamdhip64.so.4",
        "libhiprtc.so", "libhiprtc.so.7", "libhiprtc.so.6",
        "libhiprtc.so.5", "libhiprtc.so.4"
    };
    void *h = NULL;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && !h; i++) {
        void *cand = open_lib(names[i]);
        if (cand && dlsym(cand, "hiprtcCreateProgram")) h = cand;
    }
    if (!h) { fprintf(stderr, "ROCm hiprtc library not found\n"); return 2; }

    create_fn create; compile_fn compile; codesize_fn codesize; getcode_fn getcode;
    logsize_fn logsize; getlog_fn getlog; errstr_fn errstr;
    L(create, create_fn, h, "hiprtcCreateProgram");
    L(compile, compile_fn, h, "hiprtcCompileProgram");
    L(codesize, codesize_fn, h, "hiprtcGetCodeSize");
    L(getcode, getcode_fn, h, "hiprtcGetCode");
    L(logsize, logsize_fn, h, "hiprtcGetProgramLogSize");
    L(getlog, getlog_fn, h, "hiprtcGetProgramLog");
    L(errstr, errstr_fn, h, "hiprtcGetErrorString");

    void *prog = NULL;
    int rc = create(&prog, src, "cf_kernel.hip", 0, NULL, NULL);
    if (rc) { fprintf(stderr, "create: %s\n", errstr(rc)); return 1; }
    char opt[128];
    const char *opts[2];
    int nopts = 1;
    opts[0] = "-O2";
    if (argc > 2) {
        snprintf(opt, sizeof(opt), "--offload-arch=%s", argv[2]);
        opts[1] = opt;
        nopts = 2;
    }
    rc = compile(prog, nopts, opts);
    size_t ls = 0;
    logsize(prog, &ls);
    if (ls) {
        char *log = malloc(ls + 1);
        getlog(prog, log);
        log[ls] = 0;
        fprintf(stderr, "--- log ---\n%s\n-----------\n", log);
        free(log);
    }
    if (rc) { fprintf(stderr, "compile: %s\n", errstr(rc)); return 1; }
    size_t cs = 0;
    codesize(prog, &cs);
    printf("OK code=%zu bytes\n", cs);
    return 0;
}
