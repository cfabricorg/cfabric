#include <cstdio>
#include <cstdint>

int is_odd(int n);

int is_even(int n) {
    if (n == 0) return 1;
    return is_odd(n - 1);
}

int is_odd(int n) {
    if (n == 0) return 0;
    return is_even(n - 1);
}

int64_t gcd_tail(int64_t a, int64_t b) {
    if (b == 0) return a;
    return gcd_tail(b, a % b);
}

int64_t sum_tail(int64_t n, int64_t acc) {
    if (n <= 0) return acc;
    return sum_tail(n - 1, acc + n);
}

int64_t sum8(int64_t a, int64_t b, int64_t c, int64_t d,
             int64_t e, int64_t f, int64_t g, int64_t h) {
    return a + b*2 + c*3 + d*4 + e*5 + f*6 + g*7 + h*8;
}

int fib(int n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}

int main() {
    std::printf("%d %d %lld %lld %lld %d\n",
           is_even(42), is_odd(42),
           (long long)gcd_tail(1071, 462),
           (long long)sum_tail(100000, 0),
           (long long)sum8(1, 2, 3, 4, 5, 6, 7, 8),
           fib(20));
    return 0;
}
