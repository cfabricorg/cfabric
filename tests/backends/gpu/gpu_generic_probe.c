/* Generic kernel probe: argv[1]=MSL, argv[2..5]=int64 args, prints args[255]. */
#include "cfabric.h"
#include "cf_gpu_probe.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    static char src[1 << 20];
    FILE *fp;
    size_t n;
    uint64_t args[256] = {0};
    if (argc < 2 || !(fp = fopen(argv[1], "r"))) return 2;
    n = fread(src, 1, sizeof(src) - 1, fp);
    fclose(fp);
    src[n] = '\0';
    for (int i = 2; i < argc && i <= 5; i++)
        args[i - 2] = (uint64_t)strtoll(argv[i], NULL, 0);
    int rc = gpu_probe_launch(src, args, 256, NULL, 0, 1, 1);
    printf("%d %lld %s\n", rc, (long long)args[255], cf_last_error());
    return rc;
}
