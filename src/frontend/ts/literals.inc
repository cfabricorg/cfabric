/* UTF-16 string pool, scalar constants and collection literals. */
static uint32_t literal_storage(size_t bytes) {
    static const char zeroes[sizeof(uint64_t)] = {0};
    size_t padding = (0u - g_cf.str_used) % sizeof(zeroes);
    if (padding) cf_store_literal(zeroes, padding);
    return cf_reserve_literal(bytes);
}

static uint32_t allocate_literal(size_t length) {
    if (length > (INT32_MAX - sizeof(CfTsString)) / sizeof(uint16_t))
        ts_die(0, "string literal is too long");
    uint32_t offset = literal_storage(sizeof(CfTsString) + length * sizeof(uint16_t));
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    string->refs = 0;
    string->length = length;
    return offset;
}

static const CfTsString *literal_string(uint32_t offset) {
    return (const CfTsString *)(g_cf.str_pool + offset);
}

static uint32_t hex_escape(TsToken token, const char **at, const char *end, unsigned digits) {
    uint32_t value = 0;
    const char *start = *at;
    while (*at < end && (digits ? (size_t)(*at - start) < digits : **at != '}')) {
        unsigned char c = (unsigned char)*(*at)++;
        if (c >= '0' && c <= '9') c -= '0';
        else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
        else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
        else ts_die(token.line, "invalid hexadecimal string escape");
        value = value * 16 + c;
        if (value > 0x10ffff) ts_die(token.line, "invalid Unicode code point");
    }
    if (digits ? (size_t)(*at - start) != digits : (*at == start || *at == end))
        ts_die(token.line, "incomplete hexadecimal string escape");
    if (!digits) (*at)++;
    return value;
}

static uint32_t utf8_character(TsToken token, uint32_t c, const char **at, const char *end) {
    if (c < 0x80) return c;
    unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    uint32_t value = c & (0x7f >> (extra + 1));
    if (c < 0xc2 || c > 0xf4 || (size_t)(end - *at) < extra)
        ts_die(token.line, "invalid UTF-8 in string literal");
    for (unsigned i = 0; i < extra; i++) {
        unsigned char byte = (unsigned char)*(*at)++;
        if ((byte & 0xc0) != 0x80) ts_die(token.line, "invalid UTF-8 in string literal");
        value = (value << 6) | (byte & 63);
    }
    if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        ts_die(token.line, "invalid UTF-8 in string literal");
    return value;
}

static size_t decode_literal(TsToken token, uint16_t *text) {
    size_t length = 0;
    const char *at = token.text.ptr + 1, *end = at + token.text.len - 2;
    while (at < end) {
        uint32_t c = (unsigned char)*at++;
        if (c == '\\' && token.kind != '/') {
            c = (unsigned char)*at++;
            switch (c) {
            case '\r': if (at < end && *at == '\n') at++; continue;
            case '\n': continue;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'v': c = '\v'; break;
            case 'x': c = hex_escape(token, &at, end, 2); break;
            case 'u':
                if (at < end && *at == '{') {
                    at++;
                    c = hex_escape(token, &at, end, 0);
                } else {
                    c = hex_escape(token, &at, end, 4);
                }
                break;
            case '0':
                if (at < end && digit(*at))
                    ts_die(token.line, "invalid decimal escape in string literal");
                c = 0;
                break;
            case '1': case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9':
                ts_die(token.line, "invalid decimal escape in string literal");
            default: c = utf8_character(token, c, &at, end); break;
            }
        } else if (c == '\r') {
            if (at < end && *at == '\n') at++;
            c = '\n';
        } else {
            c = utf8_character(token, c, &at, end);
        }
        if (c > 0xffff) {
            c -= 0x10000;
            if (text) text[length] = (uint16_t)(0xd800 | (c >> 10));
            length++;
            c = 0xdc00 | (c & 1023);
        }
        if (text) text[length] = (uint16_t)c;
        length++;
    }
    return length;
}

static TsValue string_literal(TsParser *p, TsToken token) {
    size_t length = decode_literal(token, NULL);
    uint32_t offset = allocate_literal(length);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    decode_literal(token, string->text);
    return ts_value(TS_TYPE_STRING, string_address(p, offset));
}

static TsValue ascii_literal(TsParser *p, CfStr ascii) {
    uint32_t offset = allocate_literal(ascii.len);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    for (size_t i = 0; i < ascii.len; i++) string->text[i] = (unsigned char)ascii.ptr[i];
    return ts_value(TS_TYPE_STRING, string_address(p, offset));
}

static double decimal_literal(TsToken token) {
    char *end;
    if (memchr(token.text.ptr, '_', token.text.len)) {
        char *digits = malloc(token.text.len + 1);
        if (!digits) ts_die(token.line, "cannot allocate numeric literal");
        size_t n = 0;
        for (size_t i = 0; i < token.text.len; i++)
            if (token.text.ptr[i] != '_') digits[n++] = token.text.ptr[i];
        digits[n] = 0;
        double value = strtod(digits, &end);
        bool valid = end == digits + n;
        free(digits);
        if (!valid) ts_die(token.line, "invalid decimal literal");
        return value;
    }
    double number = strtod(token.text.ptr, &end);
    if (end != token.text.ptr + token.text.len)
        ts_die(token.line, "invalid decimal literal");
    return number;
}

static TsValue number_value(TsParser *p, double number) {
    int64_t bits;
    memcpy(&bits, &number, sizeof(bits));
    return ts_value(TY_F64, constant(p, FLAG_FLOAT, bits));
}

static TsValue bigint_literal(TsParser *p, TsToken tok) {
    const char *s = tok.text.ptr, *end = s + tok.text.len - 1;
    unsigned radix = *s == '0' ? bi_prefix(s[1]) : 0;
    if (radix) s += 2;
    else radix = 10;
    size_t size = sizeof(CfTsBigInt) + ((end - s + 7) / 8) * sizeof(uint32_t);
    uint32_t offset = literal_storage(size);
    CfTsBigInt *b = (CfTsBigInt *)(g_cf.str_pool + offset);
    memset(b, 0, size);
    b->box.tag = CF_TS_BIGINT;
    for (; s < end; s++) if (*s != '_') bi_append(b, radix, bi_digit(*s));
    return ts_value(TS_TYPE_BIGINT, string_address(p, offset));
}

static const CfTsBigInt *bigint_constant(TsValue value) {
    if (value.type != TS_TYPE_BIGINT || g_cf.nodes[value.wire].op != OP_STR_ADDR) return NULL;
    return (const CfTsBigInt *)(g_cf.str_pool + g_cf.nodes[value.wire].imm);
}

static TsValue folded_bigint(TsParser *p, const CfTsBigInt *b) {
    size_t size = sizeof(CfTsBigInt) + b->length * sizeof(uint32_t);
    uint32_t offset = literal_storage(size);
    memcpy(g_cf.str_pool + offset, b, size);
    return ts_value(TS_TYPE_BIGINT, string_address(p, offset));
}

static TsValue literal_value(TsParser *p, TsToken tok) {
    switch (tok.kind) {
    /* Allocate mutable defaults only on the missing-argument path. */
    case '{': return runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    case '[': return runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    case TS_NUM: return number_value(p, decimal_literal(tok));
    case TS_BIGINT: return bigint_literal(p, tok);
    case TS_TRUE: case TS_FALSE:
        return ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, tok.kind == TS_TRUE));
    case TS_STRING: return string_literal(p, tok);
    case TS_NULL: case TS_UNDEFINED: return empty_value(p, tok.kind == TS_NULL);
    default: ts_die(tok.line, "expected a literal");
    }
}

static TsValue interpolate(TsParser *p, TsValue item) {
    if (item.type != TS_TYPE_ANY) return item;
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_interpolate"), TS_TYPE_ANY, &item, 1);
}

static TsValue object_key(TsParser *p, TsLexer *start) {
    TsToken token = p->lex.token;
    if (take(p, '[')) {
        TsValue key = interpolate(p, expression(p, 1));
        /* A computed method's synthetic function begins at the closing
         * bracket so its key expression is evaluated exactly once. */
        *start = p->lex;
        expect(p, ']', "']' after property key");
        if (key.type == TS_TYPE_STRING) return key;
        return materialize(p, concatenate(p, ascii_literal(p, CF_STR_LIT("")), key, token.line));
    }
    if (take(p, TS_STRING)) return string_literal(p, token);
    if (take(p, TS_NUM)) {
        char text[CF_TS_NUMBER_TEXT];
        size_t length = cf_ts_format_number(decimal_literal(token), text);
        return ascii_literal(p, cf_str_between(text, text + length));
    }
    if (!name_start(*token.text.ptr))
        ts_die(token.line, "expected an object property name");
    advance(&p->lex);
    return ascii_literal(p, token.text);
}

/* Borrow the receiver and consume the key. Keep native keys unboxed even
 * when the receiver's type is only known at run time. */
static TsValue get_property(TsParser *p, TsValue object, TsValue key, int line) {
    key = materialize(p, key);
    CfStr helper;
    if (key.type == TS_TYPE_STRING) helper = CF_STR_LIT("__cf_ts_get_name");
    else if (key.type == TY_F64) helper = CF_STR_LIT("__cf_ts_get_index");
    else {
        key = coerce(p, line, TS_TYPE_ANY, key);
        helper = CF_STR_LIT("__cf_ts_any_get");
    }
    TsValue args[] = {object, key};
    TsValue result = runtime_call(p, helper, TS_TYPE_ANY, args, 2);
    release_value(p, key);
    return result;
}

static void set_property(TsParser *p, TsValue object, TsValue key, TsValue value, int line) {
    TsValue args[] = {object, key, coerce(p, line, TS_TYPE_ANY, value)};
    runtime_call(p, CF_STR_LIT("__cf_ts_object_set"), TY_VOID, args, 3);
    release_value(p, args[2]);
}

static void copy_items(TsParser *p, TsValue target, bool array, int line) {
    TsValue args[] = {target, coerce(p, line, TS_TYPE_ANY, expression(p, 1))};
    if (array) begin_throwing_call(p);
    runtime_call(p, array ? CF_STR_LIT("__cf_ts_array_extend") : CF_STR_LIT("__cf_ts_object_copy"),
                 TY_VOID, args, 2);
    release_value(p, args[1]);
    if (array) end_throwing_call(p);
}

static TsValue object_literal(TsParser *p) {
    TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != '}') {
        TsToken property = p->lex.token;
        if (take(p, TS_SPREAD)) copy_items(p, object, false, property.line);
        else {
            if (cf_str_eq(property.text, CF_STR_LIT("async")) && peek_kind(p) == '*')
                ts_die(property.line, "native async generators are unsupported");
            bool generator = take(p, '*');
            bool getter = cf_str_eq(property.text, CF_STR_LIT("get"));
            bool accessor = (getter || cf_str_eq(property.text, CF_STR_LIT("set"))) &&
                            (peek_kind(p) == TS_NAME || peek_kind(p) == '[');
            if (accessor) advance(&p->lex);
            TsLexer start = p->lex;
            TsValue key = object_key(p, &start);
            if (generator && p->lex.token.kind != '(') ts_die(property.line, "expected a generator method");
            if (p->lex.token.kind == '(') {
                p->lex = start;
                p->lex.token.kind = generator ? '*' : TS_FUNCTION;
                int kind = accessor ? (getter ? TS_GETTER : TS_SETTER) : TS_METHOD;
                TsValue args[] = {object, key, inline_closure(p), ts_value(TY_I64, constant(p, FLAG_NONNEG, kind+4))};
                runtime_call(p, CF_STR_LIT("__cf_ts_install_member"), TY_VOID, args, 4);
                release_value(p, args[2]);
                release_value(p, key);
                if (!take(p, ',')) break;
                continue;
            }
            TsValue value;
            if (take(p, ':')) value = expression(p, 1);
            else if (property.kind == TS_NAME) value = local_value(p, property);
            else ts_die(p->lex.token.line, "expected ':' after object property name");
            set_property(p, object, key, value, property.line);
            release_value(p, key);
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after object literal");
    return object;
}

static void append_array_item(TsParser *p, TsValue array, TsValue value, int line) {
    TsValue args[] = {array, coerce(p, line, TS_TYPE_ANY, value)};
    runtime_call(p, CF_STR_LIT("__cf_ts_array_push"), TY_F64, args, 2);
    release_value(p, args[1]);
}

static TsValue array_literal(TsParser *p) {
    TsValue array = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != ']') {
        TsToken item = p->lex.token;
        if (take(p, TS_SPREAD)) copy_items(p, array, true, item.line);
        else {
            TsValue value = item.kind == ',' ? empty_value(p, false) : expression(p, 1);
            append_array_item(p, array, value, item.line);
        }
        if (!take(p, ',')) break;
    }
    expect(p, ']', "']' after array literal");
    return array;
}
