/* UTF-16 string pool, scalar constants and collection literals. */
static uint32_t literal_storage(size_t bytes) {
    static const char zeroes[sizeof(uint64_t)] = {0};
    size_t padding = (0u - g_cf.str_used) % sizeof(zeroes);
    if (padding) cf_store_literal(zeroes, padding);
    return cf_reserve_literal(bytes);
}

/* See CfTsString: the text is padded to words, plus one. */
static size_t cf_ts_string_bytes(size_t length) {
    return sizeof(CfTsString) + 2 * sizeof(uint64_t) +
           (length & ~(size_t)(CF_TS_WORD_UNITS - 1)) * sizeof(uint16_t);
}

static uint32_t allocate_literal(size_t length) {
    if (length > INT32_MAX / 4)
        ts_die(0, "string literal is too long");
    uint32_t offset = literal_storage(cf_ts_string_bytes(length));
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    memset(string, 0, cf_ts_string_bytes(length));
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
        if (c == '\\' && token.kind != TS_REGEXP && token.kind != '/') {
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
    unsigned radix = token.text.len > 2 && token.text.ptr[0] == '0' ? bi_prefix(token.text.ptr[1]) : 0;
    if (radix == 2 || radix == 8) {
        /* Pack from the low end so strtod rounds the entire integer once,
         * including bits beyond the precision of a double. */
        char *buf = malloc(token.text.len + 1);
        if (!buf) ts_die(token.line, "cannot allocate numeric literal");
        char *out = buf + token.text.len;
        *out = 0;
        unsigned bits = 0, pending = 0;
        for (size_t i = token.text.len; i > 2;) {
            char c = token.text.ptr[--i];
            if (c == '_') continue;
            pending |= (unsigned)(c - '0') << bits;
            bits += radix == 2 ? 1 : 3;
            if (bits >= 4) {
                *--out = "0123456789abcdef"[pending & 15];
                pending >>= 4;
                bits -= 4;
            }
        }
        if (bits) *--out = "0123456789abcdef"[pending];
        *--out = 'x';
        *--out = '0';
        double value = strtod(out, NULL);
        free(buf);
        return value;
    }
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

static uint32_t bool_box_offset;
static bool bool_boxes_ready;

static void prepare_bool_boxes(void) {
    if (bool_boxes_ready) return;
    bool_box_offset = literal_storage(2 * sizeof(CfTsAny));
    CfTsAny *boxes = (CfTsAny *)(g_cf.str_pool + bool_box_offset);
    memset(boxes, 0, 2 * sizeof(CfTsAny));
    boxes[0].tag = CF_TS_BOOLEAN;
    boxes[0].as.boolean = false;
    boxes[1].tag = CF_TS_BOOLEAN;
    boxes[1].as.boolean = true;
    bool_boxes_ready = true;
}

static uint16_t bool_box_pointer(TsParser *p, uint16_t bool_wire) {
    prepare_bool_boxes();
    uint16_t base = string_address(p, bool_box_offset);
    if (bool_wire != WIRE_NONE && bool_wire < g_cf.node_count) {
        const Node *n = &g_cf.nodes[bool_wire];
        if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
            uint64_t v = (uint64_t)g_cf.consts[n->imm];
            if (v == 0) return base;
            if (v == 1) return emit(p, OP_ADD_IMM, FLAG_PURE, 0, base, WIRE_NONE, (int32_t)sizeof(CfTsAny));
        }
    }
    uint16_t twice = emit(p, OP_SHL_IMM, FLAG_PURE, 1, bool_wire, WIRE_NONE, 0);
    uint16_t three = op(p, OP_ADD, 0, bool_wire, twice);
    uint16_t offset = emit(p, OP_SHL_IMM, FLAG_PURE, 3, three, WIRE_NONE, 0);
    return op(p, OP_ADD, 0, base, offset);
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

static TsValue new_property_site(TsParser *p, uint32_t size) {
    uint32_t id = allocate_data(p->lex.token.line, TY_VOID, size);
    /* No object looks like this. */
    for (uint32_t way = 0; way < CF_TS_SITE_BUCKETS + CF_TS_SITE_FIXED; way++)
        initial_word(id, sizeof(CfTsSeen) * way, -1);
    return ts_value(TY_I64, emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, g_cf.globals[id].data_off));
}

/* Remember per property read where the property was. Code outside loops and
 * functions runs once and has no use for that. A Map has its own `size`. */
static bool property_site(TsParser *p, TsValue key, TsValue *site) {
    if (!string_is_literal(key) || (!p->control && !lowering_functions) ||
        g_cf.global_count > MAX_GLOBALS / 2) return false;
    const CfTsString *name = literal_string((uint32_t)g_cf.nodes[key.wire].imm);
    if (name->length == 4 && name->text[0] == 's' && name->text[1] == 'i') return false;
    *site = new_property_site(p, sizeof(CfTsSite));
    return true;
}

/* Borrow the receiver and consume the key. Keep native keys unboxed even
 * when the receiver's type is only known at run time. */
static TsValue get_property(TsParser *p, TsValue object, TsValue key, int line) {
    key = materialize(p, key);
    p->held.wire = 0;
    TsValue at[3] = {object, key};
    if (property_site(p, key, &at[2]))
        return runtime_call(p, CF_STR_LIT("__cf_ts_get_name_at"), TS_TYPE_ANY, at, 3);
    CfStr helper;
    if (key.type == TS_TYPE_STRING) helper = CF_STR_LIT("__cf_ts_get_name");
    else if (key.type == TY_F64 || key.type == TS_TYPE_INT) {
        key = coerce(p, line, TY_F64, key);
        helper = CF_STR_LIT("__cf_ts_get_index");
    } else {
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

static uint32_t literal_property_index(const CfTsString *key) {
    uint64_t n = 0;
    if (!key->length || key->length > 10) return 0xffffffffu;
    if (key->length > 1 && key->text[0] == '0') return 0xffffffffu;
    for (size_t i = 0; i < key->length; i++) {
        uint16_t c = key->text[i];
        if (c < '0' || c > '9') return 0xffffffffu;
        n = 10 * n + (c - '0');
    }
    return n < 0xffffffffu ? (uint32_t)n : 0xffffffffu;
}

static void store_literal_word(TsParser *p, uint16_t base, int32_t offset,
                               uint8_t aux, uint16_t wire) {
    uint16_t store = emit(p, OP_MEM_ST, 0, aux, base, WIRE_NONE, offset);
    g_cf.nodes[store].in2 = wire;
}

static void flush_object_literal(TsParser *p, TsValue *object, bool *created,
                                 TsValue *keys, TsValue *values, unsigned count) {
    if (!count) return;
    if (!*created) {
        TsValue arg = ts_value(TY_I64, constant(p, FLAG_NONNEG, (int64_t)count));
        *object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object_literal"), TS_TYPE_ANY, &arg, 1);
        *created = true;
    }
    uint16_t collection = emit(p, OP_MEM_LD, 0, MEM_I64, object->wire, WIRE_NONE,
                               (int32_t)offsetof(CfTsAny, as));
    uint16_t entries = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                            (int32_t)offsetof(CfTsCollection, entries));
    for (unsigned i = 0; i < count; i++) {
        int32_t at = (int32_t)(i * sizeof(CfTsProperty));
        store_literal_word(p, entries, at + (int32_t)offsetof(CfTsProperty, key), MEM_I64, keys[i].wire);
        bool numeric = values[i].type == TY_F64;
        store_literal_word(p, entries, at + (int32_t)offsetof(CfTsProperty, slot),
                           numeric ? MEM_F64 : MEM_I64, values[i].wire);
        uint32_t index = 0xffffffffu;
        if (keys[i].wire < g_cf.node_count && g_cf.nodes[keys[i].wire].op == OP_STR_ADDR)
            index = literal_property_index(literal_string((uint32_t)g_cf.nodes[keys[i].wire].imm));
        uint16_t index_wire = constant(p, FLAG_NONNEG, (int64_t)index);
        store_literal_word(p, entries, at + (int32_t)offsetof(CfTsProperty, index), MEM_U32, index_wire);
        store_literal_word(p, entries, at + (int32_t)offsetof(CfTsProperty, flags), MEM_U16, constant(p, FLAG_NONNEG, 0));
        store_literal_word(p, entries, at + (int32_t)offsetof(CfTsProperty, numeric), MEM_U16,
                           constant(p, FLAG_NONNEG, numeric));
    }
    uint16_t length_wire = constant(p, FLAG_NONNEG, (int64_t)count);
    store_literal_word(p, collection, (int32_t)offsetof(CfTsCollection, length), MEM_I64, length_wire);
    if (g_cf.global_count > MAX_GLOBALS / 2) return;
    uint32_t known = label(p);
    uint32_t id = allocate_data(p->lex.token.line, TY_VOID, 8);
    TsValue args[2] = {*object, ts_value(TY_I64, emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, g_cf.globals[id].data_off))};
    uint16_t shape = emit(p, OP_MEM_LD, 0, MEM_U32, args[1].wire, WIRE_NONE, 0);
    store_literal_word(p, object->wire, (int32_t)offsetof(CfTsAny, shape), MEM_U32, shape);
    uint32_t unknown = label(p);
    branch(p, OP_BRZ, shape, unknown);
    branch(p, OP_JMP, WIRE_NONE, known);
    rare(p, unknown);
    runtime_call(p, CF_STR_LIT("__cf_ts_literal_shape"), TY_VOID, args, 2);
    branch(p, OP_LABEL, WIRE_NONE, known);
}

static bool scalar_local(TsParser *p, TsToken name, uint32_t id, const CfStr *keys,
                         const TsValue *values, unsigned count);

static TsValue object_literal(TsParser *p, TsToken local) {
    CfStr names[16];
    TsValue object = ts_value(TS_TYPE_ANY, WIRE_NONE);
    bool created = false;
    bool literal_append = true;
    TsValue pending_keys[16], pending_values[16];
    unsigned pending_count = 0;
    uint32_t literal_keys[16];
    unsigned literal_key_count = 0;
    while (p->lex.token.kind != '}') {
        TsToken property = p->lex.token;
        if (take(p, TS_SPREAD)) {
            if (pending_count) {
                flush_object_literal(p, &object, &created, pending_keys, pending_values, pending_count);
                pending_count = 0;
            }
            if (!created) {
                object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
                created = true;
            }
            literal_append = false;
            copy_items(p, object, false, property.line);
        } else {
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
                if (pending_count) {
                    flush_object_literal(p, &object, &created, pending_keys, pending_values, pending_count);
                    pending_count = 0;
                }
                if (!created) {
                    object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
                    created = true;
                }
                literal_append = false;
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
            if (literal_append && key.type == TS_TYPE_STRING && key.wire < g_cf.node_count &&
                g_cf.nodes[key.wire].op == OP_STR_ADDR) {
                uint32_t offset = (uint32_t)g_cf.nodes[key.wire].imm;
                const CfTsString *text = literal_string(offset);
                bool duplicate = false;
                for (unsigned i = 0; i < literal_key_count; i++) {
                    const CfTsString *seen = literal_string(literal_keys[i]);
                    if (seen->length == text->length &&
                        memcmp(seen->text, text->text, text->length * sizeof(uint16_t)) == 0) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate && pending_count < 16) {
                    literal_keys[literal_key_count++] = offset;
                    names[pending_count] = property.kind == TS_NAME ? property.text : (CfStr){0};
                    pending_keys[pending_count] = key;
                    pending_values[pending_count] = coerce(p, property.line,
                        value.type == TY_F64 || value.type == TS_TYPE_INT ? TY_F64 : TS_TYPE_ANY, value);
                    pending_count++;
                    if (pending_count == 16) {
                        flush_object_literal(p, &object, &created, pending_keys, pending_values, pending_count);
                        pending_count = 0;
                        literal_append = false;
                    }
                    if (!take(p, ',')) break;
                    continue;
                }
            }
            if (literal_append) {
                if (pending_count) {
                    flush_object_literal(p, &object, &created, pending_keys, pending_values, pending_count);
                    pending_count = 0;
                }
                literal_append = false;
            }
            if (!created) {
                object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
                created = true;
            }
            set_property(p, object, key, value, property.line);
            release_value(p, key);
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after object literal");
    if (!created && pending_count && scalar_local(p, local, 0, names, pending_values, pending_count))
        return ts_value(TS_TYPE_SCALAR, WIRE_NONE);
    if (pending_count)
        flush_object_literal(p, &object, &created, pending_keys, pending_values, pending_count);
    if (!created)
        object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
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
