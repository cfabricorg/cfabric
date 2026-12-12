/* ============================================================================
 * Unified CPU/GPU verification probe.
 *
 *   unified_probe <c-source> <gpu-file|-> <function> <cpu|gpu> <scenario> [args]
 *
 * Set CF_GPU_TARGET=hip to run GPU scenarios on AMD instead of Apple Metal.
 *
 * Both modes compile the C source first, so global initializers have run and
 * the data arena is copied into the device globals buffer byte-for-byte.
 * Pointer arguments are passed as offsets on both sides; the GPU mode maps
 * them to addresses inside the Metal device buffer after it has been created.
 * Scenario data lives at fixed offsets so host and device see identical bytes.
 * The probe itself uses no malloc: all buffers are static.
 * ============================================================================ */
#include "cfabric.h"
#include <stdbool.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#define SCEN_BYTES 65536u
#define OFF_A 0x1000u
#define OFF_B 0x2000u
#define OFF_C 0x3000u
#define OFF_OUT 0x4000u

static unsigned char *g_dev;
static size_t g_dev_bytes;
static bool s_hip;   /* CF_GPU_TARGET=hip selects AMD instead of Metal */
static unsigned g_threads = 1;
static unsigned g_iters = 1;
static unsigned char g_host[SCEN_BYTES];
static char g_csrc[1 << 20];
static char g_msl[1 << 20];
static uint64_t g_args[256];

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static char g_out[512];

static const char *k_base_kernel =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void cf_k_0(device uint64_t *args, device uchar *globals,\n"
    "                   uint tid [[thread_position_in_grid]]) {\n"
    "  args[254] = (uint64_t)globals;\n"
    "}\n";

/* Same probe kernel for HIP: report the globals pointer the device sees. */
static const char *k_hip_base_kernel =
    "typedef unsigned long long uint64_t;\n"
    "extern \"C\" __global__ void cf_k_0(uint64_t *args, unsigned char *globals) {\n"
    "  args[254] = (uint64_t)globals;\n"
    "}\n";

static int launch_gpu(void) {
    if (s_hip)
        return cf_hip_launch(g_msl, g_args, 256, NULL, g_dev_bytes, 1, g_threads);
    return cf_metal_launch(g_msl, g_args, 256, NULL, g_dev_bytes, 1, g_threads);
}

/* Metal's MTLBuffer `contents` pointer need not match the device address; ask
 * the device for its own base. HIP uses host-mapped buffers, so the mapped
 * globals pointer is the address the device sees on an APU. */
static uintptr_t device_base(void) {
    if (s_hip) {
        if (cf_hip_launch(k_hip_base_kernel, g_args, 256, g_dev, g_dev_bytes, 1, g_threads) != 0) {
            printf("ERR %s\n", cf_last_error());
            return 0;
        }
        return (uintptr_t)cf_hip_globals_ptr();
    }
    uint64_t saved = g_args[254];
    if (cf_metal_launch(k_base_kernel, g_args, 256, g_dev, g_dev_bytes, 1, g_threads) != 0)
        return 0;
    uintptr_t b = (uintptr_t)g_args[254];
    g_args[254] = saved;
    return b;
}

static uint64_t num(const char *s) {
    return s ? (uint64_t)strtoll(s, NULL, 0) : 0ULL;
}

static uint64_t ptrarg(uint32_t off, bool gpu, uintptr_t devbase) {
    return gpu ? (uint64_t)(devbase + off) : (uint64_t)(uintptr_t)(g_host + off);
}

static void put_i32(uint32_t off, int32_t v) {
    memcpy(g_host + off, &v, 4);
    memcpy(g_dev + off, &v, 4);
}
static void put_i64(uint32_t off, int64_t v) {
    memcpy(g_host + off, &v, 8);
    memcpy(g_dev + off, &v, 8);
}
static void put_f32(uint32_t off, float v) {
    memcpy(g_host + off, &v, 4);
    memcpy(g_dev + off, &v, 4);
}
static void put_f64(uint32_t off, double v) {
    memcpy(g_host + off, &v, 8);
    memcpy(g_dev + off, &v, 8);
}
static int32_t get_i32(uint32_t off, bool gpu) {
    int32_t v;
    memcpy(&v, (gpu ? g_dev : g_host) + off, 4);
    return v;
}

static void fill_data(void) {
    /* A: 4-byte words + doubles/floats; B: second array; C: third array.
     * Every scenario overwrites only the region it needs. */
    memset(g_host, 0, sizeof(g_host));
    memset(g_dev, 0, g_dev_bytes);
}

static void setup_scenario(int sc, int argc, char **argv, bool gpu,
                           uintptr_t devbase) {
    int64_t n0 = (int64_t)num(argv[6]);
    int64_t n1 = (int64_t)num(argv[7]);
    int64_t n2 = (int64_t)num(argv[8]);
    int64_t n3 = (int64_t)num(argv[9]);
    int i;
    g_args[0] = (uint64_t)n0;
    g_args[1] = (uint64_t)n1;
    g_args[2] = (uint64_t)n2;
    g_args[3] = (uint64_t)n3;
    switch (sc) {
    case 1:  /* swap_i32(int *a, int *b) */
        put_i32(OFF_A, 10); put_i32(OFF_A + 4, 25);
        put_i32(OFF_B, 30); put_i32(OFF_B + 4, 40);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 2:  /* inc_param(int x, int *out) */
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 3:  /* cmp_i32_asc(const int *, const int *) */
        put_i32(OFF_A, 5); put_i32(OFF_B, 9);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 4:  /* use8(S8 s): 8-byte struct passed by pointer */
        put_i32(OFF_A, 1); put_i32(OFF_A + 4, 2);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        break;
    case 5:  /* use20(S20 s): five bytes + two uint32 */
        put_i32(OFF_A, 0x04030201); put_i32(OFF_A + 4, 5);
        put_i32(OFF_A + 8, 6); put_i32(OFF_A + 12, 7);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        break;
    case 6:  /* pick8(int c, S8 x, S8 y) -> hidden result pointer */
        put_i32(OFF_A, 3); put_i32(OFF_A + 4, 4);
        put_i32(OFF_B, 5); put_i32(OFF_B + 4, 6);
        g_args[3] = g_args[0];  /* keep c for the CPU-side ABI call */
        g_args[0] = ptrarg(OFF_OUT, gpu, devbase);
        g_args[1] = ptrarg(OFF_A, gpu, devbase);
        g_args[2] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 7:  /* dot3(const Vec3 *, const Vec3 *) */
        for (i = 0; i < 3; i++) {
            put_f64(OFF_A + i * 8, i + 1);
            put_f64(OFF_B + i * 8, (i + 1) * 0.5);
        }
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 8: case 18:  /* dot_f64(const double *, const double *, int) */
        for (i = 0; i < 8; i++) {
            put_f64(OFF_A + i * 8, (i + 1) * 0.5);
            put_f64(OFF_B + i * 8, (8 - i) * 0.25);
        }
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        g_args[2] = 8;
        break;
    case 9:  /* dot_f32(const float *, const float *, int) */
        for (i = 0; i < 8; i++) {
            put_f32(OFF_A + i * 4, (i + 1) * 0.5f);
            put_f32(OFF_B + i * 4, (8 - i) * 0.25f);
        }
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = ptrarg(OFF_B, gpu, devbase);
        g_args[2] = 8;
        break;
    case 10: case 17:  /* sum(const int *, int) / dot_i32(a, b, n) */
        for (i = 0; i < 8; i++) {
            put_i32(OFF_A + i * 4, i + 1);
            put_i32(OFF_B + i * 4, (i % 3) + 1);
        }
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        if (sc == 10) g_args[1] = 8;
        else {
            g_args[1] = ptrarg(OFF_B, gpu, devbase);
            g_args[2] = 8;
        }
        break;
    case 16: /* apply_op(fnptr, x, y): core id + 1 on device */
        g_args[0] = 1;  /* op_add is core 0; CPU call uses the real fn ptr */
        g_args[1] = 7; g_args[2] = 5;
        break;
    case 19: /* saxpy_f32(float a, const float *x, float *y, int n) */
        for (i = 0; i < 8; i++) {
            put_f32(OFF_A + i * 4, i + 1);
            put_f32(OFF_B + i * 4, i);
        }
        g_args[1] = ptrarg(OFF_A, gpu, devbase);
        g_args[2] = ptrarg(OFF_B, gpu, devbase);
        g_args[3] = 8;
        break;
    case 20: /* saxpy_f64(double a, const double *x, double *y, int n) */
        for (i = 0; i < 8; i++) {
            put_f64(OFF_A + i * 8, i + 1);
            put_f64(OFF_B + i * 8, i);
        }
        g_args[1] = ptrarg(OFF_A, gpu, devbase);
        g_args[2] = ptrarg(OFF_B, gpu, devbase);
        g_args[3] = 8;
        break;
    case 23: /* sum_array(const long *v, int n) */
        for (i = 0; i < 8; i++) put_i64(OFF_A + i * 8, i + 1);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = 8;
        break;
    case 22: /* out_helper(double x, double y, double *out_sum, int *out_flag) */
        g_args[0] = 2; g_args[1] = 3;
        g_args[2] = ptrarg(OFF_A, gpu, devbase);
        g_args[3] = ptrarg(OFF_B, gpu, devbase);
        break;
    case 21: /* copy_overlap_test(int32_t *buf, int n) */
        for (i = 0; i < 12; i++) put_i32(OFF_A + i * 4, i + 1);
        g_args[0] = ptrarg(OFF_A, gpu, devbase);
        g_args[1] = 8;
        break;
    default: break;
    }
}

static void emit_result(int sc, bool gpu, uintptr_t base, uint64_t raw) {
    int a, b, i;
    switch (sc) {
    case 1:
        a = get_i32(OFF_A, gpu); b = get_i32(OFF_B, gpu);
        snprintf(g_out, sizeof(g_out), "%d,%d,%d,%d", a, b,
                 get_i32(OFF_A + 4, gpu), get_i32(OFF_B + 4, gpu));
        break;
    case 2:
        snprintf(g_out, sizeof(g_out), "%d", get_i32(OFF_B, gpu));
        break;
    case 6: {
        int32_t x, y;
        if (gpu) {
            uint64_t off = raw - (uint64_t)base;
            memcpy(&x, g_dev + off, 4);
            memcpy(&y, g_dev + off + 4, 4);
        } else {
            x = get_i32(OFF_OUT, false);
            y = get_i32(OFF_OUT + 4, false);
        }
        snprintf(g_out, sizeof(g_out), "%d,%d", x, y);
        break;
    }
    case 7: case 8: case 9: case 18: case 19: case 20:
        /* FP results are truncated to int64 in args[255] on both targets. */
        snprintf(g_out, sizeof(g_out), "%lld", (long long)(int64_t)raw);
        break;
    case 11:  /* get_pair(): normalize the returned global address */
        snprintf(g_out, sizeof(g_out), "%lld",
                 (long long)(int64_t)(raw - (uint64_t)base));
        break;
    case 21:
        for (a = 0, i = 0; i < 12; i++) a += get_i32(OFF_A + i * 4, gpu);
        snprintf(g_out, sizeof(g_out), "%d", a);
        break;
    case 22: {
        const unsigned char *p = gpu ? g_dev : g_host;
        double sum = 0;
        int flag = 0;
        memcpy(&sum, p + OFF_A, 8);
        memcpy(&flag, p + OFF_B, 4);
        snprintf(g_out, sizeof(g_out), "%lld,%lld,%d", (long long)(int64_t)raw,
                 (long long)(int64_t)sum, flag);
        break;
    }
    default:
        (void)b;
        snprintf(g_out, sizeof(g_out), "%lld", (long long)(int64_t)raw);
        break;
    }
}

int main(int argc, char **argv) {
    FILE *f;
    size_t n;
    bool gpu;
    int sc;
    const char *fn, *mode;
    uintptr_t base = 0;
    uint64_t raw = 0;
    if (argc < 6) return 2;
    {
        const char *target = getenv("CF_GPU_TARGET");
        s_hip = target && strcmp(target, "hip") == 0;
    }
    fn = argv[3]; mode = argv[4];
    gpu = strcmp(mode, "gpu") == 0;
    sc = (int)num(argv[5]);

    f = fopen(argv[1], "r");
    if (!f) return 2;
    n = fread(g_csrc, 1, sizeof(g_csrc) - 1, f);
    g_csrc[n] = '\0';
    fclose(f);
    if (gpu) {
        f = fopen(argv[2], "r");
        if (!f) return 2;
        n = fread(g_msl, 1, sizeof(g_msl) - 1, f);
        g_msl[n] = '\0';
        fclose(f);
    }
    if (cf_compile(g_csrc) != 0) { printf("ERR %s\n", cf_last_error()); return 1; }
    {
        const char *mb = getenv("CF_PROBE_GLOBALS_MB");
        const char *th = getenv("CF_PROBE_THREADS");
        const char *it = getenv("CF_PROBE_ITERS");
        size_t bytes = mb ? (size_t)atoi(mb) * 1024u * 1024u : 4u * 1024u * 1024u;
        if (th && atoi(th) > 0) g_threads = (unsigned)atoi(th);
        if (it && atoi(it) > 0) g_iters = (unsigned)atoi(it);
        g_dev = (unsigned char *)malloc(bytes);
        if (!g_dev) { printf("ERR probe allocation\n"); return 1; }
        g_dev_bytes = bytes;
    }
    fill_data();
    {
        unsigned char *arena = (unsigned char *)cf_data_arena_ptr();
        uint32_t asz = cf_data_size();
        if (arena && asz > 0 && asz <= g_dev_bytes)
            memcpy(g_dev, arena, asz);
    }
    /* Fill scenario bytes first, then upload them with the globals image. */
    setup_scenario(sc, argc, argv, false, 0);
    if (gpu) {
        base = device_base();             /* allocate + upload globals */
        if (!base) { printf("ERR no device buffer\n"); return 1; }
        /* Host scenario pointers become addresses in the device globals
         * buffer now that its base address is known. */
        for (int i = 0; i < 4; i++) {
            uintptr_t p = (uintptr_t)g_args[i];
            if (p >= (uintptr_t)g_host && p < (uintptr_t)g_host + SCEN_BYTES)
                g_args[i] = (uint64_t)(base + (p - (uintptr_t)g_host));
        }
    } else {
        base = (uintptr_t)cf_data_arena_ptr();
    }

    if (gpu) {
        long long t0;
        /* Warm up: first launch compiles the MSL and copies globals in. */
        int rc = launch_gpu();
        if (rc != 0) { printf("ERR %s\n", cf_last_error()); return 1; }
        raw = g_args[255];
        t0 = now_ns();
        for (unsigned i = 1; i < g_iters; i++) {
            rc = launch_gpu();
            if (rc != 0) { printf("ERR %s\n", cf_last_error()); return 1; }
        }
        fprintf(stderr, "TIME_NS %lld\n", now_ns() - t0);
        {   /* Host mapping sees device writes on unified-memory Metal. */
            const unsigned char *dp = s_hip
                ? (const unsigned char *)cf_hip_globals_ptr()
                : (const unsigned char *)cf_gpu_globals_ptr();
            if (dp) memcpy(g_dev, dp, g_dev_bytes);
        }
    } else {
        void *p = cf_get_fn(fn);
        long long t0;
        if (!p) { printf("NOFN\n"); return 1; }
        t0 = now_ns();
        for (unsigned it = 0; it < g_iters; it++)
        switch (sc) {
        case 1:  ((void (*)(int *, int *))p)((int *)(uintptr_t)g_args[0],
                                             (int *)(uintptr_t)g_args[1]); break;
        case 2:  ((void (*)(int, int *))p)((int)g_args[0],
                                          (int *)(uintptr_t)g_args[1]); break;
        case 3:  raw = (uint64_t)(int64_t)((int (*)(const int *, const int *))p)(
                     (const int *)(uintptr_t)g_args[0], (const int *)(uintptr_t)g_args[1]); break;
        case 4:  raw = (uint64_t)(int64_t)((int (*)(const void *))p)(
                     (const void *)(uintptr_t)g_args[0]); break;
        case 5:  raw = (uint64_t)(int64_t)((int (*)(const void *))p)(
                     (const void *)(uintptr_t)g_args[0]); break;
        case 6: {
                    /* Struct return: callee returns a pointer to its own temp. */
                    void *ret = ((void *(*)(int, const void *, const void *))p)(
                        (int)g_args[3], (const void *)(uintptr_t)g_args[1],
                        (const void *)(uintptr_t)g_args[2]);
                    memcpy(g_host + OFF_OUT, ret, 8);
                    break;
                }
        case 7:  {
                    double d = ((double (*)(const void *, const void *))p)(
                        (const void *)(uintptr_t)g_args[0],
                        (const void *)(uintptr_t)g_args[1]);
                    raw = (uint64_t)(int64_t)d; break;
                }
        case 8: case 18: {
                    double d = ((double (*)(const double *, const double *, int))p)(
                        (const double *)(uintptr_t)g_args[0],
                        (const double *)(uintptr_t)g_args[1], (int)g_args[2]);
                    raw = (uint64_t)(int64_t)d; break;
                }
        case 9:  {
                    float ff = ((float (*)(const float *, const float *, int))p)(
                        (const float *)(uintptr_t)g_args[0],
                        (const float *)(uintptr_t)g_args[1], (int)g_args[2]);
                    raw = (uint64_t)(int64_t)ff; break;
                }
        case 10: raw = (uint64_t)(int64_t)((int (*)(const int *, int))p)(
                     (const int *)(uintptr_t)g_args[0], (int)g_args[1]); break;
        case 11: raw = (uint64_t)(uintptr_t)((void *(*)(void))p)(); break;
        case 16: {
                    void *addfn = cf_get_fn("op_add");
                    raw = (uint64_t)(int64_t)((int (*)(void *, int, int))p)(
                        addfn, (int)g_args[1], (int)g_args[2]); break;
                }
        case 17: raw = (uint64_t)(int64_t)((int (*)(const int *, const int *, int))p)(
                     (const int *)(uintptr_t)g_args[0],
                     (const int *)(uintptr_t)g_args[1], (int)g_args[2]); break;
        case 19: {
                    float ff = ((float (*)(float, const float *, float *, int))p)(
                        2.0f, (const float *)(uintptr_t)g_args[1],
                        (float *)(uintptr_t)g_args[2], (int)g_args[3]);
                    raw = (uint64_t)(int64_t)ff; break;
                }
        case 20: {
                    double d = ((double (*)(double, const double *, double *, int))p)(
                        2.0, (const double *)(uintptr_t)g_args[1],
                        (double *)(uintptr_t)g_args[2], (int)g_args[3]);
                    raw = (uint64_t)(int64_t)d; break;
                }
        case 21: ((void (*)(int *, int))p)((int *)(uintptr_t)g_args[0],
                                           (int)g_args[1]); break;
        case 23: raw = (uint64_t)((int64_t (*)(const int64_t *, int))p)(
                     (const int64_t *)(uintptr_t)g_args[0], (int)g_args[1]); break;
        case 22: raw = (uint64_t)(int64_t)((int (*)(double, double, double *, int *))p)(
                     2.0, 3.0, (double *)(uintptr_t)g_args[2],
                     (int *)(uintptr_t)g_args[3]); break;
        default: raw = (uint64_t)(int64_t)((long long (*)(long long, long long,
                                                        long long, long long))p)(
                     (long long)g_args[0], (long long)g_args[1],
                     (long long)g_args[2], (long long)g_args[3]);
                 break;
        }
        fprintf(stderr, "TIME_NS %lld\n", now_ns() - t0);
    }
    emit_result(sc, gpu, base, raw);
    printf("%s\n", g_out);
    return 0;
}
