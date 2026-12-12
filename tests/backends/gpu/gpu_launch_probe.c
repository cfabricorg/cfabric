/* Probe for tests/backends/gpu/test_gpu_targets.py: the launcher must fail cleanly when no
 * CUDA/HIP driver library is installed, instead of crashing. */
#include "cfabric.h"
#include <stdio.h>

int main(void) {
    uint64_t args[256] = {0};
    unsigned char globals[64] = {0};
    int rc = cf_gpu_launch("// empty kernel\n", args, 256, globals, sizeof(globals), 1, 1);
    printf("cf_gpu_launch rc=%d err=%s\n", rc, cf_last_error());
    return 0;
}
