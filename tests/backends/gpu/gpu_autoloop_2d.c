/* Probe: launch a flattened 2D auto-loop kernel, print img[31]. */
#include "cfabric.h"
#include "cf_gpu_probe.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    static char src[1 << 20];
    FILE *fp;
    size_t n;
    unsigned char globals[256] = {0};
    uint64_t args[256] = {0};
    if (argc != 2 || !(fp = fopen(argv[1], "r"))) return 2;
    n = fread(src, 1, sizeof(src) - 1, fp);
    fclose(fp);
    src[n] = '\0';
    int rc = gpu_probe_launch(src, args, 256, globals, sizeof(globals), 1, 32);
    printf("rc=%d value=%d\n", rc, ((int *)globals)[31]);
    return rc;
}
