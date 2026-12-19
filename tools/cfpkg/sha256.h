#ifndef CFPKG_SHA256_H
#define CFPKG_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char data[64];
    size_t datalen;
} CfPkgSha256;

void cfpkg_sha256_init(CfPkgSha256 *ctx);
void cfpkg_sha256_update(CfPkgSha256 *ctx, const void *data, size_t length);
void cfpkg_sha256_final(CfPkgSha256 *ctx, unsigned char digest[32]);
void cfpkg_sha256_hex(const unsigned char digest[32], char out[65]);

#endif
