/* qsort on arrays large enough to show the difference between insertion sort
 * (O(n^2)) and the heapsort the target now uses: ~1000 ints, 200 doubles and
 * an array of strings, plus the sorted/all-equal/empty edge cases. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}
static int cmp_str(const void *a, const void *b) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    return strcmp(x, y);
}
static int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int data[997];
static double ds[200];
static const char *ss[6] = { "pear", "apple", "fig", "banana", "kiwi", "date" };

long run(void) {
    unsigned s = 12345;
    for (int i = 0; i < 997; i++) {
        s = s * 1103515245u + 12345u;
        data[i] = (int)(s >> 16) - 16384;
    }
    qsort(data, 997, sizeof data[0], cmp_int);
    long acc = 0;
    for (int i = 0; i < 997; i++) acc = acc * 31 + data[i];

    for (int i = 0; i < 200; i++) {
        s = s * 1103515245u + 12345u;
        ds[i] = (double)(s % 1000) / 7.0 - 30.0;
    }
    qsort(ds, 200, sizeof ds[0], cmp_dbl);
    for (int i = 0; i < 200; i++) acc = acc * 31 + (long)(ds[i] * 1000);

    qsort(ss, 6, sizeof ss[0], cmp_str);
    acc = acc * 31 + ss[0][0] + ss[5][0];

    /* A sorted array, an all-equal one and an empty one. */
    qsort(data, 997, sizeof data[0], cmp_int);
    qsort(data, 0, sizeof data[0], cmp_int);
    for (int i = 0; i < 997; i++) data[i] = 7;
    qsort(data, 997, sizeof data[0], cmp_int);
    return (acc + data[0]) & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
int main(void) { printf("%ld\n", run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif
