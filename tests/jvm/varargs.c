/* Variadic definitions: the callee receives a hidden pointer to an area the
 * caller packed, and va_start returns a cursor into it.  Covers integer and
 * double arguments, the default promotions, va_copy, a nested variadic call,
 * a call through a function pointer, and a call in a loop (the area is
 * released on every return). */
#include <stdarg.h>

static long sum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    va_end(ap);
    return s;
}

static double dsum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, double);
    va_end(ap);
    return s;
}

/* The named parameter is an FP value; the varargs mix int, double and long. */
static long mixed(double base, int n, ...) {
    va_list ap;
    va_start(ap, n);
    long s = (long)base;
    for (int i = 0; i < n; i++) {
        if (i % 3 == 0)      s += va_arg(ap, int);
        else if (i % 3 == 1) s += (long)va_arg(ap, double);
        else                 s += va_arg(ap, long);
    }
    va_end(ap);
    return s;
}

/* Both cursors advance independently. */
static long copied(int n, ...) {
    va_list ap, aq;
    va_start(ap, n);
    va_copy(aq, ap);
    long s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    for (int i = 0; i < n; i++) s += va_arg(aq, int);
    va_end(aq);
    va_end(ap);
    return s;
}

static long pick(int which, ...) {
    va_list ap;
    va_start(ap, which);
    long a = va_arg(ap, int);
    long b = va_arg(ap, int);
    va_end(ap);
    return which ? b : a;
}

/* A variadic callee that calls another variadic function before reading its
 * own varargs.  The nested call must not disturb this activation's area. */
static long nested(int n, ...) {
    va_list ap;
    long head = sum(3, 100, 200, 300);
    va_start(ap, n);
    long s = head;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    va_end(ap);
    return s;
}

typedef long (*vfn)(int, ...);

static long through_pointer(vfn f, int n) {
    return f(n, 11, 22, 33);
}

long run(void) {
    long acc = sum(5, 1, 2, 3, 4, 5);
    acc += sum(0);
    acc += sum(10, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    acc += (long)dsum(4, 1.5, 2.5, 3.5, 4.5);
    acc += mixed(2.75, 6, 10, 4.5, 1000L, 20, 5.5, 2000L);
    acc += copied(4, 10, 20, 30, 40);
    acc += pick(0, 7, 9) + pick(1, 7, 9);
    acc += nested(3, 1, 2, 3);
    acc += through_pointer(sum, 3);

    /* One area per call must be released before the next iteration. */
    long loop = 0;
    for (int i = 0; i < 5000; i++) loop += sum(3, i, i + 1, i + 2);
    acc += loop & 0xFFF;
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
