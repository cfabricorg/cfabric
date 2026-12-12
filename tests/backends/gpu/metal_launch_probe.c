/* Probe for tests/backends/gpu/test_gpu_targets.py: load a generated MSL file, launch the
 * cf_k_0 kernel with args {3,4} and print rc, args[255] and the diagnostic. */
#include "cfabric.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    static char src[1 << 20];
    FILE *fp;
    size_t n;
    uint64_t args[256] = {0};

    if (argc != 2 || !(fp = fopen(argv[1], "r"))) return 2;
    n = fread(src, 1, sizeof(src) - 1, fp);
    fclose(fp);
    src[n] = '\0';
    args[0] = 3;
    args[1] = 4;
    int rc = cf_metal_launch(src, args, 256, NULL, 0, 1, 1);
    printf("%d %llu %s\n", rc, (unsigned long long)args[255], cf_last_error());
    return 0;
}
