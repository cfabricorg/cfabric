/* V stores i128 and u128 as two little-endian words. Keep intermediate
 * words in the scalar IR, with a record at the boundaries of expressions. */
typedef struct { uint16_t lo, hi; } VInt128;

static uint16_t word_constant(VParser *p, int64_t n) {
    return constant(p, VT_USIZE, n).wire;
}

static uint16_t word_compare(VParser *p, uint8_t cc, uint16_t a, uint16_t b) {
    return emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a, b, WIRE_NONE, 0);
}

static uint16_t word_select(VParser *p, uint16_t test, uint16_t yes, uint16_t no) {
    return emit(p, OP_MUX, FLAG_PURE, 0, yes, no, test, 0);
}

static VInt128 int128_parts(VParser *p, VValue value) {
    if (int128_type(value.type))
        return (VInt128){load_field(p, value, &(VField){.type = VT_USIZE}).wire,
                         load_field(p, value, &(VField){.type = VT_USIZE, .offset = 8}).wire};
    uint16_t hi = unsigned_integer(underlying(value.type)) ? word_constant(p, 0)
        : op(p, OP_ASR, value.wire, word_constant(p, 63));
    return (VInt128){value.wire, hi};
}

static VValue int128_value(VParser *p, VType type, VInt128 bits) {
    VValue result = new_record(p, type);
    store_field(p, result, &(VField){.type = VT_USIZE}, (VValue){.type = VT_USIZE, .wire = bits.lo});
    store_field(p, result, &(VField){.type = VT_USIZE, .offset = 8}, (VValue){.type = VT_USIZE, .wire = bits.hi});
    return result;
}

static VValue int128_literal(VParser *p, VType type, __uint128_t bits) {
    return int128_value(p, type, (VInt128){word_constant(p, (int64_t)bits), word_constant(p, (int64_t)(bits >> 64))});
}

static VValue widen_integer(VParser *p, VType type, VValue value) {
    return int128_value(p, type, int128_parts(p, value));
}

static uint16_t unsigned_product_high(VParser *p, uint16_t a, uint16_t b) {
    uint16_t high = op(p, OP_SMULH, a, b), shift = word_constant(p, 63);
    /* Correct the signed high half for each input with its top bit set. */
    high = op(p, OP_ADD, high, op(p, OP_AND, op(p, OP_ASR, a, shift), b));
    return op(p, OP_ADD, high, op(p, OP_AND, op(p, OP_ASR, b, shift), a));
}

static VInt128 int128_add_sub(VParser *p, uint8_t code, VInt128 a, VInt128 b) {
    uint16_t low = op(p, code, a.lo, b.lo);
    uint16_t carry = code == OP_ADD ? word_compare(p, CC_LO, low, a.lo) : word_compare(p, CC_LO, a.lo, b.lo);
    return (VInt128){low, op(p, code, op(p, code, a.hi, b.hi), carry)};
}

static VInt128 int128_negate(VParser *p, VInt128 a) {
    uint16_t zero = word_constant(p, 0);
    return int128_add_sub(p, OP_SUB, (VInt128){zero, zero}, a);
}

static VValue int128_compare(VParser *p, uint8_t cc, VValue left, VValue right) {
    VInt128 a = int128_parts(p, left), b = int128_parts(p, right);
    bool uns = underlying(left.type) == VT_U128 || underlying(right.type) == VT_U128;
    uint16_t same = word_compare(p, CC_EQ, a.hi, b.hi);
    uint16_t result;
    if (cc == CC_EQ || cc == CC_NE) {
        result = op(p, OP_AND, same, word_compare(p, CC_EQ, a.lo, b.lo));
        if (cc == CC_NE) result = op(p, OP_LNOT, result, WIRE_NONE);
    } else {
        if (cc == CC_GT || cc == CC_GE) {
            VInt128 swap = a;
            a = b;
            b = swap;
        }
        uint16_t low = word_compare(p, cc == CC_LT || cc == CC_GT ? CC_LO : CC_LS, a.lo, b.lo);
        result = word_select(p, same, low, word_compare(p, uns ? CC_LO : CC_LT, a.hi, b.hi));
    }
    return (VValue){.type = VT_BOOL, .wire = result};
}

static VValue int128_shift(VParser *p, uint8_t code, VValue left, VValue right, int at) {
    VInt128 a = int128_parts(p, left), b = int128_parts(p, right);
    uint16_t zero = word_constant(p, 0), width = word_constant(p, 64);
    uint16_t count = word_select(p, b.hi, word_constant(p, -1), b.lo);
    if (!int128_type(left.type))
        return shift_integer(p, code, left, (VValue){.type = VT_USIZE, .wire = count}, at);
    bool lshift = code == OP_SHL;
    bool signed_shift = code == OP_ASR && underlying(left.type) == VT_I128;
    uint8_t shift = lshift ? OP_SHL : signed_shift ? OP_ASR : OP_LSR;
    uint16_t first = lshift ? a.lo : a.hi, second = lshift ? a.hi : a.lo;
    uint16_t fill = signed_shift ? op(p, OP_ASR, first, word_constant(p, 63)) : zero;
    uint16_t n = op(p, OP_AND, count, word_constant(p, 63));
    uint16_t other = op(p, OP_AND, op(p, OP_NEG, n, WIRE_NONE), word_constant(p, 63));
    uint16_t small = word_compare(p, CC_LO, count, width);
    uint16_t in_range = word_compare(p, CC_LO, count, word_constant(p, 128));
    uint16_t shifted = op(p, shift, first, n);
    uint16_t cross = word_select(p, n, op(p, lshift ? OP_LSR : OP_SHL, first, other), zero);
    uint16_t combined = op(p, OP_OR, op(p, lshift ? OP_SHL : OP_LSR, second, n), cross);
    first = word_select(p, small, shifted, fill);
    second = word_select(p, small, combined, word_select(p, in_range, shifted, fill));
    VInt128 result = lshift ? (VInt128){first, second} : (VInt128){second, first};
    return int128_value(p, code == OP_LSR ? VT_U128 : left.type, result);
}

static VInt128 int128_with_sign(VParser *p, VInt128 a, uint16_t negative) {
    VInt128 negated = int128_negate(p, a);
    return (VInt128){word_select(p, negative, negated.lo, a.lo), word_select(p, negative, negated.hi, a.hi)};
}

/* Normalize into a single word, retaining a sticky bit for discarded
 * digits. The target's unsigned conversion then rounds exactly once. */
static VValue int128_to_float(VParser *p, VType type, VValue value, int at) {
    VType target = type;
    type = underlying(type);
    VInt128 a = int128_parts(p, value);
    uint16_t zero = word_constant(p, 0), one = word_constant(p, 1), mask = word_constant(p, 63);
    uint16_t sign = zero;
    if (underlying(value.type) == VT_I128) {
        sign = op(p, OP_LSR, a.hi, mask);
        a = int128_with_sign(p, a, sign);
    }
    uint16_t leading = op(p, OP_CLZ, a.hi, WIRE_NONE), width = word_constant(p, 64);
    uint16_t n = op(p, OP_SUB, width, leading);
    uint16_t left = op(p, OP_AND, leading, mask), right = op(p, OP_AND, n, mask);
    uint16_t low = word_select(p, word_compare(p, CC_EQ, n, width), zero, op(p, OP_LSR, a.lo, right));
    uint16_t sticky = word_compare(p, CC_NE, op(p, OP_SHL, a.lo, left), zero);
    uint16_t top = op(p, OP_OR, op(p, OP_SHL, a.hi, left), op(p, OP_OR, low, sticky));
    uint16_t bits = word_select(p, word_compare(p, CC_EQ, a.hi, zero), a.lo, top);
    VValue result = coerce(p, type, (VValue){.type = VT_USIZE, .wire = bits}, at, false);
    /* Both scale factors fit in a signed word even for n == 64. */
    uint16_t half = op(p, OP_LSR, n, one);
    uint16_t x = op(p, OP_SHL, one, half), y = op(p, OP_SHL, one, op(p, OP_SUB, n, half));
    if (underlying(value.type) == VT_I128) x = word_select(p, sign, op(p, OP_SUB, zero, x), x);
    VValue factor = coerce(p, type, (VValue){.type = VT_I64, .wire = x}, at, false);
    VValue rest = coerce(p, type, (VValue){.type = VT_I64, .wire = y}, at, false);
    result = float_op(p, OP_FMUL, result, float_op(p, OP_FMUL, factor, rest.wire).wire);
    result.type = target;
    return result;
}

static VValue float_to_int128(VParser *p, VType type, VValue value, int at) {
    value.type = underlying(value.type);
    value = coerce(p, VT_F64, value, at, false);
    VValue magnitude = float_op(p, OP_FABS, value, WIRE_NONE);
    VValue scale = float_constant(p, VT_F64, 0x1p64);
    VValue high = coerce(p, VT_USIZE, float_op(p, OP_FDIV, magnitude, scale.wire), at, true);
    VValue base = float_op(p, OP_FMUL, coerce(p, VT_F64, high, at, false), scale.wire);
    VValue low = coerce(p, VT_USIZE, float_op(p, OP_FSUB, magnitude, base.wire), at, true);
    uint16_t negative = compare(p, CC_LT, value, float_constant(p, VT_F64, 0.0)).wire;
    return int128_value(p, type, int128_with_sign(p, (VInt128){low.wire, high.wire}, negative));
}

static void write_word_slot(VParser *p, uint16_t slot, uint16_t wire) {
    write_slot(p, slot, (VValue){.type = VT_USIZE, .wire = wire});
}

/* Shift one dividend bit into the remainder, then replace that bit with
 * the next quotient bit. Work with magnitudes so min_i128 / -1 wraps. */
static VInt128 int128_divide(VParser *p, VInt128 a, VInt128 b, bool is_signed, bool remainder) {
    uint16_t zero = word_constant(p, 0), one = word_constant(p, 1), top = word_constant(p, 63);
    guard_or_panic(p, op(p, OP_OR, b.lo, b.hi), "division by zero");
    uint16_t sign = zero;
    if (is_signed) {
        uint16_t sa = op(p, OP_LSR, a.hi, top), sb = op(p, OP_LSR, b.hi, top);
        a = int128_with_sign(p, a, sa);
        b = int128_with_sign(p, b, sb);
        sign = remainder ? sa : op(p, OP_XOR, sa, sb);
    }
    uint16_t qlo = typed_slot(p, VT_USIZE), qhi = typed_slot(p, VT_USIZE);
    uint16_t rlo = typed_slot(p, VT_USIZE), rhi = typed_slot(p, VT_USIZE);
    uint16_t count = typed_slot(p, VT_USIZE);
    write_word_slot(p, qlo, a.lo);
    write_word_slot(p, qhi, a.hi);
    write_word_slot(p, rlo, zero);
    write_word_slot(p, rhi, zero);
    write_word_slot(p, count, word_constant(p, 128));
    uint32_t loop = label(p);
    mark(p, loop);
    uint16_t lo = read_slot(p, VT_USIZE, qlo).wire, hi = read_slot(p, VT_USIZE, qhi).wire;
    uint16_t low = read_slot(p, VT_USIZE, rlo).wire, high = read_slot(p, VT_USIZE, rhi).wire;
    VInt128 r = {
        op(p, OP_OR, op(p, OP_SHL, low, one), op(p, OP_LSR, hi, top)),
        op(p, OP_OR, op(p, OP_SHL, high, one), op(p, OP_LSR, low, top)),
    };
    uint16_t take = word_select(p, word_compare(p, CC_EQ, r.hi, b.hi),
                                word_compare(p, CC_HS, r.lo, b.lo), word_compare(p, CC_HI, r.hi, b.hi));
    VInt128 reduced = int128_add_sub(p, OP_SUB, r, b);
    write_word_slot(p, rlo, word_select(p, take, reduced.lo, r.lo));
    write_word_slot(p, rhi, word_select(p, take, reduced.hi, r.hi));
    write_word_slot(p, qlo, op(p, OP_OR, op(p, OP_SHL, lo, one), take));
    write_word_slot(p, qhi, op(p, OP_OR, op(p, OP_SHL, hi, one), op(p, OP_LSR, lo, top)));
    uint16_t next = op(p, OP_SUB, read_slot(p, VT_USIZE, count).wire, one);
    write_word_slot(p, count, next);
    branch(p, OP_BRNZ, next, loop);
    VInt128 result = {read_slot(p, VT_USIZE, remainder ? rlo : qlo).wire,
                      read_slot(p, VT_USIZE, remainder ? rhi : qhi).wire};
    return is_signed ? int128_with_sign(p, result, sign) : result;
}

static VValue int128_binary(VParser *p, uint8_t code, VValue left, VValue right, int at) {
    if (code == OP_SHL || code == OP_ASR || code == OP_LSR) return int128_shift(p, code, left, right, at);
    VType type = int128_type(left.type) ? left.type : right.type;
    VInt128 a = int128_parts(p, left), b = int128_parts(p, right), result;
    switch (code) {
    case OP_ADD: case OP_SUB:
        result = int128_add_sub(p, code, a, b);
        break;
    case OP_AND: case OP_OR: case OP_XOR:
        result = (VInt128){op(p, code, a.lo, b.lo), op(p, code, a.hi, b.hi)};
        break;
    case OP_SDIV: case OP_SMOD:
        result = int128_divide(p, a, b, underlying(type) == VT_I128, code == OP_SMOD);
        break;
    case OP_MUL: {
        uint16_t cross = op(p, OP_ADD, op(p, OP_MUL, a.hi, b.lo), op(p, OP_MUL, a.lo, b.hi));
        result.lo = op(p, OP_MUL, a.lo, b.lo);
        result.hi = op(p, OP_ADD, unsigned_product_high(p, a.lo, b.lo), cross);
        break;
    }
    default: cf_die(at, "V: unsupported 128-bit operator");
    }
    return int128_value(p, type, result);
}
