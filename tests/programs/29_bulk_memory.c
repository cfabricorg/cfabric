/* Bulk memory lowering: local aggregate zero-fill and struct copies above the
 * 64-byte threshold become single OP_MEM_BLOCK nodes (one per block) instead
 * of per-element load/store pairs. Cross-checked against clang. */
#include <stdio.h>
#include <string.h>

struct Big { int a[37]; double d; char tail[23]; };
struct Pair { struct Big b[4]; };

static int zero_sums(void) {
    int total = 0;
    { char b[65]  = {0}; for (int i = 0; i < 65; i++)  total += b[i]; }
    { char b[200] = {0}; for (int i = 0; i < 200; i++) total += b[i]; }
    { int  a[64]  = {0}; for (int i = 0; i < 64; i++)  total += a[i]; }
    { int  a[100] = {0}; for (int i = 0; i < 100; i++) total += a[i]; }
    { double d[9] = {0}; for (int i = 0; i < 9; i++)   total += (int)d[i]; }
    { char b[1001] = {0}; for (int i = 0; i < 1001; i++) total += b[i]; }
    return total;
}

static int partial_then_read(void) {
    int a[1000] = {1};
    a[999] = 7;
    return a[0] + a[1] + a[999];
}

static int copy_sizes(void) {
    int total = 0;
    { struct Big x, y; memset(&x, 0, sizeof x); x.a[0] = 3; x.d = 2.5; x.tail[5] = 9;
      /* sizeof is target-dependent (LP64 host vs ILP32 target), so add a
       * neutral yes/no that the two objects agree in size, not the size. */
      y = x; total += y.a[0] + (int)y.d + y.tail[5] + (sizeof y == sizeof x ? 1 : 0); }
    { struct Pair p, q; memset(&p, 0, sizeof p); p.b[2].a[10] = 40;
      q = p; total += q.b[2].a[10]; }
    { char s[300]; memset(s, 5, sizeof s); char t[300]; memcpy(t, s, sizeof t);
      total += t[0] + t[299]; }
    return total;
}

static int self_assign(void) {
    struct Big x; memset(&x, 0, sizeof x); x.a[3] = 11;
    x = x;
    return x.a[3];
}

static int tail_shapes(void) {
    int total = 0;
    { char b[17]  = {0}; total += b[16] + (int)sizeof b; }
    { char b[15]  = {0}; total += b[14]; }
    { char b[13]  = {0}; total += b[12]; }
    { char b[7]   = {0}; total += b[6]; }
    { struct { int a[10]; } s = {{1,2}}, t; t = s; total += t.a[0] + t.a[1] + t.a[9]; }
    return total;
}

int main(void) {
    printf("zero_sums=%d\n", zero_sums());
    printf("partial=%d\n", partial_then_read());
    printf("copy_sizes=%d\n", copy_sizes());
    printf("self_assign=%d\n", self_assign());
    printf("tail_shapes=%d\n", tail_shapes());
    /* one large zeroed local: exercises the block form end to end
     * (8000 ints: the biggest frame wasm's runtime handled before this
     * change -- the wasm frame cliff above that is pre-existing) */
    static const int n = 8000;
    int sum = 0;
    {
        int big[8000] = {0};
        big[7999] = n;
        for (int i = 0; i < 8000; i += 7999) sum += big[i] / n;
    }
    printf("large=%d\n", sum);
    return 0;
}
