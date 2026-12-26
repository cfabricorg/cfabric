/* Native BigInts share the ownership convention of boxed JS values.
 * Small values are by far the common case (BigInt64 and 128-bit math), so
 * four-limb boxes are recycled through the shared freelist in the prelude. */
static CfTsBigInt *bi_new(size_t words) {
    CfTsBigInt *b;
    uint32_t capacity;
    if (words > 0x7ffffff) cf_ts_core_error("BigInt size limit exceeded");
    capacity = words <= 4 ? 4 : (uint32_t)words;
    if (capacity == 4 && cf_ts_bigint_pool) {
        b = cf_ts_bigint_pool;
        cf_ts_bigint_pool = *(CfTsBigInt **)b;
        cf_ts_bigint_pool_count--;
    } else {
        b = malloc(sizeof(CfTsBigInt) + capacity * sizeof(uint32_t));
        if (!b) cf_ts_core_error("cannot allocate BigInt");
    }
    memset(b, 0, sizeof(CfTsBigInt) + capacity * sizeof(uint32_t));
    b->box.lifetime.refs = 1;
    b->box.tag = CF_TS_BIGINT;
    b->capacity = capacity;
    return b;
}

static void bi_drop(CfTsBigInt *b) {
    if (b->capacity == 4 && cf_ts_bigint_pool_count < CF_TS_BIGINT_POOL_LIMIT) {
        *(CfTsBigInt **)b = cf_ts_bigint_pool;
        cf_ts_bigint_pool = b;
        cf_ts_bigint_pool_count++;
        return;
    }
    free(b);
}

static CfTsBigInt *bi_new_small(void) {
    CfTsBigInt *b;
    if (cf_ts_bigint_pool) {
        b = cf_ts_bigint_pool;
        cf_ts_bigint_pool = *(CfTsBigInt **)b;
        cf_ts_bigint_pool_count--;
    } else {
        b = malloc(sizeof(CfTsBigInt) + 4 * sizeof(uint32_t));
        if (!b) cf_ts_core_error("cannot allocate BigInt");
    }
    b->box.lifetime.refs = 1;
    b->box.tag = CF_TS_BIGINT;
    b->capacity = 4;
    return b;
}

#define bi_alloc_small bi_new_small
typedef CfTsBigInt CfBigInt;
#include "../bigint/bigint.h"

/* Numeric helpers return a null placeholder on the exceptional edge. The
 * frontend releases the arguments before branching to the nearest catch. */
static void *bi_error(const char *name, const char *message) {
    CfTsAny *error;
    if (!cf_ts_guard_depth) cf_ts_core_error(message);
    error = cf_ts_native_error(name, message);
    __cf_ts_raise(error, false);
    return 0;
}

void __cf_ts_expect_bigint(const CfTsAny *value) {
    cf_ts_core_expect_tag(value, CF_TS_BIGINT, "bigint");
}

static CfTsBigInt *bi_parse(const CfTsString *s) {
    size_t i = 0, end = s->length;
    unsigned radix = 10, negative = 0;
    CfTsBigInt *b;
    while (i < end && cf_ts_trim_space(s->text[i])) i++;
    while (end > i && cf_ts_trim_space(s->text[end - 1])) end--;
    if (i == end) return bi_new(0);
    if (s->text[i] == '-' || s->text[i] == '+') {
        negative = s->text[i] == '-';
        i++;
    } else if (end - i >= 2 && s->text[i] == '0' && bi_prefix(s->text[i + 1])) {
        radix = bi_prefix(s->text[i + 1]);
        i += 2;
    }
    if (i == end) return bi_error("SyntaxError", "invalid BigInt string");
    b = bi_new((end - i + 7) / 8);
    while (i < end) {
        unsigned digit = bi_digit(s->text[i++]);
        if (digit >= radix) {
            bi_drop(b);
            return bi_error("SyntaxError", "invalid BigInt string");
        }
        bi_append(b, radix, digit);
    }
    if (b->length) b->negative = negative;
    return b;
}

/* Decode the exact represented integer, including doubles outside int64_t. */
static CfTsBigInt *bi_from_double(double n) {
    uint64_t bits, significand;
    int exponent, i;
    CfTsBigInt *b;
    if (n == 0) return bi_new(0);
    memcpy(&bits, &n, 8);
    exponent = (int)((bits >> 52) & 2047) - 1023;
    significand = (bits & 0xfffffffffffffULL) | 0x10000000000000ULL;
    if (exponent < 0 || exponent > 1023 ||
        (exponent < 52 && (significand & ((1ULL << (52 - exponent)) - 1))))
        return bi_error("RangeError", "BigInt requires an integer");
    if (exponent <= 63) return bi_small(exponent <= 52 ? significand >> (52 - exponent) :
                                       significand << (exponent - 52), (uint32_t)(bits >> 63));
    b = bi_new(1 + exponent / 32);
    b->negative = (uint32_t)(bits >> 63);
    b->length = 1 + exponent / 32;
    for (i = 0; i <= 52 && i <= exponent; i++) {
        unsigned bit = exponent - i;
        if ((significand >> (52 - i)) & 1)
            b->words[bit / 32] |= 1u << (bit % 32);
    }
    return b;
}

CfTsAny *__cf_ts_bigint_from_u64(uint64_t value) {
    return (CfTsAny *)bi_small(value, 0);
}

CfTsAny *__cf_ts_bigint(CfTsAny *value) {
    if (value->tag == CF_TS_BIGINT) return __cf_ts_any_retain(value);
    if (value->tag == CF_TS_NUMBER) return (CfTsAny *)bi_from_double(value->as.number);
    if (value->tag == CF_TS_BOOLEAN) return (CfTsAny *)bi_from_double(value->as.boolean ? 1.0 : 0.0);
    if (value->tag == CF_TS_STRING) return (CfTsAny *)bi_parse(value->as.string);
    return bi_error("TypeError", "cannot convert value to BigInt");
}

CfTsString *__cf_ts_bigint_text(const CfTsAny *value, double radix) {
    const CfTsBigInt *b = (const CfTsBigInt *)value;
    CfTsString *s;
    uint32_t *copy;
    size_t i, n = 0;
    uint32_t length;
    if (!(radix >= 2 && radix < 37))
        return bi_error("RangeError", "BigInt radix must be between 2 and 36");
    if (value->tag == CF_TS_NUMBER) {
        double x = value->as.number;
        uint64_t bits;
        memcpy(&bits, &x, 8);
        if ((uint32_t)radix == 10 || ((bits >> 52) & 2047) == 2047) {
            CfTsStringPart part;
            part.kind = CF_TS_PART_ANY;
            part.value.any = value;
            return __cf_ts_join_parts(&part, 1);
        }
        /* Integer addresses fit in a register. Convert them directly into
         * the string buffer without allocating a temporary BigInt. */
        if (x >= -9007199254740991.0 && x <= 9007199254740991.0 && (long long)x == x) {
            uint64_t magnitude = (uint64_t)(long long)(x < 0 ? -x : x);
            uint32_t base = (uint32_t)radix;
            uint16_t digits[54];
            do {
                uint32_t d = (uint32_t)(magnitude % base);
                digits[n++] = d < 10 ? '0' + d : 'a' + d - 10;
                magnitude /= base;
            } while (magnitude);
            if (x < 0) digits[n++] = '-';
            s = cf_ts_new_string(n);
            for (i = 0; i < n; i++) s->text[i] = digits[n - i - 1];
            return s;
        }
        CfTsBigInt *wide = bi_from_double(x);
        if (!wide) return 0;
        s = __cf_ts_bigint_text((CfTsAny *)wide, radix);
        bi_drop(wide);
        return s;
    }
    __cf_ts_expect_bigint(value);
    length = b->length;
    if (!length) {
        s = cf_ts_new_string(1);
        s->text[0] = '0';
        return s;
    }
    copy = malloc(length * sizeof(uint32_t));
    if (!copy) cf_ts_core_error("cannot format BigInt");
    memcpy(copy, b->words, length * sizeof(uint32_t));
    s = cf_ts_new_string((size_t)length * 32 + 1);
    while (length) {
        uint32_t d = bi_div_small(copy, length, (uint32_t)radix);
        s->text[n++] = d < 10 ? '0' + d : 'a' + d - 10;
        if (!copy[length - 1]) length--;
    }
    free(copy);
    if (b->negative) s->text[n++] = '-';
    for (i = 0; i < n / 2; i++) {
        uint16_t c = s->text[i];
        s->text[i] = s->text[n - i - 1];
        s->text[n - i - 1] = c;
    }
    cf_ts_shrink_string(s, n);
    return s;
}

CfTsString *__cf_ts_value_text(CfTsAny *value);

static bool cf_ts_needs_primitive(const CfTsAny *value) {
    return value->tag == CF_TS_ARRAY || value->tag == CF_TS_OBJECT || value->tag == CF_TS_BUFFER;
}

double __cf_ts_number(const CfTsAny *value) {
    const CfTsBigInt *b;
    CfTsString *digits;
    char text[315];
    size_t i;
    double result;
    if (value->tag == CF_TS_STRING) {
        CfTsString *s = __cf_ts_string_trim(value->as.string);
        char *buf = malloc(s->length + 1), *end;
        if (!buf) cf_ts_core_error("cannot convert string to number");
        for (i = 0; i < s->length; i++) buf[i] = s->text[i] < 128 ? (char)s->text[i] : '?';
        buf[i] = 0;
        result = strtod(buf, &end);
        if (end != buf + i) result = 0.0 / 0.0;
        free(buf);
        __cf_ts_string_release(s);
        return result;
    }
    if (cf_ts_needs_primitive(value)) {
        CfTsString *text = __cf_ts_value_text((CfTsAny *)value);
        if (!text) return 0.0 / 0.0;
        CfTsAny *primitive = cf_ts_box_owned_string(text);
        result = __cf_ts_number(primitive);
        __cf_ts_any_release(primitive);
        return result;
    }
    if (value->tag != CF_TS_BIGINT) return cf_ts_core_numeric(value);
    b = (const CfTsBigInt *)value;
    if (!b->length) return 0;
    if (b->length <= 2 && !(bi_word(b) >> 63)) {
        result = (double)(long long)bi_word(b);
        return b->negative ? -result : result;
    }
    if (b->length > 32) return b->negative ? -1.0 / 0.0 : 1.0 / 0.0;
    /* Use strtod's single rounding for all 1024 possible significant bits. */
    digits = __cf_ts_bigint_text(value, 10);
    for (i = 0; i < digits->length; i++) text[i] = (char)digits->text[i];
    text[i] = 0;
    __cf_ts_string_release(digits);
    return strtod(text, 0);
}

static CfTsString *cf_ts_custom_text(CfTsAny *value, CfTsAny *method, CfTsAny *arg) {
    CfTsAny *result = cf_ts_call_instance(value, method, arg, 0);
    if (!result) return 0;
    if (result->tag != CF_TS_STRING) {
        __cf_ts_any_release(result);
        return bi_error("TypeError", "toString must return a string");
    }
    CfTsString *text = __cf_ts_string_retain(result->as.string);
    __cf_ts_any_release(result);
    return text;
}

CfTsAny *__cf_ts_interpolate(CfTsAny *value) {
    if (value->tag == CF_TS_OBJECT) {
        CfTsAny *method = cf_ts_instance_method(value, "toString");
        if (method) {
            CfTsString *text = cf_ts_custom_text(value, method, 0);
            return text ? cf_ts_box_owned_string(text) : 0;
        }
    }
    return __cf_ts_any_retain(value);
}

CfTsString *__cf_ts_value_text(CfTsAny *value) {
    CfTsStringPart part;
    if (value->tag == CF_TS_OBJECT) {
        CfTsAny *method = cf_ts_instance_method(value, "toString");
        if (method) return cf_ts_custom_text(value, method, 0);
    }
    if (value->tag == CF_TS_BUFFER) return __cf_ts_buffer_text(value);
    if (value->tag == CF_TS_BIGINT) return __cf_ts_bigint_text(value, 10);
    if (__cf_ts_nullish(value)) cf_ts_core_error("cannot call toString on null or undefined");
    part.kind = CF_TS_PART_ANY;
    part.value.any = value;
    return __cf_ts_join_parts(&part, 1);
}

/* A numeric argument is a radix only on numeric receivers. */
CfTsString *__cf_ts_value_text_arg(CfTsAny *value, double arg) {
    if (value->tag == CF_TS_BIGINT || value->tag == CF_TS_NUMBER)
        return __cf_ts_bigint_text(value, arg);
    CfTsAny *method = cf_ts_instance_method(value, "toString");
    if (!method) return __cf_ts_value_text(value);
    CfTsAny *boxed = __cf_ts_any_from_number(arg);
    CfTsString *text = cf_ts_custom_text(value, method, boxed);
    __cf_ts_any_release(boxed);
    return text;
}

double fmod(double x, double y);
double pow(double x, double y);

static uint32_t bi_uint32(double x) {
    uint64_t bits;
    memcpy(&bits, &x, 8);
    if (((bits >> 52) & 2047) == 2047) return 0;
    return (uint32_t)(long long)fmod(x, 4294967296.0);
}

/* Number shifts use a masked 5-bit count and a single 32-bit word. */
double __cf_ts_bitwise(double left, double right, long long op) {
    uint32_t x = bi_uint32(left), y = bi_uint32(right), n = y & 31;
    if (op == 'U') return (double)(x >> n);
    if (op == 'R') return (double)((int32_t)x >> n);
    if (op == 'L') x <<= n;
    else if (op == '&') x &= y;
    else if (op == '|') x |= y;
    else if (op == '^') x ^= y;
    else x = ~x;
    return (double)(int32_t)x;
}

CfTsAny *__cf_ts_arithmetic(const CfTsAny *left, const CfTsAny *right, long long op) {
    double x, y;
    if (left->tag == CF_TS_BIGINT || right->tag == CF_TS_BIGINT) {
        CfTsBigInt *r;
        if (left->tag != right->tag) return bi_error("TypeError", "cannot mix BigInt and number");
        if (op == 'A') return bi_error("TypeError", "BigInt does not support unary plus");
        if (op == 'U') return bi_error("TypeError", "BigInt does not support unsigned right shift");
        if (op == 'I' || op == 'D') {
            CfTsBigInt *one = bi_small(1, 0);
            r = bi_add((const CfTsBigInt *)left, one, op == 'D');
            bi_drop(one);
        } else r = bi_calc((int)op, (const CfTsBigInt *)left, (const CfTsBigInt *)right);
        if (!r && op == 'P') return bi_error("RangeError", "BigInt exponent is negative or too large");
        if (!r && (op == 'L' || op == 'R')) return bi_error("RangeError", "BigInt shift is too large");
        if (!r) return bi_error("RangeError", "BigInt division by zero");
        return (CfTsAny *)r;
    }
    if (op == 'A') return __cf_ts_any_from_number(__cf_ts_number(left));
    /* Dynamic operators use ToNumber. Strict unboxing is reserved for
     * typed ABI boundaries and must not reject an absent property here. */
    x = left->tag == CF_TS_NUMBER ? left->as.number : __cf_ts_number(left);
    if (op == 'N') return __cf_ts_any_from_number(-x);
    if (op == 'I') return __cf_ts_any_from_number(x + 1);
    if (op == 'D') return __cf_ts_any_from_number(x - 1);
    if (op == '~') return __cf_ts_any_from_number(__cf_ts_bitwise(x, 0, op));
    y = right->tag == CF_TS_NUMBER ? right->as.number : __cf_ts_number(right);
    if (op == '-') return __cf_ts_any_from_number(x - y);
    if (op == '*') return __cf_ts_any_from_number(x * y);
    if (op == 'P') return __cf_ts_any_from_number(pow(x, y));
    if (op == '/') return __cf_ts_any_from_number(x / y);
    if (op == '%') {
        if (x >= -9007199254740991.0 && x <= 9007199254740991.0 &&
            y >= -9007199254740991.0 && y <= 9007199254740991.0) {
            long long a = (long long)x, b = (long long)y;
            if ((double)a == x && (double)b == y && b != 0) {
                double r = (double)(a % b);
                if (r == 0 && 1.0 / x < 0) r = -0.0;
                return __cf_ts_any_from_number(r);
            }
        }
        return __cf_ts_any_from_number(fmod(x, y));
    }
    return __cf_ts_any_from_number(__cf_ts_bitwise(x, y, op));
}

/* Compare the integer part exactly. Only doubles below 2^52 can have
 * a fractional part, and those can be truncated safely in a native word. */
static double bi_compare_number(const CfTsBigInt *a, double n) {
    CfTsBigInt *b;
    int order;
    double whole = n;
    if (n != n) return n;
    if (n > 1.7976931348623157e308) return -1;
    if (n < -1.7976931348623157e308) return 1;
    if (n > -4503599627370496.0 && n < 4503599627370496.0) whole = (double)(long long)n;
    b = bi_from_double(whole);
    order = bi_compare(a, b);
    bi_drop(b);
    if (order) return order;
    if (n == whole) return 0;
    return n < whole ? 1 : -1;
}

/* String order is lexicographic on UTF-16 code units, independent of
 * locale and host byte order. */
double __cf_ts_string_compare(const CfTsString *a, const CfTsString *b) {
    size_t n = a->length < b->length ? a->length : b->length;
    for (size_t i = 0; i < n; i++)
        if (a->text[i] != b->text[i]) return a->text[i] < b->text[i] ? -1 : 1;
    if (a->length == b->length) return 0;
    return a->length < b->length ? -1 : 1;
}

double __cf_ts_numeric_compare(const CfTsAny *left, const CfTsAny *right) {
    double a, b;
    if (left->tag == CF_TS_NUMBER && right->tag == CF_TS_NUMBER) {
        a = left->as.number;
        b = right->as.number;
        return a == b ? 0.0 : a - b;
    }
    /* Array and ordinary object conversions can turn both operands into
     * strings. Choose lexical ordering only after those conversions. */
    bool first = cf_ts_needs_primitive(left);
    if (first || cf_ts_needs_primitive(right)) {
        const CfTsAny *value = first ? left : right;
        CfTsString *text = __cf_ts_value_text((CfTsAny *)value);
        if (!text) return 0.0 / 0.0;
        CfTsAny *primitive = cf_ts_box_owned_string(text);
        double order = first ? __cf_ts_numeric_compare(primitive, right)
                             : __cf_ts_numeric_compare(left, primitive);
        __cf_ts_any_release(primitive);
        return order;
    }
    if (left->tag == CF_TS_STRING && right->tag == CF_TS_STRING)
        return __cf_ts_string_compare(left->as.string, right->as.string);
    if (left->tag == CF_TS_BIGINT && right->tag == CF_TS_BIGINT)
        return bi_compare((const CfTsBigInt *)left, (const CfTsBigInt *)right);
    if (left->tag == CF_TS_BIGINT)
        return bi_compare_number((const CfTsBigInt *)left, __cf_ts_number(right));
    if (right->tag == CF_TS_BIGINT)
        return -bi_compare_number((const CfTsBigInt *)right, __cf_ts_number(left));
    a = __cf_ts_number(left);
    b = __cf_ts_number(right);
    return a == b ? 0.0 : a - b;
}

CfTsAny *__cf_ts_bigint_width(double width, const CfTsAny *value, bool is_signed) {
    if (width != width) width = 0;
    if (width <= -1 || width >= 9007199254740992.0) return bi_error("RangeError", "invalid BigInt width");
    if (value->tag != CF_TS_BIGINT) return bi_error("TypeError", "expected bigint");
    return (CfTsAny *)bi_width((const CfTsBigInt *)value, (uint64_t)(long long)width, is_signed);
}

bool __cf_ts_number_test(const CfTsAny *value, bool nan) {
    if (value->tag != CF_TS_NUMBER) return false;
    uint64_t bits;
    memcpy(&bits, &value->as.number, 8);
    bits &= 0x7fffffffffffffffULL;
    return nan ? bits > 0x7ff0000000000000ULL : bits < 0x7ff0000000000000ULL;
}

bool __cf_ts_is_integer(const CfTsAny *value, bool safe) {
    double n;
    uint64_t bits;
    if (value->tag != CF_TS_NUMBER) return false;
    n = value->as.number;
    memcpy(&bits, &n, 8);
    if (((bits >> 52) & 2047) == 2047) return false;
    if (n >= 9007199254740992.0 || n <= -9007199254740992.0) return !safe;
    return (double)(long long)n == n;
}
