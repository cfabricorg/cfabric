#include <stdio.h>
static int sumsq(int n) { return n < 1 ? 0 : n * n + sumsq(n - 1); }
int main(void) { printf("%d\n", sumsq(1000)); return 0; }
