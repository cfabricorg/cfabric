/* Inspect a package or run two requests from stdin with the public C API. */
#include "cf_cuda_package.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static CfCudaInput read_array(size_t bytes) {
    void *data = malloc(bytes);
    if (!data || fread(data, 1, bytes, stdin) != bytes) {
        fprintf(stderr, "missing %zu-byte array\n", bytes);
        exit(2);
    }
    return (CfCudaInput){data, bytes};
}

static size_t width(CfCudaFormat fmt) {
    return fmt == CF_CUDA_FP32 ? sizeof(float) : sizeof(uint16_t);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char err[256] = "";
    CfCudaPackage *p = cf_cuda_package_load(argv[1], err, sizeof(err));
    if (!p) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    size_t n = cf_cuda_package_count(p);
    if (argc == 2) {
        printf("%zu %" PRIu64 " %" PRIu64 "\n", n, cf_cuda_package_passes(p), cf_cuda_package_min_uses(p));
        for (size_t i = 0; i < n; i++) {
            const CfCudaPlan *m = cf_cuda_package_plan(p, i);
            printf("%u %u %u %s %u %s%s\n", m->rows, m->cols, m->batch,
                   m->batched ? (m->separate ? "separate" : "fused") : (m->warp ? "warp" : "thread"),
                   m->threads, m->packed ? "packed" : "row_major",
                   m->unrolled ? " unrolled" : m->fixed_cols ? " fixed" : "");
        }
        cf_cuda_package_free(p);
        return 0;
    }
    bool calibrate = (size_t)argc == 5 + n && !strcmp(argv[argc-1], "--calibrate");
    if (!calibrate && (size_t)argc != 4 + n) return 2;
    uint64_t uses = strtoull(argv[2], NULL, 10), passes = strtoull(argv[3], NULL, 10);
    CfCudaBinding *layers = calloc(n, sizeof(*layers));
    CfCudaInput *skips = calloc(n, sizeof(*skips));
    if (!layers || !skips) return 2;
    const CfCudaPlan *first = cf_cuda_package_plan(p, 0), *last = cf_cuda_package_plan(p, n-1);
    size_t input_bytes = width(first->features) * first->cols * first->batch;
    size_t outputs = (size_t)last->batch * last->rows, nskip = 0;
    for (size_t i = 0; i < n; i++) {
        const CfCudaPlan *m = cf_cuda_package_plan(p, i);
        layers[i].weights = read_array(width(m->weights) * m->rows * m->cols);
        if (m->bias) layers[i].bias = read_array(sizeof(float) * m->rows);
        layers[i].skip_from = atoi(argv[4+i]);
        if (m->residual && layers[i].skip_from == CF_CUDA_SKIP_EXTERNAL)
            skips[nskip++].bytes = sizeof(float) * m->batch * m->rows;
    }
    CfCudaRun *run = cf_cuda_package_bind(p, 0, layers, n, uses, err, sizeof(err));
    cf_cuda_package_free(p);
    for (size_t i = 0; i < n; i++) {
        free((void *)layers[i].weights.data);
        free((void *)layers[i].bias.data);
    }
    free(layers);
    float *out = malloc(outputs * sizeof(float));
    if (!out) return 2;
    int rc = 1;
    if (!run) goto done;
    for (int i = 0; i < 2; i++) {
        CfCudaInput x = read_array(input_bytes);
        for (size_t k = 0; k < nskip; k++) skips[k] = read_array(skips[k].bytes);
        if (!i && calibrate) {
            CfCudaGraphTimings t;
            bool original = cf_cuda_run_graph(run);
            if (!cf_cuda_run_calibrate(run, x, skips, nskip, 0, uses, &t, err, sizeof(err)) ||
                cf_cuda_run_graph(run) != original) return 2;
            if (cf_cuda_run_calibrate(run, x, skips, nskip, passes, uses, &t, err, sizeof(err))) {
                free((void *)x.data);
                for (size_t k = 0; k < nskip; k++) free((void *)skips[k].data);
                goto done;
            }
            if (cf_cuda_run_graph(run) != (t.min_uses && uses >= t.min_uses)) return 2;
            fprintf(stderr, "threshold=%" PRIu64 " ", t.min_uses);
            if (!cf_cuda_run(run, x, skips, nskip, passes + 1, out, outputs, err, sizeof(err))) return 2;
        }
        if (!i) fprintf(stderr, "%s\n", cf_cuda_run_graph(run) ? "graph" : "direct");
        if (!cf_cuda_run(run, x, skips, nskip, passes, out, outputs-1, err, sizeof(err))) return 2;
        int failed = cf_cuda_run(run, x, skips, nskip, passes, out, outputs, err, sizeof(err));
        free((void *)x.data);
        for (size_t k = 0; k < nskip; k++) free((void *)skips[k].data);
        if (failed || fwrite(out, sizeof(float), outputs, stdout) != outputs) goto done;
    }
    rc = 0;
done:
    if (rc) fprintf(stderr, "%s\n", err);
    cf_cuda_run_free(run);
    free(out);
    free(skips);
    return rc;
}
