/* Run the pair.json example from docs/chapel.md on device zero. */
#include "cf_cuda_package.h"
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s pair.json\n", argv[0]);
        return 2;
    }
    const float a[] = {1, 0, 0, 1, 1, 1};
    const float b[] = {1, 0, 1, 0, 1, 1};
    const CfCudaBinding layers[] = {
        {.weights = {a, sizeof(a)}},
        {.weights = {b, sizeof(b)}}
    };
    char error[256];
    CfCudaPackage *package = cf_cuda_package_load(argv[1], error, sizeof(error));
    if (!package) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    uint64_t passes = cf_cuda_package_passes(package);
    CfCudaRun *run = cf_cuda_package_bind(package, 0, layers, 2, 100, error, sizeof(error));
    cf_cuda_package_free(package);
    if (!run) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }

    const float x[] = {2, 3};
    float y[2];
    int rc = cf_cuda_run(run, (CfCudaInput){x, sizeof(x)}, NULL, 0, passes ? passes : 1,
                         y, 2, error, sizeof(error));
    cf_cuda_run_free(run);
    if (rc) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    printf("%g %g\n", y[0], y[1]);
    return y[0] == 7 && y[1] == 8 ? 0 : 1;
}
