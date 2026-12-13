/* 64-bit array subscripts.  On a 32-bit target a `long long` index is
 * lowered as the address of a word pair, so the subscript must use the
 * value's low word - using the handle as the index adds &pair * scale and
 * walks off the array.  Runtime indices only, so nothing is folded away. */
#include <stdio.h>

static volatile long long s_i64;
static volatile unsigned long long s_u64;

static int g_tab[8];

struct rec { int n; int vals[6]; };

int main(void) {
    s_i64 = 3;
    s_u64 = 2;
    for (int i = 0; i < 8; i++) g_tab[i] = (i + 1) * 10;

    /* A bytecode-style dispatch: `vars[code[pc++]]` with 64-bit elements. */
    long long code[8];
    code[0] = 5; code[1] = 1; code[2] = 7; code[3] = 2;
    long long vars[8];
    for (int i = 0; i < 8; i++) vars[i] = 0;
    int pc = 0;
    vars[code[pc++]] = 111;
    vars[code[pc++]] = 222;
    vars[code[pc++]] = 333;
    printf("%lld %lld %lld %lld %lld\n", vars[5], vars[1], vars[7], vars[2], vars[4]);

    /* Negative 64-bit index through a pointer into the middle of an array. */
    int *mid = &g_tab[4];
    long long off = -2;
    printf("%d %d %d\n", mid[off], mid[off + 1], *(mid + off + 3));

    /* Unsigned 64-bit index, and one derived from arithmetic. */
    unsigned long long u = s_u64;
    printf("%d %d %d\n", g_tab[u], g_tab[u + 3], g_tab[u * 2 - 1]);

    /* A member array of a local struct, indexed by a runtime 64-bit value. */
    struct rec r;
    r.n = 4;
    for (int i = 0; i < 6; i++) r.vals[i] = 100 + i;
    long long k = s_i64;
    printf("%d %d %d\n", r.n, r.vals[k], r.vals[k + 2]);

    /* Signed 64-bit index into a global through a computed base. */
    long long base = 6;
    printf("%d %d\n", g_tab[base], g_tab[base - 5]);
    return 0;
}
