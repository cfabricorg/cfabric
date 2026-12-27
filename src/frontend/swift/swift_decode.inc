/* Typed reads over Foundation's native JSON tree. Keep the Decoder's
 * original byte pair for single-value witnesses. Keyed containers borrow
 * the parsed dictionary for the duration of init(from:). */
static uint16_t json_is_kind(SwiftParser *p, uint16_t obj, const char *name) {
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    return sw_objc_send(p, NULL, "isKindOfClass:", obj, &cls, 1);
}

static uint16_t json_parse_data(SwiftParser *p, SwVal data, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "keyed JSON decoding requires native macOS");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
    uint16_t bytes[] = {sw_packed_bytes(p, data, 0, line), data.w[1]};
    uint16_t input = sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, bytes, 2);
    cls = sw_objc_lookup(p, "objc_getClass", "NSJSONSerialization");
    uint16_t args[] = {input, sw_const(4), sw_const(0)};
    return sw_objc_send(p, "NSJSONSerialization", "JSONObjectWithData:options:error:", cls, args, 3);
}

static uint16_t json_lookup(SwiftParser *p, uint16_t obj, const char *name, int len, int line) {
    uint16_t key = sw_nsstring_object(p, sw_string_value(p, name, len, line), line);
    uint16_t result = sw_objc_send(p, NULL, "objectForKey:", obj, &key, 1);
    sw_objc_send(p, NULL, "release", key, NULL, 0);
    return result;
}

static void json_require(uint16_t valid, uint32_t fail) {
    sw_node(OP_BRZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, fail);
}

static SwVal json_read_object(SwiftParser *p, uint16_t obj, int type, uint32_t fail, int line) {
    SwType t = p->types[type];
    SwVal out = {.type = type, .n = sw_type_nvals(p, type)};
    if (t.kind == SW_T_OPTIONAL) {
        uint32_t done = cf_new_label(line);
        unsigned slots[SW_MAX_WIRES];
        for (int j = 0; j < out.n; j++) {
            slots[j] = sw_new_slot(p->core);
            sw_write_slot(slots[j], sw_const(0));
        }
        sw_node(OP_BRZ, 0, 0, obj, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_BRNZ, 0, 0, json_is_kind(p, obj, "NSNull"), WIRE_NONE, WIRE_NONE, done);
        SwVal value = json_read_object(p, obj, t.inner, fail, line);
        sw_write_slot(slots[0], sw_const(1));
        for (int j = 0; j < value.n; j++) sw_write_slot(slots[j + 1], value.w[j]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        for (int j = 0; j < out.n; j++) out.w[j] = sw_read_slot(slots[j]);
        return out;
    }
    json_require(obj, fail);
    if (t.kind == SW_T_STRING) {
        json_require(json_is_kind(p, obj, "NSString"), fail);
        uint16_t encoding = sw_const(4);
        out.w[1] = sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", obj, &encoding, 1);
        uint16_t bytes = sw_objc_send(p, NULL, "UTF8String", obj, NULL, 0);
        json_require(bytes, fail);
        out.w[0] = sw_field_arena_alloc_words(p, out.w[1], line);
        sw_unpack_bytes(p, out.w[0], bytes, out.w[1], line);
        return out;
    }
    if (t.kind == SW_T_INT || t.kind == SW_T_BOOL) {
        json_require(json_is_kind(p, obj, "NSNumber"), fail);
        uint16_t encoding = sw_objc_send(p, NULL, "objCType", obj, NULL, 0);
        uint16_t code = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), encoding, WIRE_NONE, WIRE_NONE, 0);
        uint16_t boolean = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, code, sw_const('c'), WIRE_NONE, 0);
        if (t.kind == SW_T_BOOL) {
            json_require(boolean, fail);
            out.w[0] = sw_objc_send(p, NULL, "boolValue", obj, NULL, 0);
        } else {
            sw_node(OP_BRNZ, 0, 0, boolean, WIRE_NONE, WIRE_NONE, fail);
            uint16_t str = sw_objc_send(p, NULL, "stringValue", obj, NULL, 0);
            SwVal text = json_read_object(p, str, SW_TYPE_STRING, fail, line);
            SwVal number = sw_parse_decimal(p, text, 1, line);
            json_require(number.w[0], fail);
            out.w[0] = number.w[1];
        }
        return out;
    }
    if (t.kind == SW_T_KEYED_DECODING) {
        json_require(json_is_kind(p, obj, "NSDictionary"), fail);
        out.w[0] = obj;
        return out;
    }
    sw_die(line, "unsupported keyed JSON decoding type");
    return out;
}

static SwVal json_checked_read(SwiftParser *p, uint16_t obj, int type, int line) {
    int width = sw_type_nvals(p, type);
    if (width >= SW_MAX_WIRES) sw_die(line, "decoded value exceeds the wire limit");
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = width + 1};
    unsigned slots[SW_MAX_WIRES];
    uint32_t fail = cf_new_label(line), done = cf_new_label(line);
    SwVal value = json_read_object(p, obj, type, fail, line);
    for (int j = 0; j < out.n; j++) {
        slots[j] = sw_new_slot(p->core);
        sw_write_slot(slots[j], j ? value.w[j - 1] : sw_const(1));
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    for (int j = 0; j < out.n; j++) sw_write_slot(slots[j], sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < out.n; j++) out.w[j] = sw_read_slot(slots[j]);
    return sw_effect_result(p, out, p->try_mode, line);
}

static int json_key_type(SwiftParser *p, int line) {
    sw_expect_word(p, "keyedBy");
    sw_expect_sym(p, ":");
    int key = sw_parse_type(p);
    if (!sw_is_enum(p, key) || !p->enums[p->types[key].ref].coding_key)
        sw_die(line, "expected CodingKey enum");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "self");
    return sw_type_intern(p, SW_T_KEYED_DECODING, 0, key);
}

static SwVal json_keyed_member(SwiftParser *p, SwVal receiver, const char *field, int line) {
    sw_expect_sym(p, "(");
    if (p->types[receiver.type].kind == SW_T_DECODER) {
        int type = json_key_type(p, line);
        sw_expect_sym(p, ")");
        return json_checked_read(p, json_parse_data(p, receiver, line), type, line);
    }
    int type;
    if (!strcmp(field, "nestedContainer")) type = json_key_type(p, line);
    else {
        int optional = !strcmp(field, "decodeIfPresent");
        if (!optional && strcmp(field, "decode")) sw_die(line, "unsupported keyed decoding member '%s'", field);
        type = sw_parse_type(p);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "self");
        if (optional) type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    }
    sw_expect_sym(p, ",");
    sw_expect_word(p, "forKey");
    sw_expect_sym(p, ":");
    sw_expect_sym(p, ".");
    int key_type = p->types[receiver.type].inner;
    SwEnum *keys = &p->enums[p->types[key_type].ref];
    int k = sw_enum_case_index(p, keys, p->lex.t.text, line);
    sw_next(&p->lex);
    sw_expect_sym(p, ")");
    SwEnumCase *key = &keys->cases[k];
    uint16_t obj = json_lookup(p, receiver.w[0], key->raw, key->raw_len, line);
    return json_checked_read(p, obj, type, line);
}
