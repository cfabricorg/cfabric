/* Shared CFabric SHA-256 & hex codec core.
 *
 * Language-agnostic cryptographic hash & hex encoding helper for Python
 * hashlib/binascii, Lua, Ruby, JS, V, and Rust-like frontends. */

static uint32_t cf_sha_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static const uint32_t cf_sha_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static void cf_sha_block(uint32_t st[8], const unsigned char blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = cf_sha_rotr(w[i - 15], 7) ^ cf_sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = cf_sha_rotr(w[i - 2], 17) ^ cf_sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = cf_sha_rotr(e, 6) ^ cf_sha_rotr(e, 11) ^ cf_sha_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + cf_sha_k[i] + w[i];
        uint32_t S0 = cf_sha_rotr(a, 2) ^ cf_sha_rotr(a, 13) ^ cf_sha_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void *cfrt_hex_encode(const char *s) {
    static const char hex[] = "0123456789abcdef";
    uint64_t n = 0;
    if (s) while (s[n]) n++;
    char *out = (char *)malloc((size_t)(n * 2u + 1u));
    if (!out) abort();
    for (uint64_t i = 0; i < n; i++) {
        unsigned char b = (unsigned char)s[i];
        out[i * 2u] = hex[(b >> 4) & 0xfu];
        out[i * 2u + 1u] = hex[b & 0xfu];
    }
    out[n * 2u] = '\0';
    return out;
}

void *cfrt_sha256_hex(const char *s) {
    static const char hex[] = "0123456789abcdef";
    uint64_t len = 0;
    if (s) while (s[len]) len++;
    uint32_t st[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    unsigned char blk[64];
    uint64_t pos = 0;
    while (pos + 64u <= len) {
        for (int i = 0; i < 64; i++) blk[i] = (unsigned char)s[pos + (uint64_t)i];
        cf_sha_block(st, blk);
        pos += 64u;
    }
    uint64_t rem = len - pos;
    for (int i = 0; i < 64; i++) blk[i] = 0u;
    for (uint64_t i = 0; i < rem; i++) blk[i] = (unsigned char)s[pos + i];
    blk[rem] = 0x80u;
    if (rem >= 56u) {
        cf_sha_block(st, blk);
        for (int i = 0; i < 64; i++) blk[i] = 0u;
    }
    uint64_t bitlen = len * 8ULL;
    for (int i = 0; i < 8; i++)
        blk[56 + i] = (unsigned char)((bitlen >> (56 - i * 8)) & 0xffu);
    cf_sha_block(st, blk);
    char *out = (char *)malloc(65u);
    if (!out) abort();
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 4; j++) {
            unsigned char b = (unsigned char)((st[i] >> (24 - j * 8)) & 0xffu);
            out[(i * 4 + j) * 2] = hex[(b >> 4) & 0xfu];
            out[(i * 4 + j) * 2 + 1] = hex[b & 0xfu];
        }
    }
    out[64] = '\0';
    return out;
}
