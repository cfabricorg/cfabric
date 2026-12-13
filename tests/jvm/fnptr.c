/* Function pointers: direct calls through a variable, a static table of
 * callbacks, a callback passed to a helper, and a void callback. */
#include <stdio.h>

typedef long (*binop)(long, long);

static long add(long a, long b) { return a + b; }
static long mul(long a, long b) { return a * b; }
static long sub(long a, long b) { return a - b; }

static binop g_table[3] = { add, mul, sub };

static long apply(binop f, long a, long b) { return f(a, b); }

static long g_sink;
static void bump(long v) { g_sink += v * 3; }
typedef void (*action)(long);

static long run_actions(action f, long n) {
    for (long i = 1; i <= n; i++) f(i);
    return g_sink;
}

static long pick(int which) {
    switch (which) {
    case 0: return 11;
    case 1: return 22;
    default: return 33;
    }
}
typedef long (*supplier)(int);

long run(void) {
    binop f = add;
    long acc = f(100, 23);
    acc += apply(mul, 7, 6);
    for (int i = 0; i < 3; i++) acc = acc * 2 + g_table[i](9, 4);
    supplier s = pick;
    acc += s(0) + s(1) + s(2);
    acc += apply(acc > 1000 ? sub : add, 5, 8);
    acc += run_actions(bump, 4);
    return (acc + g_sink) & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
