/* Shared CFabric deterministic PRNG core (xoshiro256**).
 *
 * Language-agnostic pseudo-random generator for Python random, Lua math.random,
 * Ruby rand, JS Math.random, etc. */

static uint64_t cf_rng_s[4] = {
    0x9e3779b97f4a7c15ULL, 0xbf58476d1ce4e5b9ULL,
    0x94d049bb133111ebULL, 0x517cc1b727220a95ULL
};

static uint64_t cf_rng_rotl(uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

static uint64_t cf_rng_splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

void cfrt_rng_seed(uint64_t seed) {
    uint64_t x = seed;
    cf_rng_s[0] = cf_rng_splitmix64(&x);
    cf_rng_s[1] = cf_rng_splitmix64(&x);
    cf_rng_s[2] = cf_rng_splitmix64(&x);
    cf_rng_s[3] = cf_rng_splitmix64(&x);
}

uint64_t cfrt_rng_next_u64(void) {
    uint64_t result = cf_rng_rotl(cf_rng_s[1] * 5ULL, 7) * 9ULL;
    uint64_t t = cf_rng_s[1] << 17;
    cf_rng_s[2] ^= cf_rng_s[0];
    cf_rng_s[3] ^= cf_rng_s[1];
    cf_rng_s[1] ^= cf_rng_s[2];
    cf_rng_s[0] ^= cf_rng_s[3];
    cf_rng_s[2] ^= t;
    cf_rng_s[3] = cf_rng_rotl(cf_rng_s[3], 45);
    return result;
}

long long cfrt_rng_randint(long long lo, long long hi) {
    if (hi <= lo) return lo;
    unsigned long long span = (unsigned long long)(hi - lo) + 1ULL;
    return lo + (long long)(cfrt_rng_next_u64() % span);
}

double cfrt_rng_uniform01(void) {
    return (double)(cfrt_rng_next_u64() >> 11) * (1.0 / 9007199254740992.0);
}
