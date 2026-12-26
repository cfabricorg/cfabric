#define _POSIX_C_SOURCE 200809L

#include "archive.h"

#include "util.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARC_MAX_UNCOMPRESSED (256u * 1024u * 1024u)
#define ARC_MAX_BITS 15
#define ARC_MAX_LITLEN 288
#define ARC_MAX_DIST 32
#define ARC_MAX_CODELEN 19

static void arc_error(char *error, size_t error_size, const char *message) {
    if (!error || !error_size) return;
    snprintf(error, error_size, "%s", message);
}

/* ------------------------------------------------------------------ */
/* Output buffer for the inflated tar stream                           */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} ArcOut;

static int arc_reserve(ArcOut *out, size_t extra, char *error,
                       size_t error_size) {
    if (extra > ARC_MAX_UNCOMPRESSED - out->len) {
        arc_error(error, error_size, "archive expands beyond the size limit");
        return -1;
    }
    size_t need = out->len + extra;
    if (need <= out->cap) return 0;
    size_t cap = out->cap ? out->cap : 4096;
    while (cap < need) {
        if (cap > ARC_MAX_UNCOMPRESSED / 2) {
            cap = ARC_MAX_UNCOMPRESSED;
            break;
        }
        cap *= 2;
    }
    unsigned char *grown = (unsigned char *)realloc(out->data, cap);
    if (!grown) {
        arc_error(error, error_size, "out of memory inflating archive");
        return -1;
    }
    out->data = grown;
    out->cap = cap;
    return 0;
}

static int arc_push(ArcOut *out, unsigned char byte, char *error,
                    size_t error_size) {
    if (arc_reserve(out, 1, error, error_size) != 0) return -1;
    out->data[out->len++] = byte;
    return 0;
}

/* ------------------------------------------------------------------ */
/* DEFLATE (RFC 1951)                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const unsigned char *src;
    size_t len;
    size_t pos;
    uint32_t bits;
    int nbits;
    char *error;
    size_t error_size;
    int failed;
} ArcBits;

static uint32_t arc_bits(ArcBits *br, int count) {
    while (br->nbits < count) {
        if (br->pos >= br->len) {
            if (!br->failed)
                arc_error(br->error, br->error_size,
                          "truncated deflate stream in archive");
            br->failed = 1;
            return 0;
        }
        br->bits |= (uint32_t)br->src[br->pos++] << br->nbits;
        br->nbits += 8;
    }
    uint32_t mask = count == 32 ? 0xffffffffu : ((1u << count) - 1u);
    uint32_t value = br->bits & mask;
    br->bits >>= count;
    br->nbits -= count;
    return value;
}

typedef struct {
    short count[ARC_MAX_BITS + 1];
    short symbol[ARC_MAX_LITLEN];
} ArcHuff;

static int arc_huff_build(ArcHuff *huff, const unsigned char *lengths,
                          size_t count) {
    memset(huff, 0, sizeof(*huff));
    if (count > ARC_MAX_LITLEN) return -1;
    for (size_t i = 0; i < count; i++) {
        if (lengths[i] > ARC_MAX_BITS) return -1;
        huff->count[lengths[i]]++;
    }
    if (huff->count[0] == (short)count) return 0;
    int left = 1;
    for (int len = 1; len <= ARC_MAX_BITS; len++) {
        left <<= 1;
        left -= huff->count[len];
        if (left < 0) return -1;
    }
    int offs[ARC_MAX_BITS + 1];
    offs[1] = 0;
    for (int len = 1; len < ARC_MAX_BITS; len++)
        offs[len + 1] = offs[len] + huff->count[len];
    for (size_t sym = 0; sym < count; sym++) {
        if (lengths[sym] != 0)
            huff->symbol[offs[lengths[sym]]++] = (short)sym;
    }
    return 0;
}

static int arc_huff_decode(ArcBits *br, const ArcHuff *huff, int *symbol) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= ARC_MAX_BITS; len++) {
        uint32_t bit = arc_bits(br, 1);
        if (br->failed) return -1;
        code |= (int)bit;
        int count = huff->count[len];
        if (code - count < first) {
            *symbol = huff->symbol[index + (code - first)];
            return 0;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    arc_error(br->error, br->error_size, "invalid Huffman code in archive");
    br->failed = 1;
    return -1;
}

static int arc_build_fixed(ArcHuff *litlen, ArcHuff *dist) {
    unsigned char lit_lens[ARC_MAX_LITLEN];
    for (size_t i = 0; i <= 143; i++) lit_lens[i] = 8;
    for (size_t i = 144; i <= 255; i++) lit_lens[i] = 9;
    for (size_t i = 256; i <= 279; i++) lit_lens[i] = 7;
    for (size_t i = 280; i <= 287; i++) lit_lens[i] = 8;
    unsigned char dist_lens[32];
    for (size_t i = 0; i < 32; i++) dist_lens[i] = 5;
    return arc_huff_build(litlen, lit_lens, 288) == 0 &&
           arc_huff_build(dist, dist_lens, 32) == 0 ? 0 : -1;
}

static int arc_build_dynamic(ArcBits *br, ArcHuff *litlen, ArcHuff *dist,
                             char *error, size_t error_size) {
    uint32_t hlit = arc_bits(br, 5) + 257;
    uint32_t hdist = arc_bits(br, 5) + 1;
    uint32_t hclen = arc_bits(br, 4) + 4;
    if (br->failed || hlit > 286 || hdist > ARC_MAX_DIST) {
        arc_error(error, error_size, "invalid dynamic Huffman header in archive");
        return -1;
    }
    static const unsigned char order[ARC_MAX_CODELEN] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    unsigned char cl_lens[19];
    memset(cl_lens, 0, sizeof(cl_lens));
    for (uint32_t i = 0; i < hclen; i++) {
        cl_lens[order[i]] = (unsigned char)arc_bits(br, 3);
    }
    if (br->failed) return -1;
    ArcHuff clen;
    if (arc_huff_build(&clen, cl_lens, ARC_MAX_CODELEN) != 0) {
        arc_error(error, error_size, "invalid code-length tree in archive");
        return -1;
    }
    unsigned char lens[ARC_MAX_LITLEN + ARC_MAX_DIST];
    size_t total = (size_t)hlit + hdist;
    size_t index = 0;
    while (index < total) {
        int sym = 0;
        if (arc_huff_decode(br, &clen, &sym) != 0) return -1;
        if (sym <= 15) {
            lens[index++] = (unsigned char)sym;
        } else if (sym == 16) {
            if (index == 0) {
                arc_error(error, error_size, "invalid code-length repeat in archive");
                return -1;
            }
            uint32_t repeat = arc_bits(br, 2) + 3;
            if (br->failed || repeat > total - index) {
                arc_error(error, error_size, "code-length repeat overflow in archive");
                return -1;
            }
            unsigned char prev = lens[index - 1];
            for (uint32_t i = 0; i < repeat; i++) lens[index++] = prev;
        } else if (sym == 17) {
            uint32_t repeat = arc_bits(br, 3) + 3;
            if (br->failed || repeat > total - index) {
                arc_error(error, error_size, "code-length repeat overflow in archive");
                return -1;
            }
            for (uint32_t i = 0; i < repeat; i++) lens[index++] = 0;
        } else if (sym == 18) {
            uint32_t repeat = arc_bits(br, 7) + 11;
            if (br->failed || repeat > total - index) {
                arc_error(error, error_size, "code-length repeat overflow in archive");
                return -1;
            }
            for (uint32_t i = 0; i < repeat; i++) lens[index++] = 0;
        } else {
            arc_error(error, error_size, "invalid code-length symbol in archive");
            return -1;
        }
    }
    if (arc_huff_build(litlen, lens, hlit) != 0 ||
        arc_huff_build(dist, lens + hlit, hdist) != 0) {
        arc_error(error, error_size, "invalid Huffman tree in archive");
        return -1;
    }
    return 0;
}

static int arc_inflate_huffman(ArcBits *br, ArcOut *out, const ArcHuff *litlen,
                               const ArcHuff *dist, char *error,
                               size_t error_size) {
    static const unsigned short length_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const unsigned char length_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const unsigned short dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
        6145, 8193, 12289, 16385, 24577
    };
    static const unsigned char dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    for (;;) {
        int sym = 0;
        if (arc_huff_decode(br, litlen, &sym) != 0) return -1;
        if (sym < 256) {
            if (arc_push(out, (unsigned char)sym, error, error_size) != 0)
                return -1;
            continue;
        }
        if (sym == 256) return 0;
        if (sym > 285) {
            arc_error(error, error_size, "invalid literal/length symbol in archive");
            return -1;
        }
        int lidx = sym - 257;
        uint32_t length = length_base[lidx] + arc_bits(br, length_extra[lidx]);
        if (br->failed) return -1;
        int dsym = 0;
        if (arc_huff_decode(br, dist, &dsym) != 0) return -1;
        if (dsym > 29) {
            arc_error(error, error_size, "invalid distance symbol in archive");
            return -1;
        }
        uint32_t distance = dist_base[dsym] + arc_bits(br, dist_extra[dsym]);
        if (br->failed) return -1;
        if (distance == 0 || distance > out->len) {
            arc_error(error, error_size, "invalid back-reference in archive");
            return -1;
        }
        if (arc_reserve(out, length, error, error_size) != 0) return -1;
        for (uint32_t i = 0; i < length; i++) {
            out->data[out->len] = out->data[out->len - distance];
            out->len++;
        }
    }
}

static int arc_inflate_block(ArcBits *br, ArcOut *out, char *error,
                             size_t error_size) {
    uint32_t final = arc_bits(br, 1);
    uint32_t type = arc_bits(br, 2);
    if (br->failed) return -1;
    if (type == 0) {
        br->bits = 0;
        br->nbits = 0;
        uint32_t len = arc_bits(br, 16);
        uint32_t nlen = arc_bits(br, 16);
        if (br->failed) return -1;
        if ((len ^ 0xffffu) != nlen) {
            arc_error(error, error_size, "invalid stored block in archive");
            return -1;
        }
        if (len > br->len - br->pos) {
            arc_error(error, error_size, "truncated stored block in archive");
            return -1;
        }
        if (arc_reserve(out, len, error, error_size) != 0) return -1;
        memcpy(out->data + out->len, br->src + br->pos, len);
        out->len += len;
        br->pos += len;
    } else if (type == 1 || type == 2) {
        ArcHuff litlen, dist;
        int rc = type == 1 ? arc_build_fixed(&litlen, &dist)
                           : arc_build_dynamic(br, &litlen, &dist, error,
                                               error_size);
        if (rc != 0) {
            if (error && !error[0])
                arc_error(error, error_size, "invalid deflate block in archive");
            return -1;
        }
        if (arc_inflate_huffman(br, out, &litlen, &dist, error,
                                error_size) != 0)
            return -1;
    } else {
        arc_error(error, error_size, "reserved deflate block type in archive");
        return -1;
    }
    return final ? 1 : 0;
}

static uint32_t arc_crc32(const unsigned char *data, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static int arc_gunzip(const unsigned char *src, size_t len, ArcOut *out,
                      char *error, size_t error_size) {
    if (len < 18 || src[0] != 0x1f || src[1] != 0x8b || src[2] != 8) {
        arc_error(error, error_size, "not a gzip-compressed archive");
        return -1;
    }
    unsigned flags = src[3];
    if (flags & 0xe0u) {
        arc_error(error, error_size, "invalid gzip header flags in archive");
        return -1;
    }
    size_t pos = 10;
    if (flags & 4u) {
        if (pos + 2 > len) {
            arc_error(error, error_size, "truncated gzip header in archive");
            return -1;
        }
        size_t xlen = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
        pos += 2;
        if (xlen > len - pos) {
            arc_error(error, error_size, "truncated gzip extra field in archive");
            return -1;
        }
        pos += xlen;
    }
    if (flags & 8u) {
        while (pos < len && src[pos] != 0) pos++;
        if (pos >= len) {
            arc_error(error, error_size, "truncated gzip filename in archive");
            return -1;
        }
        pos++;
    }
    if (flags & 16u) {
        while (pos < len && src[pos] != 0) pos++;
        if (pos >= len) {
            arc_error(error, error_size, "truncated gzip comment in archive");
            return -1;
        }
        pos++;
    }
    if (flags & 2u) {
        if (pos + 2 > len) {
            arc_error(error, error_size, "truncated gzip header checksum in archive");
            return -1;
        }
        pos += 2;
    }
    ArcBits br;
    memset(&br, 0, sizeof(br));
    br.src = src;
    br.len = len;
    br.pos = pos;
    br.error = error;
    br.error_size = error_size;
    int final = 0;
    while (!final) {
        int rc = arc_inflate_block(&br, out, error, error_size);
        if (rc < 0) return -1;
        final = rc;
    }
    /* The remaining bits of the byte holding the final EOB are padding. */
    br.bits = 0;
    br.nbits = 0;
    if (br.pos + 8 > len) {
        arc_error(error, error_size, "truncated gzip trailer in archive");
        return -1;
    }
    uint32_t expected_crc = (uint32_t)src[br.pos] |
                            ((uint32_t)src[br.pos + 1] << 8) |
                            ((uint32_t)src[br.pos + 2] << 16) |
                            ((uint32_t)src[br.pos + 3] << 24);
    uint32_t expected_size = (uint32_t)src[br.pos + 4] |
                             ((uint32_t)src[br.pos + 5] << 8) |
                             ((uint32_t)src[br.pos + 6] << 16) |
                             ((uint32_t)src[br.pos + 7] << 24);
    br.pos += 8;
    if (br.pos != len) {
        arc_error(error, error_size, "trailing data after gzip stream in archive");
        return -1;
    }
    if (arc_crc32(out->data, out->len) != expected_crc) {
        arc_error(error, error_size, "gzip CRC32 mismatch in archive");
        return -1;
    }
    if ((uint32_t)out->len != expected_size) {
        arc_error(error, error_size, "gzip size mismatch in archive");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Tar extraction                                                      */
/* ------------------------------------------------------------------ */

static int arc_all_zero(const unsigned char *block, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (block[i] != 0) return 0;
    return 1;
}

static int arc_tar_number(const unsigned char *field, size_t len,
                          uint64_t *out) {
    if (len == 0) return -1;
    if (field[0] & 0x80u) {
        if (field[0] & 0x40u) return -1;
        uint64_t value = (uint64_t)(field[0] & 0x7fu);
        for (size_t i = 1; i < len; i++) {
            if (value > UINT64_MAX / 256u) return -1;
            value = value * 256u + field[i];
        }
        *out = value;
        return 0;
    }
    size_t i = 0;
    while (i < len && (field[i] == ' ' || field[i] == '\0')) i++;
    if (i == len) {
        *out = 0;
        return 0;
    }
    uint64_t value = 0;
    for (; i < len; i++) {
        unsigned char c = field[i];
        if (c == '\0' || c == ' ') {
            while (i + 1 < len && (field[i + 1] == '\0' ||
                                   field[i + 1] == ' '))
                i++;
            if (i + 1 < len) return -1;
            break;
        }
        if (c < '0' || c > '7') return -1;
        if (value > (UINT64_MAX - (uint64_t)(c - '0')) / 8u) return -1;
        value = value * 8u + (uint64_t)(c - '0');
    }
    *out = value;
    return 0;
}

static void arc_tar_string(const unsigned char *field, size_t len,
                           char *out, size_t out_size) {
    size_t n = 0;
    while (n < len && field[n] != '\0') n++;
    if (n >= out_size) n = out_size - 1;
    memcpy(out, field, n);
    out[n] = '\0';
}

/* Strip the required top-level directory and normalize the remainder.
 * Returns 0 on success, -1 on unsafe/malformed paths. */
static int arc_normalize_tar_path(const char *raw, const char *top_dir,
                                  char *out, size_t out_size) {
    if (!raw || !raw[0] || raw[0] == '/') return -1;
    char prefix[256];
    size_t prefix_len = strlen(top_dir);
    if (prefix_len == 0 || prefix_len >= sizeof(prefix)) return -1;
    memcpy(prefix, top_dir, prefix_len);
    prefix[prefix_len] = '\0';

    const char *p = raw;
    size_t out_len = 0;
    int first = 1;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t comp_len = (size_t)(p - start);
        if (comp_len == 1 && start[0] == '.') continue;
        if (comp_len == 2 && start[0] == '.' && start[1] == '.') return -1;
        if (first) {
            if (comp_len != prefix_len || memcmp(start, prefix, prefix_len) != 0)
                return -1;
            first = 0;
            continue;
        }
        if (out_len + (out_len ? 1 : 0) + comp_len + 1 > out_size) return -1;
        if (out_len) out[out_len++] = '/';
        memcpy(out + out_len, start, comp_len);
        out_len += comp_len;
        out[out_len] = '\0';
    }
    if (first) return -1;
    if (out_len == 0) out[0] = '\0';
    return 0;
}

static int arc_mkdir_parents(const char *path, char *error,
                             size_t error_size) {
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) return 0;
    size_t len = (size_t)(slash - path);
    if (len >= CFPKG_PATH_MAX) {
        arc_error(error, error_size, "archive path is too long");
        return -1;
    }
    char parent[CFPKG_PATH_MAX];
    memcpy(parent, path, len);
    parent[len] = '\0';
    return cfpkg_mkdir_p(parent, error, error_size);
}

static int arc_join_path(const char *root, const char *rel, char *out,
                         size_t out_size, char *error, size_t error_size) {
    size_t rl = strlen(root), el = strlen(rel);
    if (rl + (el ? 1 + el : 0) + 1 > out_size) {
        arc_error(error, error_size, "archive path is too long");
        return -1;
    }
    memcpy(out, root, rl);
    size_t pos = rl;
    if (el) {
        if (pos && out[pos - 1] != '/') out[pos++] = '/';
        memcpy(out + pos, rel, el);
        pos += el;
    }
    out[pos] = '\0';
    return 0;
}

static int arc_extract_tar(const unsigned char *data, size_t len,
                           const char *top_dir, const char *dest_root,
                           char *error, size_t error_size) {
    size_t pos = 0;
    int entries = 0;
    char *override_path = NULL;
    while (pos + 512 <= len) {
        const unsigned char *hdr = data + pos;
        if (arc_all_zero(hdr, 512)) break;
        uint64_t stored_sum = 0;
        if (arc_tar_number(hdr + 148, 8, &stored_sum) != 0) {
            free(override_path);
            arc_error(error, error_size, "invalid tar header checksum in archive");
            return -1;
        }
        uint64_t sum = 0;
        for (size_t i = 0; i < 512; i++)
            sum += (i >= 148 && i < 156) ? (unsigned char)' ' : hdr[i];
        if (sum != stored_sum) {
            free(override_path);
            arc_error(error, error_size, "tar header checksum mismatch in archive");
            return -1;
        }
        uint64_t size64 = 0;
        if (arc_tar_number(hdr + 124, 12, &size64) != 0 ||
            size64 > (uint64_t)(len - (pos + 512)) ||
            size64 > (uint64_t)SIZE_MAX) {
            free(override_path);
            arc_error(error, error_size, "invalid tar entry size in archive");
            return -1;
        }
        size_t size = (size_t)size64;
        if (size > SIZE_MAX - 511u) {
            free(override_path);
            arc_error(error, error_size, "tar entry size overflow in archive");
            return -1;
        }
        size_t padded = (size + 511u) & ~(size_t)511u;
        if (pos + 512 > len || padded > len - (pos + 512)) {
            free(override_path);
            arc_error(error, error_size, "truncated tar entry in archive");
            return -1;
        }
        const unsigned char *payload = data + pos + 512;
        char type = (char)hdr[156];
        pos += 512 + padded;

        if (type == 'L' || type == 'K') {
            if (type == 'K') continue;
            size_t plen = 0;
            while (plen < size && payload[plen] != '\0' && payload[plen] != '\n')
                plen++;
            free(override_path);
            override_path = (char *)malloc(plen + 1);
            if (!override_path) {
                arc_error(error, error_size, "out of memory");
                return -1;
            }
            memcpy(override_path, payload, plen);
            override_path[plen] = '\0';
            continue;
        }
        if (type == 'x' || type == 'g') {
            if (type == 'g') continue;
            size_t off = 0;
            while (off < size) {
                size_t rec_start = off;
                size_t rec_len = 0;
                int saw_digit = 0;
                while (off < size && payload[off] >= '0' && payload[off] <= '9') {
                    saw_digit = 1;
                    if (rec_len > (SIZE_MAX - (size_t)(payload[off] - '0')) / 10u) {
                        free(override_path);
                        arc_error(error, error_size, "invalid PAX header in archive");
                        return -1;
                    }
                    rec_len = rec_len * 10u + (size_t)(payload[off] - '0');
                    off++;
                }
                if (!saw_digit || off >= size || payload[off] != ' ' ||
                    rec_len < (off - rec_start) + 2 ||
                    rec_len > size - rec_start) {
                    free(override_path);
                    arc_error(error, error_size, "invalid PAX header in archive");
                    return -1;
                }
                size_t payload_start = off + 1;
                size_t payload_end = rec_start + rec_len;
                if (payload[payload_end - 1] != '\n' ||
                    payload_end <= payload_start) {
                    free(override_path);
                    arc_error(error, error_size, "invalid PAX record in archive");
                    return -1;
                }
                size_t line_len = payload_end - 1 - payload_start;
                if (line_len >= 5 &&
                    memcmp(payload + payload_start, "path=", 5) == 0) {
                    size_t vlen = line_len - 5;
                    free(override_path);
                    override_path = (char *)malloc(vlen + 1);
                    if (!override_path) {
                        arc_error(error, error_size, "out of memory");
                        return -1;
                    }
                    memcpy(override_path, payload + payload_start + 5, vlen);
                    override_path[vlen] = '\0';
                }
                off = payload_end;
            }
            continue;
        }
        if (type != '0' && type != '\0' && type != '5') {
            free(override_path);
            arc_error(error, error_size,
                      "unsupported tar entry type in archive (links/devices are rejected)");
            return -1;
        }

        char raw_path[512];
        if (override_path) {
            if (strlen(override_path) >= sizeof(raw_path)) {
                free(override_path);
                arc_error(error, error_size, "archive entry path is too long");
                return -1;
            }
            strcpy(raw_path, override_path);
            free(override_path);
            override_path = NULL;
        } else {
            char name[101], prefix[156];
            arc_tar_string(hdr, 100, name, sizeof(name));
            if (hdr[257] == 'u' && hdr[258] == 's' && hdr[259] == 't' &&
                hdr[260] == 'a' && hdr[261] == 'r' && hdr[262] == '0' &&
                hdr[263] == '0' && hdr[345] != '\0') {
                arc_tar_string(hdr + 345, 155, prefix, sizeof(prefix));
                if (snprintf(raw_path, sizeof(raw_path), "%s/%s", prefix,
                             name) >= (int)sizeof(raw_path)) {
                    free(override_path);
                    arc_error(error, error_size, "archive entry path is too long");
                    return -1;
                }
            } else {
                if (strlen(name) >= sizeof(raw_path)) {
                    free(override_path);
                    arc_error(error, error_size, "archive entry path is too long");
                    return -1;
                }
                strcpy(raw_path, name);
            }
        }

        char rel[CFPKG_PATH_MAX];
        if (arc_normalize_tar_path(raw_path, top_dir, rel, sizeof(rel)) != 0) {
            arc_error(error, error_size,
                      "unsafe or unexpected path in crate archive");
            return -1;
        }
        if (rel[0] == '\0') {
            if (type == '0' || type == '\0') {
                arc_error(error, error_size, "crate archive has a file at top level");
                return -1;
            }
            continue;
        }
        char full[CFPKG_PATH_MAX];
        if (arc_join_path(dest_root, rel, full, sizeof(full), error,
                          error_size) != 0)
            return -1;
        if (type == '5' || (size == 0 && raw_path[strlen(raw_path) - 1] == '/')) {
            if (cfpkg_mkdir_p(full, error, error_size) != 0) return -1;
            entries++;
            continue;
        }
        if (arc_mkdir_parents(full, error, error_size) != 0) return -1;
        if (cfpkg_is_directory(full)) {
            arc_error(error, error_size,
                      "crate archive uses a directory path for a file");
            return -1;
        }
        FILE *file = fopen(full, "wb");
        if (!file) {
            arc_error(error, error_size, "cannot create extracted file");
            return -1;
        }
        if (size && fwrite(payload, 1, size, file) != size) {
            fclose(file);
            arc_error(error, error_size, "cannot write extracted file");
            return -1;
        }
        if (fclose(file) != 0) {
            arc_error(error, error_size, "cannot close extracted file");
            return -1;
        }
        entries++;
    }
    free(override_path);
    if (pos + 512 > len && pos < len) {
        arc_error(error, error_size, "truncated tar archive");
        return -1;
    }
    if (entries == 0) {
        arc_error(error, error_size, "empty tar archive");
        return -1;
    }
    return 0;
}

int cfpkg_extract_crate_archive(const char *archive_path, const char *top_dir,
                                const char *dest_root, char *error,
                                size_t error_size) {
    if (error && error_size) error[0] = '\0';
    if (!archive_path || !top_dir || !dest_root || !top_dir[0] ||
        !dest_root[0]) {
        arc_error(error, error_size, "invalid archive extraction arguments");
        return -1;
    }
    char *source = NULL;
    size_t length = 0;
    if (cfpkg_read_file(archive_path, &source, &length, error, error_size) != 0)
        return -1;
    ArcOut out;
    memset(&out, 0, sizeof(out));
    int rc = arc_gunzip((const unsigned char *)source, length, &out, error,
                        error_size);
    free(source);
    if (rc == 0) {
        if (cfpkg_mkdir_p(dest_root, error, error_size) != 0)
            rc = -1;
    }
    if (rc == 0)
        rc = arc_extract_tar(out.data, out.len, top_dir, dest_root, error,
                             error_size);
    free(out.data);
    return rc;
}
