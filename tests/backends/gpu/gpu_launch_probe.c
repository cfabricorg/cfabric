/* Probe for tests/backends/gpu/test_gpu_targets.py: the launcher must fail cleanly when no
 * CUDA/HIP driver library is installed, instead of crashing. */
#include "cfabric.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    CfCudaKernel kernel = {0};
    if (cf_cuda_load(&kernel, NULL) != -1 ||
        cf_cuda_launch_device(&kernel, 1, 0, 1, 32, NULL) != -1 ||
        cf_cuda_unload(&kernel) != 0) return 1;
    uint64_t args[256] = {0};
    unsigned char globals[64] = {0};
    int rc = cf_gpu_launch("// empty kernel\n", args, 256, globals, sizeof(globals), 1, 1);
    printf("cf_gpu_launch rc=%d err=%s\n", rc, cf_last_error());
    cf_gpu_set_kernel_filter("square");
    const char *ptx = cf_compile_fab_ptx("square(x: int) -> int = x * x\n", NULL);
    if (!ptx || !strstr(ptx, "mul.lo.u64")) return 2;
    if (cf_compile_ptx("int other(void){return 1;}", NULL)) return 3;
    cf_gpu_set_kernel_filter(NULL);
    ptx = cf_compile_ptx("#include \"cf_cuda.h\"\n"
                         "float f(float x){return cf_cuda_warp_sum(x);}", "include");
    if (!ptx || !strstr(ptx, "shfl.sync.bfly")) return 4;
    if (cf_compile("int native(void){return 42;}") || !cf_get_fn("native")) return 5;
    return 0;
}
