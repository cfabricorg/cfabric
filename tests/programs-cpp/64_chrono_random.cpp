#include <cstdio>
#include <chrono>
#include <random>

int main() {
    using namespace std::chrono;
    milliseconds ms(1500);
    seconds s = duration_cast<seconds>(ms);
    minutes m = duration_cast<minutes>(s);
    std::printf("ms=%lld s=%lld m=%lld\n", (long long)ms.count(),
           (long long)s.count(), (long long)m.count());

    duration<int, std::milli> d(250);
    std::printf("dcount=%d dsec=%d\n", d.count(),
           (int)duration_cast<seconds>(d).count());

    std::mt19937 rng(12345);
    std::uniform_int_distribution<int> dist(1, 100);
    long long total = 0;
    for (int i = 0; i < 1000; i++) total += dist(rng);
    std::printf("mt sum=%lld\n", total);

    std::mt19937_64 rng64(999);
    std::uniform_real_distribution<double> rd(0.0, 1.0);
    double rsum = 0.0;
    for (int i = 0; i < 100; i++) rsum += rd(rng64);
    std::printf("rsum=%.6f\n", rsum);
    return 0;
}
