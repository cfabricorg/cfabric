#include <stdio.h>
static int isprime(int n, int d) {
    if (n < 2) return 0;
    if (n < d * d) return 1;
    if (n % d < 1) return 0;
    return isprime(n, d + 1);
}
static int nextprime(int n) { return isprime(n, 2) ? n : nextprime(n + 1); }
static int sumprimes(int count, int cand, int acc) {
    if (count < 1) return acc;
    int p = nextprime(cand);
    return sumprimes(count - 1, p + 1, acc + p);
}
int main(void) { printf("%d\n", sumprimes(100, 2, 0)); return 0; }
