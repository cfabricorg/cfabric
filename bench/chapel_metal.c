/* Run and time a Chapel structured grid on Apple Metal.
 *
 * Reads the MSL emitted by `cfabric --gpu=metal --gpu-auto-loop`, parses the
 * `// cf_grid`, `// cf_arg` and `// cf_matrix` metadata comments, keeps every
 * buffer inside the device globals arena (the device address of that arena is
 * learned with a one-line probe kernel), checks the result against the same
 * integer inputs used by bench/chapel_project.c and reports GPU time.
 */
#include "cfabric.h"
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Internal benchmark interface mirrored from src/ir/cfabric_ir.h. */
typedef struct {
    int64_t setup_ns, copy_in_ns, encode_ns, submit_wait_ns, copy_out_ns;
    int64_t driver_ns, gpu_ns;
    uint64_t max_buffer_bytes, recommended_working_set_bytes;
    unsigned simd_width, max_group_size;
} CfMetalLaunchProfile;
int cf_metal_launch_profile(const char *source, uint64_t *args, unsigned nargs,
                            unsigned char *globals, size_t globals_bytes,
                            unsigned grid, unsigned group_size, CfMetalLaunchProfile *profile);

#define MAX_ARGS 16
#define MAX_AXES 4
#define MAX_DIMS 8

typedef enum { DT_OTHER, DT_F32, DT_F16, DT_BF16, DT_U16, DT_I32, DT_I64 } Dtype;

typedef struct {
    char kind[8];        /* in | out | dim */
    char name[32];
    Dtype dtype;
    int naxes;
    char axes[MAX_AXES][32];
} Arg;

static Arg args[MAX_ARGS];
static int nargs;
static char extent_name[32] = "";
static int grid_lanes = 1;
static bool grid_matrix;
static char matrix_x[32], matrix_w[32], matrix_batch[32], matrix_cols[32];
static bool have_matrix;
static int row_tile;
static char row_tile_dim[32] = "";

static Dtype dtype_of(const char *s) {
    if (!strcmp(s, "f32")) return DT_F32;
    if (!strcmp(s, "f16")) return DT_F16;
    if (!strcmp(s, "bf16")) return DT_BF16;
    if (!strcmp(s, "u16")) return DT_U16;
    if (!strcmp(s, "i32")) return DT_I32;
    if (!strcmp(s, "i64")) return DT_I64;
    return DT_OTHER;
}

static size_t dtype_size(Dtype t) {
    switch (t) {
    case DT_F32: case DT_I32: return 4;
    case DT_F16: case DT_BF16: case DT_U16: return 2;
    case DT_I64: return 8;
    default: return 0;
    }
}

typedef struct { char name[32]; long long value; } Dim;
static Dim dims[MAX_DIMS];
static int ndims;

static long long dim_value(const char *name, long long fallback) {
    for (int i = 0; i < ndims; i++)
        if (!strcmp(dims[i].name, name)) return dims[i].value;
    return fallback;
}

static const Arg *find_arg(const char *name) {
    for (int i = 0; i < nargs; i++)
        if (!strcmp(args[i].name, name)) return &args[i];
    return NULL;
}

static void parse_metadata(const char *text) {
    const char *line = text;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len > 3 && !strncmp(line, "// ", 3)) {
            char buf[512];
            size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
            memcpy(buf, line, n);
            buf[n] = 0;
            if (!strncmp(buf + 3, "cf_grid ", 8)) {
                char mode[24] = "";
                if (sscanf(buf + 11, "%31s %d %23s", extent_name, &grid_lanes, mode) >= 2)
                    grid_matrix = strstr(buf, " matrix") != NULL;
            } else if (!strncmp(buf + 3, "cf_arg ", 7)) {
                if (nargs == MAX_ARGS) return;
                Arg *a = &args[nargs];
                memset(a, 0, sizeof(*a));
                char dtype[16] = "";
                int used = 0;
                if (sscanf(buf + 10, "%7s %31s %15s%n", a->kind, a->name, dtype, &used) < 3) return;
                a->dtype = dtype_of(dtype);
                const char *rest = buf + 10 + used;
                while (*rest == ' ' && a->naxes < MAX_AXES) {
                    while (*rest == ' ') rest++;
                    if (!*rest) break;
                    int take = 0;
                    if (sscanf(rest, "%31s%n", a->axes[a->naxes], &take) != 1) break;
                    a->naxes++;
                    rest += take;
                }
                nargs++;
            } else if (!strncmp(buf + 3, "cf_row_tile ", 12)) {
                sscanf(buf + 15, "%d %31s", &row_tile, row_tile_dim);
            } else if (!strncmp(buf + 3, "cf_matrix ", 10)) {
                if (sscanf(buf + 13, "%31s %31s %31s %31s", matrix_x, matrix_w,
                           matrix_batch, matrix_cols) == 4)
                    have_matrix = true;
            }
        }
        if (!end) break;
        line = end + 1;
    }
}

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static unsigned short f32_to_bf16(float f) {
    unsigned u;
    memcpy(&u, &f, 4);
    return (unsigned short)(u >> 16);
}

static unsigned short f32_to_f16(float f) {
    unsigned u;
    memcpy(&u, &f, 4);
    unsigned sign = (u >> 16) & 0x8000u;
    int exp = (int)((u >> 23) & 0xff) - 127 + 15;
    unsigned mant = u & 0x7fffffu;
    if (exp <= 0) return (unsigned short)sign;
    if (exp >= 31) return (unsigned short)(sign | 0x7c00u);
    return (unsigned short)(sign | ((unsigned)exp << 10) | (mant >> 13));
}

static double decode(Dtype t, const void *base, size_t i) {
    if (t == DT_F32) return ((const float *)base)[i];
    if (t == DT_BF16) {
        unsigned short bits = ((const unsigned short *)base)[i];
        unsigned u = (unsigned)bits << 16;
        float f;
        memcpy(&f, &u, 4);
        return f;
    }
    if (t == DT_F16) {
        unsigned short h = ((const unsigned short *)base)[i];
        unsigned sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
        double v;
        if (!exp) v = (double)mant * (1.0 / 16777216.0);
        else if (exp == 31) v = mant ? 0.0 / 0.0 : 1.0 / 0.0;
        else {
            v = 1.0 + mant / 1024.0;
            int e = (int)exp - 15;
            while (e > 0) { v *= 2.0; e--; }
            while (e < 0) { v *= 0.5; e++; }
        }
        return sign ? -v : v;
    }
    if (t == DT_I32) return ((const int *)base)[i];
    if (t == DT_I64) return (double)((const long long *)base)[i];
    return 0;
}

static void store(Dtype t, void *base, size_t i, double v) {
    float f = (float)v;
    if (t == DT_F32) ((float *)base)[i] = f;
    else if (t == DT_I32) ((int *)base)[i] = (int)v;
    else if (t == DT_I64) ((long long *)base)[i] = (long long)v;
    else if (t == DT_BF16) ((unsigned short *)base)[i] = f32_to_bf16(f);
    else if (t == DT_F16) ((unsigned short *)base)[i] = f32_to_f16(f);
    else if (t == DT_U16) ((unsigned short *)base)[i] = (unsigned short)v;
}

static size_t arg_elements(const Arg *a, long long rows, long long cols, long long batch) {
    if (a->naxes) {
        size_t n = 1;
        for (int i = 0; i < a->naxes; i++) n *= (size_t)dim_value(a->axes[i], 0);
        return n;
    }
    if (have_matrix) {
        if (!strcmp(a->name, matrix_x)) return (size_t)(batch * cols);
        if (!strcmp(a->name, matrix_w)) return (size_t)(rows * cols);
        return (size_t)(batch * rows);
    }
    if (!strcmp(a->name, "x")) return (size_t)cols;
    if (!strcmp(a->name, "w")) return (size_t)(rows * cols);
    return (size_t)rows;
}

static const char *k_probe =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void cf_k_0(device uint64_t *a, device uchar *g,\n"
    "                   uint t [[thread_position_in_grid]]) { a[254] = (uint64_t)g; }\n";

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s KERNEL.metal [name=value ...] [--group=N] [--reps=N] "
                        "[--simdgroup] [--no-verify]\n", argv[0]);
        return 2;
    }
    static char source[1 << 22];
    FILE *fp = fopen(argv[1], "r");
    if (!fp) { perror(argv[1]); return 2; }
    size_t length = fread(source, 1, sizeof(source) - 1, fp);
    fclose(fp);
    source[length] = 0;

    int group = 32, reps = 16;
    bool simdgroup = false, verify = true;
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "--group=", 8)) group = atoi(argv[i] + 8);
        else if (!strncmp(argv[i], "--reps=", 7)) reps = atoi(argv[i] + 7);
        else if (!strcmp(argv[i], "--simdgroup")) simdgroup = true;
        else if (!strcmp(argv[i], "--no-verify")) verify = false;
        else if (ndims < MAX_DIMS) {
            const char *eq = strchr(argv[i], '=');
            if (!eq) { fprintf(stderr, "expected name=value, got %s\n", argv[i]); return 2; }
            size_t n = (size_t)(eq - argv[i]);
            if (n >= sizeof(dims[0].name)) return 2;
            memcpy(dims[ndims].name, argv[i], n);
            dims[ndims].name[n] = 0;
            dims[ndims].value = strtoll(eq + 1, NULL, 10);
            ndims++;
        }
    }
    parse_metadata(source);
    if (!nargs || !*extent_name) {
        fprintf(stderr, "no Chapel grid metadata in %s\n", argv[1]);
        return 1;
    }
    if (simdgroup) {
        static char wrapped[(1 << 22) + 64];
        snprintf(wrapped, sizeof(wrapped), "#define CFABRIC_SIMDGROUP_MATRIX 1\n%s", source);
        memcpy(source, wrapped, strlen(wrapped) + 1);
        length = strlen(source);
    }
    long long rows = dim_value("rows", 0), cols = dim_value("cols", 0);
    long long batch = dim_value("batch", 1);

    /* Lay the argument arrays out inside one device arena. */
    size_t offsets[MAX_ARGS] = {0}, sizes[MAX_ARGS] = {0};
    size_t arena_bytes = 0;
    for (int i = 0; i < nargs; i++) {
        if (!strcmp(args[i].kind, "dim")) continue;
        size_t width = dtype_size(args[i].dtype);
        if (!width) { fprintf(stderr, "unsupported dtype for %s\n", args[i].name); return 2; }
        size_t count = arg_elements(&args[i], rows, cols, batch);
        size_t bytes = count * width;
        offsets[i] = (arena_bytes + 15u) & ~(size_t)15u;
        sizes[i] = bytes;
        arena_bytes = offsets[i] + bytes;
    }
    if (!arena_bytes) arena_bytes = 16;
    unsigned char *arena = calloc(1, arena_bytes);
    if (!arena) { fprintf(stderr, "out of memory\n"); return 1; }

    uint64_t pargs[256] = {0};
    if (cf_metal_launch(k_probe, pargs, 256, arena, arena_bytes, 1, 1) != 0) {
        fprintf(stderr, "Metal probe failed: %s\n", cf_last_error());
        return 1;
    }
    uint64_t devbase = pargs[254];
    if (!devbase) { fprintf(stderr, "Metal device base unavailable\n"); return 1; }

    /* Deterministic small integers keep the FP32 reference exact. */
    uint64_t kargs[256] = {0};
    for (int i = 0; i < nargs; i++) {
        Arg *a = &args[i];
        if (!strcmp(a->kind, "dim")) {
            kargs[i] = (uint64_t)(int64_t)dim_value(a->name, 0);
            continue;
        }
        kargs[i] = devbase + offsets[i];
        if (!strcmp(a->kind, "in")) {
            size_t count = sizes[i] / dtype_size(a->dtype);
            int seed = !strcmp(a->name, "x") ? 7 : 13;
            int shift = !strcmp(a->name, "x") ? 3 : 6;
            for (size_t j = 0; j < count; j++)
                store(a->dtype, arena + offsets[i], j, (double)((int)(j % (size_t)seed) - shift));
        } else if (!strcmp(a->kind, "out")) {
            size_t count = sizes[i] / dtype_size(a->dtype);
            for (size_t j = 0; j < count; j++)
                store(a->dtype, arena + offsets[i], j, 0.0);
        }
    }

    long long grid = dim_value(extent_name, 0);
    if (grid <= 0) { fprintf(stderr, "grid extent %s=%lld\n", extent_name, grid); return 2; }
    /* The generated kernel expects one full SIMD group per grid lane when the
     * launch is cooperative; a single-lane launch gives one thread per row.
     * Mirror the MLX adapter's grid geometry for tiled and matrix kernels. */
    bool cooperative = group >= 32 && grid_lanes > 1;
    long long groups = grid;
    if (cooperative && simdgroup && have_matrix && batch >= 8 && rows % 8 == 0 &&
        cols % 8 == 0) {
        long long tiles16 = (rows / 16) * (batch / 16);
        if (rows % 16 == 0 && batch % 16 == 0 && tiles16 >= 64)
            groups = tiles16;
        else if (rows % 16 == 0 && batch % 16 == 0 &&
                 (rows / 16) * (batch / 8) >= 64)
            groups = (rows / 16) * (batch / 8);
        else
            groups = (rows / 8) * (batch / 8);
    } else if (cooperative && row_tile && grid % row_tile == 0 &&
               (*row_tile_dim ? dim_value(row_tile_dim, 0) : cols) % 4 == 0) {
        groups /= row_tile;
        if (have_matrix && groups > 0) {
            long long extra = (batch + 3) / 4, cap = 1024 / groups;
            if (cap < 1) cap = 1;
            if (extra > cap) extra = cap;
            groups *= extra;
        }
    }
    if (groups < 1) groups = 1;
    unsigned launched = (unsigned)(groups * (cooperative ? grid_lanes : 1));
    CfMetalLaunchProfile profile;
    for (int warm = 0; warm < 3; warm++)
        if (cf_metal_launch_profile(source, kargs, 256, arena, arena_bytes,
                                    launched, (unsigned)group, &profile) != 0) {
            fprintf(stderr, "Metal launch failed: %s\n", cf_last_error());
            return 1;
        }
    /* Timed launches reuse the resident argument and globals buffers: no host
     * copies enter either the wall clock or the GPU timestamp interval. */
    double *samples = calloc((size_t)reps, sizeof(double));
    double *walls = calloc((size_t)reps, sizeof(double));
    for (int r = 0; r < reps; r++) {
        double t0 = now_ns();
        if (cf_metal_launch_profile(source, NULL, 256, NULL, arena_bytes,
                                    launched, (unsigned)group, &profile) != 0) {
            fprintf(stderr, "Metal launch failed: %s\n", cf_last_error());
            return 1;
        }
        double wall = now_ns() - t0;
        samples[r] = profile.gpu_ns > 0 ? (double)profile.gpu_ns : wall;
        walls[r] = wall;
    }
    qsort(samples, (size_t)reps, sizeof(double), cmp_double);
    qsort(walls, (size_t)reps, sizeof(double), cmp_double);
    double median = samples[reps / 2];
    double wall_best = walls[reps / 2];
    /* Copy the outputs back after timing. */
    if (cf_metal_launch_profile(source, kargs, 256, arena, arena_bytes,
                                launched, (unsigned)group, &profile) != 0) {
        fprintf(stderr, "Metal launch failed: %s\n", cf_last_error());
        return 1;
    }

    int status = 0;
    if (verify) {
        const Arg *xa = find_arg(have_matrix ? matrix_x : "x");
        const Arg *wa = find_arg(have_matrix ? matrix_w : "w");
        const Arg *ya = NULL;
        for (int i = 0; i < nargs; i++) if (!strcmp(args[i].kind, "out")) ya = &args[i];
        if (!xa || !wa || !ya) {
            verify = false;
        } else {
            int xi = (int)(xa - args), wi = (int)(wa - args), yi = (int)(ya - args);
            long long batches = have_matrix ? batch : 1;
            for (long long t = 0; t < batches && !status; t++) {
                for (long long r = 0; r < rows && !status; r++) {
                    double sum = 0;
                    for (long long j = 0; j < cols; j++)
                        sum += decode(xa->dtype, arena + offsets[xi], (size_t)(t * cols + j)) *
                               decode(wa->dtype, arena + offsets[wi], (size_t)(r * cols + j));
                    double got = decode(ya->dtype, arena + offsets[yi], (size_t)(t * rows + r));
                    double tol = 1e-3 + 1e-5 * (sum < 0 ? -sum : sum);
                    if (got - sum > tol || sum - got > tol) {
                        fprintf(stderr, "%s: row %lld batch %lld got %g expected %g\n",
                                ya->name, r, t, got, sum);
                        status = 1;
                    }
                }
            }
        }
    }

    size_t traffic = 0;
    for (int i = 0; i < nargs; i++)
        if (!strcmp(args[i].kind, "in") || !strcmp(args[i].kind, "out")) traffic += sizes[i];
    double flops = 2.0 * (double)rows * (double)cols * (have_matrix ? (double)batch : 1.0);
    double gflops = median > 0 ? flops / median : 0;
    double gbps = median > 0 ? (double)traffic / median : 0;
    printf("rows=%lld cols=%lld batch=%lld gpu_ns=%.0f wall_ns=%.0f gflops=%.2f gbps=%.1f verify=%s\n",
           rows, cols, batch, median, wall_best, gflops, gbps,
           !verify ? "skipped" : status ? "fail" : "ok");
    free(samples);
    free(walls);
    free(arena);
    return status;
}
