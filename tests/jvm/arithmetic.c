/* Integer arithmetic, calls, recursion and returns. */
long fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
long gcd(long a, long b) { while (b) { long t = a % b; a = b; b = t; } return a; }
long mixed(int a, int b) {
    long r = 0;
    for (int i = 0; i < 10; i++) r += (a + i) * (b - i) - (i % 3);
    return r ^ (a * 1000 + b);
}
long run(void) { return (fib(20) + gcd(1071, 462) + mixed(7, 11)) & 0x7FFFFFFF; }

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
