/* Exercise CFabric's asynchronous driver API without CUDA build dependencies. */
#include "cfabric.h"
#include "cf_cuda_graph.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int (*alloc_device)(uint64_t *, size_t);
static int (*free_device)(uint64_t);
static int (*upload)(uint64_t, const void *, size_t);
static int (*download)(void *, uint64_t, size_t);
static int (*stream_create)(void **, unsigned);
static int (*stream_sync)(void *);
static int (*stream_destroy)(void *);
static int (*get_device)(int *);
static int (*capability)(int *, int *, int);

#define CHECK(expr) do { int rc = (expr); if (rc) { \
    fprintf(stderr, "%s failed (%d)\n", #expr, rc); return 1; } } while (0)
#define LOAD(fn, symbol) do { *(void **)(&fn) = dlsym(driver, symbol); \
    if (!fn) { fprintf(stderr, "missing %s\n", symbol); return 1; } } while (0)

static int load_kernel(CfCudaKernel *k, const char *path) {
    char text[65536];
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    size_t n = fread(text, 1, sizeof(text), f);
    int failed = ferror(f) || n == sizeof(text);
    fclose(f);
    if (failed) return 1;
    text[n] = 0;
    if (!cf_cuda_load(k, text)) return 0;
    fprintf(stderr, "%s\n", cf_last_error());
    return 1;
}

typedef struct {
    const CfCudaKernel *kernel;
    uint64_t args;
    int fail;
} ScalePair;

static int record_pair(void *stream, void *data) {
    ScalePair *pair = data;
    if (cf_cuda_launch_device(pair->kernel, pair->args, 0, 4, 64, stream)) return -1;
    if (pair->fail) return 17;
    return cf_cuda_launch_device(pair->kernel, pair->args, 0, 4, 64, stream);
}

int main(int argc, char **argv) {
    if (argc != 7) return 1;
    void *driver = dlopen("libcuda.so.1", RTLD_NOW);
    if (!driver) driver = dlopen("libcuda.so", RTLD_NOW);
    if (!driver) return 1;
    LOAD(alloc_device, "cuMemAlloc_v2");
    LOAD(free_device, "cuMemFree_v2");
    LOAD(upload, "cuMemcpyHtoD_v2");
    LOAD(download, "cuMemcpyDtoH_v2");
    LOAD(stream_create, "cuStreamCreate");
    LOAD(stream_sync, "cuStreamSynchronize");
    LOAD(stream_destroy, "cuStreamDestroy_v2");
    LOAD(get_device, "cuCtxGetDevice");
    LOAD(capability, "cuDeviceComputeCapability");
    CfCudaKernel k = {0};
    CHECK(load_kernel(&k, argv[1]));
    void *stream = NULL;
    uint64_t args[256] = {0}, device_args, x, w;
    float values[256], weights[256];
    CHECK(stream_create(&stream, 0));
    CHECK(alloc_device(&device_args, sizeof(args)));
    CHECK(alloc_device(&x, sizeof(values)));
    CHECK(alloc_device(&w, sizeof(weights)));
    for (unsigned i = 0; i < 256; i++) {
        values[i] = (float)i - 128;
        weights[i] = (i & 1) ? 2 : -3;
    }
    args[0] = args[1] = x;
    args[2] = w;
    CHECK(upload(device_args, args, sizeof(args)));
    CHECK(upload(x, values, sizeof(values)));
    CHECK(upload(w, weights, sizeof(weights)));
    for (unsigned i = 0; i < 2; i++)
        CHECK(cf_cuda_launch_device(&k, device_args, 0, 4, 64, stream));
    CHECK(stream_sync(stream));
    CHECK(download(values, x, sizeof(values)));
    for (unsigned i = 0; i < 256; i++)
        if (values[i] != ((float)i - 128) * weights[i] * weights[i]) {
            fprintf(stderr, "scale mismatch at %u: %g\n", i, values[i]);
            return 1;
        }
    CfCudaGraphApi graphs = {0};
    if (!cf_cuda_graph_init(&graphs, driver)) {
        ScalePair pair = {&k, device_args, 1};
        void *exec = NULL;
        if (cf_cuda_graph_capture(&graphs, &exec, stream, record_pair, &pair) != 17 || exec)
            return 1;
        pair.fail = 0;
        CHECK(cf_cuda_graph_capture(&graphs, &exec, stream, record_pair, &pair));
        if (!exec || !cf_cuda_graph_capture(&graphs, &exec, stream, record_pair, &pair))
            return 1;
        for (int pass = 0; pass < 2; pass++) {
            /* Replay reads updated device slots. The captured launches
             * and the discarded half-pair must not have run during capture. */
            args[0] = pass ? w : x;
            CHECK(upload(device_args, args, sizeof(args)));
            CHECK(graphs.launch(exec, stream));
            CHECK(stream_sync(stream));
            CHECK(download(values, args[0], sizeof(values)));
            for (unsigned i = 0; i < 256; i++) {
                float v = ((float)i - 128) * weights[i] * weights[i];
                v *= weights[i] * weights[i];
                if (values[i] != (pass ? v * (v * weights[i]) : v)) return 1;
            }
        }
        CHECK(graphs.release(exec));
        CHECK(upload(w, weights, sizeof(weights)));
        puts("CUDA capture, discard and replay passed");
    }
    CHECK(cf_cuda_unload(&k));
    CHECK(load_kernel(&k, argv[4]));
    args[0] = w;
    CHECK(upload(device_args, args, sizeof(args)));
    CHECK(cf_cuda_launch_device(&k, device_args, 0, 2, 64, stream));
    CHECK(stream_sync(stream));
    CHECK(download(values, x, sizeof(values)));
    for (unsigned i = 0; i < 128; i++) {
        if (values[i] != weights[2*i] - weights[2*i+1]) {
            fprintf(stderr, "float pair mismatch at %u: %g\n", i, values[i]);
            return 1;
        }
    }
    CHECK(cf_cuda_unload(&k));
    CHECK(load_kernel(&k, argv[6]));
    args[0] = x;
    args[1] = w;
    CHECK(upload(device_args, args, sizeof(args)));
    CHECK(cf_cuda_launch_device(&k, device_args, 0, 2, 64, stream));
    CHECK(stream_sync(stream));
    CHECK(download(values, x, sizeof(values)));
    for (unsigned i = 0; i < 256; i++) {
        if (values[i] != weights[i ^ 1]) {
            fprintf(stderr, "pair store mismatch at %u: %g\n", i, values[i]);
            return 1;
        }
    }
    CHECK(cf_cuda_unload(&k));
    /* Exercise every packed word, including negative zero in each lane. */
    static uint64_t expanded[65536];
    static uint32_t lanes[65536][4];
    static const float magnitudes[] = {0, 0.5f, 1, 1.5f, 2, 3, 4, 6};
    static const unsigned half[] = {0, 0x3800, 0x3c00, 0x3e00, 0x4000, 0x4200, 0x4400, 0x4600};
    CHECK(load_kernel(&k, argv[5]));
    CHECK(alloc_device(&args[0], sizeof(expanded)));
    CHECK(alloc_device(&args[1], sizeof(lanes)));
    CHECK(upload(device_args, args, sizeof(args)));
    CHECK(cf_cuda_launch_device(&k, device_args, 0, 512, 128, stream));
    CHECK(stream_sync(stream));
    CHECK(download(expanded, args[0], sizeof(expanded)));
    CHECK(download(lanes, args[1], sizeof(lanes)));
    for (unsigned i = 0; i < 65536; i++) {
        for (unsigned j = 0; j < 4; j++) {
            unsigned code = (i >> (4*j)) & 15;
            unsigned want = half[code & 7] | ((code & 8) << 12);
            float value = magnitudes[code & 7];
            if (code & 8) value = -value;
            if (((expanded[i] >> (16*j)) & 65535) != want ||
                memcmp(&lanes[i][j], &value, sizeof(value))) {
                fprintf(stderr, "E2M1 mismatch at word %04x lane %u\n", i, j);
                return 1;
            }
        }
    }
    CHECK(free_device(args[0]));
    CHECK(free_device(args[1]));
    CHECK(cf_cuda_unload(&k));
    args[0] = x;
    int dev, major, minor;
    CHECK(get_device(&dev));
    CHECK(capability(&major, &minor, dev));
    if (major < 8) puts("Skipping m16n8k16 (requires sm_80)");
    for (int kind = 2; major >= 8 && kind <= 3; kind++) {
        CHECK(load_kernel(&k, argv[kind]));
        /* Uniform fragments give the same answer in every lane: 1 + 16 * 1. */
        args[1] = args[2] = args[3] = kind == 2 ? UINT64_C(0x3c003c003c003c00)
                                                : UINT64_C(0x3f803f803f803f80);
        for (unsigned i = 0; i < 256; i++) values[i] = 1;
        CHECK(upload(x, values, sizeof(values)));
        CHECK(upload(device_args, args, sizeof(args)));
        CHECK(cf_cuda_launch_device(&k, device_args, 0, 2, 32, stream));
        CHECK(stream_sync(stream));
        CHECK(download(values, x, sizeof(values)));
        for (unsigned i = 0; i < 256; i++) {
            if (values[i] != 17) {
                fprintf(stderr, "%s mismatch at %u: %g\n", argv[kind], i, values[i]);
                return 1;
            }
        }
        CHECK(cf_cuda_unload(&k));
    }
    const char *ptx = cf_compile_ptx("long twice(long x) { return x * 2; }", NULL);
    if (!ptx) return 1;
    uint64_t first[256] = {7}, second[256] = {19};
    CfGpuCall calls[] = {{first, 256, NULL, 0}, {second, 256, NULL, 0}};
    CHECK(cf_gpu_launch_batch(ptx, calls, 2, 1, 1));
    if (first[255] != 14 || second[255] != 38) return 1;
    CHECK(stream_destroy(stream));
    CHECK(free_device(device_args));
    CHECK(free_device(x));
    CHECK(free_device(w));
    dlclose(driver);
    puts("CUDA device buffer tests passed");
    return 0;
}
