#include <cstdio>
#include <cstdint>
#include <vector>
#include <algorithm>

/* Classic prime sieve + insertion sort checksum (C version), then the
 * same count via std::vector<bool>-free byte vector. */
static int64_t prime_sieve_vec(int n) {
    std::vector<unsigned char> is_p((size_t)n, 1);
    is_p[0] = 0;
    is_p[1] = 0;
    for (int p = 2; p * p < n; p++) {
        if (is_p[p]) {
            for (int m = p * p; m < n; m += p) {
                is_p[m] = 0;
            }
        }
    }
    int64_t cnt = 0;
    for (int i = 0; i < n; i++) cnt += is_p[i];
    return cnt;
}

static uint64_t sort_checksum(std::vector<int> v) {
    std::sort(v.begin(), v.end());
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < v.size(); i++) {
        h ^= (uint64_t)(v[i] + 1000);
        h *= 1099511628211ULL;
    }
    return h;
}

int main() {
    std::vector<int> data;
    uint32_t x = 12345;
    for (int i = 0; i < 1000; i++) {
        x = x * 1103515245u + 12345u;
        data.push_back((int)((x >> 16) % 1000));
    }
    std::printf("primes_100k=%lld checksum=%llu\n",
           (long long)prime_sieve_vec(100000),
           (unsigned long long)sort_checksum(data));
    return 0;
}
