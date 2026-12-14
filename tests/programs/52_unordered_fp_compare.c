#include <math.h>
#include <stdio.h>

static volatile double value = NAN;

int main(void) {
    double x = value;
    printf("%d %d %d %d %d %d\n",
           x == 0, x != 0, x < 0, x <= 0, x > 0, x >= 0);
    if (x != x) puts("unordered");
    if (!(x < 0)) puts("not less");
    return 0;
}
