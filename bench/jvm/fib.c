/* JVM benchmark corpus — recursive Fibonacci.
 *
 * `CF_NATIVE_MAIN` builds a native driver that prints the 64-bit result; the
 * JVM target builds the same function and uses its own `main` wrapper. */
#ifdef CF_NATIVE_MAIN
#include "native_timer.h"
#endif

long fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

long bench(long n) { return fib((int)n); }

#ifdef CF_NATIVE_MAIN
CF_TIMED_MAIN(bench((long)(32 + (argc - 1) + cf_zero)), 3, 9)
#else
int main(void) { return (int)bench(32); }
#endif
