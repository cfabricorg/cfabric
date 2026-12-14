/* The strto* family: saturation at the type limits, unsigned parsing and
 * wrapping, and strtod/strtof's inf/nan/hex spellings plus their endp. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long digest(const char *s) {
    unsigned long h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h & 0x7FFFFFFF;
}

static unsigned long dbits(double d) {
    unsigned long bits;
    memcpy(&bits, &d, sizeof bits);
    /* NaN sign and payload may differ across libcs. */
    if ((bits & 0x7fffffffffffffffUL) > 0x7ff0000000000000UL)
        return 0x7ff8000000000000UL;
    return bits;
}

static char line[128];

static void probe(const char *s, int base) {
    char *e = 0;
    long a = strtol(s, &e, base); int ao = (int)(e - s);
    unsigned long b = strtoul(s, &e, base); int bo = (int)(e - s);
    long long c = strtoll(s, &e, base); int co = (int)(e - s);
    unsigned long long d = strtoull(s, &e, base); int dof = (int)(e - s);
    snprintf(line, sizeof line, "%s|%d|%ld,%d|%lu,%d|%lld,%d|%llu,%d",
             s, base, a, ao, b, bo, c, co, d, dof);
}

long run(void) {
    unsigned long acc = 0;
    probe("123", 10);          acc = acc * 31 + digest(line);
    probe("  -42xyz", 10);     acc = acc * 31 + digest(line);
    probe("0x1f", 0);          acc = acc * 31 + digest(line);
    probe("9223372036854775807", 10); acc = acc * 31 + digest(line);
    probe("9223372036854775808", 10); acc = acc * 31 + digest(line);
    probe("-9223372036854775808", 10); acc = acc * 31 + digest(line);
    probe("-9223372036854775809", 10); acc = acc * 31 + digest(line);
    probe("18446744073709551615", 10); acc = acc * 31 + digest(line);
    probe("18446744073709551616", 10); acc = acc * 31 + digest(line);
    probe("-1", 10);           acc = acc * 31 + digest(line);
    probe("zz", 36);           acc = acc * 31 + digest(line);

    const char *nums[] = { "1.5", "-2.25e2", "0x1.8p3", "-0x10", "inf",
                           "-infinity", "INF", "nan", "-NAN(x)", "0x",
                           "  +.5", "xyz", "1e", "1.5e+" };
    for (int i = 0; i < 14; i++) {
        char *e = 0;
        double d = strtod(nums[i], &e);
        int off = (int)(e - nums[i]);
        float f = strtof(nums[i], &e);
        int foff = (int)(e - nums[i]);
        snprintf(line, sizeof line, "%s|%lx,%d|%lx,%d", nums[i],
                 dbits(d), off, dbits(f), foff);
        acc = acc * 31 + digest(line);
    }
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
int main(void) { printf("%ld\n", run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
