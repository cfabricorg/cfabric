/* Generic CPU probe: argv[1]=source, argv[2]=function, argv[3..6]=int64 args. */
#include "cfabric.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    static char src[1 << 20];
    FILE *fp;
    size_t n;
    long long a[4] = {0, 0, 0, 0};
    if (argc < 3 || !(fp = fopen(argv[1], "r"))) return 2;
    n = fread(src, 1, sizeof(src) - 1, fp);
    fclose(fp);
    src[n] = '\0';
    for (int i = 3; i < argc && i <= 6; i++) a[i - 3] = strtoll(argv[i], NULL, 0);
    if (cf_compile(src) != 0) { printf("ERR %s\n", cf_last_error()); return 1; }
    void *fn = cf_get_fn(argv[2]);
    if (!fn) { printf("NOFN\n"); return 1; }
    long long r = ((long long (*)(long long, long long, long long, long long))fn)(a[0], a[1], a[2], a[3]);
    printf("%lld\n", r);
    return 0;
}
