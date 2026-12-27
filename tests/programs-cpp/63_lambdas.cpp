#include <cstdio>
#include <functional>
#include <vector>
#include <algorithm>

int main() {
    int base = 100;
    auto add_base = [base](int x) { return base + x; };
    auto add_ref = [&base](int x) { return base + x; };
    base = 200;
    std::printf("copy=%d ref=%d\n", add_base(1), add_ref(1));

    auto apply_twice = [](auto f, int x) { return f(f(x)); };
    auto inc = [](int x) { return x + 3; };
    std::printf("twice=%d\n", apply_twice(inc, 10));

    std::function<int(int)> fact = [&fact](int n) -> int {
        return n <= 1 ? 1 : n * fact(n - 1);
    };
    std::printf("fact=%d\n", fact(6));

    std::vector<int> v = {5, 3, 8, 1, 9, 2};
    std::sort(v.begin(), v.end(), [](int a, int b) { return a > b; });
    std::printf("sorted=");
    for (int x : v) std::printf("%d ", x);
    std::printf("\n");
    return 0;
}
