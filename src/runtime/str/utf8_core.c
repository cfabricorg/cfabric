/* Shared CFabric string/UTF-8 primitives.
 *
 * These helpers operate on caller-owned byte sequences so any runtime can use
 * them on its own immutable string representation.  Byte offsets are used for
 * indexing/slicing (matching Wren's UTF-8 strings); decoding returns -1 for an
 * invalid or truncated sequence. */

uint64_t cfrt_utf8_count(void *bytes, uint64_t length) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t count = 0;
    for (uint64_t i = 0; i < length; i++) {
        if ((p[i] & 0xC0u) != 0x80u) count++;
    }
    return count;
}

uint64_t cfrt_utf8_decode_len(unsigned char byte) {
    if ((byte & 0xC0u) == 0x80u) return 0u;
    if ((byte & 0xF8u) == 0xF0u) return 4u;
    if ((byte & 0xF0u) == 0xE0u) return 3u;
    if ((byte & 0xE0u) == 0xC0u) return 2u;
    return 1u;
}

int32_t cfrt_utf8_decode(const void *bytes, uint64_t length) {
    const unsigned char *p = (const unsigned char *)bytes;
    if (length == 0u) return -1;
    if (*p <= 0x7Fu) return (int32_t)*p;

    int32_t value;
    uint64_t remaining;
    if ((*p & 0xE0u) == 0xC0u) {
        value = *p & 0x1F;
        remaining = 1u;
    } else if ((*p & 0xF0u) == 0xE0u) {
        value = *p & 0x0F;
        remaining = 2u;
    } else if ((*p & 0xF8u) == 0xF0u) {
        value = *p & 0x07;
        remaining = 3u;
    } else {
        return -1;
    }

    if (remaining > length - 1u) return -1;
    while (remaining > 0u) {
        p++;
        remaining--;
        if ((*p & 0xC0u) != 0x80u) return -1;
        value = (value << 6) | (*p & 0x3F);
    }
    return value;
}

uint64_t cfrt_utf8_encode_len(int32_t value) {
    if (value < 0) return 0u;
    if (value <= 0x7F) return 1u;
    if (value <= 0x7FF) return 2u;
    if (value <= 0xFFFF) return 3u;
    if (value <= 0x10FFFF) return 4u;
    return 0u;
}

uint64_t cfrt_utf8_encode(int32_t value, void *out) {
    unsigned char *p = (unsigned char *)out;
    if (value < 0) return 0u;
    if (value <= 0x7F) {
        p[0] = (unsigned char)value;
        return 1u;
    }
    if (value <= 0x7FF) {
        p[0] = (unsigned char)(0xC0u | ((value & 0x7C0) >> 6));
        p[1] = (unsigned char)(0x80u | (value & 0x3F));
        return 2u;
    }
    if (value <= 0xFFFF) {
        p[0] = (unsigned char)(0xE0u | ((value & 0xF000) >> 12));
        p[1] = (unsigned char)(0x80u | ((value & 0xFC0) >> 6));
        p[2] = (unsigned char)(0x80u | (value & 0x3F));
        return 3u;
    }
    if (value <= 0x10FFFF) {
        p[0] = (unsigned char)(0xF0u | ((value & 0x1C0000) >> 18));
        p[1] = (unsigned char)(0x80u | ((value & 0x3F000) >> 12));
        p[2] = (unsigned char)(0x80u | ((value & 0xFC0) >> 6));
        p[3] = (unsigned char)(0x80u | (value & 0x3F));
        return 4u;
    }
    return 0u;
}

/* Byte offset of the codepoint at `cp_index`, or `length` if out of range. */
uint64_t cfrt_utf8_cp_to_byte(const void *bytes, uint64_t length,
                              uint64_t cp_index) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t i = 0u;
    uint64_t cp = 0u;
    while (i < length) {
        if (cp == cp_index) return i;
        uint64_t step = cfrt_utf8_decode_len(p[i]);
        if (step == 0u || step > length - i) step = 1u;
        i += step;
        cp++;
    }
    return length;
}

uint64_t cfrt_str_find(void *haystack, uint64_t hay_length,
                       void *needle, uint64_t needle_length) {
    const unsigned char *h = (const unsigned char *)haystack;
    const unsigned char *n = (const unsigned char *)needle;
    if (needle_length == 0u) return 0u;
    if (needle_length > hay_length) return ~(uint64_t)0;
    uint64_t last = hay_length - needle_length;
    for (uint64_t i = 0; i <= last; i++) {
        if (h[i] != n[0]) continue;
        uint64_t j = 1u;
        while (j < needle_length && h[i + j] == n[j]) j++;
        if (j == needle_length) return i;
    }
    return ~(uint64_t)0;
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
    return cfrt_str_find(haystack, hay_length, needle, needle_length) !=
           ~(uint64_t)0;
}
