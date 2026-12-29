#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* The standard-library surface CFabric used to be missing: the strto* family,
 * memchr/strcspn/strspn/strpbrk/strncat, and INT64_MIN.  Without these
 * declarations any program calling them failed with "implicit declaration",
 * because CFabric refuses to invent a prototype (that is a deliberate choice:
 * an implicit int return would be silently wrong on LP64).
 *
 * Each result is printed, so a *wrong prototype* -- the one way a declaration
 * can do real harm -- shows up as a wrong number instead of a compile success.
 *
 * fputs is declared too but is not exercised here: it needs a FILE*, and the
 * wasm backend cannot represent extern objects, so it belongs to the hosted
 * surface rather than the portable one. */

int main(void) {
    /* strtoull/strtoll/strtol: bases, signs, and the end pointer. */
    {
        char *end = 0;
        unsigned long long u = strtoull("ff", &end, 16);
        int u_done = (*end == '\0');
        long long s = strtoll("-42xyz", &end, 10);
        int s_done = (*end == 'x');
        long h = strtol("0x1f", &end, 0);
        int h_done = (*end == '\0');
        long dec = strtol("123", &end, 10);
        printf("strto=%llu,%d %lld,%d %ld,%d %ld,%d\n",
               u, u_done, s, s_done, h, h_done, dec, (*end == '\0'));
    }

    /* strtod, with an exponent. */
    {
        char *end = 0;
        double dv = strtod("2.5e3", &end);
        printf("strtod=%.1f,%d\n", dv, (*end == '\0'));
    }

    /* memchr: pointer into the same object, and the not-found case. */
    {
        const char *hay = "abcde";
        const char *hit = memchr(hay, 'd', 5);
        const char *miss = memchr(hay, 'z', 5);
        printf("memchr=%d,%d\n", (int)(hit - hay), (int)(miss == 0));
    }

    /* strcspn / strspn / strpbrk */
    {
        const char *s = "abc:def";
        const char *p = strpbrk(s, ":;");
        printf("span=%d,%d,%d\n",
               (int)strcspn(s, ":"), (int)strspn("aaabbb", "a"),
               p ? (int)(p - s) : -1);
    }

    /* strncat stops at n and stays terminated. */
    {
        char buf[16] = "ab";
        strncat(buf, "cdef", 2);
        printf("ncat=%s,%d\n", buf, (int)strlen(buf));
    }

    /* INT64_MIN is the one boundary value that needs its own macro. */
    printf("i64min=%d,%d\n", (int)(INT64_MIN < 0), (int)((INT64_MIN + 1) < 0));

    /* RAND_MAX is part of the hosted stdlib.h surface. */
    printf("rand_max=%d\n", (int)(RAND_MAX >= 32767));
    return 0;
}
