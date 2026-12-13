/* binary64 arithmetic, comparisons and conversions. */
double poly(double x) { return ((3.5 * x - 2.25) * x + 7.0) * x - 1.5; }

long run(void) {
    double acc = 0.0;
    for (int i = 1; i <= 20000; i++) {
        double x = (double)i / 20000.0;
        acc += poly(x) * (i & 1 ? 1.0 : -0.5);
    }
    int k = (int)(acc * 1000.0);
    float f = (float)acc;
    double back = (double)f;
    return ((long)k + (long)(back * 10.0)) & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
