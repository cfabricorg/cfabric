/* Shared by the literal folder and the compiled runtime. The caller provides
 * zeroed storage via bi_new. Operations never mutate their input values. */
static unsigned bi_digit(unsigned c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 16;
}

static unsigned bi_prefix(unsigned c) {
    if (c == 'x' || c == 'X') return 16;
    if (c == 'o' || c == 'O') return 8;
    if (c == 'b' || c == 'B') return 2;
    return 0;
}

/* At most four bits per input digit. The caller reserves ceil(digits/8)
 * words and validates the digits before appending. */
static void bi_append(CfTsBigInt *b, unsigned radix, unsigned digit) {
    uint64_t carry = digit;
    uint32_t i;
    for (i = 0; i < b->length; i++) {
        carry += (uint64_t)b->words[i] * radix;
        b->words[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry) b->words[b->length++] = (uint32_t)carry;
}

static uint32_t bi_div_small(uint32_t *words, uint32_t length, uint32_t divisor) {
    uint64_t carry = 0;
    while (length) {
        length--;
        carry = (carry << 32) | words[length];
        words[length] = (uint32_t)(carry / divisor);
        carry %= divisor;
    }
    return (uint32_t)carry;
}

static CfTsBigInt *bi_normalize(CfTsBigInt *b) {
    while (b->length && !b->words[b->length - 1]) b->length--;
    if (!b->length) b->negative = 0;
    return b;
}

static CfTsBigInt *bi_copy(const CfTsBigInt *a) {
    CfTsBigInt *b = bi_new(a->length);
    b->negative = a->negative;
    b->length = a->length;
    if (a->length) memcpy(b->words, a->words, a->length * sizeof(uint32_t));
    return b;
}

/* Small values keep the same box layout. Use native unsigned operations
 * where the result fits and fall back to limb arithmetic on overflow. */
static uint64_t bi_word(const CfTsBigInt *a) {
    if (!a->length) return 0;
    if (a->length == 1) return a->words[0];
    return ((uint64_t)a->words[1] << 32) | a->words[0];
}

static CfTsBigInt *bi_small(uint64_t magnitude, unsigned negative) {
#ifdef bi_alloc_small
    CfTsBigInt *r = bi_alloc_small();
#else
    CfTsBigInt *r = bi_new(2);
#endif
    if (magnitude) {
        r->words[0] = (uint32_t)magnitude;
        r->words[1] = (uint32_t)(magnitude >> 32);
        r->length = r->words[1] ? 2 : 1;
        r->negative = negative;
    } else {
        r->length = 0;
        r->negative = 0;
    }
    return r;
}

static int bi_magnitude(const CfTsBigInt *a, const CfTsBigInt *b) {
    uint32_t n = a->length;
    if (n != b->length) return n < b->length ? -1 : 1;
    while (n) {
        n--;
        if (a->words[n] != b->words[n]) return a->words[n] < b->words[n] ? -1 : 1;
    }
    return 0;
}

static int bi_compare(const CfTsBigInt *a, const CfTsBigInt *b) {
    if (a->negative != b->negative) return a->negative ? -1 : 1;
    if (a->negative) return bi_magnitude(b, a);
    return bi_magnitude(a, b);
}

/* In-place magnitude subtraction with a >= b. */
static void bi_subtract(CfTsBigInt *a, const CfTsBigInt *b) {
    uint64_t borrow = 0;
    uint32_t i;
    for (i = 0; i < a->length; i++) {
        uint64_t d = (uint64_t)a->words[i] - borrow;
        if (i < b->length) d -= b->words[i];
        a->words[i] = (uint32_t)d;
        borrow = d >> 63;
    }
    bi_normalize(a);
}

static CfTsBigInt *bi_add(const CfTsBigInt *a, const CfTsBigInt *b, unsigned subtract) {
    CfTsBigInt *r;
    uint32_t n, i;
    uint64_t carry = 0;
    if (a->length <= 2 && b->length <= 2) {
        uint64_t x = bi_word(a), y = bi_word(b);
        if (a->negative != (b->negative ^ subtract)) {
            if (x >= y) return bi_small(x - y, a->negative);
            return bi_small(y - x, b->negative ^ subtract);
        }
        if (x + y >= x) return bi_small(x + y, a->negative);
    }
    if (a->negative != (b->negative ^ subtract)) {
        if (bi_magnitude(a, b) >= 0) {
            r = bi_copy(a);
            bi_subtract(r, b);
        } else {
            r = bi_copy(b);
            r->negative ^= subtract;
            bi_subtract(r, a);
        }
        return r;
    }
    n = a->length > b->length ? a->length : b->length;
    r = bi_new(n + 1);
    r->negative = a->negative;
    for (i = 0; i < n; i++) {
        if (i < a->length) carry += a->words[i];
        if (i < b->length) carry += b->words[i];
        r->words[i] = (uint32_t)carry;
        carry >>= 32;
    }
    r->length = n;
    if (carry) r->words[r->length++] = (uint32_t)carry;
    return r;
}

static CfTsBigInt *bi_multiply(const CfTsBigInt *a, const CfTsBigInt *b) {
    CfTsBigInt *r;
    uint32_t i, j;
    if (!a->length || !b->length) return bi_small(0, 0);
    if (a->length == 1 && b->length == 1)
        return bi_small((uint64_t)a->words[0] * b->words[0], a->negative ^ b->negative);
    if (a->length <= 2 && b->length <= 2) {
        uint64_t a0 = a->words[0], a1 = a->length > 1 ? a->words[1] : 0;
        uint64_t b0 = b->words[0], b1 = b->length > 1 ? b->words[1] : 0;
        uint64_t p00 = a0 * b0;
        uint64_t p01 = a0 * b1;
        uint64_t p10 = a1 * b0;
        uint64_t p11 = a1 * b1;
        uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffULL) + (p10 & 0xffffffffULL);
        uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#ifdef bi_alloc_small
        r = bi_alloc_small();
#else
        r = bi_new(4);
#endif
        r->negative = a->negative ^ b->negative;
        r->words[0] = (uint32_t)p00;
        r->words[1] = (uint32_t)mid;
        r->words[2] = (uint32_t)hi;
        r->words[3] = (uint32_t)(hi >> 32);
        r->length = 4;
        return bi_normalize(r);
    }
    r = bi_new(a->length + b->length);
    r->length = a->length + b->length;
    r->negative = a->negative ^ b->negative;
    for (i = 0; i < a->length; i++) {
        uint64_t carry = 0;
        for (j = 0; j < b->length; j++) {
            /* (2^32-1)^2 + two 32-bit addends fits exactly in 64 bits. */
            carry += (uint64_t)a->words[i] * b->words[j] + r->words[i + j];
            r->words[i + j] = (uint32_t)carry;
            carry >>= 32;
        }
        r->words[i + b->length] = (uint32_t)carry;
    }
    return bi_normalize(r);
}

/* Divide magnitudes, then restore signs for truncation toward zero. */
static CfTsBigInt *bi_divide(const CfTsBigInt *a, const CfTsBigInt *b, bool remainder) {
    CfTsBigInt *q, *r;
    size_t bit;
    if (!b->length) return 0;
    if (a->length <= 2 && b->length <= 2) {
        uint64_t x = bi_word(a), y = bi_word(b);
        if (remainder) return bi_small(x % y, a->negative);
        return bi_small(x / y, a->negative ^ b->negative);
    }
    if (bi_magnitude(a, b) < 0) return remainder ? bi_copy(a) : bi_new(0);
    if (b->length == 1) {
        uint32_t rem;
        q = bi_copy(a);
        rem = bi_div_small(q->words, q->length, b->words[0]);
        if (remainder) {
            q->length = 1;
            q->words[0] = rem;
        } else q->negative ^= b->negative;
        return bi_normalize(q);
    }
    q = bi_new(a->length);
    q->length = a->length;
    q->negative = a->negative ^ b->negative;
    r = bi_new(b->length + 1);
    bit = (size_t)a->length * 32;
    while (bit) {
        bit--;
        bi_append(r, 2, (a->words[bit / 32] >> (bit % 32)) & 1);
        if (bi_magnitude(r, b) >= 0) {
            bi_subtract(r, b);
            q->words[bit / 32] |= 1u << (bit % 32);
        }
    }
    if (remainder) {
        bi_drop(q);
        r->negative = a->negative;
        return bi_normalize(r);
    }
    bi_drop(r);
    return bi_normalize(q);
}

/* Read successive low words as if sign-extended to infinite width. */
static uint32_t bi_twos_word(const CfTsBigInt *b, uint32_t i, uint32_t *carry) {
    uint32_t word = i < b->length ? b->words[i] : 0;
    uint64_t value;
    if (!b->negative) return word;
    value = (uint64_t)(uint32_t)~word + *carry;
    *carry = (uint32_t)(value >> 32);
    return (uint32_t)value;
}

static CfTsBigInt *bi_from_twos(CfTsBigInt *r, unsigned negative) {
    if (negative) {
        uint32_t i, carry = 1;
        r->negative = 1;
        for (i = 0; i < r->length; i++) r->words[i] = bi_twos_word(r, i, &carry);
    }
    return bi_normalize(r);
}

static CfTsBigInt *bi_width(const CfTsBigInt *a, uint64_t bits, bool is_signed) {
    uint32_t i, carry = 1, sign, mask;
    CfTsBigInt *r;
    if (!bits) return bi_new(0);
    if (bits > (uint64_t)a->length * 32 && (is_signed || !a->negative)) return bi_copy(a);
    r = bi_new((bits + 31) / 32);
    r->length = (uint32_t)((bits + 31) / 32);
    for (i = 0; i < r->length; i++) r->words[i] = bi_twos_word(a, i, &carry);
    sign = 1u << ((bits - 1) % 32);
    mask = sign | (sign - 1);
    if (is_signed && (r->words[i - 1] & sign)) {
        r->words[i - 1] |= ~mask;
        return bi_from_twos(r, 1);
    }
    r->words[i - 1] &= mask;
    return bi_normalize(r);
}

/* Include a sign-extension word even when the magnitude fills its top limb. */
static CfTsBigInt *bi_bitwise(int op, const CfTsBigInt *a, const CfTsBigInt *b) {
    uint32_t ac = 1, bc = 1, i;
    if (!a->negative && !b->negative && op != '~') {
        if (op == '&') {
            if (b->length <= 2) return bi_small(bi_word(a) & bi_word(b), 0);
            if (a->length <= 2) return bi_small(bi_word(a) & bi_word(b), 0);
        } else if (a->length <= 2 && b->length <= 2) {
            uint64_t x = bi_word(a), y = bi_word(b);
            return bi_small(op == '|' ? (x | y) : (x ^ y), 0);
        }
    }
    uint32_t n = a->length > b->length ? a->length : b->length;
    CfTsBigInt *r = bi_new(n + 1);
    r->length = n + 1;
    for (i = 0; i <= n; i++) {
        uint32_t x = bi_twos_word(a, i, &ac);
        uint32_t y = bi_twos_word(b, i, &bc);
        if (op == '&') r->words[i] = x & y;
        else if (op == '|') r->words[i] = x | y;
        else if (op == '^') r->words[i] = x ^ y;
        else r->words[i] = ~x;
    }
    return bi_from_twos(r, r->words[n] >> 31);
}

/* Negative counts reverse the shift. A right shift of a negative value
 * rounds down, so increment its magnitude if any discarded bit was set. */
static CfTsBigInt *bi_shift(const CfTsBigInt *a, const CfTsBigInt *b, bool left) {
    CfTsBigInt *r;
    uint32_t i, skip, bits;
    uint64_t carry = 0;
    if (!a->length || !b->length) return bi_copy(a);
    if (b->negative) left = !left;
    if (!a->negative && a->length <= 2 && b->length == 1 && b->words[0] < 64) {
        uint64_t x = bi_word(a);
        uint32_t sh = b->words[0];
        if (!left) return bi_small(x >> sh, 0);
        if (sh == 0 || (x >> (64 - sh)) == 0) return bi_small(x << sh, 0);
#ifdef bi_alloc_small
        r = bi_alloc_small();
#else
        r = bi_new(4);
#endif
        uint64_t lo = x << sh;
        uint64_t hi = x >> (64 - sh);
        r->negative = 0;
        r->words[0] = (uint32_t)lo;
        r->words[1] = (uint32_t)(lo >> 32);
        r->words[2] = (uint32_t)hi;
        r->words[3] = (uint32_t)(hi >> 32);
        r->length = 4;
        return bi_normalize(r);
    }
    skip = b->words[0] / 32;
    bits = b->words[0] % 32;
    if (left) {
        if (b->length > 1) return 0;
        r = bi_new(a->length + skip + 1);
        r->negative = a->negative;
        for (i = 0; i < a->length; i++) {
            carry |= (uint64_t)a->words[i] << bits;
            r->words[skip + i] = (uint32_t)carry;
            carry >>= 32;
        }
        r->length = a->length + skip;
        if (carry) r->words[r->length++] = (uint32_t)carry;
        return r;
    }
    if (b->length > 1 || skip >= a->length) {
        r = bi_new(1);
        r->negative = a->negative;
        r->length = a->negative;
        r->words[0] = a->negative;
        return r;
    }
    r = bi_new(a->length - skip + 1);
    r->negative = a->negative;
    r->length = a->length - skip;
    if (a->negative) {
        for (i = 0; i < skip; i++) if (a->words[i]) carry = 1;
        if (a->words[skip] & ((1u << bits) - 1)) carry = 1;
    }
    for (i = skip; i < a->length; i++) {
        uint64_t pair = a->words[i];
        if (i + 1 < a->length) pair |= (uint64_t)a->words[i + 1] << 32;
        carry += (uint32_t)(pair >> bits);
        r->words[i - skip] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry) r->words[r->length++] = (uint32_t)carry;
    return bi_normalize(r);
}

/* Square and multiply from the high bit, keeping one live accumulator. */
static CfTsBigInt *bi_power(const CfTsBigInt *a, const CfTsBigInt *b) {
    uint32_t mask = 0x80000000u, count;
    CfTsBigInt *r;
    if (b->negative) return 0;
    if (!b->length) return bi_small(1, 0);
    if (!a->length) return bi_new(0);
    count = b->words[0];
    if (a->length == 1 && a->words[0] == 1) return bi_small(1, a->negative & count);
    if (b->length > 1 || count >= 0xffffffe0u) return 0;
    while (!(mask & count)) mask >>= 1;
    r = bi_copy(a);
    while ((mask >>= 1) != 0) {
        CfTsBigInt *next = bi_multiply(r, r);
        bi_drop(r);
        r = next;
        if (count & mask) {
            next = bi_multiply(r, a);
            bi_drop(r);
            r = next;
        }
    }
    return r;
}

static CfTsBigInt *bi_calc(int op, const CfTsBigInt *a, const CfTsBigInt *b) {
    if (op == '+') return bi_add(a, b, 0);
    if (op == '-') return bi_add(a, b, 1);
    if (op == '*') return bi_multiply(a, b);
    if (op == 'P') return bi_power(a, b);
    if (op == '/' || op == '%') return bi_divide(a, b, op == '%');
    if (op == 'N') {
        CfTsBigInt *r = bi_copy(a);
        if (r->length) r->negative ^= 1;
        return r;
    }
    if (op == 'L' || op == 'R') return bi_shift(a, b, op == 'L');
    if (op == '&' || op == '^' || op == '|' || op == '~') return bi_bitwise(op, a, b);
    return 0;
}
