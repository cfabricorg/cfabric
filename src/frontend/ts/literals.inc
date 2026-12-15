/* UTF-16 string pool, scalar constants and collection literals. */
static uint32_t allocate_literal(size_t length) {
    if (length > (INT32_MAX - sizeof(CfTsString)) / sizeof(uint16_t))
        cf_die(0, "TypeScript: string literal is too long");
    static const char zeroes[sizeof(uint64_t)] = {0};
    size_t padding = (0u - g_cf.str_used) % sizeof(zeroes);
    if (padding) cf_store_literal(zeroes, padding);
    uint32_t offset = cf_reserve_literal(sizeof(CfTsString) + length * sizeof(uint16_t));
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
        else cf_die(token.line, "TypeScript: invalid hexadecimal string escape");
        value = value * 16 + c;
        if (value > 0x10ffff) cf_die(token.line, "TypeScript: invalid Unicode code point");
    }
    if (digits ? (size_t)(*at - start) != digits : (*at == start || *at == end))
        cf_die(token.line, "TypeScript: incomplete hexadecimal string escape");
    if (!digits) (*at)++;
    return value;
}

static uint32_t utf8_character(TsToken token, uint32_t c, const char **at, const char *end) {
    if (c < 0x80) return c;
    unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    uint32_t value = c & (0x7f >> (extra + 1));
    if (c < 0xc2 || c > 0xf4 || (size_t)(end - *at) < extra)
        cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
    for (unsigned i = 0; i < extra; i++) {
        unsigned char byte = (unsigned char)*(*at)++;
        if ((byte & 0xc0) != 0x80) cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
        value = (value << 6) | (byte & 63);
    }
    if ((extra == 2 && value < 0x800) || (extra == 3 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        cf_die(token.line, "TypeScript: invalid UTF-8 in string literal");
    return value;
}

static size_t decode_literal(TsToken token, uint16_t *text) {
    size_t length = 0;
    const char *at = token.text.ptr + 1, *end = at + token.text.len - 2;
    while (at < end) {
        uint32_t c = (unsigned char)*at++;
        if (c == '\\') {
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
                    cf_die(token.line, "TypeScript: invalid decimal escape in string literal");
                c = 0;
                break;
            case '1': case '2': case '3': case '4': case '5':
            case '6': case '7': case '8': case '9':
                cf_die(token.line, "TypeScript: invalid decimal escape in string literal");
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
    return (TsValue){TS_TYPE_STRING, string_address(p, offset)};
}

static TsValue ascii_literal(TsParser *p, CfStr ascii) {
    uint32_t offset = allocate_literal(ascii.len);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    for (size_t i = 0; i < ascii.len; i++) string->text[i] = (unsigned char)ascii.ptr[i];
    return (TsValue){TS_TYPE_STRING, string_address(p, offset)};
}

static double decimal_literal(TsToken token) {
    char *end;
    double number = strtod(token.text.ptr, &end);
    if (end != token.text.ptr + token.text.len)
        cf_die(token.line, "TypeScript: invalid decimal literal");
    return number;
}

static TsValue number_value(TsParser *p, double number) {
    int64_t bits;
    memcpy(&bits, &number, sizeof(bits));
    return (TsValue){TY_F64, constant(p, FLAG_FLOAT, bits)};
}

static TsValue literal_value(TsParser *p, TsToken tok) {
    switch (tok.kind) {
    case TS_NUM: return number_value(p, decimal_literal(tok));
    case TS_TRUE: case TS_FALSE:
        return (TsValue){TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, tok.kind == TS_TRUE)};
    case TS_STRING: return string_literal(p, tok);
    case TS_NULL: case TS_UNDEFINED: return empty_value(p, tok.kind == TS_NULL);
    default: cf_die(tok.line, "TypeScript: expected a literal");
    }
}

/* Preserve the native signature. An omitted argument is supplied by the
 * caller. An explicitly passed boxed value defaults only for undefined. */

static TsValue object_key(TsParser *p) {
    TsToken token = p->lex.token;
    if (take(p, TS_STRING)) return string_literal(p, token);
    if (take(p, TS_NUM)) {
        char text[CF_TS_NUMBER_TEXT];
        size_t length = cf_ts_format_number(decimal_literal(token), text);
        return ascii_literal(p, cf_str_between(text, text + length));
    }
    if (!name_start(*token.text.ptr))
        cf_die(token.line, "TypeScript: expected an object property name");
    advance(&p->lex);
    return ascii_literal(p, token.text);
}

static void set_property(TsParser *p, TsValue object, TsValue key, TsValue value, int line) {
    TsValue args[] = {object, key, coerce(p, line, TS_TYPE_ANY, value)};
    runtime_call(p, CF_STR_LIT("__cf_ts_object_set"), TY_VOID, args, 3);
    release_value(p, args[2]);
}

static TsValue object_literal(TsParser *p) {
    TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != '}') {
        TsToken property = p->lex.token;
        TsValue key = object_key(p);
        TsValue value;
        if (take(p, ':')) value = expression(p, 1);
        else if (property.kind == TS_NAME) value = local_value(p, property);
        else cf_die(p->lex.token.line, "TypeScript: expected ':' after object property name");
        set_property(p, object, key, value, property.line);
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after object literal");
    return object;
}

static TsValue array_literal(TsParser *p) {
    TsValue array = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    while (p->lex.token.kind != ']') {
        TsToken item = p->lex.token;
        TsValue value = item.kind == ',' ? empty_value(p, false) : expression(p, 1);
        TsValue args[] = {array, coerce(p, item.line, TS_TYPE_ANY, value)};
        runtime_call(p, CF_STR_LIT("__cf_ts_array_push"), TY_F64, args, 2);
        release_value(p, args[1]);
        if (!take(p, ',')) break;
    }
    expect(p, ']', "']' after array literal");
    return array;
}
