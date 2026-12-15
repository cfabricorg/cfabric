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
