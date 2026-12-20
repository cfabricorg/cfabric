#include <stdio.h>

int buf[1048576];

long update(int *a, int *b, int n) {
    long sum = 0;
    for (int i = 0; i < n; i++) {
        int v = b[i] + 1;
        a[i] = v;
        sum += v;
    }
    return sum;
}

void reverse(int *a, int *b, int n) {
    for (int i = 0; i < n; i++) {
        int v = b[0 - i];
        a[i] = v + 1;
    }
}

void combine(int *a, int *b, int *c, int n) {
    for (int i = 0; i < n; i++) {
        int v = (b[i] ^ c[i]) + 1;
        a[i] = v;
    }
}

void slice(int *a, int *b, int start, int end) {
    for (int i = start; i <= end; i += 2) {
        int v = b[i];
        a[i] = v;
    }
}

int main(void) {
    int n = 524288;
    printf("%ld ", update(buf + 1, buf, n));
    printf("%ld ", update(buf + n, buf, n));
    printf("%ld ", update(buf, buf, n));
    printf("%ld ", update(buf, buf + 1, n));
    printf("%ld ", update(buf, buf, -1));
    reverse(buf + n, buf + n - 1, n);
    reverse(buf, buf + n - 1, n);
    combine(buf + n, buf, buf, n);
    combine(buf + 1, buf, buf + n, n - 1);
    long hash = 0;
    int j = 0;
    while (j < 2 * n) {
        hash += ((long)buf[j]) * (j % 257);
        j++;
    }
    printf("%ld", hash);
    slice(buf, buf + 4, 4, 7); /* 4,6 vs 8,10 */
    slice(buf, buf + 4, 4, 8); /* overlap at 8 */
    return 0;
}
