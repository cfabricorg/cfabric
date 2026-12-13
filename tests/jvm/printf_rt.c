/* printf/snprintf with the format only known at run time: the arguments are
 * packed into the vararg area and the runtime formatter parses the format.
 * Also checks printf's C return value (the number of bytes emitted) and that
 * the format argument is evaluated exactly once. */
#include <stdio.h>
#include <string.h>

static int g_pick;
static const char *pick(void) {
    g_pick++;
    switch (g_pick) {
    case 1: return "n=%d f=%.2f s=%s\n";
    case 2: return "%g|%u|%c|%.3d";
    default: return "%d-%d-%d";
    }
}

static char buf[64];

long run(void) {
    long acc = 0;
    int n = printf(pick(), 42, 2.5, "ok");
    acc = acc * 31 + n;

    n = printf(pick(), 0.0001, 3000000000u, 'Z', 7);
    acc = acc * 31 + n;
    printf("\n");

    n = snprintf(buf, 8, pick(), 1, 2, 3);
    acc = acc * 31 + n + (int)strlen(buf) + buf[0];

    n = snprintf(buf, sizeof buf, pick(), -1, -2, -3);
    acc = acc * 31 + n + (int)strlen(buf) + (buf[2] == '-');

    /* Exactly one evaluation of the format expression. */
    acc = acc * 31 + g_pick;

    /* A literal format still prints (its length is not counted: see the
     * known limitation in docs/jvm-target.md). */
    printf("%s", "literal\n");
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
int main(void) { printf("result=%ld\n", run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
