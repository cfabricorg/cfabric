/* Shared CFabric string/UTF-8 primitives.
 *
 * These helpers operate on caller-owned byte sequences so any runtime can use
 * them on its own immutable string representation. */

uint64_t cfrt_utf8_count(void *bytes, uint64_t length) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t count = 0;
    for (uint64_t i = 0; i < length; i++) {
        if ((p[i] & 0xC0u) != 0x80u) count++;
    }
    return count;
}

uint64_t cfrt_str_hash(void *bytes, uint64_t length) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t h = 1469598103934665603ULL;
    for (uint64_t i = 0; i < length; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint32_t cfrt_str_contains(void *haystack, uint64_t hay_length,
                           void *needle, uint64_t needle_length) {
    const unsigned char *h = (const unsigned char *)haystack;
    const unsigned char *n = (const unsigned char *)needle;
    if (needle_length == 0u) return 1u;
    if (needle_length > hay_length) return 0u;
    uint64_t last = hay_length - needle_length;
    for (uint64_t i = 0; i <= last; i++) {
        if (h[i] != n[0]) continue;
        uint64_t j = 1u;
        while (j < needle_length && h[i + j] == n[j]) j++;
        if (j == needle_length) return 1u;
    }
    return 0u;
}
