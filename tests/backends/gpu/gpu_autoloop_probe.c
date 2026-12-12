/* Probe for --gpu-auto-loop: launch generated MSL and print args[255]. */
#include "cfabric.h"
#include "cf_gpu_probe.h"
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
    int rc = gpu_probe_launch(src, args, 256, NULL, 0, 1, 8);
    printf("%d %llu %s\n", rc, (unsigned long long)args[255], cf_last_error());
    return 0;
}
