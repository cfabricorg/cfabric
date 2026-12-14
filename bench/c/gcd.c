#include <stdio.h>
static int gcd(int a, int b) { return b < 1 ? a : gcd(b, a % b); }
static int sumgcd(int i, int acc) { return i < 1 ? acc : sumgcd(i - 1, acc + gcd(i, 123456)); }
int main(void) { printf("%d\n", sumgcd(4000, 0)); return 0; }
