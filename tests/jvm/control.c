/* Branches, unsigned wraparound and deep recursion. */
static unsigned long mix(unsigned long x) {
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDUL;
    x ^= x >> 29;
    return x;
}

long ack(int m, int n) {
    if (m == 0) return n + 1;
    if (n == 0) return ack(m - 1, 1);
    return ack(m - 1, ack(m, n - 1));
}

long run(void) {
    unsigned long h = 0;
    for (unsigned long i = 0; i < 5000; i++) h = mix(h ^ i);
    long a = ack(2, 3);
    return (long)((h + (unsigned long)a) & 0x7FFFFFFF);
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
