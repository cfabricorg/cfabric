#include <cstdio>

int main() {
    int sum = 0;
    for (int i = 0; i < 100; i++) {
        if (i % 7 == 0) continue;
        if (i > 60) break;
        sum += i;
    }

    int d = 10, prod = 1;
    do {
        prod += d--;
    } while (d > 0);

    int x = 5;
    int a = x++;
    int b = ++x;
    int c = x--;
    int e = --x;

    int short_c = 0;
    if (0 && (++short_c > 0)) sum += 1000;
    if (1 || (++short_c > 0)) sum += 1;

    std::printf("%d %d %d %d %d %d %d %d\n", sum, prod, a, b, c, e, x, short_c);
    return 0;
}
