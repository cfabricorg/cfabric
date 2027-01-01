static void save_field_default(VField *field, VLexer expression) {
    if (field_defaults.count == UINT32_MAX) cf_die(expression.token.line, "V: too many field initializers");
    VFieldDefault *data = V_RESERVE(field_defaults, field_defaults.count + 1, expression.token.line, "V: out of memory for struct field defaults");
    data[field_defaults.count++] = (VFieldDefault){.expression = expression, .function = WIRE_NONE};
    field->default_expression = (uint32_t)field_defaults.count;
}

static bool c_constant_reference(VLexer lex);
static VType constant_cast_type(VToken token);
static void skip_constant_args(VParser *p);
static void skip_constant_fallback(VParser *p);

static bool static_infix(int kind) {
    /* arith_op also recognizes postfix updates and compound assignments. */
    return precedence(kind) > 0 && (arith_op(kind) || kind == V_AND || kind == V_OR || static_comparison(kind));
}

static void skip_initializer_suffix(VParser *p, int at) {
    while (kind(p) == '.' || kind(p) == '(' || kind(p) == '[') {
        if (take(p, '.')) expect_member_name(p, "an initializer member");
        else if (!v_skip_group(&p->lex, kind(p)))
            cf_die(at, "V: unterminated initializer call or subscript");
    }
}

static bool defer_named_field_default(VParser *p, VField *field, bool allow_reference) {
    VLexer start = p->lex, after = start;
    if (after.token.kind != V_NAME) return false;
    v_advance(&after);
    bool qualified = after.token.kind == '.';
    while (after.token.kind == '.') {
        v_advance(&after);
        if (!word_token(after.token)) return false;
        v_advance(&after);
    }
    if (type_application_followed_by(after, '(') || (callback_type(field->type) && after.token.kind == '['))
        v_skip_group(&after, '[');
    if (after.token.kind == '(') {
        if (!qualified && (constant_cast_type(start.token) || cf_str_eq(start.token.text, CF_STR_LIT("sizeof"))))
            return false;
        p->lex = after;
        v_advance(&p->lex);
        skip_constant_args(p);
        skip_initializer_suffix(p, start.token.line);
        if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
    } else {
        if (!allow_reference || after.token.kind == '{' || after.token.kind == '[') return false;
        if (after.token.line == start.token.line && after.token.kind != '}' &&
            after.token.kind != ';' && after.token.kind != '@') return false;
        p->lex = after;
    }
    save_field_default(field, start);
    return true;
}

static void register_field_default(VParser *p, VField *field) {
    if (callback_type(field->type) && kind(p) == V_FN) {
        save_field_default(field, p->lex);
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected a callback body");
        skip_block(&p->lex);
        return;
    }
    if (underlying(field->type) == VT_ERROR && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
        v_advance(&p->lex);
        field->has_default = true;
        return;
    }
    if (c_constant_reference(p->lex)) {
        VLexer after = p->lex;
        for (int i = 0; i < 3; i++) v_advance(&after);
        if (!arith_op(after.token.kind)) {
            /* The declaration and its C header bridge are registered after layout. */
            save_field_default(field, p->lex);
            p->lex = after;
            return;
        }
    }
    if (enum_type(field->type)) {
        VType previous = p->expected_enum;
        p->expected_enum = field->type;
        VStaticValue initial = parse_static_value(p, field->name);
        p->expected_enum = previous;
        if (enum_identity(initial.type) != enum_identity(field->type))
            cf_die(line(p), "V: expected a member of '%s'", type_name(field->type));
        field->initial = initial.value;
        field->has_default = true;
        return;
    }
    VLexer start = p->lex;
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken value = token(p);
    VType type = underlying(field->type);
    bool literal = true;
    if (!negative && !positive && (c_pointer(type) || callback_type(type)) &&
        (kind(p) == V_UNSAFE || (kind(p) == V_NAME && cf_str_eq(value.text, CF_STR_LIT("nil"))))) {
        bool wrapped = take(p, V_UNSAFE);
        if (wrapped) expect(p, '{', "'{' before nil");
        else if (type != VT_POINTER && !callback_type(type) && !v_is_c_file(p->program->files[p->file].path))
            cf_die(value.line, "V: nil requires unsafe");
        VToken nil = wrapped && kind(p) == V_INTEGER && cf_str_eq(token(p).text, CF_STR_LIT("0"))
            ? expect(p, V_INTEGER, "zero") : expect(p, V_NAME, "nil");
        if (nil.kind == V_NAME && !cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected nil as a pointer default");
        if (wrapped) expect(p, '}', "'}' after nil");
        field->initial.integer = 0;
    } else if (type == VT_RUNE && !negative && !positive && take(p, V_RUNE)) {
        field->initial.integer = v_rune_value(value);
    } else if ((type == VT_INT || type == VT_I32 || type == VT_I64 || type == VT_USIZE ||
               narrow_integer(type) || type == VT_RUNE || type == VT_U32 || floating(type)) &&
               take(p, V_INTEGER)) {
        int64_t integer = signed_integer_literal(value, negative, type);
        if (type == VT_USIZE && negative && integer != 0 && !translated_file(p)) cf_die(value.line, "V: negative usize default");
        if (type == VT_U32 && integer < 0) cf_die(value.line, "V: negative unsigned default");
        if (narrow_integer(type) && !fits_narrow_integer(type, integer, false))
            cf_die(value.line, "V: integer default overflows %s", type_name(type));
        if (floating(type)) field->initial.real = (double)integer;
        else field->initial.integer = integer;
    } else if (floating(type) && take(p, V_FLOAT)) {
        double real = float_literal(value);
        field->initial.real = negative ? -real : real;
    } else if (!negative && !positive && type == VT_BOOL &&
               (take(p, V_TRUE) || take(p, V_FALSE))) {
        field->initial.integer = value.kind == V_TRUE;
    } else if (!negative && !positive && type == VT_STRING && (take(p, V_STRING) || take(p, V_RAWSTRING))) {
        field->initial.string = store_v_literal(value);
    } else {
        literal = false;
    }
    if (!literal || static_infix(kind(p))) {
        p->lex = start;
        /* A default that simply names a value (a global, own or imported,
         * qualified or not — Vinix: `data_end u64 = page_size` with
         * memory's global) is evaluated per construction, not compile
         * time: defer the stored expression instead of dying as an
         * unknown constant. Resolution happens when the default is
         * evaluated, after every module's declarations are registered;
         * calls and casts keep the static path below. */
        if (!negative && !positive && kind(p) == V_NAME) {
            VToken head = token(p);
            VLexer look = p->lex;
            v_advance(&look);
            bool defer = false;
            if (look.token.kind == '.') {
                VLexer after = look;
                v_advance(&after);
                if (after.token.kind == V_NAME) {
                    VLexer tail = after;
                    v_advance(&tail);
                    if (tail.token.kind != '(' && tail.token.kind != '{' && !static_infix(tail.token.kind)) {
                        p->lex = after;
                        v_advance(&p->lex);
                        defer = true;
                    }
                }
            } else if (look.token.kind != '(' && look.token.kind != '{' && !static_infix(look.token.kind)) {
                v_advance(&p->lex);
                defer = true;
            }
            if (defer) {
                skip_initializer_suffix(p, head.line);
                if (kind(p) == V_INC || kind(p) == V_DEC) v_advance(&p->lex);
                save_field_default(field, start);
                return;
            }
            p->lex = start;
        }
        VStaticValue initial = parse_static_value(p, field->name);
        if (initial.runtime) {
            /* Deferred (e.g. a const derived from a not-yet-registered
             * imported global): evaluate the stored expression per
             * construction instead of requiring a static value now. */
            save_field_default(field, start);
            return;
        }
        if (initial.type != type && initial.type != field->type) {
            bool integer = initial.type == VT_INT || initial.type == VT_I32 || initial.type == VT_RUNE || initial.type == VT_U32;
            int64_t n = initial.value.integer;
            bool fits = integer && (type == VT_I64 ||
                ((type == VT_INT || type == VT_I32) && (integer_width(type) == 64 || (n >= INT32_MIN && n <= INT32_MAX))) ||
                (narrow_integer(type) && fits_narrow_integer(type, n, false)) ||
                ((type == VT_RUNE || type == VT_U32 || type == VT_USIZE) && initial.value.integer >= 0));
            if (!fits && !(floating(type) && (initial.type == VT_INT || floating(initial.type))))
                cf_die(value.line, "V: expected a %s constant as a struct field default", type_name(field->type));
            initial = cast_static_value(initial, type, value.line);
        }
        field->initial = initial.value;
    }
    field->has_default = true;
}

static VStaticValue integer_bits(VType type, uint64_t bits) {
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    bits &= mask;
    if (!unsigned_integer(type) && (bits & (UINT64_C(1) << (width - 1)))) bits |= ~mask;
    VStaticValue value = {.type = type};
    memcpy(&value.value.integer, &bits, sizeof(bits));
    return value;
}

static VType static_integer_type(VStaticValue left, VStaticValue right, VToken op) {
    if (!integer_width(left.type) || !integer_width(right.type))
        cf_die(op.line, "V: constant operator requires integer operands");
    if (left.type == right.type || op.kind == V_SHL || op.kind == V_SHR || op.kind == V_USHR)
        return left.type;
    if (left.type == VT_USIZE || right.type == VT_USIZE) {
        VStaticValue other = left.type == VT_USIZE ? right : left;
        if (other.value.integer < 0 || other.type == VT_I64)
            cf_die(op.line, "V: incompatible integer types in constant expression");
        return VT_USIZE;
    }
    if (left.type == VT_INT) {
        VStaticValue swap = left;
        left = right;
        right = swap;
    }
    if (left.type == VT_I64 || right.type == VT_I64) return VT_I64;
    if (left.type == VT_I32 || right.type == VT_I32) return VT_I32;
    if (right.type == VT_INT && right.untyped_integer && narrow_integer(left.type) &&
        fits_narrow_integer(left.type, right.value.integer, false)) return left.type;
    return VT_INT;
}

static __uint128_t static_int128(VStaticValue value, int at) {
    if (int128_type(value.type)) return value.value.wide;
    if (!integer_width(value.type)) cf_die(at, "V: integer constant required");
    if (unsigned_integer(value.type)) return (uint64_t)value.value.integer;
    return (__uint128_t)value.value.integer;
}

static VStaticValue fold_int128(VStaticValue left, VStaticValue right, VToken op) {
    VType type = int128_type(left.type) ? left.type : right.type;
    __uint128_t a = static_int128(left, op.line), b = static_int128(right, op.line), bits;
    bool uns = type == VT_U128;
    switch (op.kind) {
    case '+': bits = a + b; break;
    case '-': bits = a - b; break;
    case '*': bits = a * b; break;
    case '&': bits = a & b; break;
    case '|': bits = a | b; break;
    case '^': bits = a ^ b; break;
    case '/': case '%': {
        if (!b) cf_die(op.line, "V: division by zero in constant expression");
        bool neg_a = !uns && (a >> 127), neg_b = !uns && (b >> 127);
        if (neg_a) a = 0 - a;
        if (neg_b) b = 0 - b;
        bits = op.kind == '/' ? a / b : a % b;
        if (op.kind == '/' ? neg_a != neg_b : neg_a) bits = 0 - bits;
        break;
    }
    case V_SHL: case V_SHR: case V_USHR:
        if (!int128_type(left.type)) {
            if (b >= integer_width(left.type)) cf_die(op.line, "V: shift count out of range in constant expression");
            return fold_integer(left, integer_bits(VT_USIZE, (uint64_t)b), op);
        }
        if (b >= 128) cf_die(op.line, "V: shift count out of range in constant expression");
        if (op.kind == V_SHL) bits = a << b;
        else if (op.kind == V_SHR && !uns && (a >> 127)) bits = ~((~a) >> b);
        else bits = a >> b;
        if (op.kind == V_USHR) type = VT_U128;
        break;
    default: cf_die(op.line, "V: unsupported 128-bit constant operator");
    }
    return (VStaticValue){.type = type, .value.wide = bits};
}

static VStaticValue fold_integer(VStaticValue left, VStaticValue right, VToken op) {
    if (op.kind == V_USHR && left.integer_literal && left.type == VT_INT && integer_width(right.type)) {
        uint64_t count = (uint64_t)right.value.integer;
        return integer_bits(VT_U32, count < 32 ? (uint32_t)left.value.integer >> count : 0);
    }
    if (int128_type(left.type) || int128_type(right.type)) return fold_int128(left, right, op);
    VType type = static_integer_type(left, right, op);
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    uint64_t a = (uint64_t)left.value.integer, b = (uint64_t)right.value.integer;
    uint64_t bits;
    switch (op.kind) {
    case '+': bits = a + b; break;
    case '-': bits = a - b; break;
    case '*': bits = a * b; break;
    case V_POWER:
        if (right.value.integer < 0) {
            if (!a) bits = UINT64_MAX;
            else if (a == 1 || (a == UINT64_MAX && !unsigned_integer(type))) bits = b & 1 ? a : 1;
            else bits = 0;
        } else {
            bits = 1;
            for (; b; b >>= 1, a *= a)
                if (b & 1) bits *= a;
        }
        break;
    case '/': case '%': {
        if (!b) cf_die(op.line, "V: division by zero in constant expression");
        if (unsigned_integer(type)) {
            bits = op.kind == '/' ? a / b : a % b;
        } else {
            int64_t dividend = left.value.integer, divisor = right.value.integer;
            if (dividend == INT64_MIN && divisor == -1)
                cf_die(op.line, "V: signed division overflows in constant expression");
            bits = op.kind == '/' ? dividend / divisor : dividend % divisor;
        }
        break;
    }
    case '&': bits = a & b; break;
    case '|': bits = a | b; break;
    case '^': bits = a ^ b; break;
    case V_SHL: case V_SHR: case V_USHR:
        if (b >= width) cf_die(op.line, "V: shift count out of range in constant expression");
        if (op.kind == V_SHL) {
            bits = a << b;
        } else {
            bits = (a & mask) >> b;
            if (op.kind == V_SHR && !unsigned_integer(type) && left.value.integer < 0)
                bits |= mask ^ (mask >> b);
        }
        break;
    default: cf_die(op.line, "V: unsupported constant operator");
    }
    VStaticValue result = integer_bits(op.kind == V_USHR ? unsigned_integer_type(type) : type, bits);
    result.untyped_integer = op.kind != V_USHR && left.untyped_integer && right.untyped_integer;
    return result;
}

static VType constant_cast_type(VToken token) {
    VType type = builtin_type(token);
    return type == VT_INT || type == VT_I32 || type == VT_I64 || narrow_integer(type) || type == VT_RUNE || type == VT_U32 || type == VT_USIZE ||
        int128_type(type) || floating(type) ? type : VT_VOID;
}

static VType constant_alias_cast(VParser *p, VLexer *lex) {
    VLexer after = *lex;
    VToken name = after.token;
    if (name.kind != V_NAME) return VT_VOID;
    v_advance(&after);
    int module = -1;
    if (after.token.kind == '.') {
        module = v_find_import(&p->program->files[p->file], name.text, false);
        if (module < 0) return VT_VOID;
        v_advance(&after);
        name = after.token;
        if (name.kind != V_NAME) return VT_VOID;
        v_advance(&after);
    }
    if (after.token.kind != '(') return VT_VOID;
    *lex = after;
    if (p->scanning_static) return VT_VOID;
    VType alias = module < 0 ? unqualified_alias(p, name) : accessible_alias(p, (uint16_t)module, name);
    VType base = underlying(alias);
    if (alias && array_type(base)) {
        v_advance(&after);
        return after.token.kind == '[' ? alias : VT_VOID;
    }
    if (!alias || (enum_type(alias) && enum_identity(alias) == alias) || (!integer_width(base) && !floating(base))) return VT_VOID;
    return alias;
}

static void resolve_constant(VParser *p, VConstant *value);

static VLexer select_constant_branch(VParser *p, CfStr name) {
    VLexer selected = {0};
    bool otherwise = false;
    do {
        bool enabled = otherwise || comptime_condition(p, 1);
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time constant branch");
        if (enabled && !selected.token.kind) {
            selected = p->lex;
            v_advance(&selected);
        }
        skip_block(&p->lex);
        if (otherwise || !take(p, V_CT_ELSE)) break;
        otherwise = !take(p, V_CT_IF);
    } while (true);
    if (!selected.token.kind) cf_die(line(p), "V: no selected branch for constant '%.*s'", CF_STR_FMT(name));
    return selected;
}

static VStaticValue parse_static_condition(VParser *p, CfStr name) {
    enter(p);
    VLexer selected = select_constant_branch(p, name), after = p->lex;
    p->lex = selected;
    VStaticValue value = parse_static_value(p, name);
    expect(p, '}', "'}' after compile-time constant");
    p->lex = after;
    p->depth--;
    return value;
}

static VStaticValue coerce_static_element(VStaticValue value, VType type, int at) {
    if (!type || !value.type || value.type == type) return value;
    if (record_type(type) && underlying(type) == underlying(value.type)) {
        value.type = type;
        return value;
    }
    if (value.type == VT_INT || value.type == VT_I32 || value.type == VT_RUNE || value.type == VT_U32) {
        int64_t number = value.value.integer;
        if (narrow_integer(type)) {
            if (!fits_narrow_integer(type, number, false))
                cf_die(at, "V: constant array element overflows %s", type_name(type));
            return cast_static_value(value, type, at);
        }
        if (type == VT_INT || type == VT_I32 || type == VT_I64 || ((type == VT_RUNE || type == VT_U32 || type == VT_USIZE) && number >= 0) || floating(type))
            return cast_static_value(value, type, at);
    }
    if (type == VT_F32 && value.type == VT_F64) return cast_static_value(value, type, at);
    cf_die(at, "V: constant array elements must have one type");
}

static size_t reserve_static_items(size_t count, int at) {
    size_t base = static_array_items.count;
    if (!count) return base;
    V_RESERVE(static_array_items, base + count, at, "V: cannot collect constant collection elements");
    static_array_items.count += count;
    return base;
}

static void collect_static_items(const VStaticValue *items, size_t count, int at) {
    size_t base = reserve_static_items(count, at);
    if (count) memcpy(static_array_items.data + base, items, count * sizeof(*items));
}

static uint32_t finish_static_items(size_t base, bool save, int at) {
    size_t count = static_array_items.count - base;
    static_array_items.count = base;
    size_t first = array_constants.count;
    if (save && count) {
        if (count > UINT32_MAX - first) cf_die(at, "V: too many constant collection elements");
        VStaticValue *data = V_RESERVE(array_constants, first + count, at, "V: cannot allocate constant collection literal");
        memcpy(data + first, static_array_items.data + base, count * sizeof(*data));
        array_constants.count += count;
    }
    return (uint32_t)first;
}

static bool fixed_array_type_followed_by(VLexer lex, int delimiter) {
    const char *end;
    do {
        v_advance(&lex);
        while (lex.token.kind != ']') {
            int kind = lex.token.kind;
            if (!kind || kind == ',') return false;
            if (kind == '(' || kind == '[' || kind == '{') {
                if (!v_skip_group(&lex, kind)) return false;
            } else {
                v_advance(&lex);
            }
        }
        int at = lex.token.line;
        end = lex.next;
        v_advance(&lex);
        if (lex.token.line != at) return false;
    } while (lex.token.kind == '[');
    if (array_logical_and(lex, end)) return false;
    while (lex.token.kind == '&' || lex.token.kind == V_AND || lex.token.kind == '?') v_advance(&lex);
    if (lex.token.kind == V_CHAN ||
        (lex.token.kind == V_NAME && cf_str_eq(lex.token.text, CF_STR_LIT("thread")))) {
        v_advance(&lex);
        if (lex.token.kind == delimiter) return true;
        if (lex.token.kind == '?' || lex.token.kind == '!') v_advance(&lex);
        while (lex.token.kind == '&') v_advance(&lex);
    }
    while (lex.token.kind == '[' && v_skip_group(&lex, '[')) {
        while (lex.token.kind == '?' || lex.token.kind == '&') v_advance(&lex);
    }
    while (lex.token.kind == V_NAME && cf_str_eq(lex.token.text, CF_STR_LIT("map"))) {
        v_advance(&lex);
        if (!v_skip_group(&lex, '[')) return false;
        while (lex.token.kind == '?' || lex.token.kind == '&' || lex.token.kind == '[') {
            if (lex.token.kind != '[') v_advance(&lex);
            else if (!v_skip_group(&lex, '[')) return false;
        }
    }
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    return lex.token.kind == delimiter || type_application_followed_by(lex, delimiter);
}

static VStaticValue parse_fixed_array_constant(VParser *p, CfStr name, int at) {
    if (p->scanning_static) {
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected '{' after fixed array type");
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    VType type = parse_type(p);
    VArrayType array = array_of(type);
    expect(p, '{', "'{' after fixed array type");
    VStaticValue initial = {0};
    size_t base = static_array_items.count;
    bool repeated = true;
    if (!take(p, '}')) {
        enter(p);
        VToken field = expect(p, V_NAME, "init in fixed array literal");
        if (!cf_str_eq(field.text, CF_STR_LIT("init"))) cf_die(field.line, "V: expected init in fixed array literal");
        expect(p, ':', "':' after init");
        VLexer expression = p->lex;
        uint32_t outer = p->constant_array_index;
        bool used = p->constant_index_used;
        p->constant_index_used = false;
        for (uint32_t i = 0; i < array.length; i++) {
            p->constant_array_index = i + 1;
            p->lex = expression;
            initial = coerce_static_element(parse_static_value(p, name), array.element, at);
            if (!p->constant_index_used) break;
            repeated = false;
            collect_static_items(&initial, 1, at);
        }
        p->constant_array_index = outer;
        p->constant_index_used = used;
        take(p, ',');
        expect(p, '}', "'}' after fixed array initializer");
        p->depth--;
    }
    if (repeated) collect_static_items(&initial, 1, at);
    uint32_t first = finish_static_items(base, true, at);
    return (VStaticValue){.type = type, .first = first, .count = array.length, .repeated = repeated};
}

static VStaticValue parse_constant_expression(VParser *p, CfStr name, int min_prec, bool defer);

static VStaticValue parse_static_array(VParser *p, CfStr name, VType element, bool defer) {
    int at = line(p);
    if (peek(p) == ']') {
        VType type = parse_type(p);
        expect(p, '{', "'{' after constant array type");
        expect(p, '}', "'}' for an empty constant array");
        return (VStaticValue){.type = type};
    }
    if (fixed_array_type_followed_by(p->lex, '{')) return parse_fixed_array_constant(p, name, at);
    expect(p, '[', "'[' in constant array");
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static;
    enter(p);
    uint32_t count = 0;
    bool pending = false, runtime = false, untyped = !element;
    do {
        if (!kind(p)) cf_die(at, "V: unterminated constant array literal");
        int element_line = line(p);
        VType expected = p->expected_enum, integer = p->expected_integer;
        p->expected_enum = enum_type(element) ? element : VT_VOID;
        p->expected_integer = wide_integer(element) ? element : VT_VOID;
        VStaticValue value = parse_constant_expression(p, name, 1, defer);
        runtime |= value.runtime;
        p->expected_enum = expected;
        p->expected_integer = integer;
        if (!count && !element) element = value.type;
        if (untyped && value.untyped_integer && element == VT_INT && value.type == VT_I64) {
            element = VT_I64;
            for (size_t i = base; i < static_array_items.count; i++) static_array_items.data[i].type = element;
        }
        untyped &= value.untyped_integer;
        if (count == UINT32_MAX) cf_die(at, "V: too many constant array elements");
        value = coerce_static_element(value, element, element_line);
        pending |= !value.type;
        if (save && !pending) collect_static_items(&value, 1, at);
        count++;
        take(p, ',');
    } while (kind(p) != ']');
    expect(p, ']', "']' after constant array");
    p->depth--;
    bool fixed = take(p, '!');
    uint32_t first = finish_static_items(base, save && !pending && !runtime, at);
    if (pending) return (VStaticValue){0};
    VType type = array_tag(element, fixed ? count : 0, at);
    return (VStaticValue){.type = type, .first = first, .count = count, .runtime = runtime};
}

static bool static_map_key_equal(VType type, VStaticValue a, VStaticValue b) {
    if (array_type(type)) {
        VArrayType array = array_of(type);
        bool repeat_a = !a.type || a.repeated, repeat_b = !b.type || b.repeated;
        uint32_t count = repeat_a && repeat_b ? 1 : array.length;
        for (uint32_t i = 0; i < count; i++) {
            VStaticValue left = a.type ? array_constants.data[a.first + (repeat_a ? 0 : i)] : a;
            VStaticValue right = b.type ? array_constants.data[b.first + (repeat_b ? 0 : i)] : b;
            if (!static_map_key_equal(array.element, left, right)) return false;
        }
        return true;
    }
    if (underlying(type) == VT_STRING) {
        if (!a.type || !b.type) {
            uint32_t offset = a.type ? a.value.string : b.value.string;
            return (!a.type && !b.type) || (!binary_literal_size(offset) && !g_cf.str_pool[offset]);
        }
        return !literal_order(a.value.string, b.value.string);
    }
    if (floating(type)) return float_bits(type, a.value.real) == float_bits(type, b.value.real);
    int64_t left = !a.type && enum_type(type) ? enum_default_value(type) : a.value.integer;
    int64_t right = !b.type && enum_type(type) ? enum_default_value(type) : b.value.integer;
    return left == right;
}

static VStaticValue parse_static_map(VParser *p, CfStr name) {
    int at = expect(p, '{', "'{' in constant map").line;
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static, pending = false, runtime = false;
    VType key = VT_VOID, value = VT_VOID;
    uint32_t count = 0;
    enter(p);
    do {
        int entry_line = line(p);
        VStaticValue items[2];
        VType expected = p->expected_enum;
        p->expected_enum = enum_type(key) ? key : VT_VOID;
        items[0] = parse_static_value(p, name);
        expect(p, ':', "':' after map key");
        unsigned value_depth = p->constant_map_value_depth;
        p->constant_map_value_depth = p->resolving_constant_map ? p->depth : 0;
        p->expected_enum = enum_type(value) ? value : VT_VOID;
        items[1] = parse_static_value(p, name);
        p->expected_enum = expected;
        p->constant_map_value_depth = value_depth;
        if (!count) {
            key = items[0].type;
            value = items[1].type;
        }
        if ((key && items[0].type && key != items[0].type) ||
            (value && items[1].type && value != items[1].type))
            cf_die(entry_line, "V: constant map keys and values must have consistent types");
        pending |= !items[0].type || !items[1].type;
        if (items[0].runtime) cf_die(entry_line, "V: a constant map key must be known at compile time");
        runtime |= items[1].runtime;
        if (save && !pending && !runtime) {
            if (!supported_map_key(key))
                cf_die(entry_line, "V: unsupported map key type '%s'", type_name(key));
            for (size_t i = base; i < static_array_items.count; i += 2)
                if (static_map_key_equal(key, static_array_items.data[i], items[0]))
                    cf_die(entry_line, "V: duplicate key in constant map literal");
            collect_static_items(items, 2, at);
        }
        if (count == UINT32_MAX / 2) cf_die(at, "V: too many constant map entries");
        count++;
        take(p, ',');
    } while (!take(p, '}'));
    p->depth--;
    uint32_t first = finish_static_items(base, save && !pending && !runtime, at);
    if (pending) return (VStaticValue){0};
    return (VStaticValue){.type = map_tag(key, value, at), .first = first, .count = count, .runtime = runtime};
}

static bool static_record_literal(VLexer lex, VLexer *body) {
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    if (lex.token.kind != '{') return false;
    *body = lex;
    return true;
}

static VStaticValue parse_static_record(VParser *p, CfStr constant_name, VLexer body, bool defer) {
    if (p->scanning_static) {
        p->lex = body;
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    int at = line(p);
    VType type = parse_type(p);
    if (!record_type(type) || record_of(type)->is_sum || record_of(type)->is_union ||
        record_of(type)->is_interface || record_of(type)->is_map)
        cf_die(at, "V: expected a struct type in constant literal");
    VRecord *record = record_of(type);
    layout_record(p, record);
    if (record->noinit && record->module != current_module(p))
        cf_die(at, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    expect(p, '{', "'{' in constant struct literal");
    size_t base = reserve_static_items(record->field_count, at);
    if (record->field_count)
        memset(static_array_items.data + base, 0, record->field_count * sizeof(*static_array_items.data));
    size_t initialized = begin_field_set(record, at);
    bool runtime = false;
    bool named = word_token(token(p)) && peek(p) == ':';
    uint32_t position = 0;
    enter(p);
    while (!take(p, '}')) {
        int field_at = line(p), index;
        if (named) {
            VToken name = expect_member_name(p, "a field name");
            expect(p, ':', "':' after field name");
            index = field_index(record, name.text);
            if (index < 0) cf_die(name.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(name.text), record->name);
        } else {
            if (position == record->field_count) cf_die(field_at, "V: too many fields in '%s' literal", record->name);
            index = (int)position++;
        }
        const VField *field = &record->fields[index];
        check_field_access(p, record, field, field_at);
        mark_field_initialized(record, initialized + (size_t)index, field_at);
        VType expected = p->expected_enum;
        p->expected_enum = enum_type(field->type) ? field->type : VT_VOID;
        VStaticValue value;
        int id = callback_type(field->type) && kind(p) == V_NAME ?
                 find_function(p, current_module(p), token(p).text, VT_VOID) : -1;
        if (id >= 0) {
            VToken name = expect(p, V_NAME, "a callback");
            if (!compatible_callback(field->type, function_reference_type(p, id, name), 0))
                cf_die(field_at, "V: incompatible callback for field '%.*s'", CF_STR_FMT(field->name));
            value = (VStaticValue){.type = field->type, .value.function = (uint32_t)id + 1};
        } else if (pointer_type(field->type) && take(p, V_UNSAFE)) {
            expect(p, '{', "'{' in constant pointer initializer");
            value = (VStaticValue){.type = field->type};
            if (take(p, '&')) {
                VToken target = expect(p, V_NAME, "a constant array name");
                const VConstant *array = find_constant(current_module(p), target.text);
                if (!array || !array->resolving || !cf_str_eq(target.text, constant_name) ||
                    array->static_initializer.token.kind != '[')
                    cf_die(target.line, "V: expected the enclosing constant array");
                value.indexed_address = true;
                value.first = (uint32_t)(array - constants.data);
                expect(p, '[', "'[' after constant array");
                VStaticValue index = parse_static_value(p, constant_name);
                if (!integer_width(index.type) || index.runtime)
                    cf_die(target.line, "V: expected a constant integer index");
                value.value.integer = index.value.integer;
                expect(p, ']', "']' after constant array index");
            } else {
                VToken nil = expect(p, V_NAME, "nil");
                if (!cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected nil");
            }
            expect(p, '}', "'}' after constant pointer initializer");
        } else {
            if (field->inline_array && kind(p) == '[')
                value = parse_static_array(p, constant_name, array_of(field->type).element, defer);
            else
                value = parse_constant_expression(p, constant_name, 1, defer);
            runtime |= value.runtime;
            value = coerce_static_element(value, field->type, field_at);
        }
        static_array_items.data[base + (size_t)index] = value;
        p->expected_enum = expected;
        if (!take(p, ',') && kind(p) != '}' && (!named || line(p) == field_at))
            cf_die(line(p), "V: expected ',' or '}' after field value");
    }
    p->depth--;
    if (position && position != record->field_count)
        cf_die(at, "V: positional '%s' literal requires all fields", record->name);
    check_literal_fields(p, record, initialized, at);
    initialized_fields.count = initialized;
    uint32_t first = finish_static_items(base, !runtime, at);
    return (VStaticValue){.type = type, .first = first, .count = record->field_count, .runtime = runtime};
}

static VStaticValue cast_static_value(VStaticValue value, VType type, int at) {
    value.type = underlying(value.type);
    if (array_type(type) && value.type == type) return value;
    if (value.type == VT_BOOL && (integer_width(type) || floating(type))) value.type = VT_INT;
    if (int128_type(type)) {
        if (floating(value.type)) {
            double n = trunc(value.value.real);
            double limit = type == VT_U128 ? 0x1p128 : 0x1p127;
            if (!(n >= (type == VT_U128 ? 0.0 : -limit) && n < limit))
                cf_die(at, "V: constant cast overflows %s", type_name(type));
            __uint128_t bits = (__uint128_t)fabs(n);
            return (VStaticValue){.type = type, .value.wide = n < 0 ? 0 - bits : bits};
        }
        return (VStaticValue){.type = type, .value.wide = static_int128(value, at)};
    }
    if (int128_type(value.type)) {
        __uint128_t bits = value.value.wide;
        if (integer_width(type)) return integer_bits(type, (uint64_t)bits);
        if (!floating(type)) cf_die(at, "V: constant cast requires a number");
        bool negative = value.type == VT_I128 && (bits >> 127);
        if (negative) bits = 0 - bits;
        double real = type == VT_F32 ? (float)bits : (double)bits;
        return (VStaticValue){.type = type, .value.real = negative ? -real : real};
    }
    bool integer = integer_width(value.type) != 0;
    if (!integer && !floating(value.type)) cf_die(at, "V: constant cast requires a number");
    if (floating(type)) {
        double real = floating(value.type) ? value.value.real : value.type == VT_USIZE
            ? (double)(uint64_t)value.value.integer : (double)value.value.integer;
        if (type == VT_F32) real = (float)real;
        return (VStaticValue){.type = type, .value.real = real};
    }
    if (!integer) {
        bool uns = unsigned_integer(type);
        double result = trunc(value.value.real);
        double limit = ldexp(1.0, (int)integer_width(type) - !uns);
        if (!(result >= (uns ? 0.0 : -limit) && result < limit))
            cf_die(at, "V: constant cast overflows %s", type_name(type));
        uint64_t bits = uns ? (uint64_t)result : (uint64_t)(int64_t)result;
        return integer_bits(type, bits);
    }
    int64_t n = value.value.integer;
    if (narrow_integer(type)) {
        if (!fits_narrow_integer(type, n, true)) cf_die(at, "V: constant cast overflows %s", type_name(type));
        n = narrow_integer_value(type, n);
    }
    switch (type) {
    case VT_RUNE: case VT_U32: n = (uint32_t)n; break;
    case VT_INT: if (cf_target_dos32()) n = (int32_t)n; break;
    case VT_I32: n = (int32_t)n; break;
    }
    return (VStaticValue){.type = type, .value.integer = n};
}

static VStaticValue signed_static_value(VStaticValue value, VToken token, bool negative) {
    if (int128_type(value.type)) {
        if (negative) value.value.wide = 0 - value.value.wide;
        return value;
    }
    if (integer_width(value.type)) {
        uint64_t bits = (uint64_t)value.value.integer;
        VStaticValue result = integer_bits(value.type, negative ? 0 - bits : bits);
        result.untyped_integer = value.untyped_integer;
        return result;
    }
    if (floating(value.type)) {
        if (negative) value.value.real = -value.value.real;
    } else if (value.type) {
        cf_die(token.line, "V: unary sign requires a numeric constant");
    }
    return value;
}

static VStaticValue parse_define_value(VParser *p, int at) {
    expect(p, '(', "'(' after $d");
    VToken token = expect(p, V_STRING, "a define name in $d");
    CfStr name = cf_str(token.text.ptr + 1, token.text.len - 2);
    expect(p, ',', "',' before the $d default value");
    enter(p);
    VStaticValue value = parse_static_value(p, name);
    p->depth--;
    expect(p, ')', "')' after the $d default value");
    if (!value.type) return value;
    if (value.type != VT_BOOL && value.type != VT_STRING && !integer_width(value.type) && !floating(value.type))
        cf_die(at, "V: $d requires a scalar default value");

    const char *input = NULL;
    for (uint32_t i = g_cf.cli_def_count; i; i--) {
        if (!cf_str_eq(name, cf_str_cstr(g_cf.cli_defs_name[i - 1]))) continue;
        input = g_cf.cli_defs_val[i - 1];
        break;
    }
    if (!input) return value;
    if (value.type == VT_STRING) {
        if (p->declaring_records || p->saving_static) value.value.string = cf_store_literal(input, strlen(input) + 1);
        return value;
    }
    if (value.type == VT_BOOL) {
        if (!strcmp(input, "true") || !strcmp(input, "1")) value.value.integer = true;
        else if (!strcmp(input, "false") || !strcmp(input, "0")) value.value.integer = false;
        else cf_die(at, "V: expected a bool value for -D%.*s", CF_STR_FMT(name));
        return value;
    }
    VLexer lex = {.next = input, .token.line = at};
    v_advance(&lex);
    bool negative = lex.token.kind == '-';
    if (negative || lex.token.kind == '+') v_advance(&lex);
    VToken number = lex.token;
    v_advance(&lex);
    if (lex.token.kind || (number.kind != V_INTEGER && !(number.kind == V_FLOAT && floating(value.type))))
        cf_die(at, "V: expected a numeric literal for -D%.*s", CF_STR_FMT(name));
    if (floating(value.type)) {
        double result = number.kind == V_FLOAT ? float_literal(number)
                                               : (double)signed_integer_literal(number, false, VT_I64);
        result = negative ? -result : result;
        value.value.real = value.type == VT_F32 ? (float)result : result;
    } else {
        VType wide = value.type == VT_USIZE || value.type == VT_U32 ? value.type : VT_I64;
        int64_t result = signed_integer_literal(number, negative, wide);
        if ((negative && unsigned_integer(value.type)) ||
            (narrow_integer(value.type) && !fits_narrow_integer(value.type, result, false)) ||
            (integer_width(value.type) == 32 && !unsigned_integer(value.type) && (result < INT32_MIN || result > INT32_MAX)))
            cf_die(at, "V: -D%.*s overflows %s", CF_STR_FMT(name), type_name(value.type));
        value.value.integer = result;
    }
    return value;
}

static VStaticValue fold_float(VStaticValue left, VStaticValue right, VToken op) {
    bool f32 = left.type == VT_F32 || right.type == VT_F32;
    bool f64 = (left.type == VT_F64 && !left.untyped_float) || (right.type == VT_F64 && !right.untyped_float);
    VType type = f32 && !f64 ? VT_F32 : VT_F64;
    double a = cast_static_value(left, type, op.line).value.real;
    double b = cast_static_value(right, type, op.line).value.real;
    double result;
    switch (op.kind) {
    case '+': result = a + b; break;
    case '-': result = a - b; break;
    case '*': result = a * b; break;
    case V_POWER: result = pow(a, b); break;
    case '/':
        if (b == 0) cf_die(op.line, "V: division by zero in constant expression");
        result = a / b;
        break;
    default: cf_die(op.line, "V: unsupported floating-point constant operator");
    }
    return (VStaticValue){.type = type, .untyped_float = !f32 && !f64,
                          .value.real = type == VT_F32 ? (float)result : result};
}

static void resolve_enum_member(VParser *p, VType owner, size_t index);
static VType comptime_type_expression(VParser *p);

static VStaticValue static_enum_member(VParser *p, VType type, VToken member) {
    if (flag_enum_type(type) && cf_str_eq(member.text, CF_STR_LIT("zero")) && take(p, '(')) {
        expect(p, ')', "')' after zero");
        return (VStaticValue){.type = type};
    }
    const VEnumMember *entry = lookup_enum_member(type, member.text);
    if (entry) {
        size_t index = entry - enum_members.data;
        if (entry->pending) resolve_enum_member(p, enum_identity(type), index);
        if (p->initializing_enum && enum_members.data[index].symbolic) p->symbolic_enum = true;
    }
    return (VStaticValue){.type = type, .value.integer = find_enum_member(type, member)};
}

static VConstant *constant_reference(VParser *p, CfStr qualifier, VToken name, VStaticValue *function) {
    const VFile *scope = &p->program->files[p->file];
    int module = v_find_import(scope, qualifier.len ? qualifier : name.text, !qualifier.len);
    const VConstant *target = qualifier.len ? accessible_constant(p, module, name)
                                            : unqualified_constant(p, name, module);
    if (target) return &constants.data[target - constants.data];
    if (module < 0 && !qualifier.len) module = current_module(p);
    int id = module >= 0 ? find_function(p, module, name.text, VT_VOID) : -1;
    if (id < 0) cf_die(name.line, "V: unknown constant '%.*s'", CF_STR_FMT(name.text));
    *function = (VStaticValue){.type = function_reference_type(p, id, name), .value.function = (uint32_t)id + 1};
    return NULL;
}

/* A literal-initialized global folds like a constant in static contexts
 * (Vinix: `const chunk_size = page_size` where memory.page_size is a
 * __global initialized to u64(0x1000) in the arch file selected for this
 * build). Falls back to the declaring-pass cache when the global itself
 * is not registered yet in this pass. */
/* AUDIT[RED] V-13 (source): Vinix workaround folds mutable __global into compile-time const */
static bool literal_global_fold(VParser *p, CfStr qualifier, VToken name, VStaticValue *out) {
    const VGlobal *global = NULL;
    if (qualifier.len) {
        int module = v_find_import(&p->program->files[p->file], qualifier, false);
        if (module >= 0 && !accessible_constant(p, (uint16_t)module, name))
            global = find_global((uint16_t)module, name.text);
    } else {
        int module = v_find_import(&p->program->files[p->file], name.text, true);
        if (module < 0 && !find_constant(current_module(p), name.text))
            global = visible_global(p, name.text);
    }
    if (global && global->initial.type && !global->initializer.kind &&
        !global->expression.token.kind && !global->c_initializer.kind && !global->c_extern) {
        *out = (VStaticValue){.type = global->initial.type,
                              .untyped_float = global->initial.untyped_float,
                              .untyped_integer = global->initial.untyped_integer,
                              .value = global->initial.value};
        return true;
    }
    if (global) return false;
    const VFile *scope = &p->program->files[p->file];
    uint16_t self = current_module(p);
    int best = -1;
    for (size_t i = 0; i < literal_globals.count; i++) {
        const VLiteralGlobal *entry = &literal_globals.data[i];
        if (!cf_str_eq(entry->name, name.text)) continue;
        int rank = 0;
        if (qualifier.len) {
            int qm = v_find_import(scope, qualifier, false);
            if (qm < 0 || entry->module != (uint16_t)qm) continue;
            rank = 2;
        } else if (entry->module == self) rank = 2;
        else {
            for (size_t j = 0; j < scope->import_count; j++)
                if (scope->imports[j].module == entry->module) rank = 1;
        }
        if (rank > best) best = (int)i;
        if (best == 2) break;
    }
    if (best < 0) return false;
    const VStaticValue *initial = &literal_globals.data[best].initial;
    *out = (VStaticValue){.type = initial->type,
                          .untyped_float = initial->untyped_float,
                          .untyped_integer = initial->untyped_integer,
                          .value = initial->value};
    return true;
}

static VStaticValue static_constant_reference(VParser *p, VToken name, bool defer) {
    if (p->constant_array_index && (cf_str_eq(name.text, CF_STR_LIT("index")) || cf_str_eq(name.text, CF_STR_LIT("it")))) {
        p->constant_index_used = true;
        return (VStaticValue){.type = VT_INT, .value.integer = p->constant_array_index - 1};
    }
    const VConstant *qualified = current_module_constant(p, name.text, &p->lex);
    if (!qualified && defer && kind(p) == '.') {
        const VGlobal *global = visible_global(p, name.text);
        const VConstant *source = find_constant(current_module(p), name.text);
        if (global || source) {
            VType type;
            if (global) type = global->type;
            else {
                size_t index = (size_t)(source - constants.data);
                resolve_constant(p, &constants.data[index]);
                type = infer_constant_type(p, &constants.data[index]);
            }
            type = path_value_type(p, type, &p->lex, true);
            if (!type) cf_die(name.line, "V: invalid constant field access");
            return (VStaticValue){.type = type, .runtime = true};
        }
    }
    CfStr qualifier = {0};
    if (!qualified && take(p, '.')) {
        qualifier = name.text;
        name = expect_member_name(p, "a qualified constant name");
        if (take(p, '.')) {
            VToken member = expect_member_name(p, "an enum member");
            if (p->scanning_static) {
        if (take(p, '(')) skip_constant_args(p);
        return (VStaticValue){0};
    }
            int module = v_find_import(&p->program->files[p->file], qualifier, false);
            VType type = module < 0 ? VT_VOID : accessible_alias(p, (uint16_t)module, name);
            if (!enum_type(type)) cf_die(name.line, "V: expected a qualified enum type");
            return static_enum_member(p, type, member);
        }
        if (!p->scanning_static) {
            VType type = unqualified_alias(p, (VToken){.text = qualifier, .line = name.line});
            if (enum_type(type)) return static_enum_member(p, type, name);
        }
    }
    if (p->scanning_static) {
        if (take(p, '(')) skip_constant_args(p);
        return (VStaticValue){0};
    }
    if (!qualified) {
        VStaticValue folded;
        if (literal_global_fold(p, qualifier, name, &folded)) return folded;
    }
    VStaticValue function;
    VConstant *value = qualified ? &constants.data[qualified - constants.data]
                                 : constant_reference(p, qualifier, name, &function);
    if (!value) return function;
    size_t index = (size_t)(value - constants.data);
    unsigned value_depth = p->constant_map_value_depth;
    bool inferring = value_depth && p->depth == value_depth;
    p->constant_map_value_depth = 0;
    resolve_constant(p, value);
    p->constant_map_value_depth = value_depth;
    value = &constants.data[index];
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (runtime_constant(value) && (inferring || defer)) {
        size_t source = (size_t)(value - constants.data);
        VType type = infer_constant_type(p, value);
        constants.data[source].type = type;
        return (VStaticValue){.type = type, .runtime = true};
    }
    if (!value->type || runtime_constant(value) || value->process_arguments)
        cf_die(name.line, "V: '%.*s' is not a compile-time constant", CF_STR_FMT(name.text));
    return (VStaticValue){.type = value->type, .untyped_float = value->untyped_float,
                          .untyped_integer = value->untyped_integer, .repeated = value->array_repeated,
                          .value = value->value,
                          .first = value->array_first, .count = value->array_count};
}

static VStaticValue static_string_literal(VParser *p, VToken text) {
    bool save = p->declaring_records || p->saving_static;
    VLexer member = p->lex;
    if (kind(p) == '.') v_advance(&member);
    if (kind(p) != '.' || !cf_str_eq(member.token.text, CF_STR_LIT("bytes")))
        return (VStaticValue){.type = VT_STRING, .value.string = save ? store_v_literal(text) : 0};
    p->lex = member;
    v_advance(&p->lex);
    expect(p, '(', "'(' after bytes");
    expect(p, ')', "')' after bytes");
    VStaticValue result = {.type = array_tag(VT_BYTE, 0, text.line)};
    if (save) {
        uint32_t offset = text.kind == V_RAWSTRING ? v_store_string(text) :
            v_store_sized_string(cf_str(text.text.ptr + 1, text.text.len - 2), text.line, &result.count);
        const char *bytes = g_cf.str_pool + offset;
        if (!result.count) result.count = (uint32_t)strlen(bytes);
        size_t base = reserve_static_items(result.count, text.line);
        for (uint32_t i = 0; i < result.count; i++)
            static_array_items.data[base + i] = (VStaticValue){.type = VT_BYTE, .value.integer = (uint8_t)bytes[i]};
        result.first = finish_static_items(base, true, text.line);
    }
    return result;
}

static void skip_branch_condition(VParser *p) {
    while (kind(p) && kind(p) != '{' && kind(p) != '}') {
        if (kind(p) == '(' || kind(p) == '[') {
            if (!v_skip_group(&p->lex, kind(p))) cf_die(line(p), "V: unterminated constant condition");
        } else {
            v_advance(&p->lex);
        }
    }
}

/* `const x = if flag { 6 } else { 5 }` folds when the condition is itself a
 * constant. A runtime condition leaves the constant to the runtime path. */
static VStaticValue parse_static_branch(VParser *p, CfStr name) {
    VStaticValue value = {0};
    enter(p);
    bool otherwise = false, chosen = false, runtime = false;
    do {
        if (otherwise) {
            chosen = true;
        } else {
            VLexer condition = p->lex;
            VToken names[V_MAX_TUPLE_ITEMS];
            bool mutable[V_MAX_TUPLE_ITEMS], scanning = p->scanning_static;
            /* Enum members must fold now, including C symbols and calls
             * that were intentionally deferred during declaration scanning. */
            if (!p->initializing_enum) p->scanning_static = true;
            VStaticValue tested = read_guard_bindings(p, names, mutable)
                ? (VStaticValue){.runtime = true} : parse_static_value(p, name);
            p->scanning_static = scanning;
            if (!tested.type || tested.runtime) {
                runtime = true;
                p->lex = condition;
                skip_branch_condition(p);
            } else {
                chosen = tested.type == VT_BOOL && tested.value.integer != 0;
            }
        }
        if (runtime) {
            skip_block(&p->lex);
        } else if (chosen && !value.type) {
            if (kind(p) != '{') cf_die(line(p), "V: expected a constant branch");
            v_advance(&p->lex);
            value = parse_static_value(p, name);
            expect(p, '}', "'}' after constant branch");
        } else {
            chosen = false;
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, V_ELSE)) break;
        otherwise = !take(p, V_IF);
    } while (true);
    p->depth--;
    if (runtime) return (VStaticValue){.runtime = true};
    if (!value.type) return value;
    return value;
}

static VStaticValue parse_static_atom(VParser *p, CfStr name, bool defer) {
    if (kind(p) == V_CT_EVAL || (kind(p) == '$' && token(p).text.len > 1) ||
        (kind(p) == V_NAME && comptime_value_function(p, p->lex)))
        return parse_comptime_value(p);
    if (take(p, '!')) {
        int at = line(p);
        enter(p);
        VStaticValue value = parse_static_atom(p, name, defer);
        p->depth--;
        if (!value.type && p->scanning_static) return value;
        if (value.type != VT_BOOL) cf_die(at, "V: logical negation requires bool");
        value.value.integer = !value.value.integer;
        return value;
    }
    if (take(p, '~')) {
        int at = line(p);
        enter(p);
        VStaticValue value = parse_static_expression(p, name, precedence(V_POWER));
        p->depth--;
        if (!value.type) return value;
        VType type = flag_enum_type(value.type) ? underlying(value.type) : numeric_base(value.type);
        if (int128_type(type)) return (VStaticValue){.type = type, .value.wide = ~value.value.wide};
        if (!integer_width(type)) cf_die(at, "V: bitwise complement requires an integer or flag enum");
        VStaticValue bits = integer_bits(type, ~(uint64_t)value.value.integer);
        if (flag_enum_type(value.type)) bits.type = value.type;
        return bits;
    }
    if (take(p, V_CT_IF)) return parse_static_condition(p, name);
    if (take(p, V_IF)) return parse_static_branch(p, name);
    if (p->scanning_static && kind(p) == '&' && peek(p) == '{') {
        v_advance(&p->lex);
        skip_block(&p->lex);
        return (VStaticValue){.runtime = true};
    }
    if (kind(p) == '&' && peek(p) == V_NAME && (defer || p->scanning_static)) {
        VLexer after = p->lex;
        v_advance(&after);
        VToken target = after.token;
        v_advance(&after);
        if (after.token.kind == ',' || after.token.kind == ']' || after.token.kind == '}') {
            p->lex = after;
            if (p->scanning_static) return (VStaticValue){0};
            VStaticValue item = static_constant_reference(p, target, true);
            return (VStaticValue){.type = typed_pointer_tag(item.type, 1, target.line), .runtime = true};
        }
    }
    if (kind(p) == '&' || kind(p) == V_AND) {
        VType type = VT_VOID;
        if (p->scanning_static) skip_alias_target(p);
        else type = parse_type(p);
        if (kind(p) == '{' && (p->scanning_static || defer || p->constant_map_value_depth == p->depth)) {
            skip_block(&p->lex);
            return (VStaticValue){.type = type, .runtime = true};
        }
        expect(p, '(', "'(' after reference type");
        expect(p, V_UNSAFE, "unsafe before nil");
        expect(p, '{', "'{' before nil");
        VToken nil = kind(p) == V_INTEGER && cf_str_eq(token(p).text, CF_STR_LIT("0"))
            ? expect(p, V_INTEGER, "zero") : expect(p, V_NAME, "nil");
        if (nil.kind == V_NAME && !cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected a nil reference");
        expect(p, '}', "'}' after nil");
        expect(p, ')', "')' after nil reference");
        return (VStaticValue){.type = type};
    }
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken literal_token = token(p);
    if (negative || positive) {
        VLexer after = p->lex;
        v_advance(&after);
        if (kind(p) != V_INTEGER || infix_kind(&after) == V_POWER) {
            enter(p);
            VStaticValue result = parse_static_expression(p, name, precedence(V_POWER));
            p->depth--;
            return result.type ? signed_static_value(result, literal_token, negative) : result;
        }
    }
    if (p->comptime_frame && !p->scanning_static && literal_token.kind == V_NAME) {
        VStaticValue value = comptime_local_value(p, literal_token.text);
        if (value.type) {
            v_advance(&p->lex);
            value = comptime_local_path(p, value);
            return negative || positive ? signed_static_value(value, literal_token, negative) : value;
        }
    }
    VLexer operand = p->lex;
    VType alias_cast = negative || positive ? VT_VOID : constant_alias_cast(p, &operand);
    VLexer body;
    VStaticValue entry = {0};
    if (take(p, V_CT_DEFINE)) {
        entry = parse_define_value(p, literal_token.line);
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_INTEGER)) {
        entry.type = p->expected_integer ? p->expected_integer : VT_I64;
        entry.untyped_integer = !p->expected_integer;
        entry.integer_literal = true;
        if (p->comptime_frame && entry.untyped_integer && !negative) {
            entry.value.integer = signed_integer_literal(literal_token, false, VT_USIZE);
            if (entry.value.integer < 0) entry.type = VT_USIZE;
        } else entry.value.integer = signed_integer_literal(literal_token, negative, entry.type);
        if (entry.untyped_integer && entry.type == VT_I64 &&
            (integer_width(VT_INT) == 64 || (entry.value.integer >= INT32_MIN && entry.value.integer <= INT32_MAX)))
            entry.type = VT_INT;
    } else if (take(p, '(')) {
        enter(p);
        entry = parse_constant_expression(p, name, 1, defer);
        expect(p, ')', "')' after constant expression");
        p->depth--;
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_FLOAT)) {
        entry.type = VT_F64;
        entry.untyped_float = true;
        double value = float_literal(literal_token);
        entry.value.real = negative ? -value : value;
    } else if (p->comptime_frame && !negative && !positive && take(p, V_INTERPOLATED_STRING)) {
        return p->scanning_static ? (VStaticValue){0} : comptime_interpolated_string(p, literal_token);
    } else if (!negative && !positive && take(p, V_CSTRING)) {
        entry.type = VT_C_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_store_string(literal_token);
    } else if (!negative && !positive && (take(p, V_STRING) || take(p, V_RAWSTRING))) {
        entry = static_string_literal(p, literal_token);
    } else if (!negative && !positive && (kind(p) == V_CT_FILE || kind(p) == V_CT_DIR || kind(p) == V_CT_LINE)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = source_location(p, literal_token);
        v_advance(&p->lex);
    } else if (!negative && !positive && comptime_string_token(kind(p))) {
        v_advance(&p->lex);
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_store_string_text(comptime_string(p, literal_token), literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_VMOD_FILE)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_manifest_literal(p->program, p->file, literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_VMODROOT)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = vmodroot_literal(p);
    } else if (!negative && !positive && take(p, V_CT_VEXEROOT)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = vexeroot_literal(p, literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_VEXE)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = vexe_literal(p, literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_METHOD)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_store_string_text(CF_STR_LIT(""), literal_token.line);
    } else if (!negative && !positive && take(p, V_RUNE)) {
        entry.type = VT_RUNE;
        entry.value.integer = v_rune_value(literal_token);
    } else if (!negative && !positive && take(p, '.')) {
        VToken member = expect_member_name(p, "an enum member");
        if (p->scanning_static) {
            if (take(p, '(')) skip_constant_args(p);
            return (VStaticValue){0};
        }
        if (!p->expected_enum) cf_die(member.line, "V: shorthand enum member needs a known enum type");
        entry = static_enum_member(p, p->expected_enum, member);
        if (p->initializing_enum == entry.type)
            entry.type = underlying(entry.type);
    } else if (!negative && !positive && (take(p, V_TRUE) || take(p, V_FALSE))) {
        entry.type = VT_BOOL;
        entry.value.integer = literal_token.kind == V_TRUE;
    } else if (!negative && !positive && kind(p) == '[') {
        return parse_static_array(p, name, VT_VOID, defer);
    } else if (!negative && !positive && kind(p) == '{') {
        return parse_static_map(p, name);
    } else if (!negative && !positive && !p->comptime_frame && static_record_literal(p->lex, &body)) {
        return parse_static_record(p, name, body, defer);
    } else if (c_constant_reference(p->lex)) {
        v_advance(&p->lex);
        expect(p, '.', "'.' before C symbol");
        if (p->initializing_enum) p->symbolic_enum = true;
        entry = c_numeric_constant(p, expect(p, V_NAME, "a C numeric constant"));
        if (negative && floating(entry.type)) entry.value.real = -entry.value.real;
        else if (negative) entry = integer_bits(entry.type, 0 - (uint64_t)entry.value.integer);
    } else if (kind(p) == V_NAME && (peek(p) == '[' || peek(p) == '(') &&
               cf_str_eq(literal_token.text, CF_STR_LIT("typeof"))) {
        VType type = VT_VOID;
        if (peek(p) == '(') {
            if (p->scanning_static) {
                v_advance(&p->lex);
                if (!v_skip_group(&p->lex, '(')) cf_die(literal_token.line, "V: invalid typeof expression");
            } else type = comptime_type_expression(p);
        } else if (p->scanning_static) {
            v_advance(&p->lex);
            if (!v_skip_group(&p->lex, '[') || kind(p) != '(' || !v_skip_group(&p->lex, '('))
                cf_die(literal_token.line, "V: invalid typeof expression");
        } else {
            v_advance(&p->lex);
            type = reflected_type_argument(p);
        }
        expect(p, '.', "'.' before typeof property");
        VToken property = expect(p, V_NAME, "a typeof property");
        if (cf_str_eq(property.text, CF_STR_LIT("name"))) {
            if (p->scanning_static) return (VStaticValue){0};
            return (VStaticValue){.type = VT_STRING, .value.string = v_store_string_text(cf_str_cstr(type_name(type)), property.line)};
        }
        if (!cf_str_eq(property.text, CF_STR_LIT("idx"))) cf_die(property.line, "V: expected typeof index");
        if (p->scanning_static) return (VStaticValue){0};
        entry.type = VT_INT;
        entry.value.integer = reflected_index(type);
    } else if (kind(p) == V_NAME && cf_str_eq(literal_token.text, CF_STR_LIT("sizeof"))) {
        v_advance(&p->lex);
        expect(p, '(', "'(' after sizeof");
        entry = parse_sizeof(p, literal_token.line);
        if (negative) entry = signed_static_value(entry, literal_token, true);
    } else if (kind(p) == V_NAME && cf_str_eq(literal_token.text, CF_STR_LIT("__offsetof"))) {
        v_advance(&p->lex);
        expect(p, '(', "'(' after __offsetof");
        entry = parse_offsetof(p, literal_token.line);
        if (negative) entry = signed_static_value(entry, literal_token, true);
    } else if (literal_token.kind == V_NAME && operand.token.kind == '(') {
        VType type = alias_cast ? underlying(alias_cast) : constant_cast_type(literal_token);
        p->lex = operand;
        v_advance(&p->lex);
        if (!type && (p->scanning_static || defer)) {
            skip_constant_args(p);
            return (VStaticValue){.runtime = !p->scanning_static};
        }
        if (!type) cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
        enter(p);
        int64_t literal;
        __uint128_t bits;
        VStaticValue value;
        if (int128_type(type) && take_int128_literal(p, type, &bits))
            value = (VStaticValue){.type = type, .value.wide = bits};
        else if (take_wide_integer_literal(p, type, &literal))
            value = (VStaticValue){.type = type, .value.integer = literal};
        else value = parse_static_value(p, name);
        p->depth--;
        expect(p, ')', "')' after constant cast operand");
        if (!value.type) return value;
        if (enum_type(alias_cast) && enum_identity(alias_cast) != enum_identity(value.type))
            cf_die(literal_token.line, "V: expected a member of %s", type_name(alias_cast));
        if ((p->comptime_frame || p->initializing_enum) && integer_width(value.type) && integer_width(type))
            value = integer_bits(type, (uint64_t)value.value.integer);
        else value = cast_static_value(value, type, literal_token.line);
        if (alias_cast) value.type = alias_cast;
        return value;
    } else if (take(p, V_NAME)) {
        entry = static_constant_reference(p, literal_token, defer);
        while (take(p, '[')) {
            int at = line(p);
            enter(p);
            VStaticValue index = parse_static_value(p, name);
            p->depth--;
            expect(p, ']', "']' after constant index");
            if (p->scanning_static) continue;
            if (!array_type(entry.type) || !integer_width(index.type) || index.runtime)
                cf_die(at, "V: expected a constant array and integer index");
            if ((uint64_t)index.value.integer >= entry.count)
                cf_die(at, "V: constant array index out of bounds");
            entry = array_constants.data[entry.first + (entry.repeated ? 0 : (uint32_t)index.value.integer)];
            if (!entry.type) cf_die(at, "V: cannot index an implicit default in a constant initializer");
        }
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else {
        cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
    }
    return entry;
}

static VStaticValue concat_static_strings(VParser *p, VStaticValue left, VStaticValue right) {
    VStaticValue value = {.type = VT_STRING};
    if (p->declaring_records || p->saving_static) {
        uint32_t a = binary_literal_size(left.value.string), b = binary_literal_size(right.value.string);
        size_t left_size = a ? a : strlen(g_cf.str_pool + left.value.string);
        size_t right_size = (b ? b : strlen(g_cf.str_pool + right.value.string)) + 1;
        uint32_t offset = cf_reserve_literal(left_size + right_size);
        memcpy(g_cf.str_pool + offset, g_cf.str_pool + left.value.string, left_size);
        memcpy(g_cf.str_pool + offset + left_size, g_cf.str_pool + right.value.string, right_size);
        value.value.string = (a || b) ? remember_binary_literal(offset, (uint32_t)(left_size + right_size - 1), line(p)) : offset;
    }
    return value;
}

static bool static_comparison(int kind) {
    return kind == V_EQ || kind == V_NE || kind == '<' || kind == '>' || kind == V_LE || kind == V_GE;
}

static VStaticValue compare_static_values(VStaticValue left, VStaticValue right, VToken op) {
    int order;
    if (left.type == VT_STRING && right.type == VT_STRING) {
        order = literal_order(left.value.string, right.value.string);
    } else if (floating(left.type) || floating(right.type)) {
        double a = cast_static_value(left, VT_F64, op.line).value.real;
        double b = cast_static_value(right, VT_F64, op.line).value.real;
        if (isnan(a) || isnan(b)) return (VStaticValue){.type = VT_BOOL, .value.integer = op.kind == V_NE};
        order = (a > b) - (a < b);
    } else if (int128_type(left.type) || int128_type(right.type)) {
        __uint128_t a = static_int128(left, op.line), b = static_int128(right, op.line);
        if ((int128_type(left.type) ? left.type : right.type) == VT_I128) {
            a ^= (__uint128_t)1 << 127;
            b ^= (__uint128_t)1 << 127;
        }
        order = (a > b) - (a < b);
    } else {
        int64_t a = left.value.integer, b = right.value.integer;
        if (left.type == VT_BOOL && right.type == VT_BOOL && (op.kind == V_EQ || op.kind == V_NE)) {
            order = (a > b) - (a < b);
        } else {
            VType type = static_integer_type(left, right, op);
            order = unsigned_integer(type) ? ((uint64_t)a > (uint64_t)b) - ((uint64_t)a < (uint64_t)b)
                                           : (a > b) - (a < b);
        }
    }
    bool result = false;
    switch (op.kind) {
    case V_EQ: result = order == 0; break;
    case V_NE: result = order != 0; break;
    case '<': result = order < 0; break;
    case '>': result = order > 0; break;
    case V_LE: result = order <= 0; break;
    case V_GE: result = order >= 0; break;
    }
    return (VStaticValue){.type = VT_BOOL, .value.integer = result};
}

static VStaticValue parse_constant_expression(VParser *p, CfStr name, int min_prec, bool defer) {
    VLexer start = p->lex;
    VStaticValue value = parse_static_atom(p, name, defer);
    while (precedence(infix_kind(&p->lex)) >= min_prec && static_infix(kind(p))) {
        VToken op = read_infix(&p->lex);
        enter(p);
        VType expected = p->expected_enum;
        if (flag_enum_type(value.type) && flag_bit_operation(arith_op(op.kind))) p->expected_enum = value.type;
        bool scanning = p->scanning_static;
        bool short_circuit = p->comptime_frame && !scanning && value.type == VT_BOOL &&
            ((op.kind == V_AND && !value.value.integer) || (op.kind == V_OR && value.value.integer));
        if (short_circuit) p->scanning_static = true;
        VStaticValue right = parse_constant_expression(p, name, rhs_precedence(op.kind), defer);
        p->scanning_static = scanning;
        p->expected_enum = expected;
        p->depth--;
        if (short_circuit) continue;
        if (scanning && p->comptime_frame) {
            value = (VStaticValue){0};
            continue;
        }
        if (value.runtime || right.runtime) {
            if (!defer) cf_die(op.line, "V: runtime map entries must be direct constant references");
            value = (VStaticValue){.runtime = true};
            continue;
        }
        if (!enum_type(value.type)) value.type = underlying(value.type);
        if (!enum_type(right.type)) right.type = underlying(right.type);
        if (!value.type || !right.type) value = (VStaticValue){0};
        else if (flag_enum_type(value.type) && enum_identity(value.type) == enum_identity(right.type) &&
                 flag_bit_operation(arith_op(op.kind))) {
            VType type = value.type;
            value.type = right.type = underlying(type);
            value = fold_integer(value, right, op);
            value.type = type;
        } else if (static_comparison(op.kind)) {
            value = compare_static_values(value, right, op);
        } else if (op.kind == V_AND || op.kind == V_OR) {
            if (value.type != VT_BOOL || right.type != VT_BOOL)
                cf_die(op.line, "V: logical constant operators require bool operands");
            value.value.integer = op.kind == V_AND ? value.value.integer && right.value.integer
                                                   : value.value.integer || right.value.integer;
        } else if (op.kind == '+' && value.type == VT_STRING && right.type == VT_STRING)
            value = concat_static_strings(p, value, right);
        else if (floating(value.type) || floating(right.type)) value = fold_float(value, right, op);
        else if (p->symbolic_enum && (op.kind == V_SHL || op.kind == V_SHR || op.kind == V_USHR) &&
                 integer_width(value.type) && integer_width(right.type) &&
                 (uint64_t)right.value.integer >= integer_width(value.type)) {
            /* Symbolic enum shifts use the width of the left operand.
             * Invalid counts, including negative values, yield zero. */
            value = integer_bits(op.kind == V_USHR ? unsigned_integer_type(value.type) : value.type, 0);
        } else value = fold_integer(value, right, op);
    }
    /* Resolve all dependencies first so the normal expression inference
     * sees the types of forward references, including on the right. */
    if (defer && value.runtime && !value.type)
        value.type = inference_expression(p, &start, min_prec, 0).type;
    return value;
}

static VStaticValue parse_static_expression(VParser *p, CfStr name, int min_prec) {
    return parse_constant_expression(p, name, min_prec, false);
}

static VStaticValue parse_static_value(VParser *p, CfStr name) {
    return parse_static_expression(p, name, 1);
}

static void skip_constant_args(VParser *p) {
    unsigned depth = 1;
    while (depth) {
        if (!kind(p)) cf_die(line(p), "V: unterminated initializer call");
        if (kind(p) == '(') depth++;
        if (kind(p) == ')') depth--;
        v_advance(&p->lex);
    }
}

static void skip_constant_fallback(VParser *p) {
    if (kind(p) != '{') cf_die(line(p), "V: expected a block after or");
    skip_block(&p->lex);
}

static void set_static_constant(VConstant *entry, VStaticValue value) {
    entry->type = value.type;
    entry->untyped_float = value.untyped_float;
    entry->untyped_integer = value.untyped_integer;
    entry->value = value.value;
    entry->array_first = value.first;
    entry->array_count = value.count;
    entry->array_repeated = value.repeated;
}

static bool c_constant_reference(VLexer lex) {
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    return lex.token.kind != '(';
}

static bool dotted_call(VLexer lex) {
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (!word_token(lex.token)) return false;
    v_advance(&lex);
    return lex.token.kind == '(';
}

/* Nested calls, function literals and guard bindings may require code
 * generation even when the outer initializer is a literal. */
static bool take_runtime_group(VParser *p) {
    int open = kind(p), close = open == '[' ? ']' : open == '(' ? ')' : '}';
    unsigned depth = 1;
    bool runtime = open == '{' && peek(p) == V_INCLUSIVE;
    VLexer item = p->lex;
    while (depth) {
        v_advance(&item);
        if (!item.token.kind) return false;
        if (item.token.kind == open) depth++;
        if (item.token.kind == close) depth--;
        if (item.token.kind == V_FN || item.token.kind == V_DECLARE ||
            item.token.kind == V_INTERPOLATED_STRING || item.token.kind == V_OR_BLOCK || dotted_call(item))
            runtime = true;
    }
    v_advance(&item);
    if (open == '[' && item.token.kind == '!') v_advance(&item);
    if (!runtime && !dotted_call(item)) return false;
    p->lex = item;
    while (dotted_call(p->lex)) {
        v_advance(&p->lex);
        v_advance(&p->lex);
        expect(p, '(', "'(' after collection method");
        skip_constant_args(p);
    }
    return true;
}

static void register_constant(VParser *p, bool public, bool markused) {
    VToken name = expect(p, V_NAME, "a constant name");
    if (cf_str_eq(name.text, CF_STR_LIT("C")) && take(p, '.')) {
        register_foreign_constant(p);
        return;
    }
    expect(p, '=', "'=' in constant declaration");
    uint16_t module = current_module(p);
    VConstant entry = {.name = name.text, .module = module, .file = p->file, .public = public, .markused = markused};
    /* A compile-time condition selects the initializer, which may itself
     * need a runtime getter (for example a call into an imported module). */
    VLexer after_branch = {0};
    bool selected = false;
    if (kind(p) == V_CT_IF) {
        VLexer start = p->lex;
        v_advance(&p->lex);
        VLexer arm = select_constant_branch(p, name.text);
        selected = ends_expression(kind(p));
        after_branch = p->lex;
        p->lex = selected ? arm : start;
    }
    bool folded = false;
    VLexer expression = p->lex;
    VStaticValue path_literal;
    const VConstant *source = kind(p) == V_NAME && (peek(p) == '.' || peek(p) == '[') ?
                              find_constant(current_module(p), token(p).text) : NULL;
    if (literal_join_path(p, &path_literal)) {
        set_static_constant(&entry, path_literal);
        folded = true;
    } else if (source && source->type == VT_STRING && !runtime_constant(source)) {
        VStaticValue text = {.type = VT_STRING, .value = source->value};
        v_advance(&p->lex);
        if (fold_string_chain(p, &text) && ends_expression(kind(p))) {
            set_static_constant(&entry, text);
            folded = true;
        } else {
            entry.expression = expression;
            skip_initializer_suffix(p, name.line);
        }
    } else if ((kind(p) == V_STRING || kind(p) == V_RAWSTRING) && peek(p) == '.') {
        VLexer suffix = p->lex;
        v_advance(&suffix);
        v_advance(&suffix);
        if (!cf_str_eq(suffix.token.text, CF_STR_LIT("bytes"))) {
            VStaticValue text = {.type = VT_STRING, .value.string = store_v_literal(token(p))};
            v_advance(&p->lex);
            VLexer methods = p->lex;
            if (fold_string_chain(p, &text) && ends_expression(kind(p))) {
                set_static_constant(&entry, text);
                folded = true;
            } else {
                p->lex = methods;
                entry.expression = expression;
                skip_initializer_suffix(p, name.line);
            }
        }
    } else if (kind(p) == V_FN || (kind(p) == '[' && peek(p) == ']')) {
        entry.expression = expression;
        skip_alias_target(p);
        skip_block(&p->lex);
        skip_initializer_suffix(p, name.line);
    } else if (kind(p) == '?' && peek(p) == V_NAME) {
        entry.expression = expression;
        v_advance(&p->lex);
        skip_alias_target(p);
        skip_initializer_suffix(p, name.line);
    } else if ((kind(p) == '[' || kind(p) == '{' || kind(p) == '(') && take_runtime_group(p)) {
        entry.expression = expression;
    } else if (kind(p) == '&' && peek(p) == V_NAME) {
        VLexer target = p->lex;
        v_advance(&target);
        v_advance(&target);
        if (target.token.kind == '.') {
            v_advance(&target);
            v_advance(&target);
        }
        if (target.token.kind == '[') {
            VLexer saved = p->lex;
            skip_alias_target(p);
            if (kind(p) == '{') {
                skip_block(&p->lex);
                entry.expression = expression;
            } else p->lex = saved;
        } else if (target.token.kind != '(') {
            if (target.token.kind == '{') skip_block(&target);
            p->lex = target;
            entry.expression = expression;
        }
    } else if (kind(p) == V_UNSAFE || (kind(p) == '&' && peek(p) == '{')) {
        entry.expression = expression;
        v_advance(&p->lex);
        skip_block(&p->lex);
    } else if (take(p, V_CT_EMBED)) {
        entry.expression = expression;
        expect(p, '(', "'(' after $embed_file");
        skip_constant_args(p);
        entry.embedded_file = kind(p) != '.';
        if (!entry.embedded_file) expect_embed_to_string(p);
        entry.type = VT_STRING;
        while (take(p, '.')) {
            VToken trim = expect_member_name(p, "a string method");
            if (!string_trim_method(trim.text)) cf_die(trim.line, "V: unsupported embedded string method");
            expect(p, '(', "'(' after trim method");
            skip_constant_args(p);
        }
    } else if (kind(p) == '[' && peek(p) == ']') {
        entry.type = parse_type(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected '{' after constant array type");
        if (peek(p) != '}') entry.expression = expression;
        skip_block(&p->lex);
    } else if (take(p, V_CSTRING)) {
        entry.type = VT_C_STRING;
        entry.expression = expression;
    } else if (take(p, V_INTERPOLATED_STRING)) {
        entry.type = VT_STRING;
        entry.expression = expression;
    } else if (kind(p) == V_NAME && !c_constant_reference(p->lex) &&
        !cf_str_eq(token(p).text, CF_STR_LIT("typeof")) &&
        !cf_str_eq(token(p).text, CF_STR_LIT("sizeof")) && !cf_str_eq(token(p).text, CF_STR_LIT("__offsetof")) &&
        !constant_cast_type(token(p))) {
        VToken target = expect(p, V_NAME, "a constant initializer");
        VToken member = {0};
        if (take(p, '.')) member = expect_member_name(p, "a constant initializer member");
        bool imported = member.kind && v_find_import(&p->program->files[p->file], target.text, false) >= 0;
        if (imported && dotted_call(p->lex)) {
            v_advance(&p->lex);
            member = expect_member_name(p, "a static method name");
        }
        bool generic = type_application_followed_by(p->lex, '(');
        if (generic || type_application_followed_by(p->lex, '{')) v_skip_group(&p->lex, '[');
        if (take(p, '(')) {
            bool parameterless = !generic && kind(p) == ')';
            skip_constant_args(p);
            if (!member.kind && parameterless && kind(p) != V_OR_BLOCK && ends_expression(kind(p)))
                entry.initializer = target;
            else
                entry.expression = expression;
            if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
            else if (kind(p) == '!' || kind(p) == '?') v_advance(&p->lex);
        } else if (kind(p) == '{') {
            entry.expression = expression;
            skip_block(&p->lex);
        } else if (arith_op(kind(p)) && (!member.kind || imported || flag_bit_operation(arith_op(kind(p))))) {
            p->lex = expression;
        } else if (kind(p) == '[' || (member.kind && (!imported || kind(p) == '.'))) {
            entry.expression = expression;
        } else {
            entry.reference = member.kind ? member : target;
            if (member.kind) entry.qualifier = target.text;
        }
        if (entry.expression.token.kind) {
            skip_initializer_suffix(p, name.line);
            /* A trailing ! or ? unwraps the compile-time result (e.g.
             * `const names = [c'a', c'b']!`); consume it here too. */
            if (kind(p) == '!' || kind(p) == '?') v_advance(&p->lex);
            if (static_infix(kind(p)) || static_comparison(kind(p))) {
                if (static_comparison(kind(p))) entry.type = VT_BOOL;
                v_advance(&p->lex);
                p->scanning_static = true;
                parse_static_value(p, name.text);
                p->scanning_static = false;
            }
        }
    }
    if (!folded && !entry.initializer.kind && !entry.reference.kind && !entry.expression.token.kind) {
        size_t first_array = array_constants.count;
        p->scanning_static = true;
        VStaticValue value = parse_static_value(p, name.text);
        p->scanning_static = false;
        if (value.type) {
            set_static_constant(&entry, value);
        } else {
            array_constants.count = first_array;
            entry.static_initializer = expression;
        }
    }
    if (kind(p) == '!' || kind(p) == '?') v_advance(&p->lex);
    if (precedence(kind(p)) || kind(p) == '.' || kind(p) == '(' || kind(p) == '[')
        cf_die(line(p), "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name.text));
    if (selected) {
        expect(p, '}', "'}' after compile-time constant");
        p->lex = after_branch;
    }
    take(p, ';');
    if (!p->declaring_records) return;
    if (find_constant(module, name.text))
        cf_die(name.line, "V: duplicate constant '%.*s'", CF_STR_FMT(name.text));
    save_constant(entry, name.line);
}

static bool enum_constant_initializer(VParser *p, VLexer lex) {
    VToken owner = lex.token;
    if (owner.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    VToken member = lex.token;
    if (!word_token(member)) return false;
    v_advance(&lex);
    VType type = VT_VOID;
    if (lex.token.kind == '.') {
        int module = v_find_import(&p->program->files[p->file], owner.text, false);
        if (module < 0) return false;
        type = accessible_alias(p, (uint16_t)module, member);
        v_advance(&lex);
        member = lex.token;
        if (!word_token(member)) return false;
        v_advance(&lex);
    } else {
        type = unqualified_alias(p, owner);
    }
    return ends_expression(lex.token.kind) && enum_type(type) && lookup_enum_member(type, member.text);
}

static void resolve_constant(VParser *p, VConstant *value) {
    size_t index = (size_t)(value - constants.data);
    if (value->expression.token.kind) {
        uint16_t file = p->file;
        const char *path = g_cf.diagnostic_file;
        p->file = value->file;
        g_cf.diagnostic_file = p->program->files[p->file].path;
        VLexer initializer = value->expression, cast = initializer;
        bool static_value = constant_alias_cast(p, &cast) || enum_constant_initializer(p, initializer);
        if (!static_value && initializer.token.kind == V_NAME)
            static_value = comptime_value_function(p, initializer);
        value = &constants.data[index];
        if (static_value) {
            value->static_initializer = value->expression;
            value->expression.token.kind = 0;
        }
        p->file = file;
        g_cf.diagnostic_file = path;
    }
    bool pending = value->static_initializer.token.kind != 0;
    if (!pending && (!value->reference.kind || value->aliased_constant)) return;
    if (value->resolving)
        cf_die(pending ? value->static_initializer.token.line : value->reference.line,
               "V: circular reference in constant '%.*s'", CF_STR_FMT(value->name));
    value->resolving = true;
    enter(p);
    uint16_t file = p->file;
    VLexer after = p->lex;
    uint16_t bindings = p->bindings;
    uint32_t outer_index = p->constant_array_index;
    p->constant_array_index = 0;
    VComptimeFrame *frame = p->comptime_frame;
    const char *path = g_cf.diagnostic_file;
    p->file = value->file;
    p->bindings = 0;
    p->comptime_frame = NULL;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (pending) {
        bool saving = p->saving_static, resolving_map = p->resolving_constant_map;
        p->saving_static = true;
        p->lex = value->static_initializer;
        p->resolving_constant_map = kind(p) == '{';
        VStaticValue initial = parse_constant_expression(p, value->name, 1, true);
        value = &constants.data[index];
        if (initial.runtime) {
            value->expression = value->static_initializer;
            value->type = initial.type;
        } else {
            set_static_constant(value, initial);
        }
        value->static_initializer.token.kind = 0;
        p->saving_static = saving;
        p->resolving_constant_map = resolving_map;
    } else {
        VStaticValue folded;
        if (literal_global_fold(p, value->qualifier, value->reference, &folded)) {
            set_static_constant(value, folded);
            value->reference = (VToken){0};
            value->resolving = false;
            p->file = file;
            p->bindings = bindings;
            p->constant_array_index = outer_index;
            p->comptime_frame = frame;
            p->lex = after;
            g_cf.diagnostic_file = path;
            p->depth--;
            return;
        }
        VStaticValue function;
        VConstant *target = constant_reference(p, value->qualifier, value->reference, &function);
        value = &constants.data[index];
        if (!target) {
            set_static_constant(value, function);
            value->reference = (VToken){0};
        } else {
            size_t target_index = (size_t)(target - constants.data);
            resolve_constant(p, target);
            target = &constants.data[target_index];
            value = &constants.data[index];
            value->aliased_constant = target->aliased_constant ? target->aliased_constant
                                                              : (size_t)(target - constants.data) + 1;
            if (value->markused) constants.data[value->aliased_constant - 1].markused = true;
        }
    }
    value->resolving = false;
    p->file = file;
    p->bindings = bindings;
    p->constant_array_index = outer_index;
    p->comptime_frame = frame;
    p->lex = after;
    g_cf.diagnostic_file = path;
    p->depth--;
}

static uint32_t constant_array_symbol(const VConstant *value, int at) {
    VType element = array_of(value->type).element;
    if (!value->array_symbol) {
        uint32_t stride = element_stride(element);
        if (!stride || value->array_count > DATA_ARENA_SIZE / stride)
            cf_die(at, "V: constant array storage is too large");
        uint32_t size = value->array_count * stride;
        uint32_t offset = reserve_global_storage(element, size ? size : stride, at);
        /* Publish the symbol before emitting fields that refer back to it. */
        constants.data[value - constants.data].array_symbol = g_cf.global_count;
        initialize_static_array(element, offset, (VStaticValue){.first = value->array_first,
                                .count = value->array_count, .repeated = value->array_repeated}, at);
    }
    return value->array_symbol - 1;
}

static VValue constant_array_data(VParser *p, const VConstant *value, int at) {
    uint32_t offset = g_cf.globals[constant_array_symbol(value, at)].data_off;
    return (VValue){.type = VT_POINTER,
                    .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
}
