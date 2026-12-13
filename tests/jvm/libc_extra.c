/* The remaining libc surface on the JVM target: the strto* family, memchr,
 * strcspn/strspn/strpbrk, strncat and snprintf with a literal format. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Static buffers keep run() free of address-taken locals, so the test can
 * also exercise the method splitter. */
static char abuf[32];
static char line[64];
static char small[8];
static char one[4];
static char zero[4];
static char *end;

long run(void) {
    long acc = 0;

    acc += strtoull("ff", &end, 16) + (*end == 0);
    acc += (long)strtoll("-42xyz", &end, 10) + (*end == 'x');
    acc += strtol("0x1f", &end, 0) + (*end == 0);
    acc += strtol("777", &end, 8) + strtol("zz", 0, 36);

    double d = strtod("2.5e3", &end);
    acc += (long)d + (*end == 0) + (long)(strtod(".5", 0) * 100);
    acc += (long)(strtod("-1.25", 0) * 100);

    const char *hay = "abcde";
    acc += (long)((const char *)memchr(hay, 'd', 5) - hay);
    acc += memchr(hay, 'z', 5) == 0;
    acc += (long)strcspn("abc:def", ":;");
    acc += (long)strspn("aaabbb", "a");
    acc += (long)(strpbrk("abc:def", ":;") - "abc:def");

    abuf[0] = 'a'; abuf[1] = 'b'; abuf[2] = 0;
    strncat(abuf, "cdef", 2);
    acc += (long)strlen(abuf);
    strcat(abuf, "!");
    acc += (long)strlen(abuf);

    int n = snprintf(line, sizeof line, "n=%d total=%lld pi=%.3f", 64, 85344LL, 3.14159);
    acc += n + (long)strlen(line);
    int m = snprintf(small, 8, "%s-%d", "abcdef", 12345);
    acc += m + (long)strlen(small) + m;
    acc += snprintf(one, 1, "xyz");
    acc += snprintf(zero, 0, "%d", 99);

    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
