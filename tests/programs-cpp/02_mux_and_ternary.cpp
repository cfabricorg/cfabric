#include <cstdio>
#include <cstdint>

static int64_t collatz_steps(int64_t n) {
    int64_t steps = 0;
    while (n != 1) {
        if ((n & 1) == 0) {
            n = n >> 1;
        } else {
            n = 3 * n + 1;
        }
        steps++;
    }
    return steps;
}

static int classify(int x) {
    int r = 0;
    switch (x) {
    case 0: r = 10; break;
    case 1:
    case 2: r = 25; break;
    case 5: r = 50; break;
    default: r = (x > 5) ? (x * 2) : (-x); break;
    }
    return r;
}

int main() {
    int64_t total = 0;
    for (int64_t i = 1; i <= 500; i++) total += collatz_steps(i);
    int sum = 0;
    for (int i = -3; i <= 8; i++) sum += classify(i);
    int a = 17, b = 42;
    int mx = (a > b) ? a : b;
    int mn = (a < b) ? a : b;
    std::printf("%lld %d %d %d\n", (long long)total, sum, mx, mn);
    return 0;
}
