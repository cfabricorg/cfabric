/* Native half of chapel_cuda_resident.py --native. The Python benchmark
 * sends the same row-major matrices, biases, inputs and reference results
 * to this process. No process startup, transfers or checks enter the timer. */
#include "cf_cuda_package.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *read_array(size_t bytes) {
    void *data = malloc(bytes);
    if (!data || fread(data, 1, bytes, stdin) != bytes) {
        fprintf(stderr, "cannot read %zu bytes of benchmark data\n", bytes);
        exit(1);
    }
    return data;
}

static void samples(const char *name, const uint64_t *ns) {
    printf("\"%s\":[", name);
    for (int i = 0; i < CF_CUDA_GRAPH_TRIALS; i++) printf("%s%" PRIu64, i ? "," : "", ns[i]);
    printf("],");
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s PACKAGE USES < benchmark-data\n", argv[0]);
        return 2;
    }
    char err[256] = "";
    char *end;
    errno = 0;
    uint64_t uses = strtoull(argv[2], &end, 10);
    if (errno || *end || !uses || argv[2][0] == '-') {
        fprintf(stderr, "expected a positive call count\n");
        return 2;
    }
    CfCudaPackage *p = cf_cuda_package_load(argv[1], err, sizeof(err));
    if (!p) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    uint64_t passes = cf_cuda_package_passes(p);
    const CfCudaPlan *up = cf_cuda_package_plan(p, 0), *down = cf_cuda_package_plan(p, 1);
    if (cf_cuda_package_count(p) != 2 || !passes || !up->batched || !down->batched ||
        !up->bias || !down->bias || up->residual || !down->residual ||
        up->cols != down->rows || up->rows != down->cols || up->batch != down->batch) {
        fprintf(stderr, "expected a profiled two-layer chain with an input residual\n");
        cf_cuda_package_free(p);
        return 1;
    }
    size_t bytes = sizeof(float) * up->cols * up->batch;
    CfCudaBinding layers[2] = {0};
    for (int i = 0; i < 2; i++) {
        const CfCudaPlan *m = cf_cuda_package_plan(p, i);
        size_t weights = sizeof(uint16_t) * m->rows * m->cols, bias = sizeof(float) * m->rows;
        layers[i].weights = (CfCudaInput){read_array(weights), weights};
        layers[i].bias = (CfCudaInput){read_array(bias), bias};
        layers[i].skip_from = CF_CUDA_SKIP_INPUT;
    }
    /* Bind direct even when the original Python profile favors replay. */
    CfCudaRun *run = cf_cuda_package_bind(p, 0, layers, 2, 0, err, sizeof(err));
    cf_cuda_package_free(p);
    for (int i = 0; i < 2; i++) {
        free((void *)layers[i].weights.data);
        free((void *)layers[i].bias.data);
    }
    int rc = 1;
    float *out = malloc(bytes);
    CfCudaGraphTimings t;
    if (!run || !out) goto done;
    for (int i = 0; i < 2; i++) {
        CfCudaInput x = {read_array(bytes), bytes};
        void *expected = read_array(bytes);
        int failed = !i && cf_cuda_run_calibrate(run, x, NULL, 0, passes, uses, &t, err, sizeof(err));
        if (!failed)
            failed = cf_cuda_run(run, x, NULL, 0, passes, out, bytes / sizeof(float), err, sizeof(err));
        if (!failed && memcmp(expected, out, bytes)) {
            snprintf(err, sizeof(err), "native output mismatch on input %d", i);
            failed = 1;
        }
        free((void *)x.data);
        free(expected);
        if (failed) goto done;
    }
    printf("{");
    samples("direct", t.direct);
    samples("graph", t.graph);
    samples("capture", t.capture);
    samples("first", t.first);
    printf("\"min_uses\":%" PRIu64 ",\"replay\":%s}\n", t.min_uses, cf_cuda_run_graph(run) ? "true" : "false");
    rc = 0;
done:
    if (rc) fprintf(stderr, "%s\n", *err ? err : "cannot allocate benchmark output");
    cf_cuda_run_free(run);
    free(out);
    return rc;
}
