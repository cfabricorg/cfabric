/* vsnprintf with a format string that is only known at run time: the shim
 * parses it at runtime and consumes the va_list cursor.  Integer bases,
 * strings, chars, flags/width/precision, 64-bit values and truncation. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>

static char g_buf[160];

static int vfmt(unsigned long size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_buf, size, fmt, ap);
    va_end(ap);
    return n;
}

static long digest(const char *s) {
    unsigned long h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h & 0x7FFFFFFF;
}

long run(void) {
    unsigned long acc = 0;
    int n;
    n = vfmt(sizeof g_buf, "d=%d i=%i u=%u x=%x X=%X o=%o c=%c s=%s",
             -42, 7, 3000000000u, 255u, 255u, 8u, 'Q', "ok");
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(sizeof g_buf, "w=%5d l=%-5d z=%05d p=%03d", 42, 42, 42, 7);
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(sizeof g_buf, "f=%.3f F=%.1f e=%e", 2.5, -0.25, 1234.5);
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(sizeof g_buf, "ld=%ld lu=%lu lx=%lx", -1234567890123L,
             (unsigned long)18446744073709551615UL, 0xABCDEF0123UL);
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(sizeof g_buf, "lit %% only");
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(8, "n=%d long", 12345);            /* truncates, returns full length */
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(0, "%d", 99);                      /* size 0 writes nothing */
    acc = acc * 31 + n;

    /* C's %g trims trailing zeros (Java keeps them); '#' keeps them. */
    n = vfmt(sizeof g_buf, "g=%g %.3g %#g %.0g %G", 0.0001, 1234.5, 2.5, 2.5, 1e20);
    acc = acc * 31 + n + digest(g_buf);

    /* Integer precision: zeros before the digits, width after the sign. */
    n = vfmt(sizeof g_buf, "p=%.3d w=%6.3d s=%+6.3d x=%08.3x o=%#.3o z=%.0d",
             42, 42, 42, 42, 8, 0);
    acc = acc * 31 + n + digest(g_buf);

    /* %u with width, and the largest unsigned value. */
    n = vfmt(sizeof g_buf, "u=%u w=%8u m=%lu", 42u, 42u, 18446744073709551615UL);
    acc = acc * 31 + n + digest(g_buf);

    /* Negative zero keeps its sign; inf/nan use the C spellings. */
    n = vfmt(sizeof g_buf, "z=%f p=%.1f", -0.0, -0.0);
    acc = acc * 31 + n + digest(g_buf);

    n = vfmt(sizeof g_buf, "i=%f N=%f e=%e g=%g",
             INFINITY, (double)NAN, -INFINITY, INFINITY);
    acc = acc * 31 + n + digest(g_buf);

    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
