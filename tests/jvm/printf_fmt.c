/* printf with a literal format: the same C formatting rules as vsnprintf,
 * for integer precision, %u width, %g trailing zeros and -0.0. */
#include <stdio.h>

static long digest(const char *s) {
    long h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h & 0x7FFFFFFF;
}

static char buf[256];

long run(void) {
    long acc = 0;
    int n;

    snprintf(buf, sizeof buf, "[%.3d|%6.3d|%+6.3d|%#.3o|%.0d|%08.3x]",
             42, 42, 42, 8, 0, 42);
    acc = acc * 31 + digest(buf) + (buf[1] == '0');

    snprintf(buf, sizeof buf, "[%u|%8u|%lu|%x|%#x|%X|%#X]",
             3000000000u, 3000000000u, 18446744073709551615UL,
             255u, 255u, 255u, 255u);
    acc = acc * 31 + digest(buf);

    snprintf(buf, sizeof buf, "[%g|%g|%g|%g|%#g|%.3g|%.0g]",
             100000.0, 0.0001, 1234.5, 0.0, 2.5, 1234.5, 2.5);
    acc = acc * 31 + digest(buf);

    snprintf(buf, sizeof buf, "[%f|%.1f|%e|%g]", -0.0, -0.0, -0.0, -0.0);
    acc = acc * 31 + digest(buf);

    /* Literal formats go through the same C parser as vsnprintf. */
    n = snprintf(buf, sizeof buf, "[%g|%g|%.3d|%u|%#x|%.0g]",
                 2.5, 1e20, 42, 3000000000u, 255u, 2.5);
    acc = acc * 31 + n + digest(buf);

    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
int main(void) { printf("%ld\n", run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
