#include "util.h"
#include "policy.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* --- SHA-256 (used by in-process Mach-O code signing) -------------------- */
#if defined(__APPLE__) && !defined(__CFABRIC__)
#include <CommonCrypto/CommonDigest.h>
#endif

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t sha_rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (unsigned i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 |
               (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (unsigned i = 16; i < 64; i++) {
        uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t s1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void cf_sha256(const void *data, size_t len, uint8_t out[32]) {
#if defined(__APPLE__) && !defined(__CFABRIC__)
    /* Mach-O signing hashes each 4 KiB page. Use libSystem's accelerated
     * digest when the length fits its one-shot interface. */
    if (len <= UINT32_MAX && CC_SHA256(data, (CC_LONG)len, out)) return;
#endif
    uint32_t h[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    const uint8_t *p = data;
    size_t n = len;
    while (n >= 64) { sha_block(h, p); p += 64; n -= 64; }
    uint8_t tail[128] = {0};
    if (len) memcpy(tail, p, n);
    tail[n] = 0x80;
    size_t total = n + 1 + 8 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8u;
    for (unsigned i = 0; i < 8; i++)
        tail[total - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha_block(h, tail);
    if (total == 128) sha_block(h, tail + 64);
    for (unsigned i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)h[i];
    }
}

void cf_write_zeros(FILE *out, uint64_t count) {
    static const unsigned char zeros[256];
    while (count) {
        size_t chunk = count < sizeof(zeros) ? (size_t)count : sizeof(zeros);
        if (fwrite(zeros, 1, chunk, out) != chunk) return;
        count -= chunk;
    }
}

bool cf_write_file(const char *path, const void *data, size_t size) {
    if (cf_safe_enabled()) cf_safe_check_output(path);
    FILE *out = fopen(path, "wb");
    if (!out) return false;
    if (size && (fwrite(data, 1, size, out) != size || ferror(out))) {
        int error = errno;
        fclose(out);
        errno = error;
        return false;
    }
    return fclose(out) == 0;
}

bool cf_find_executable(const char *name, char *resolved) {
    const char *entry = cf_safe_getenv("PATH");
    while (entry) {
        const char *end = strchr(entry, ':');
        size_t len = end ? (size_t)(end - entry) : strlen(entry);
        char path[PATH_MAX];
        if (len < sizeof(path)) {
            int n = snprintf(path, sizeof(path), "%.*s/%s", len ? (int)len : 1, len ? entry : ".", name);
            struct stat st;
            if (n > 0 && (size_t)n < sizeof(path) && access(path, X_OK) == 0 &&
                stat(path, &st) == 0 && S_ISREG(st.st_mode))
                return realpath(path, resolved) != NULL;
        }
        entry = end ? end + 1 : NULL;
    }
    return false;
}

bool cf_wait_child(pid_t pid) {
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited > 0 && status == 0;
}

static const unsigned char probe_marker[] = {
    0x43, 0x46, 0x56, 0x41, 0x4c, 0x41, 0x9b, 0xf2,
    0x6d, 0x38, 0xa5, 0x75, 0xce, 0xe9, 0x19, 0x07,
};

bool cf_c_probe_marker(FILE *out, bool string) {
    for (size_t i = 0; i < sizeof(probe_marker); i++)
        if (fprintf(out, string ? "\\%03o" : "%u,", (unsigned)probe_marker[i]) < 0) return false;
    return true;
}

bool cf_c_probe_begin(FILE *out) {
    return fputs("const unsigned char cfabric_layout_probe[] = {\n", out) != EOF &&
           cf_c_probe_marker(out, false);
}

bool cf_c_probe_u32(FILE *in, uint32_t *value) {
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        int byte = fgetc(in);
        if (byte == EOF) return false;
        result |= (uint32_t)byte << shift;
    }
    *value = result;
    return true;
}

static bool seek_probe(FILE *in) {
    size_t matched = 0;
    int byte;
    while ((byte = fgetc(in)) != EOF) {
        if (byte == probe_marker[matched]) {
            if (++matched == sizeof(probe_marker)) return true;
        } else {
            matched = byte == probe_marker[0];
        }
    }
    return false;
}

bool cf_c_probe(void *data, bool (*write)(FILE *, void *), bool (*read)(FILE *, void *),
                bool (*compile)(const char *, const char *)) {
    if (cf_safe_enabled()) return false;   /* probing needs a host compiler */
    const char *tmp = cf_safe_getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char directory[PATH_MAX];
    int length = snprintf(directory, sizeof(directory), "%s/cfabric-layout-XXXXXX", tmp);
    if (length < 0 || (size_t)length >= sizeof(directory) || !mkdtemp(directory)) return false;
    char source[PATH_MAX + 16], object[PATH_MAX + 16];
    snprintf(source, sizeof(source), "%s/layout.c", directory);
    snprintf(object, sizeof(object), "%s/layout.o", directory);
    FILE *file = fopen(source, "w");
    bool ok = false;
    if (file) {
        ok = write(file, data);
        if (fclose(file)) ok = false;
    }
    if (ok) ok = compile(source, object);
    if (ok) {
        file = fopen(object, "rb");
        ok = file && seek_probe(file) && read(file, data);
        if (file) fclose(file);
    }
    unlink(source);
    unlink(object);
    rmdir(directory);
    return ok;
}
