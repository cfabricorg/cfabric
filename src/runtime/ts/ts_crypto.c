/* UUID v4 and SHA-1 fingerprints for node:crypto. All inputs are borrowed. */
int getentropy(void *data, size_t length);

CfTsString *__cf_ts_random_uuid(void) {
    unsigned char bytes[16];
    const char *hex = "0123456789abcdef";
    size_t i, n = 0;
    if (getentropy(bytes, 16) != 0) cf_ts_core_error("node:crypto randomUUID failed");
    bytes[6] = (bytes[6] & 15) | 64;
    bytes[8] = (bytes[8] & 63) | 128;
    CfTsString *out = cf_ts_new_string(36);
    for (i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out->text[n++] = '-';
        out->text[n++] = hex[bytes[i] >> 4];
        out->text[n++] = hex[bytes[i] & 15];
    }
    return out;
}

static uint32_t cf_ts_rol32(uint32_t x, unsigned shift) {
    return (x << shift) | (x >> (32 - shift));
}

static void cf_ts_sha1_block(uint32_t *state, const unsigned char *bytes) {
    uint32_t w[80];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    unsigned i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)bytes[4*i] << 24) | ((uint32_t)bytes[4*i+1] << 16)
             | ((uint32_t)bytes[4*i+2] << 8) | bytes[4*i+3];
    }
    for (i = 16; i < 80; i++)
        w[i] = cf_ts_rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    for (i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        uint32_t next = cf_ts_rol32(a, 5) + f + e + w[i] + k;
        e = d;
        d = c;
        c = cf_ts_rol32(b, 30);
        b = a;
        a = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

CfTsAny *__cf_ts_sha1(const CfTsAny *input) {
    uint32_t state[5] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u};
    unsigned char tail[128];
    size_t n, i;
    char *utf8 = 0;
    const unsigned char *bytes;
    if (input->tag == CF_TS_STRING) {
        utf8 = cf_ts_encode_utf8(input->as.string, &n);
        bytes = (const unsigned char *)utf8;
    } else {
        cf_ts_core_expect_tag(input, CF_TS_BUFFER, "Buffer or string");
        bytes = (const unsigned char *)(input + 1);
        n = input->as.byte_length;
    }
    uint64_t bits = (uint64_t)n * 8;
    while (n >= 64) {
        cf_ts_sha1_block(state, bytes);
        bytes += 64;
        n -= 64;
    }
    size_t size = n < 56 ? 64 : 128;
    for (i = 0; i < n; i++) tail[i] = bytes[i];
    free(utf8);
    tail[n] = 128;
    for (i = n + 1; i < size - 8; i++) tail[i] = 0;
    for (i = 0; i < 8; i++) tail[size - 1 - i] = (unsigned char)(bits >> (8 * i));
    cf_ts_sha1_block(state, tail);
    if (size == 128) cf_ts_sha1_block(state, tail + 64);
    CfTsAny *out = cf_ts_buffer_new(20);
    for (i = 0; i < 20; i++)
        ((unsigned char *)(out + 1))[i] = (unsigned char)(state[i / 4] >> (24 - 8 * (i % 4)));
    return out;
}

CfTsString *__cf_ts_sha1_hex(const CfTsAny *input, bool upper) {
    CfTsAny *digest = __cf_ts_sha1(input);
    const unsigned char *bytes = (const unsigned char *)(digest + 1);
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    CfTsString *out = cf_ts_new_string(40);
    size_t i;
    for (i = 0; i < 20; i++) {
        out->text[2*i] = hex[bytes[i] >> 4];
        out->text[2*i+1] = hex[bytes[i] & 15];
    }
    __cf_ts_any_release(digest);
    return out;
}

double __cf_ts_random(void) {
    uint64_t bits;
    if (getentropy(&bits, sizeof(bits)) != 0) cf_ts_core_error("Math.random failed");
    return (double)(long long)(bits >> 11) / 9007199254740992.0;
}
