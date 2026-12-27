#include <cstdio>
#include <cstdint>

int main() {
    int32_t a = -100, b = 7;
    uint32_t ua = 0xFFFFFF00u, ub = 16u;
    int64_t la = -100000000000LL, lb = 33333LL;
    uint64_t ula = 1000000000000ULL, ulb = 64ULL;

    int8_t s8 = (int8_t)200;
    uint8_t u8 = (uint8_t)(-5);
    int16_t s16 = (int16_t)40000;
    uint16_t u16 = (uint16_t)(-1);

    std::printf("%d %d %d %d\n", a / b, a % b, a >> 2, (int)(ua / ub));
    std::printf("%u %u %u\n", ua >> 4, ua % 32u, (unsigned)(ua > 100u));
    std::printf("%lld %lld %llu %llu\n", (long long)(la / lb), (long long)(la % lb),
           (unsigned long long)(ula / ulb), (unsigned long long)(ula % ulb));
    std::printf("%d %u %d %u\n", (int)s8, (unsigned)u8, (int)s16, (unsigned)u16);
    std::printf("%d %d %d\n", (a & 0xFF) ^ 0x55, (1 << 10) | 7, ~0);
    return 0;
}
