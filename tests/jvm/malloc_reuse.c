/* malloc/free with a real free list: 20k allocation cycles, block reuse,
 * coalescing into one large block after freeing everything, and calloc. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char pat(int k) { return (unsigned char)(k * 37 + 11); }

long run(void) {
    long acc = 0;

    /* Must not exhaust the 8 MiB region: every block is freed again. */
    for (int i = 0; i < 20000; i++) {
        unsigned char *p = (unsigned char *)malloc(512);
        if (!p) return -1;
        memset(p, pat(i), 512);
        acc += p[0] + p[511];
        free(p);
    }

    /* Freeing half the blocks and reallocating reuses them, and the blocks
     * that stay live keep their contents. */
    unsigned char *blk[100];
    for (int i = 0; i < 100; i++) {
        blk[i] = (unsigned char *)malloc(1024);
        memset(blk[i], i, 1024);
    }
    for (int i = 0; i < 100; i += 2) free(blk[i]);
    for (int i = 0; i < 50; i++) {
        unsigned char *q = (unsigned char *)malloc(1024);
        if (!q) return -5;
        memset(q, pat(i), 1024);
        acc += q[0] + q[1023];
        free(q);
    }
    for (int i = 1; i < 100; i += 2) {
        if (blk[i][0] != (unsigned char)i || blk[i][1023] != (unsigned char)i) return -2;
        acc += blk[i][0];
    }
    for (int i = 1; i < 100; i += 2) free(blk[i]);

    /* After everything is freed the coalesced span backs one large block. */
    unsigned char *big = (unsigned char *)malloc(100 * 1024);
    if (!big) return -3;
    big[0] = 1; big[100 * 1024 - 1] = 2;
    acc += big[0] + big[100 * 1024 - 1];
    free(big);

    long *z = (long *)calloc(128, sizeof(long));
    if (!z) return -4;
    for (int i = 0; i < 128; i++) acc += z[i];
    free(z);
    free((void *)0);

    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
int main(void) { printf("%ld\n", run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
