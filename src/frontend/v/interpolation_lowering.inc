typedef struct {
    VValue args[MAX_CALL_ARGS];
    char format[8 * MAX_CALL_ARGS];
    size_t format_len;
    uint8_t count;
} VInterpolation;

typedef struct {
    CfStr modifiers;
    char conversion;
    bool precision, plus;
    VValue width, digits;
} VInterpolationFormat;

static VValue interpolation_size(VParser *p, const char **cursor, const char *end, int at) {
    p->lex = (VLexer){.next = *cursor + 1, .token.line = at};
    v_advance(&p->lex);
    VValue value = expression(p, 1);
    if (kind(p) != ')' || p->lex.next > end) cf_die(at, "V: expected ')' after interpolation size");
    *cursor = p->lex.next;
    return coerce(p, VT_INT, value, at, false);
}

static VInterpolationFormat parse_interpolation_format(VParser *p, const char *begin, const char *end,
                                                       char modifiers[22], int at) {
    VInterpolationFormat result = {0};
    const char *cursor = begin;
    char *out = modifiers;
    bool left = false, zeros = false;
    while (cursor < end && strchr("-+0", *cursor)) {
        left |= *cursor == '-';
        result.plus |= *cursor == '+';
        zeros |= *cursor == '0';
        cursor++;
    }
    if (left) *out++ = '-';
    if (zeros && !(left && result.plus)) *out++ = '0';
    for (int field = 0; field < 2; field++) {
        if (field) {
            if (cursor == end || *cursor != '.') break;
            result.precision = true;
            *out++ = *cursor++;
        }
        if (cursor < end && *cursor == '(') {
            VValue size = interpolation_size(p, &cursor, end, at);
            if (field) result.digits = size;
            else result.width = size;
            *out++ = '*';
        } else {
            const char *digits = cursor;
            while (cursor < end && isdigit((unsigned char)*cursor)) cursor++;
            if (field && cursor == digits) cf_die(at, "V: expected digits after interpolation precision");
            if ((out - modifiers) + (cursor - digits) > 20) cf_die(at, "V: interpolation format too long");
            memcpy(out, digits, cursor - digits);
            out += cursor - digits;
        }
    }
    result.modifiers = cf_str_between(modifiers, out);
    if (cursor < end && strchr("bcdopsufFeEgGxX", *cursor)) result.conversion = *cursor++;
    if (cursor != end || cursor == begin || result.modifiers.len > 20)
        cf_die(at, "V: unsupported interpolation format");
    return result;
}

static uint8_t interpolation_sizes(VInterpolationFormat spec, VValue *args) {
    uint8_t count = 0;
    if (spec.width.type) args[count++] = spec.width;
    if (spec.digits.type) args[count++] = spec.digits;
    return count;
}

static VValue format_with_args(VParser *p, VValue format, VValue *args, uint8_t count, int at) {
    args[0] = constant(p, VT_C_STRING, 0);
    args[1] = constant(p, VT_USIZE, 0);
    args[2] = format;
    VValue length = native_call(p, "snprintf", VT_INT, args, count, 3);
    VValue valid = compare(p, CC_GE, length, constant(p, VT_INT, 0));
    guard_or_panic(p, valid.wire, "cannot format V string");
    length.type = VT_USIZE;
    args[1] = int_op(p, OP_ADD, length, constant(p, VT_USIZE, 1));
    VValue result = allocate_string(p, args[1], at);
    args[0] = result;
    native_call(p, "snprintf", VT_INT, args, count, 3);
    result.string_size = length.wire + 1;
    return result;
}

static VValue format_string(VParser *p, const char *format, VValue *args, uint8_t count, int at) {
    return format_with_args(p, string_constant(p, format), args, count, at);
}

static VValue boxed_method_text(VParser *p, VValue receiver, VToken member, VValue result) {
    if (!receiver.interface_box || result.type != VT_STRING || !cf_str_eq(member.text, CF_STR_LIT("str")))
        return result;
    VValue box = {.type = VT_POINTER, .wire = receiver.interface_box - 1};
    VValue tag = load_field(p, box, &interface_identity_field);
    uint16_t reference = op(p, OP_AND, tag.wire, constant(p, VT_INT, V_BOXED_POINTER).wire);
    VValue prefix = {.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
        string_constant(p, "&").wire, string_constant(p, "").wire, reference, 0)};
    return format_string(p, "%s%s", (VValue[5]){[3] = prefix, [4] = result}, 5, member.line);
}

/* V's fixed notation always spells positive infinity with a plus sign.
 * Select the flag before formatting so width and alignment include it. */
static VValue fixed_float_string(VParser *p, VValue value, VInterpolationFormat spec, int at) {
    char format[25];
    snprintf(format, sizeof(format), "%%+%.*s%c", CF_STR_FMT(spec.modifiers), spec.conversion);
    VValue signed_format = string_constant(p, format);
    format[1] = '%';
    VValue normal_format = string_constant(p, format + 1);
    VValue infinite = compare(p, CC_EQ, value, float_constant(p, VT_F64, INFINITY));
    VValue selected = {.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                       signed_format.wire, normal_format.wire, infinite.wire, 0)};
    VValue args[6];
    uint8_t count = 3 + interpolation_sizes(spec, args + 3);
    args[count++] = value;
    return format_with_args(p, selected, args, count, at);
}

static VValue error_string(VParser *p, VValue error, int at) {
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, "nil"));
    branch(p, OP_BRZ, error.wire, done);
    write_slot(p, result, string_constant(p, "none"));
    branch(p, OP_BRZ, load_field(p, error, &sum_tag_field).wire, done);
    VValue code = error_value(p, error, false);
    VValue message = error_value(p, error, true);
    write_slot(p, result, message);
    branch(p, OP_BRNZ, compare(p, CC_LE, code, constant(p, VT_INT, 0)).wire, done);
    VValue args[5] = {[3] = message, [4] = code};
    write_slot(p, result, format_string(p, "%s; code: %d", args, 5, at));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue interpolate_flag_enum(VParser *p, VValue value, const VNamedType *enumeration, int at) {
    VType strings = array_tag(VT_STRING, 0, at);
    VValue parts = reserve_array_literal(p, strings, enumeration->enum_count);
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    uint16_t count = typed_slot(p, VT_INT);
    write_slot(p, count, zero);
    for (size_t i = 0; i < enumeration->enum_count; i++) {
        const VEnumMember *member = &enum_members.data[enumeration->enum_first + i];
        uint32_t next = label(p);
        VValue mask = constant(p, value.type, member->value);
        branch(p, OP_BRZ, op(p, OP_AND, value.wire, mask.wire), next);
        uint32_t offset = cf_reserve_literal(member->name.len + 2);
        g_cf.str_pool[offset] = '.';
        cf_str_terminate(g_cf.str_pool + offset + 1, member->name);
        VValue index = read_slot(p, VT_INT, count);
        store_field(p, element_address(p, parts, index), &(VField){.type = VT_STRING}, literal(p, offset));
        write_slot(p, count, int_op(p, OP_ADD, index, one));
        mark(p, next);
    }
    store_field(p, parts, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, read_slot(p, VT_INT, count));
    VValue flags = join_string_values(p, parts, string_constant(p, " | "), at);
    VValue args[5] = {[3] = string_constant(p, enumeration->name), [4] = flags};
    return format_string(p, "%s{%s}", args, 5, at);
}

static VValue interpolate_enum(VParser *p, VValue value, int at) {
    for (VType type = value.type; type; type = alias_of(type)->aliased) {
        int method = find_function(p, alias_of(type)->module, CF_STR_LIT("str"), type);
        if (method < 0) continue;
        if (functions[method].param_count != 1 || functions[method].result != VT_STRING)
            cf_die(at, "V: an enum str method must take no arguments and return string");
        value.type = type;
        if (functions[method].borrow_receiver) value = borrowed_receiver(p, value, &functions[method], at);
        return invoke_function(p, method, &value, at);
    }
    const VNamedType *enumeration = enum_definition(value.type);
    if (enumeration->flag_enum) return interpolate_flag_enum(p, value, enumeration, at);

    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t end = label(p);
    for (size_t i = 0; i < enumeration->enum_count; i++) {
        const VEnumMember *member = &enum_members.data[enumeration->enum_first + i];
        uint32_t next = label(p);
        VValue matches = compare(p, CC_EQ, value, constant(p, value.type, member->value));
        branch(p, OP_BRZ, matches.wire, next);
        write_slot(p, result, literal(p, v_store_string_text(member->name, at)));
        jump(p, end);
        mark(p, next);
    }

    /* A 64-bit decimal needs at most 20 characters plus the terminator. */
    VValue buffer = stack_value(p, VT_STRING, reserve_stack(p, 21, 1));
    bool uns = unsigned_integer(enumeration->base);
    value.type = uns ? VT_USIZE : VT_I64;
    VValue args[] = {buffer, constant(p, VT_USIZE, 21),
                     string_constant(p, uns ? "%" PRIu64 : "%" PRId64), value};
    native_call(p, "snprintf", VT_INT, args, 4, 3);
    write_slot(p, result, buffer);
    mark(p, end);
    return read_slot(p, VT_STRING, result);
}

static int64_t interpolation_width(VInterpolationFormat spec, bool left, int at) {
    if (spec.width.type) cf_die(at, "V: dynamic width is unsupported for this conversion");
    int64_t width = 0;
    for (size_t i = left; i < spec.modifiers.len; i++) {
        width = width * 10 + spec.modifiers.ptr[i] - '0';
        if (width > INT32_MAX) cf_die(at, "V: interpolation width is too large");
    }
    return width;
}

static VValue interpolate_signed_base(VParser *p, VValue value, VInterpolationFormat spec, int at) {
    const char *flags = spec.modifiers.ptr;
    bool left = spec.modifiers.len && *flags == '-';
    bool zeros = spec.modifiers.len > left && flags[left] == '0';
    int64_t width = interpolation_width(spec, left, at);

    VValue zero = constant(p, VT_INT, 0), empty = string_constant(p, "");
    VValue negative = compare(p, CC_LT, value, zero);
    VValue dash = string_constant(p, "-");
    VValue sign = {.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                  dash.wire, empty.wire, negative.wire, 0)};
    VValue magnitude = {.type = VT_USIZE, .wire = op(p, OP_ABS, value.wire, WIRE_NONE)};
    VValue padding = int_op(p, OP_SUB, constant(p, VT_INT, width), negative);
    bool upper = spec.conversion == 'X', octal = spec.conversion == 'o';
    if (width && !left && !zeros) {
        /* Count the digits first so the spaces precede the sign. */
        uint16_t nonzero = op(p, OP_OR, magnitude.wire, constant(p, VT_USIZE, 1).wire);
        VValue leading = {.type = VT_INT, .wire = op(p, OP_CLZ, nonzero, WIRE_NONE)};
        VValue bits = int_op(p, OP_SUB, constant(p, VT_INT, octal ? 66 : 67), leading);
        VValue digits = int_op(p, octal ? OP_SDIV : OP_ASR, bits, constant(p, VT_INT, octal ? 3 : 2));
        padding = int_op(p, OP_SUB, padding, digits);
        VValue positive = compare(p, CC_GT, padding, zero);
        padding.wire = emit(p, OP_MUX, FLAG_PURE, 0, padding.wire, zero.wire, positive.wire, 0);
        VValue args[7] = {[3] = padding, [4] = empty, [5] = sign, [6] = magnitude};
        return format_string(p, octal ? "%*s%s%llo" : upper ? "%*s%s%llX" : "%*s%s%llx", args, 7, at);
    }
    if (!width) padding = zero;
    const char *format = octal ? (left ? "%s%-*llo" : "%s%0*llo") :
        left ? (upper ? "%s%-*llX" : "%s%-*llx") : (upper ? "%s%0*llX" : "%s%0*llx");
    VValue args[6] = {[3] = sign, [4] = padding, [5] = magnitude};
    return format_string(p, format, args, 6, at);
}

static VValue format_integer_digits(VParser *p, VValue digits, VValue end, VValue negative,
                                    VInterpolationFormat spec, int at) {
    VValue zero = constant(p, VT_INT, 0);
    bool left = spec.modifiers.len && *spec.modifiers.ptr == '-';
    bool zeros = spec.modifiers.len > left && spec.modifiers.ptr[left] == '0';
    VValue width = spec.width;
    if (!width.type && spec.modifiers.len) width = constant(p, VT_INT, interpolation_width(spec, left, at));
    VValue positive_sign = string_constant(p, spec.plus ? "+" : ""), dash = string_constant(p, "-");
    VValue sign = {.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                  dash.wire, positive_sign.wire, negative.wire, 0)};
    if (zeros && !left) {
        VValue padding = {.type = VT_INT, .wire = op(p, OP_SUB, digits.wire, end.wire)};
        padding = int_op(p, OP_ADD, padding, width);
        negative.type = VT_INT;
        padding = int_op(p, OP_SUB, padding, spec.plus ? constant(p, VT_INT, 1) : negative);
        VValue positive = compare(p, CC_GT, padding, zero);
        padding.wire = emit(p, OP_MUX, FLAG_PURE, 0, padding.wire, zero.wire, positive.wire, 0);
        VValue args[7] = {[3] = sign, [4] = padding, [5] = zero, [6] = digits};
        return format_string(p, "%s%.*d%s", args, 7, at);
    }
    VValue args[5] = {[3] = sign, [4] = digits};
    VValue text = format_string(p, "%s%s", args, 5, at);
    if (!width.type) return text;
    VValue padded[5] = {[3] = width, [4] = text};
    return format_string(p, left ? "%-*s" : "%*s", padded, 5, at);
}

/* V rounds the shortest round-tripping decimal, then fills unused
 * fractional places with zeroes. Formatting the raw binary fraction
 * with %f instead exposes extra digits at high precision. */
static VValue fixed_decimal(VParser *p, int convert, VValue mantissa, VValue exponent,
                            VValue places, bool trim, int at) {
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    VValue ten = constant(p, VT_USIZE, 10);
    uint16_t coefficient = typed_slot(p, VT_USIZE), scale = slot(p);
    uint32_t rounded = label(p), drop = label(p);
    write_slot(p, coefficient, constant(p, VT_USIZE, 0));
    write_slot(p, scale, zero);
    branch(p, OP_BRZ, op(p, OP_OR, mantissa.wire, exponent.wire), rounded);
    VValue decimal = invoke_function(p, convert, (VValue[]){mantissa, exponent}, at);
    const VRecord *record = record_of(decimal.type);
    VValue m = load_field(p, decimal, &record->fields[0]);
    VValue e = load_field(p, decimal, &record->fields[1]);
    write_slot(p, coefficient, m);
    write_slot(p, scale, e);

    /* Discard digits from the right. Only the last discarded digit
     * determines whether to carry into the retained portion. */
    mark(p, drop);
    m = read_slot(p, VT_USIZE, coefficient);
    e = read_slot(p, VT_INT, scale);
    branch(p, OP_BRNZ, compare(p, CC_GE, int_op(p, OP_ADD, e, places), zero).wire, rounded);
    VValue quotient = int_op(p, OP_UDIV, m, ten);
    VValue remainder = int_op(p, OP_UMOD, m, ten);
    e = int_op(p, OP_ADD, e, one);
    write_slot(p, coefficient, quotient);
    write_slot(p, scale, e);
    branch(p, OP_BRNZ, int_op(p, OP_ADD, e, places).wire, drop);
    VValue carry = compare(p, CC_GE, remainder, constant(p, VT_USIZE, 5));
    write_slot(p, coefficient, int_op(p, OP_ADD, quotient, carry));
    mark(p, rounded);
    m = read_slot(p, VT_USIZE, coefficient);
    e = read_slot(p, VT_INT, scale);

    /* Leave at least one digit before the decimal point. */
    VValue width = int_op(p, OP_SUB, one, e);
    width.wire = word_select(p, compare(p, CC_LT, width, one).wire, one.wire, width.wire);
    VValue zeros = int_op(p, OP_ADD, places, e);
    VValue args[7] = {[3] = width, [4] = m, [5] = zeros, [6] = zero};
    VValue digits = format_string(p, "%.*llu%.*d", args, 7, at);
    VValue length = collection_length(p, digits, at);
    VValue whole = int_op(p, OP_SUB, length, places);
    if (trim) {
        VValue end = trim_edge(p, digits, string_constant(p, "0"), one, whole, length, true);
        places = int_op(p, OP_SUB, end, whole);
    }
    VValue point = string_constant(p, "."), empty = string_constant(p, "");
    point.wire = word_select(p, places.wire, point.wire, empty.wire);
    VValue fraction = {.type = VT_STRING, .wire = op(p, OP_ADD, digits.wire, whole.wire)};
    VValue parts[8] = {[3] = whole, [4] = digits, [5] = point, [6] = places, [7] = fraction};
    return format_string(p, "%.*s%s%.*s", parts, 8, at);
}

static VValue trimmed_exponent(VParser *p, VValue magnitude, VValue places, int at) {
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    places.wire = word_select(p, places.wire, int_op(p, OP_SUB, places, one).wire, zero.wire);
    VValue text = format_string(p, "%.*e", (VValue[5]){[3] = places, [4] = magnitude}, 5, at);
    VValue suffix = find_byte(p, text, constant(p, VT_BYTE, 'e'), collection_length(p, text, at));
    VValue end = {.type = VT_INT, .wire = op(p, OP_SUB, suffix.wire, text.wire)};
    end = trim_edge(p, text, string_constant(p, "0"), one, one, end, true);
    end = trim_edge(p, text, string_constant(p, "."), one, one, end, true);
    return format_string(p, "%.*s%s", (VValue[6]){[3] = end, [4] = text, [5] = suffix}, 6, at);
}

static VValue decimal_float_string(VParser *p, int convert, VValue value, VInterpolationFormat spec, int at) {
    const char *point = memchr(spec.modifiers.ptr, '.', spec.modifiers.len);
    const char *end = spec.modifiers.ptr + spec.modifiers.len;
    spec.modifiers.len = point - spec.modifiers.ptr;
    VValue places = spec.digits;
    if (!places.type) {
        VInterpolationFormat decimal = {.modifiers = cf_str_between(point + 1, end)};
        places = constant(p, VT_INT, interpolation_width(decimal, false, at));
    } else {
        VValue negative = compare(p, CC_LT, places, constant(p, VT_INT, 0));
        places.wire = word_select(p, negative.wire, constant(p, VT_INT, 6).wire, places.wire);
    }
    VValue raw = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    store_field(p, raw, &(VField){.type = VT_F64}, value);
    VValue bits = load_field(p, raw, &(VField){.type = VT_USIZE});
    VValue sign = {.type = VT_BOOL, .wire = op(p, OP_LSR, bits.wire, word_constant(p, 63))};
    VValue mantissa = {.type = VT_USIZE, .wire = op(p, OP_AND, bits.wire, word_constant(p, 0xfffffffffffff))};
    VValue exponent = {.type = VT_USIZE, .wire = op(p, OP_AND, word_constant(p, 2047),
                       op(p, OP_LSR, bits.wire, word_constant(p, 52)))};
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t finite = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_NE, exponent, constant(p, VT_USIZE, 2047)).wire, finite);
    VInterpolationFormat special = spec;
    special.conversion = spec.conversion ? spec.conversion : 'f';
    special.digits = (VValue){0};
    write_slot(p, result, fixed_float_string(p, value, special, at));
    jump(p, done);
    mark(p, finite);
    bool trim = !spec.conversion;
    uint16_t text = typed_slot(p, VT_STRING);
    uint32_t padded = label(p);
    if (trim) {
        uint32_t fixed = label(p);
        VValue magnitude = float_op(p, OP_FABS, value, WIRE_NONE);
        branch(p, OP_BRZ, op(p, OP_OR, mantissa.wire, exponent.wire), fixed);
        uint16_t small = float_compare(p, CC_LT, magnitude, float_constant(p, VT_F64, 0.00001));
        uint16_t large = float_compare(p, CC_GE, magnitude, float_constant(p, VT_F64, 999999.0));
        branch(p, OP_BRZ, op(p, OP_OR, small, large), fixed);
        write_slot(p, text, trimmed_exponent(p, magnitude, places, at));
        jump(p, padded);
        mark(p, fixed);
    }
    write_slot(p, text, fixed_decimal(p, convert, mantissa, exponent, places, trim, at));
    mark(p, padded);
    VValue digits = read_slot(p, VT_STRING, text);
    VValue limit = {.type = VT_POINTER, .wire = op(p, OP_ADD, digits.wire, collection_length(p, digits, at).wire)};
    write_slot(p, result, format_integer_digits(p, digits, limit, sign, spec, at));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue interpolate_binary(VParser *p, VValue value, VInterpolationFormat spec, int at) {
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    VValue negative = unsigned_integer(value.type) ? constant(p, VT_BOOL, false) : compare(p, CC_LT, value, zero);
    VValue magnitude = {.type = VT_USIZE, .wire = unsigned_integer(value.type) ? value.wire
        : op(p, OP_ABS, value.wire, WIRE_NONE)};
    VValue buffer = stack_value(p, VT_STRING, reserve_stack(p, 65, 1));
    VValue end = record_at(p, buffer, VT_POINTER, 64);
    store_field(p, end, &(VField){.type = VT_BYTE}, zero);
    uint16_t remaining = typed_slot(p, VT_USIZE), cursor = typed_slot(p, VT_POINTER);
    write_slot(p, remaining, magnitude);
    write_slot(p, cursor, end);
    uint32_t digit = label(p);
    mark(p, digit);
    VValue bits = read_slot(p, VT_USIZE, remaining);
    VValue address = read_slot(p, VT_POINTER, cursor);
    address.wire = op(p, OP_SUB, address.wire, one.wire);
    VValue byte = {.type = VT_BYTE, .wire = op(p, OP_ADD, op(p, OP_AND, bits.wire, one.wire),
                                               constant(p, VT_INT, '0').wire)};
    store_field(p, address, &(VField){.type = VT_BYTE}, byte);
    write_slot(p, cursor, address);
    bits.wire = op(p, OP_LSR, bits.wire, one.wire);
    write_slot(p, remaining, bits);
    branch(p, OP_BRNZ, bits.wire, digit);
    VValue digits = read_slot(p, VT_STRING, cursor);
    return format_integer_digits(p, digits, end, negative, spec, at);
}

/* Each step divides four base-2^32 digits. A remainder smaller than
 * the output base fits above the next digit in one native register. */
static VValue int128_digits(VParser *p, VValue value, VValue base, VInterpolationFormat spec, int at) {
    VInt128 a = int128_parts(p, value);
    VValue negative = constant(p, VT_BOOL, false);
    if (underlying(value.type) == VT_I128 && (!spec.conversion || spec.conversion == 'd' || spec.conversion == 's')) {
        negative.wire = op(p, OP_LSR, a.hi, word_constant(p, 63));
        a = int128_with_sign(p, a, negative.wire);
    }
    VValue buffer = stack_value(p, VT_STRING, reserve_stack(p, 129, 1));
    VValue end = record_at(p, buffer, VT_POINTER, 128);
    store_field(p, end, &(VField){.type = VT_BYTE}, constant(p, VT_BYTE, 0));
    uint16_t lo = typed_slot(p, VT_USIZE), hi = typed_slot(p, VT_USIZE), cursor = typed_slot(p, VT_POINTER);
    write_word_slot(p, lo, a.lo);
    write_word_slot(p, hi, a.hi);
    write_slot(p, cursor, end);
    uint16_t shift = word_constant(p, 32), mask = word_constant(p, UINT32_MAX);
    uint32_t loop = label(p);
    mark(p, loop);
    uint16_t words[] = {read_slot(p, VT_USIZE, hi).wire, read_slot(p, VT_USIZE, lo).wire};
    uint16_t rem = word_constant(p, 0);
    for (unsigned i = 0; i < 2; i++) {
        uint16_t q = word_constant(p, 0);
        for (unsigned j = 0; j < 2; j++) {
            uint16_t part = j ? op(p, OP_AND, words[i], mask) : op(p, OP_LSR, words[i], shift);
            uint16_t dividend = op(p, OP_OR, op(p, OP_SHL, rem, shift), part);
            uint16_t digit = op(p, OP_UDIV, dividend, base.wire);
            rem = op(p, OP_SUB, dividend, op(p, OP_MUL, digit, base.wire));
            q = op(p, OP_OR, op(p, OP_SHL, q, shift), digit);
        }
        words[i] = q;
    }
    write_word_slot(p, hi, words[0]);
    write_word_slot(p, lo, words[1]);
    uint16_t offset = word_select(p, word_compare(p, CC_LO, rem, word_constant(p, 10)),
                                  word_constant(p, '0'), word_constant(p, (spec.conversion == 'X' ? 'A' : 'a') - 10));
    VValue address = read_slot(p, VT_POINTER, cursor);
    address.wire = op(p, OP_SUB, address.wire, word_constant(p, 1));
    store_field(p, address, &(VField){.type = VT_BYTE}, (VValue){.type = VT_BYTE, .wire = op(p, OP_ADD, offset, rem)});
    write_slot(p, cursor, address);
    branch(p, OP_BRNZ, op(p, OP_OR, words[0], words[1]), loop);
    return format_integer_digits(p, read_slot(p, VT_STRING, cursor), end, negative, spec, at);
}

typedef struct {
    char *data;
    size_t length, capacity;
} VSignatureText;

static void append_signature(VSignatureText *text, const char *part, int at) {
    size_t size = strlen(part);
    char *data = cf_vec_reserve(text->data, &text->capacity, text->length + size + 1, 1);
    if (!data) cf_die(at, "V: cannot format function signature");
    text->data = data;
    memcpy(data + text->length, part, size + 1);
    text->length += size;
}

static void function_type_text(VSignatureText *text, VType type, unsigned depth, int at) {
    if (depth == V_MAX_DEPTH) cf_die(at, "V: function signature is nested too deeply");
    if (alias_type(type)) {
        append_signature(text, type_name(type), at);
    } else if (callback_type(type)) {
        const VCallback *signature = callback_of(type);
        append_signature(text, "fn (", at);
        for (uint8_t i = 0; i < signature->count; i++) {
            if (i) append_signature(text, ", ", at);
            if (parameter_bit(signature->mutable_params, i)) append_signature(text, "mut ", at);
            VType param = signature->params[i];
            if (signature->variadic && i + 1 == signature->count) {
                append_signature(text, "...", at);
                param = array_of(param).element;
            }
            /* V omits one leading reference marker from parameter types.
             * The return type and references nested inside containers keep it. */
            VType target = single_pointer_target(param);
            if (!alias_type(param) && target) function_type_text(text, target, depth + 1, at);
            else if (type_name(param)[0] == '&') append_signature(text, type_name(param) + 1, at);
            else function_type_text(text, param, depth + 1, at);
        }
        append_signature(text, ")", at);
        if (signature->result) {
            append_signature(text, " ", at);
            function_type_text(text, signature->result, depth + 1, at);
        }
    } else if (array_type(type)) {
        char prefix[sizeof("[4294967295]")] = "[]";
        VArrayType array = array_of(type);
        if (array.length) snprintf(prefix, sizeof(prefix), "[%u]", array.length);
        append_signature(text, prefix, at);
        function_type_text(text, array.element, depth + 1, at);
    } else if (map_type(type)) {
        const VRecord *map = record_of(type);
        append_signature(text, "map[", at);
        function_type_text(text, array_of(map->fields[0].type).element, depth + 1, at);
        append_signature(text, "]", at);
        function_type_text(text, array_of(map->fields[1].type).element, depth + 1, at);
    } else if (option_type(type) || result_type(type)) {
        append_signature(text, option_type(type) ? "?" : "!", at);
        VType payload = option_type(type) ? record_of(type)->fields[0].type : result_payload_type(type);
        if (payload) function_type_text(text, payload, depth + 1, at);
    } else if (tuple_type(type)) {
        const VRecord *tuple = record_of(type);
        append_signature(text, "(", at);
        for (uint32_t i = 0; i < tuple->field_count; i++) {
            if (i) append_signature(text, ", ", at);
            function_type_text(text, tuple->fields[i].type, depth + 1, at);
        }
        append_signature(text, ")", at);
    } else {
        append_signature(text, type_name(type), at);
    }
}

static VValue callback_string(VParser *p, VType type, int at) {
    VSignatureText text = {0};
    function_type_text(&text, underlying(type), 0, at);
    VValue result = literal(p, v_store_string_text(cf_str(text.data, text.length), at));
    free(text.data);
    return result;
}

typedef struct {
    VValue parent, indent;
    bool bare_nil, nested, recursive_items, boxed, c_field;
} VDisplayStyle;

static bool displayable_aggregate(VType type) {
    if (array_type(type)) return true;
    VType target = method_receiver_type(type);
    if (!record_type(target) || underlying(target) == VT_ARRAY_VIEW || int128_type(target)) return false;
    const VRecord *record = record_of(target);
    if (target != type && (record->is_tuple || record->is_map)) return false;
    if (record->is_union && record->field_count > 1) {
        /* A short scalar member can overlap the interface tag, but must
         * leave the payload word untouched. Larger alternatives could turn
         * arbitrary bytes into a pointer during formatting. */
        bool has_interface = false;
        for (uint32_t i = 0; i < record->field_count; i++)
            has_interface |= interface_type(record->fields[i].type);
        for (uint32_t i = 0; i < record->field_count; i++) {
            VType field = underlying(record->fields[i].type);
            if (interface_type(field)) continue;
            if (has_interface && array_type(field)) return false;
            if (array_type(field) && array_of(field).length) field = underlying(array_of(field).element);
            if (!integer_width(field) && !floating(field) && field != VT_BOOL && field != VT_POINTER) return false;
        }
    }
    return !record->opaque_c || alias_type(type) || pointer_type(type);
}

static VValue aggregate_string(VParser *p, VValue value, VDisplayStyle style, int at);
static VValue display_rune(VParser *p, VValue value);

static VValue pad_interpolated_string(VParser *p, VValue text, VInterpolationFormat spec, int at) {
    bool left = spec.modifiers.ptr[0] == '-';
    if (!left && (spec.modifiers.ptr[0] == '0' || spec.plus)) return text;
    VValue width = spec.width;
    if (width.type) {
        width.wire = op(p, OP_ABS, width.wire, WIRE_NONE);
    } else {
        int64_t size = interpolation_width(spec, left, at);
        if (!size) return text;
        width = constant(p, VT_INT, size);
    }

    /* Width is measured in display cells, including joined emoji and combining marks. */
    VToken name = {.text = CF_STR_LIT("utf8_str_visible_length"), .kind = V_NAME, .line = at};
    int id = register_vlib_function(p, VT_VOID, name);
    VValue padding;
    if (id >= 0) {
        VValue cells = invoke_function(p, id, &text, at);
        VValue zero = constant(p, VT_INT, 0);
        padding = int_op(p, OP_SUB, width, cells);
        padding.wire = word_select(p, compare(p, CC_GT, padding, zero).wire, padding.wire, zero.wire);
    } else {
        /* Standalone builds without vlib count UTF-8 runes. */
        VValue length = collection_length(p, text, at);
        length.type = VT_USIZE;
        uint16_t cursor = typed_slot(p, VT_USIZE), remaining = typed_slot(p, VT_INT);
        uint32_t loop = label(p), done = label(p);
        write_slot(p, cursor, constant(p, VT_USIZE, 0));
        write_slot(p, remaining, width);
        mark(p, loop);
        VValue index = read_slot(p, VT_USIZE, cursor);
        padding = read_slot(p, VT_INT, remaining);
        branch(p, OP_BRZ, padding.wire, done);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, done);
        VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, index.wire)};
        VValue bytes = decode_utf8(p, part, int_op(p, OP_SUB, length, index), NULL);
        write_slot(p, cursor, int_op(p, OP_ADD, index, bytes));
        write_slot(p, remaining, int_op(p, OP_SUB, padding, constant(p, VT_INT, 1)));
        jump(p, loop);
        mark(p, done);
    }
    bool zeros = left && spec.modifiers.len > 1 && spec.modifiers.ptr[1] == '0';
    VValue fill = zeros ? constant(p, VT_INT, 0) : string_constant(p, "");
    if (!left && spec.width.type) {
        VValue zero = constant(p, VT_INT, 0);
        VValue negative = compare(p, CC_LT, spec.width, zero);
        VValue before = {.type = VT_INT, .wire = word_select(p, negative.wire, zero.wire, padding.wire)};
        VValue after = {.type = VT_INT, .wire = word_select(p, negative.wire, padding.wire, zero.wire)};
        VValue fields[8] = {[3] = before, [4] = fill, [5] = text, [6] = after, [7] = fill};
        return format_string(p, "%*s%s%*s", fields, 8, at);
    }
    VValue args[6] = {0};
    args[left ? 3 : 5] = text;
    args[left ? 4 : 3] = padding;
    args[left ? 5 : 4] = fill;
    return format_string(p, zeros ? "%s%.*d" : left ? "%s%*s" : "%*s%s", args, 6, at);
}

/* A pointer alias can provide its own str method. Otherwise a named
 * scalar's method receives either the pointee or the original pointer. */
static VValue scalar_reference_str(VParser *p, VValue value, bool prefix, int at) {
    VType target = single_pointer_target(value.type);
    if (!alias_type(target) || !uses_mutable_cell(target)) return (VValue){0};
    VToken name = {.text = CF_STR_LIT("str"), .kind = V_NAME, .line = at};
    if (alias_type(value.type) && find_method(p, value, name, false) >= 0) return (VValue){0};
    int id = find_method(p, (VValue){.type = target}, name, false);
    if (id < 0) return (VValue){0};
    const VFunction *method = &functions[id];
    if (method->param_count != 1 || method->result != VT_STRING ||
        parameter_bit(method->mutable_params, 0) || method->inactive)
        cf_die(at, "V: expected a read-only str() string method");
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, "nil"));
    branch(p, OP_BRZ, value.wire, done);
    if (!method->borrow_receiver) value = load_field(p, value, &(VField){.type = target});
    value.type = method->params[0];
    VValue text = invoke_function(p, id, &value, at);
    if (prefix) text = format_string(p, "&%s", (VValue[4]){[3] = text}, 4, at);
    write_slot(p, result, text);
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static void interpolation_argument(VParser *p, VInterpolation *interpolation, VValue value,
                                   VInterpolationFormat spec, VDisplayStyle style, int at) {
    if (interpolation->count == MAX_CALL_ARGS)
        cf_die(at, "V: too many string interpolation parts for a native format call");
    bool reference = false;
    if (!spec.conversion || spec.conversion == 's') {
        if (pointer_type(value.type) && !single_pointer_target(value.type)) {
            VToken str = {.kind = V_NAME, .text = CF_STR_LIT("str"), .line = at};
            int id = find_method(p, value, str, false);
            VType c = declared_pointer_target(p, value.type, at);
            if (id >= 0 && !functions[id].unsafe_call && functions[id].param_count == 1 &&
                functions[id].result == VT_STRING && !parameter_bit(functions[id].mutable_params, 0)) {
                value = invoke_function(p, id, &value, at);
            } else if (record_type(c)) {
                VToken name = {cf_str_cstr(record_of(c)->name + 2), V_NAME, at};
                value.type = pointer_tag(name, 1, true, c);
            }
        }
        VValue text = scalar_reference_str(p, value, true, at);
        if (text.type) value = text;
        else if (spec.conversion == 's' && string_reference(value.type)) {
            value = read_string_reference(p, value, VT_STRING);
            reference = true;
        } else if (spec.conversion == 's' && underlying(single_pointer_target(value.type)) == VT_BOOL) {
            guard_or_panic(p, value.wire, "nil boolean reference");
            value = bool_string(p, load_field(p, value, &(VField){.type = VT_BOOL}));
            reference = true;
        }
    }
    if (spec.conversion != 'p' && (spec.conversion || spec.modifiers.len || spec.plus || value.mutable_reference)) {
        if (option_type(value.type)) {
            VType payload = underlying(record_of(value.type)->fields[0].type);
            if (integer_width(payload) || floating(payload) || int128_type(payload)) {
                VJoin number = {.slot = WIRE_NONE};
                uint32_t empty = label(p), done = label(p);
                branch(p, OP_BRZ, load_field(p, value, &sum_tag_field).wire, empty);
                store_join_value(p, &number, load_option_payload(p, value), at);
                jump(p, done);
                mark(p, empty);
                store_join_value(p, &number, default_value(p, record_of(value.type)->fields[0].type), at);
                mark(p, done);
                value = join_value(p, number);
            }
        }
        VType target = scalar_pointer_target(value.type);
        if (target && (integer_width(underlying(target)) || floating(underlying(target)))) {
            guard_or_panic(p, value.wire, "nil pointer in numeric interpolation");
            value = load_field(p, value, &(VField){.type = target});
        }
    }
    if (int128_type(value.type) && spec.conversion == 'c')
        value = coerce(p, VT_RUNE, value, at, true);
    if (spec.conversion == 'p') {
        if (spec.modifiers.len || !(c_pointer(value.type) || (record_type(value.type) && value.addressable_record)))
            cf_die(at, "V: pointer interpolation requires an address and no padding");
        value.type = VT_POINTER;
        spec.conversion = 0;
    } else if (spec.conversion == 'c') {
        if (spec.precision || !integer_width(underlying(value.type)))
            cf_die(at, "V: character interpolation requires an integer and no precision");
        bool left = spec.modifiers.len && spec.modifiers.ptr[0] == '-';
        int64_t width = interpolation_width(spec, left, at);
        /* Width counts a rune as one character, regardless of UTF-8 byte length. */
        const char *format = width <= 1 ? "%.*s%c" : left ? "%.*s%c%*s" : "%*s%.*s%c";
        size_t length_format = strlen(format);
        if (interpolation->count > MAX_CALL_ARGS - (width > 1 ? 5 : 3) ||
            interpolation->format_len + length_format >= sizeof(interpolation->format))
            cf_die(at, "V: too many string interpolation parts for a native format call");
        VValue text = display_rune(p, value);
        VValue length = {.type = VT_INT, .wire = text.string_size - 1};
        VValue prefix = int_op(p, OP_SUB, length, constant(p, VT_INT, 1));
        uint16_t address = op(p, OP_ADD, text.wire, prefix.wire);
        VValue last = {.type = VT_INT, .wire = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U8, address,
                                                  WIRE_NONE, WIRE_NONE, 0)};
        /* Print the last byte separately so U+0000 is counted by snprintf. */
        memcpy(interpolation->format + interpolation->format_len, format, length_format);
        interpolation->format_len += length_format;
        VValue *args = interpolation->args + interpolation->count;
        if (width > 1) {
            unsigned pad = left ? 3 : 0;
            args[pad] = constant(p, VT_INT, width - 1);
            args[pad + 1] = string_constant(p, "");
            if (!left) args += 2;
            interpolation->count += 2;
        }
        args[0] = prefix;
        args[1] = text;
        args[2] = last;
        interpolation->count += 3;
        return;
    } else if (enum_type(value.type)) {
        if (!spec.conversion || spec.conversion == 's') value = interpolate_enum(p, value, at);
    } else if ((record_type(method_receiver_type(value.type)) && !int128_type(value.type)) ||
               alias_type(value.type) || array_type(value.type)) {
        VValue receiver = value;
        receiver.type = method_receiver_type(value.type);
        VToken name = {.text = CF_STR_LIT("str"), .kind = V_NAME, .line = at};
        /* Implicit formatting can use a private str in the defining module. */
        int module = method_module(receiver.type);
        int id = module < 0 ? -1 : find_function(p, module, name.text, receiver.type);
        if (id < 0) id = find_method(p, receiver, name, false);
        if (id >= 0 && !functions[id].unsafe_call) {
            const VFunction *method = &functions[id];
            VType alias = alias_type(receiver.type) && sum_type(receiver.type) &&
                          method->receiver == underlying(receiver.type) ? receiver.type : VT_VOID;
            if (method->param_count != 1 || method->result != VT_STRING ||
                parameter_bit(method->mutable_params, 0) || method->inactive)
                cf_die(at, "V: interpolation requires an active str() string method with a read-only receiver");
            reference = receiver.type != value.type;
            if (method->borrow_receiver) receiver = borrowed_receiver(p, receiver, method, at);
            else receiver.type = method->params[0];
            if (reference) {
                uint16_t result = typed_slot(p, VT_STRING);
                uint32_t done = label(p);
                write_slot(p, result, string_constant(p, "nil"));
                branch(p, OP_BRZ, receiver.wire, done);
                write_slot(p, result, invoke_function(p, id, &receiver, at));
                mark(p, done);
                value = read_slot(p, VT_STRING, result);
            } else {
                value = invoke_function(p, id, &receiver, at);
            }
            if (alias) {
                VValue args[5] = {[3] = string_constant(p, type_name(alias)), [4] = value};
                value = format_string(p, "%s(%s)", args, 5, at);
            }
        }
    }
    if (int128_type(value.type)) {
        char c = spec.conversion;
        if (spec.precision || (c && !strchr("bouxXds", c)) ||
            (spec.plus && c && c != 'd'))
            cf_die(at, "V: invalid 128-bit integer format");
        int base = c == 'b' ? 2 : c == 'o' ? 8 : c == 'x' || c == 'X' ? 16 : 10;
        value = int128_digits(p, value, constant(p, VT_USIZE, base), spec, at);
        spec = (VInterpolationFormat){0};
    }
    if (!style.nested && interface_type(value.type)) {
        const VRecord *interface = record_of(value.type);
        int index = field_index(interface, CF_STR_LIT("str"));
        if (index >= 0 && !interface->fields[index].interface_field) {
            const VField *method = &interface->fields[index];
            const VCallback *signature = callback_of(method->type);
            if (signature->count == 1 && signature->result == VT_STRING && !method->mutable && !method->unsafe_call) {
                guard_or_panic(p, load_field(p, value, &sum_tag_field).wire, "empty interface in str()");
                VValue receiver = interface_receiver(p, value, method);
                VValue callable = load_field(p, value, method);
                value = invoke(p, OP_CALL_IND, callable.wire, VT_STRING, &receiver, 1);
            }
        }
    }
    if (channel_type(value.type)) {
        lock_word(p, value);
        VValue closed = load_field(p, value, &channel_closed);
        unlock_word(p, value);
        VValue indent = style.indent.type ? style.indent : constant(p, VT_INT, 0);
        VValue empty = string_constant(p, "");
        VValue args[10] = {[3] = string_constant(p, type_name(value.type)), [4] = indent, [5] = empty,
                           [6] = load_field(p, value, &channel_cap), [7] = bool_string(p, closed),
                           [8] = indent, [9] = empty};
        value = format_string(p, "%s{\n%*s    cap: %d, closed: %s\n%*s}", args, 10, at);
    }
    VType collection = array_pointer_target(value.type);
    if (!collection) collection = map_pointer_target(value.type);
    if (collection) {
        uint16_t result = typed_slot(p, VT_STRING);
        uint32_t done = label(p);
        write_slot(p, result, string_constant(p, "nil"));
        branch(p, OP_BRZ, value.wire, done);
        VValue text = aggregate_string(p, record_at(p, value, collection, 0), style, at);
        write_slot(p, result, format_string(p, "&%s", (VValue[4]){[3] = text}, 4, at));
        mark(p, done);
        value = read_slot(p, VT_STRING, result);
    }
    if (displayable_aggregate(value.type)) value = aggregate_string(p, value, style, at);
    if (c_pointer(value.type) && !spec.conversion) {
        value.type = VT_USIZE;
        value = format_string(p, "%" PRIx64, (VValue[4]){[3] = value}, 4, at);
    }
    if (callback_type(value.type)) value = callback_string(p, value.type, at);
    value.type = underlying(value.type);
    if (value.type == VT_RUNE && !spec.conversion && !spec.plus) value = display_rune(p, value);
    if (value.type == VT_ERROR) value = error_string(p, value, at);
    if (value.type == VT_BOOL) value = bool_string(p, value);
    if (spec.conversion == 'b' || spec.conversion == 'o' || spec.conversion == 'x' || spec.conversion == 'X') {
        if (!integer_width(value.type) || spec.precision || spec.plus) {
            const char *base = spec.conversion == 'b' ? "binary" : spec.conversion == 'o' ? "octal" : "hex";
            cf_die(at, "V: %s interpolation requires an integer and optional padding", base);
        }
        if (spec.conversion == 'b') {
            value = interpolate_binary(p, value, spec, at);
            spec = (VInterpolationFormat){0};
        } else if (!unsigned_integer(value.type)) {
            value = interpolate_signed_base(p, value, spec, at);
            spec = (VInterpolationFormat){0};
        } else {
            value.type = VT_USIZE;
        }
    }
    if (narrow_integer(value.type)) value.type = VT_INT;
    if (c_pointer(value.type)) value.type = VT_POINTER;
    if (spec.precision && !spec.conversion && integer_width(value.type)) {
        const char *point = memchr(spec.modifiers.ptr, '.', spec.modifiers.len);
        spec.modifiers = cf_str_between(spec.modifiers.ptr, point);
        spec.precision = false;
        spec.digits = (VValue){0};
    }
    if (spec.plus && (!spec.conversion || spec.conversion == 'd') && !spec.precision) {
        if (value.type == VT_USIZE) {
            VValue digits = format_string(p, "%llu", (VValue[4]){[3] = value}, 4, at);
            VValue end = {.type = VT_POINTER, .wire = op(p, OP_ADD, digits.wire, digits.string_size - 1)};
            value = format_integer_digits(p, digits, end, constant(p, VT_BOOL, false), spec, at);
            spec = (VInterpolationFormat){0};
        } else if (value.type == VT_RUNE || value.type == VT_U32) {
            value.type = VT_INT;
        }
    }
    if (floating(value.type) && !spec.precision && (!spec.conversion || spec.conversion == 'g') &&
        (!spec.modifiers.len || (spec.modifiers.len == 1 && *spec.modifiers.ptr == '-')))
        spec.plus = false;
    if (floating(value.type)) {
        for (uint16_t i = 1; i < p->program->module_count; i++) {
            if (!cf_str_eq(p->program->modules[i].name, CF_STR_LIT("strconv"))) continue;
            if (!spec.modifiers.len && !spec.conversion) {
                VToken method = {.kind = V_NAME, .text = CF_STR_LIT("str"), .line = at};
                int id = register_vlib_function(p, value.type, method);
                if (id >= 0) value = invoke_function(p, id, &value, at);
            } else if (spec.precision && (!spec.conversion || spec.conversion == 'f' || spec.conversion == 'F')) {
                int id = find_function(p, i, CF_STR_LIT("f64_to_decimal"), VT_VOID);
                if (id >= 0) {
                    const VFunction *fn = &functions[id];
                    const VRecord *decimal = record_type(fn->result) ? record_of(fn->result) : NULL;
                    if (fn->param_count != 2 || fn->params[0] != VT_USIZE || fn->params[1] != VT_USIZE ||
                        !decimal || decimal->field_count != 2 || decimal->fields[0].type != VT_USIZE ||
                        decimal->fields[1].type != VT_INT || field_index(decimal, CF_STR_LIT("m")) != 0 ||
                        field_index(decimal, CF_STR_LIT("e")) != 1)
                        cf_die(at, "V: incompatible strconv.f64_to_decimal signature");
                    value = coerce(p, VT_F64, value, at, false);
                    value = decimal_float_string(p, id, value, spec, at);
                    spec = (VInterpolationFormat){0};
                }
            }
            break;
        }
    }
    const char *conversion;
    switch (value.type) {
    case VT_STRING: conversion = "s"; break;
    case VT_I32: conversion = "d"; break;
    case VT_RUNE: case VT_U32: conversion = "u"; break;
    case VT_INT: case VT_I64: conversion = "lld"; break;
    case VT_USIZE: conversion = "llu"; break;
    case VT_POINTER: conversion = "p"; break;
    case VT_F32:
        value = coerce(p, VT_F64, value, at, false);
        /* fall through */
    case VT_F64: conversion = "g"; break;
    default: cf_die(at, "V: cannot interpolate a value of type %s", type_name(value.type));
    }
    char float_conversion[2] = {spec.conversion, 0};
    if (spec.precision && !floating(value.type)) cf_die(at, "V: interpolation precision requires a float");
    if (spec.conversion) {
        if (floating(value.type) && strchr("fFeEgG", spec.conversion)) conversion = float_conversion;
        else if (spec.conversion == 'o') conversion = "llo";
        else if (spec.conversion == 'x') conversion = "llx";
        else if (spec.conversion == 'X') conversion = "llX";
        else if (!(spec.conversion == 'd' && integer_width(value.type)) &&
                 !(spec.conversion == 's' && value.type == VT_STRING))
            cf_die(at, "V: interpolation format '%c' is invalid for %s", spec.conversion, type_name(value.type));
    }
    if ((spec.conversion == 'f' || spec.conversion == 'F') &&
        !spec.plus) {
        value = fixed_float_string(p, value, spec, at);
        conversion = "s";
        spec = (VInterpolationFormat){0};
    }
    if (spec.modifiers.len && value.type == VT_STRING) {
        value = pad_interpolated_string(p, value, spec, at);
        spec = (VInterpolationFormat){0};
    }
    if (integer_width(value.type) && (!spec.conversion || spec.conversion == 'd') &&
        spec.modifiers.len >= 2 && !memcmp(spec.modifiers.ptr, "-0", 2)) {
        const char append[] = "%s%.*d";
        if (interpolation->count > MAX_CALL_ARGS - 3 ||
            interpolation->format_len + sizeof(append) > sizeof(interpolation->format))
            cf_die(at, "V: too many string interpolation parts for a native format call");
        char decimal[5];
        snprintf(decimal, sizeof(decimal), "%%%s", conversion);
        VValue args[4] = {[3] = value};
        VValue text = format_string(p, decimal, args, 4, at);
        VValue width = constant(p, VT_INT, interpolation_width(spec, true, at));
        VValue padding = int_op(p, OP_SUB, width, collection_length(p, text, at));
        VValue zero = constant(p, VT_INT, 0), positive = compare(p, CC_GT, padding, zero);
        padding.wire = emit(p, OP_MUX, FLAG_PURE, 0, padding.wire, zero.wire, positive.wire, 0);
        /* A decimal precision of zero prints no digits for the zero operand. */
        memcpy(interpolation->format + interpolation->format_len, append, sizeof(append) - 1);
        interpolation->format_len += sizeof(append) - 1;
        interpolation->args[interpolation->count++] = text;
        interpolation->args[interpolation->count++] = padding;
        interpolation->args[interpolation->count++] = zero;
        return;
    }
    if (interpolation->count + !!spec.width.type + !!spec.digits.type >= MAX_CALL_ARGS)
        cf_die(at, "V: too many string interpolation parts for a native format call");
    interpolation->count += interpolation_sizes(spec, interpolation->args + interpolation->count);
    size_t length = strlen(conversion);
    if (interpolation->format_len + reference + 1 + spec.plus + spec.modifiers.len + length >= sizeof(interpolation->format))
        cf_die(at, "V: too many interpolation format characters");
    char *format = interpolation->format + interpolation->format_len;
    if (reference && !style.bare_nil) *format++ = '&';
    *format++ = '%';
    if (spec.plus && value.type != VT_STRING) *format++ = '+';
    if (spec.modifiers.len) {
        memcpy(format, spec.modifiers.ptr, spec.modifiers.len);
        format += spec.modifiers.len;
    }
    memcpy(format, conversion, length);
    interpolation->format_len = (size_t)(format + length - interpolation->format);
    interpolation->args[interpolation->count++] = value;
}

static VValue display_value(VParser *p, VValue value, VDisplayStyle style, int at) {
    VInterpolation interpolation = {.count = 3};
    interpolation_argument(p, &interpolation, value, (VInterpolationFormat){0}, style, at);
    if (interpolation.format_len == 2 && !memcmp(interpolation.format, "%s", 2))
        return interpolation.args[3];
    return format_string(p, interpolation.format, interpolation.args, interpolation.count, at);
}

static VValue interpolated_value(VParser *p, VValue value, int at) {
    return display_value(p, value, (VDisplayStyle){0}, at);
}

static VValue display_rune(VParser *p, VValue value) {
    VValue rune = utf8_scalar_value(p, value);
    VValue width = utf8_rune_width(p, rune);
    VValue buffer = stack_value(p, VT_STRING, reserve_stack(p, 5, 1));
    write_utf8_rune(p, buffer, rune, width);
    uint16_t end = op(p, OP_ADD, buffer.wire, width.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, end, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    buffer.string_size = width.wire + 1;
    return buffer;
}

static VValue dump_value_string(VParser *p, VValue value, int at) {
    if (enum_type(value.type)) return interpolate_enum(p, value, at);
    switch (underlying(value.type)) {
    case VT_NONE: return string_constant(p, "none");
    case VT_NIL: return string_constant(p, "0");
    case VT_RUNE: return display_rune(p, value);
    case VT_POINTER: {
        value.type = VT_USIZE;
        VValue args[4] = {[3] = value};
        return format_string(p, "%" PRIx64, args, 4, at);
    }
    default: return interpolated_value(p, value, at);
    }
}

static VValue parse_dump(VParser *p, int at) {
    const char *start = token(p).text.ptr;
    VType expected = expected_expression_type(p);
    VValue value = expected ? typed_expression(p, 1, expected) : expression(p, 1);
    const char *end = expect(p, ')', "')' after dump argument").text.ptr;
    if (value.terminates) return value;
    while (end > start && isspace((unsigned char)end[-1])) end--;
    CfStr source = cf_str_between(start, end);
    uint32_t offset = cf_reserve_literal(source.len + 1);
    cf_str_terminate(g_cf.str_pool + offset, source);
    const char *path = p->program->files[p->file].path;
    const char *slash = path ? strrchr(path, '/') : NULL;
    const char *file = slash ? slash + 1 : path ? path : "<inline>";
    VValue args[7] = {
        [3] = string_constant(p, file), [4] = constant(p, VT_INT, at),
        [5] = literal(p, offset), [6] = dump_value_string(p, value, at),
    };
    write_stderr(p, format_string(p, "[%s:%d] %s: %s\n", args, 7, at));
    return value;
}

static VValue aggregate_element_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    if (underlying(value.type) == VT_C_STRING) {
        VValue empty = string_constant(p, "");
        VValue text = {.type = VT_STRING, .wire = word_select(p, value.wire, value.wire, empty.wire)};
        return format_string(p, style.c_field ? "&C\"%s\"" : "C\"%s\"", (VValue[4]){[3] = text}, 4, at);
    }
    VType target = single_pointer_target(value.type);
    if (style.c_field && target == VT_BYTE) {
        value.type = VT_POINTER;
        return display_value(p, value, style, at);
    }
    if (string_reference(value.type) || (target && scalar_pointer_target(value.type) && !c_pointer(target))) {
        uint16_t result = typed_slot(p, VT_STRING);
        uint32_t done = label(p);
        write_slot(p, result, string_constant(p, "nil"));
        branch(p, OP_BRZ, value.wire, done);
        VValue item = string_reference(value.type) ? read_string_reference(p, value, target)
                                                   : load_field(p, value, &(VField){.type = target});
        VValue text = aggregate_element_string(p, item, style, at);
        write_slot(p, result, format_string(p, "&%s", (VValue[4]){[3] = text}, 4, at));
        mark(p, done);
        return read_slot(p, VT_STRING, result);
    }
    if (underlying(value.type) == VT_STRING) {
        VValue args[4] = {[3] = value};
        return format_string(p, "'%s'", args, 4, at);
    }
    if (underlying(value.type) == VT_RUNE && !enum_type(value.type)) {
        VValue args[4] = {[3] = display_rune(p, value)};
        return format_string(p, "`%s`", args, 4, at);
    }
    return display_value(p, value, style, at);
}

static VValue named_element_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    style.nested = true;
    VValue text = aggregate_element_string(p, value, style, at);
    if (alias_type(value.type) && !enum_type(value.type) && !callback_type(value.type) &&
        !displayable_aggregate(value.type)) {
        VToken method = {.text = CF_STR_LIT("str"), .kind = V_NAME, .line = at};
        if (find_method(p, value, method, false) < 0) {
            VValue args[5] = {[3] = string_constant(p, type_name(value.type)), [4] = text};
            return format_string(p, "%s(%s)", args, 5, at);
        }
    }
    return text;
}

/* A helper per record type permits recursive values without recursively
 * expanding their layout into the caller. The path lives on the native
 * stack. Siblings share their parent, never each other's visited nodes. */
static VValue struct_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    uint16_t id = record_helper(value.type, V_RECORD_DISPLAY, at);
    /* V renders the value inside Alias(...) at its own indentation level.
     * Keep the parent chain intact for recursive fields. */
    if (alias_type(value.type)) style.indent = (VValue){0};
    VValue args[] = {value, style.parent.type ? style.parent : constant(p, VT_POINTER, 0),
                     style.indent.type ? style.indent : constant(p, VT_INT, 0)};
    VValue text = call(p, OP_CORE_CALL, id, VT_STRING, args, 3, 3);
    if (!alias_type(value.type)) return text;
    VValue wrapper[5] = {[3] = display_type_name(p, value.type, at), [4] = text};
    return format_string(p, "%s(%s)", wrapper, 5, at);
}

static VValue interface_string(VParser *p, VValue value, VDisplayStyle style, bool union_member, int at) {
    VValue tag = load_field(p, value, &sum_tag_field);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    VValue name = display_type_name(p, value.type, at);
    write_slot(p, result, string_constant(p, union_member ? "unknown interface value" : "nil"));
    for (size_t i = 0; i < interface_tags.count; i++) {
        VType type = interface_tags.data[i];
        /* The dynamic tag registry also includes unrelated interfaces.
         * Never render an unsafe union through a generated printer. */
        if (record_type(type) && record_of(type)->is_union && !displayable_aggregate(type)) continue;
        uint32_t next = label(p);
        branch(p, OP_BRNZ, compare(p, CC_NE, tag, constant(p, VT_INT, type)).wire, next);
        VValue payload = interface_payload(p, value, type, at);
        if (record_type(type)) branch(p, OP_BRZ, payload.wire, done);
        VToken str = {.kind = V_NAME, .text = CF_STR_LIT("str"), .line = at};
        int method = record_type(type) ? find_method(p, payload, str, false) : -1;
        VValue text;
        if (method >= 0 && functions[method].unsafe_call && !style.boxed) {
            VValue label = display_type_name(p, type, at);
            text = format_string(p, "%s{}", (VValue[4]){[3] = label}, 4, at);
        } else if (type == VT_POINTER) {
            text = format_string(p, "0x%" PRIx64, (VValue[4]){[3] = payload}, 4, at);
        } else text = named_element_string(p, payload, style, at);
        VValue args[5] = {[3] = name, [4] = text};
        write_slot(p, result, style.boxed ? text : format_string(p, "%s(%s)", args, 5, at));
        jump(p, done);
        mark(p, next);
    }
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue sum_string(VParser *p, VValue value, VDisplayStyle style, int at);

static bool autostr_allow_recurse(const VRecord *record) {
    for (uint32_t i = 0; i < record->attributes.count; i++) {
        const VFieldAttribute *attr = &field_attributes.data[record->attributes.start + i];
        if (cf_str_eq(attr->name, CF_STR_LIT("autostr")) &&
            cf_str_eq(attr->argument.text, CF_STR_LIT("allowrecurse"))) return true;
    }
    return false;
}

static const VField display_parent = {.type = VT_POINTER};
static const VField display_address = {.type = VT_POINTER, .offset = 8};
static const VField display_tag = {.type = VT_INT, .packed_int = true, .offset = 16};
static const VField display_array = {.type = VT_BOOL, .offset = 20};

static VValue display_frame(VParser *p, VValue parent, VValue address, VType type) {
    VValue frame = stack_value(p, VT_POINTER, reserve_stack(p, 24, 8));
    store_field(p, frame, &display_parent, parent.type ? parent : constant(p, VT_POINTER, 0));
    store_field(p, frame, &display_address, address);
    store_field(p, frame, &display_tag, constant(p, VT_INT, type));
    store_field(p, frame, &display_array, constant(p, VT_BOOL, array_type(type)));
    return frame;
}

static bool skip_display_field(const VField *field) {
    for (uint32_t i = 0; i < field->attributes.count; i++) {
        const VFieldAttribute *attr = &field_attributes.data[field->attributes.start + i];
        if (cf_str_eq(attr->name, CF_STR_LIT("str")) && cf_str_eq(attr->argument.text, CF_STR_LIT("skip")))
            return true;
    }
    return false;
}

static VValue render_record(VParser *p, VValue value, VValue parent, VValue indent, bool boxed, int at) {
    const VRecord *record = record_of(value.type);
    VValue address = {.type = VT_POINTER, .wire = value.wire};
    VValue type = constant(p, VT_INT, value.type);
    uint16_t cursor = typed_slot(p, VT_POINTER);
    uint32_t check = label(p), next = label(p), render = label(p), circular = label(p);
    bool structure = !record->is_sum && !record->is_interface;
    bool recurse = structure && autostr_allow_recurse(record);
    uint16_t direct = structure ? typed_slot(p, VT_BOOL) : WIRE_NONE;
    if (structure) write_slot(p, direct, constant(p, VT_BOOL, 1));
    uint16_t depth = typed_slot(p, VT_INT);
    write_slot(p, depth, constant(p, VT_INT, 0));
    VValue payload = {0}, payload_type = {0};
    if (record->is_interface) {
        payload = load_field(p, value, &interface_data_field);
        payload_type = load_field(p, value, &sum_tag_field);
    }
    write_slot(p, cursor, parent);
    mark(p, check);
    VValue node = read_slot(p, VT_POINTER, cursor);
    branch(p, OP_BRZ, node.wire, render);
    /* Match builtin.autostr's address stack capacity. An interface
     * pointing at an ancestor is circular before printing its wrapper. */
    VValue level = int_op(p, OP_ADD, read_slot(p, VT_INT, depth), constant(p, VT_INT, 1));
    write_slot(p, depth, level);
    branch(p, OP_BRNZ, compare(p, CC_GE, level, constant(p, VT_INT, 64)).wire, circular);
    VValue ancestor_type = load_field(p, node, &display_tag);
    VValue ancestor = load_field(p, node, &display_address);
    if (record->is_interface) {
        uint16_t same_type = compare(p, CC_EQ, payload_type, ancestor_type).wire;
        /* Boxing an array copies its header. Compare backing storage only
         * after the dynamic tag confirms the payload is an array. */
        uint32_t other = label(p);
        branch(p, OP_BRZ, same_type, other);
        branch(p, OP_BRNZ, compare(p, CC_EQ, payload, ancestor).wire, circular);
        branch(p, OP_BRZ, load_field(p, node, &display_array).wire, other);
        VValue data = {.type = VT_POINTER, .wire = array_data(p, payload)};
        branch(p, OP_BRNZ, compare(p, CC_EQ, data, ancestor).wire, circular);
        mark(p, other);
    }
    uint16_t same = compare(p, CC_EQ, type, ancestor_type).wire;
    if (structure) {
        /* Direct recursion has a type expansion limit. A path through
         * a sum variant starts a new expansion, while the actual address
         * check still applies to every ancestor. */
        uint16_t repeated = op(p, OP_AND, same, read_slot(p, VT_BOOL, direct).wire);
        write_slot(p, direct, (VValue){.type = VT_BOOL, .wire = repeated});
        uint16_t limit = compare(p, CC_GE, level, constant(p, VT_INT, recurse ? 3 : 2)).wire;
        branch(p, OP_BRNZ, op(p, OP_AND, repeated, limit), circular);
    }
    branch(p, OP_BRZ, same, next);
    branch(p, OP_BRNZ, compare(p, CC_NE, address, ancestor).wire, next);
    mark(p, circular);
    emit(p, OP_RET, 0, 0, string_constant(p, "<circular>").wire, WIRE_NONE, WIRE_NONE, 0);
    mark(p, next);
    write_slot(p, cursor, load_field(p, node, &display_parent));
    jump(p, check);
    mark(p, render);
    VValue frame = display_frame(p, parent, address, value.type);
    VDisplayStyle nested = {.parent = frame, .indent = indent, .boxed = boxed};
    if (record->is_interface) return interface_string(p, value, nested, false, at);
    if (record->is_sum) return sum_string(p, value, nested, at);
    nested.indent = int_op(p, OP_ADD, indent, constant(p, VT_INT, 4));
    VValue name = record->anonymous_source ? string_constant(p, record->is_union ? "union " : "struct ")
                                           : display_type_name(p, record->type, at);
    VValue text;
    uint32_t visible = 0;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (!skip_display_field(&record->fields[i])) visible++;
    if (visible) {
        VType strings = array_tag(VT_STRING, 0, at);
        VValue parts = reserve_array_literal(p, strings, visible);
        for (uint32_t i = 0, out = 0; i < record->field_count; i++) {
            const VField *field = &record->fields[i];
            if (skip_display_field(field)) continue;
            VDisplayStyle field_style = nested;
            field_style.c_field = record->module == V_C_NAMESPACE;
            field_style.recursive_items = !recurse && array_type(field->type) &&
                                          underlying(array_of(field->type).element) == underlying(value.type);
            VValue item = load_field(p, value, field);
            VValue member = {0};
            /* An interface's generated str calls custom field methods
             * directly, without the reference prefix used in interpolation. */
            if ((boxed || record->is_union) && interface_type(field->type))
                member = interface_string(p, item, field_style, record->is_union, at);
            if (boxed && pointer_type(field->type)) {
                member = scalar_reference_str(p, item, false, at);
                field_style.bare_nil = true;
            }
            if (!member.type) member = named_element_string(p, item, field_style, at);
            VValue args[7] = {
                [3] = nested.indent, [4] = string_constant(p, ""),
                [5] = literal(p, v_store_string_text(field->name, at)), [6] = member,
            };
            store_array_literal_element(p, parts, out++, format_string(p, "%*s%s: %s", args, 7, at));
        }
        VValue fields = join_string_values(p, parts, string_constant(p, "\n"), at);
        VValue args[7] = {
            [3] = name, [4] = fields, [5] = indent, [6] = string_constant(p, ""),
        };
        text = format_string(p, "%s{\n%s\n%*s}", args, 7, at);
    } else {
        VValue args[4] = {[3] = name};
        text = format_string(p, "%s{}", args, 4, at);
    }
    return text;
}

static VValue struct_reference_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, style.bare_nil ? "nil" : "&nil"));
    branch(p, OP_BRZ, value.wire, done);
    value.type = method_receiver_type(value.type);
    VValue args[4] = {[3] = struct_string(p, value, style, at)};
    write_slot(p, result, format_string(p, "&%s", args, 4, at));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue sum_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    const VRecord *record = record_of(value.type);
    VValue tag = load_field(p, value, &sum_tag_field);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    VValue name = string_constant(p, type_name(value.type));
    for (uint32_t i = 0; i < record->field_count; i++) {
        uint32_t next = label(p);
        VValue selected = compare(p, CC_EQ, tag, constant(p, VT_INT, i));
        branch(p, OP_BRZ, selected.wire, next);
        const VField *field = &record->fields[i];
        VValue label_text = record->named_sum ? variant_name(p, record, field) : name;
        if (field->unit_variant) write_slot(p, result, label_text);
        else {
            VValue payload = load_field(p, value, field);
            VValue args[5] = {[3] = label_text, [4] = named_element_string(p, payload, style, at)};
            write_slot(p, result, format_string(p, "%s(%s)", args, 5, at));
        }
        jump(p, done);
        mark(p, next);
    }
    failure_exit(p, "V panic: ", string_constant(p, "invalid sum type tag"));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue tuple_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    const VRecord *record = record_of(value.type);
    VValue parts = reserve_array_literal(p, array_tag(VT_STRING, 0, at), record->field_count);
    for (uint32_t i = 0; i < record->field_count; i++) {
        VValue member = aggregate_element_string(p, load_field(p, value, &record->fields[i]), style, at);
        store_array_literal_element(p, parts, i, member);
    }
    VValue fields = join_string_values(p, parts, string_constant(p, ", "), at);
    if (alias_type(value.type)) {
        VValue args[5] = {[3] = string_constant(p, type_name(value.type)), [4] = fields};
        return format_string(p, "%s((%s))", args, 5, at);
    }
    VValue args[4] = {[3] = fields};
    return format_string(p, "(%s)", args, 4, at);
}

static VValue aggregate_string(VParser *p, VValue value, VDisplayStyle style, int at) {
    VType target = method_receiver_type(value.type);
    if (option_type(target)) {
        bool reference = target != value.type;
        uint16_t result = typed_slot(p, VT_STRING);
        uint32_t done = label(p);
        if (reference) {
            write_slot(p, result, string_constant(p, style.bare_nil ? "nil" : "&nil"));
            branch(p, OP_BRZ, value.wire, done);
            value.type = target;
        }
        VType inner = record_of(target)->fields[0].type;
        VType pointee = declared_pointer_target(p, inner, at);
        bool indirect = record_type(pointee) || string_reference(inner) ||
                        (pointee && scalar_pointer_target(inner) && !c_pointer(pointee));
        bool field = style.indent.type && !style.bare_nil;
        const char *empty = reference || (indirect && !field) ? "&Option(&nil)" :
                            indirect ? "&Option(none)" : "Option(none)";
        write_slot(p, result, string_constant(p, empty));
        branch(p, OP_BRZ, load_field(p, value, &sum_tag_field).wire, done);
        VValue payload = void_option(value.type) ? constant(p, VT_INT, 0) : load_option_payload(p, value);
        if (indirect) {
            /* A present nil reference differs from an absent option. */
            write_slot(p, result, string_constant(p, field ? "&Option(&nil)" : "&nil"));
            branch(p, OP_BRZ, payload.wire, done);
            if (record_type(pointee)) payload.type = pointee;
            else if (string_reference(inner)) payload = read_string_reference(p, payload, pointee);
            else payload = load_field(p, payload, &(VField){.type = scalar_pointer_target(inner)});
        }
        if (style.bare_nil) style.indent = (VValue){0};
        VValue text = record_type(pointee) && record_of(pointee)->opaque_c
            ? struct_string(p, payload, style, at) : named_element_string(p, payload, style, at);
        VValue args[4] = {[3] = text};
        write_slot(p, result, format_string(p, reference || indirect ? "&Option(%s)" : "Option(%s)", args, 4, at));
        mark(p, done);
        return read_slot(p, VT_STRING, result);
    }

    bool map = map_type(value.type);
    if (!map && !array_type(value.type)) {
        if (sum_type(value.type)) return struct_string(p, value, style, at);
        if (tuple_type(value.type)) return tuple_string(p, value, style, at);
        if (pointer_type(value.type)) return struct_reference_string(p, value, style, at);
        return struct_string(p, value, style, at);
    }
    style.bare_nil = true;
    VValue members = map ? load_field(p, value, &record_of(value.type)->fields[0]) : value;
    VValue values = map ? load_field(p, value, &record_of(value.type)->fields[1]) : (VValue){0};
    if (!map && interface_type(array_of(members.type).element)) {
        VValue data = {.type = VT_POINTER, .wire = array_data(p, members)};
        style.parent = display_frame(p, style.parent, data, members.type);
    }
    VValue count = array_length(p, members);
    VType strings = array_tag(VT_STRING, 0, at);
    VValue parts = allocate_array(p, strings, count, count, p->array_scope);
    p->array_scope_used = true;
    uint16_t index = typed_slot(p, VT_INT);
    uint32_t next = label(p), done = label(p);
    write_slot(p, index, constant(p, VT_INT, 0));
    mark(p, next);
    VValue i = read_slot(p, VT_INT, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, count).wire, done);
    VValue item = style.recursive_items ? string_constant(p, "<circular>")
                                       : aggregate_element_string(p, load_element(p, members, i), style, at);
    if (map) {
        VValue entry = aggregate_element_string(p, load_element(p, values, i), style, at);
        VValue args[5] = {[3] = item, [4] = entry};
        item = format_string(p, "%s: %s", args, 5, at);
    }
    store_field(p, element_address(p, parts, i), &(VField){.type = VT_STRING}, item);
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, next);
    mark(p, done);
    VValue elements = join_string_values(p, parts, string_constant(p, ", "), at);
    if (alias_type(value.type) && !style.boxed) {
        VValue args[5] = {[3] = string_constant(p, type_name(value.type)), [4] = elements};
        return format_string(p, map ? "%s({%s})" : "%s([%s])", args, 5, at);
    }
    VValue args[4] = {[3] = elements};
    return format_string(p, map ? "{%s}" : "[%s]", args, 4, at);
}

/* Keep messages containing only literal text and decimal int constants in
 * static storage. In particular, repeated failures in a shared library
 * should not retain an identical error and formatted string until unload. */
static VValue literal_interpolation(VParser *p, const VInterpolation *parts) {
    size_t size = 0;
    const char *format = parts->format;
    for (unsigned i = 3; i < parts->count; i++, format += 2) {
        VValue arg = parts->args[i];
        const Node *node = &g_cf.nodes[arg.wire];
        if (format[0] != '%') return (VValue){0};
        if (format[1] == 's' && node->op == OP_STR_ADDR && !arg.string_size)
            size += strlen(g_cf.str_pool + node->imm);
        else if (node->op == OP_CONST &&
                 ((arg.type == VT_I32 && format[1] == 'd') ||
                  ((arg.type == VT_INT || arg.type == VT_I64) && !strncmp(format, "%lld", 4)))) {
            if (arg.type != VT_I32) format += 2;
            size += snprintf(NULL, 0, "%" PRId64, (int64_t)g_cf.consts[node->imm]);
        } else return (VValue){0};
    }
    if (*format) return (VValue){0};
    uint32_t offset = cf_reserve_literal(size + 1);
    char *out = g_cf.str_pool + offset;
    for (unsigned i = 3; i < parts->count; i++) {
        const Node *node = &g_cf.nodes[parts->args[i].wire];
        if (node->op == OP_STR_ADDR) {
            const char *text = g_cf.str_pool + node->imm;
            size_t length = strlen(text);
            memcpy(out, text, length);
            out += length;
        } else {
            size_t remaining = size + 1 - (size_t)(out - (g_cf.str_pool + offset));
            out += snprintf(out, remaining, "%" PRId64, (int64_t)g_cf.consts[node->imm]);
        }
    }
    *out = 0;
    return literal(p, offset);
}

static VValue flush_interpolation(VParser *p, VInterpolation *parts, VValue prefix, int at) {
    if (parts->count == 3) return prefix;
    parts->format[parts->format_len] = '\0';
    VValue text = literal_interpolation(p, parts);
    if (!text.type) text = format_string(p, parts->format, parts->args, parts->count, at);
    parts->count = 3;
    parts->format_len = 0;
    return prefix.type ? concatenate_strings(p, prefix, text, at) : text;
}

static VValue append_interpolation(VParser *p, VInterpolation *parts, VValue prefix, VValue value,
                                   VInterpolationFormat format, int at) {
    /* A %s conversion would stop at the first zero byte. Flush any
     * preceding conversions and append these bytes by length instead. */
    if (value.string_size && underlying(value.type) == VT_STRING && !format.conversion && !format.modifiers.len) {
        if (alias_type(value.type)) value = interpolated_value(p, value, at);
        prefix = flush_interpolation(p, parts, prefix, at);
        return prefix.type ? concatenate_strings(p, prefix, value, at) : value;
    }
    interpolation_argument(p, parts, value, format, (VDisplayStyle){0}, at);
    return prefix;
}

static VValue interpolate_string(VParser *p, VToken text) {
    VInterpolation interpolation = {.count = 3};
    VValue result = {0};
    VLexer after = p->lex;
    const char *part = text.text.ptr + 1, *end = text.text.ptr + text.text.len - 1;
    int at = text.line, part_line = at;
    for (const char *s = part; s < end;) {
        if (*s != '$' || s[1] != '{') {
            if (*s == '\\' && s + 1 < end) s++;
            at += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
            continue;
        }
        if (s != part) {
            VValue prefix = v_string_literal(p, store_v_bytes(cf_str_between(part, s), part_line));
            result = append_interpolation(p, &interpolation, result, prefix, (VInterpolationFormat){0}, part_line);
        }
        int value_line = at;
        p->lex = (VLexer){.next = s + 2, .token.line = at,
            .logical_file = after.logical_file, .line_delta = after.line_delta};
        v_advance(&p->lex);
        VValue value = narrow_option_declaration(p, display_expression(p));
        char modifiers[22];
        VInterpolationFormat spec = {0};
        if (kind(p) == ':') {
            const char *format = p->lex.next;
            const char *close = format < end ? memchr(format, '}', (size_t)(end - format)) : NULL;
            if (!close) cf_die(line(p), "V: expected '}' after interpolation format");
            if (!(p->bindings && close == format + 1 && *format == '_'))
                spec = parse_interpolation_format(p, format, close, modifiers, line(p));
            s = close + 1;
        } else {
            if (kind(p) != '}') cf_die(line(p), "V: expected '}' after interpolation expression");
            s = p->lex.next;
        }
        at = line(p);
        p->lex = after;
        result = append_interpolation(p, &interpolation, result, value, spec, value_line);
        part = s;
        part_line = at;
    }
    if (part != end) {
        VValue suffix = v_string_literal(p, store_v_bytes(cf_str_between(part, end), part_line));
        result = append_interpolation(p, &interpolation, result, suffix, (VInterpolationFormat){0}, part_line);
    }
    return flush_interpolation(p, &interpolation, result, text.line);
}

