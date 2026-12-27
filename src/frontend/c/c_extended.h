#ifndef CF_C_EXTENDED_H
#define CF_C_EXTENDED_H

#include "cfabric_ir.h"
#include <math.h>
#include <string.h>

/* Tokens and global initializers carry target bytes, even when strtold
 * returns binary64 on the build host. x87 has an explicit integer bit. */
static inline void cf_pack_extended(void *dst, long double value) {
    memset(dst, 0, 16);
    if (!cf_uses_x87_quad()) {
        memcpy(dst, &value, sizeof(value));
        return;
    }
#if CF_HOST_X87_LONG_DOUBLE
    memcpy(dst, &value, 10);
#else
    uint16_t se = signbit(value) ? 0x8000 : 0;
    uint64_t mantissa = 0;
    if (!isfinite(value)) {
        se |= 0x7fff;
        mantissa = isnan(value) ? UINT64_C(0xc000000000000000) : UINT64_C(0x8000000000000000);
    } else if (value != 0) {
        int exp;
        long double frac = frexpl(fabsl(value), &exp);
        int biased = exp + 16382;
        if (biased < 1) frac = ldexpl(frac, biased - 1);
        else se |= biased;
        mantissa = (uint64_t)ldexpl(frac, 64);
    }
    memcpy(dst, &mantissa, 8);
    memcpy((unsigned char *)dst + 8, &se, 2);
#endif
}

static inline long double cf_unpack_extended(const void *src) {
#if !CF_HOST_X87_LONG_DOUBLE
    if (cf_uses_x87_quad()) {
        uint16_t se;
        uint64_t mantissa;
        memcpy(&mantissa, src, 8);
        memcpy(&se, (const unsigned char *)src + 8, 2);
        int exp = se & 0x7fff;
        long double value = exp == 0x7fff
            ? (mantissa == UINT64_C(0x8000000000000000) ? INFINITY : NAN)
            : ldexpl((long double)mantissa, (exp ? exp : 1) - 16383 - 63);
        return (se & 0x8000) ? -value : value;
    }
#endif
    long double value;
    memcpy(&value, src, sizeof(value));
    return value;
}
#endif
