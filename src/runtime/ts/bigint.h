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
    if (!a->length || !b->length) return bi_new(0);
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

static CfTsBigInt *bi_calc(int op, const CfTsBigInt *a, const CfTsBigInt *b) {
    if (op == '+') return bi_add(a, b, 0);
    if (op == '-') return bi_add(a, b, 1);
    if (op == '*') return bi_multiply(a, b);
    if (op == '/' || op == '%') return bi_divide(a, b, op == '%');
    if (op == 'N') {
        CfTsBigInt *r = bi_copy(a);
        if (r->length) r->negative ^= 1;
        return r;
    }
    return 0;
}
