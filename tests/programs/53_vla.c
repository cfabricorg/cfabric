/* C99 variable-length arrays: the bound is evaluated where the object is
 * declared and the storage comes from the dynamic stack. */
#include <stdio.h>
#include <string.h>

struct pair { int lo, hi; };

static int triangular(int n) {
    int a[n];
    for (int i = 0; i < n; i++) a[i] = i;
    int total = 0;
    for (int i = 0; i < n; i++) total += a[i];
    return total;
}

static int scaled(int n, int scale) {
    /* The bound is an arbitrary expression, not just a parameter. */
    long cells[n * 2 + 1];
    for (int i = 0; i < n * 2 + 1; i++) cells[i] = (long)i * scale;
    return (int)(cells[n * 2] / scale);
}

static int structs(int n) {
    struct pair pts[n];
    for (int i = 0; i < n; i++) {
        pts[i].lo = i;
        pts[i].hi = i * i;
    }
    struct pair *third = &pts[3];
    int total = 0;
    for (int i = 0; i < n; i++) total += pts[i].lo + pts[i].hi;
    return total + third->lo + third->hi;
}

int main(void) {
    printf("%d\n", triangular(9));
    printf("%d\n", scaled(4, 3));
    printf("%d\n", structs(6));

    int n = 11;
    char text[n];
    snprintf(text, (size_t)n, "len=%d", n);
    printf("%s %d\n", text, (int)strlen(text));

    /* A bound that changes per iteration re-declares the object each time. */
    int hits = 0;
    for (int round = 1; round <= 3; round++) {
        int marks[round * 4];
        for (int i = 0; i < round * 4; i++) marks[i] = i + round;
        hits += marks[round * 4 - 1];
    }
    printf("%d\n", hits);
    return 0;
}
