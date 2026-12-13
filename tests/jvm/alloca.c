/* alloca: dynamic arrays, a formatted tag, alignment, a loop and recursion.
 * The JVM target bumps the same arena the stack frame uses and rolls it back
 * on every return. */
#include <stdio.h>
#include <string.h>
#include <alloca.h>

static long sum_squares(int n) {
    long *p = (long *)alloca((unsigned)n * sizeof(long));
    for (int i = 0; i < n; i++) p[i] = (long)i * i;
    long s = 0;
    for (int i = 0; i < n; i++) s += p[i];
    return s;
}

static long rec(int n) {
    char *b = (char *)alloca(32);
    b[0] = (char)n;
    b[31] = (char)(n * 3);
    if (n <= 1) return b[0] + b[31];
    return rec(n - 1) + b[0] + b[31];
}

long run(void) {
    long acc = sum_squares(10);

    char *tag = (char *)alloca(64);
    snprintf(tag, 64, "sum=%ld", acc);
    acc += (long)strlen(tag) + tag[0];

    for (int k = 1; k <= 5; k++) {
        char *t = (char *)alloca((unsigned)k * 16);
        memset(t, 'a' + k, (unsigned)k * 16);
        acc += t[0] + t[k * 16 - 1];
    }

    /* alloca returns a suitably aligned pointer for any C type. */
    acc += (long)((unsigned long)alloca(1) & 15u);

    acc += rec(6);
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
