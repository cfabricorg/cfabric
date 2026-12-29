/* Darwin Decoder and its containers borrow nodes of one parsed Foundation
 * JSON tree. Recursive Decodable calls pass the child object directly. */
static uint16_t json_is_kind(SwiftParser *p, uint16_t obj, const char *name) {
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    return sw_objc_send(p, NULL, "isKindOfClass:", obj, &cls, 1);
}

static uint16_t json_parse_options(SwiftParser *p, SwVal data, int options, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "keyed JSON decoding requires native macOS");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
    uint16_t bytes[] = {sw_packed_bytes(p, data, 0, line), data.w[1]};
    uint16_t input = sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, bytes, 2);
    cls = sw_objc_lookup(p, "objc_getClass", "NSJSONSerialization");
    uint16_t args[] = {input, sw_const(options), sw_const(0)};
    return sw_objc_send(p, "NSJSONSerialization", "JSONObjectWithData:options:error:", cls, args, 3);
}

static uint16_t json_parse_data(SwiftParser *p, SwVal data, int line) {
    return json_parse_options(p, data, 4, line);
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

/* Keep failure construction off the success path. The decoder helpers
 * return the same tagged status as throwing Swift initializers. */
static uint16_t json_failure(SwiftParser *p, uint16_t obj, int type, const char *key, int length, int line) {
    if (!p->decoding_error) return sw_const(0);
    if (!p->decoding_error_core) {
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many JSON decoders");
        p->decoding_error_core = g_cf.core_count++;
    }
    SwVal name = key ? sw_string_value(p, key, length, line) :
                       (SwVal){.w = {sw_const(0), sw_const(0)}};
    uint16_t args[] = {obj, sw_const(type), name.w[0], name.w[1], sw_read_slot(p->decoding_status)};
    return sw_call_flat(p, p->decoding_error_core, args, 5, SW_TYPE_INT, NULL, 0, line).w[0];
}

static void json_check_status(SwiftParser *p, uint16_t status, uint32_t fail, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_effect_success(status), WIRE_NONE, WIRE_NONE, ok);
    sw_write_slot(p->decoding_status, status);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

uint16_t sw_corrupt_data(SwiftParser *p, SwVal description, int line) {
    if (!p->decoding_error) return sw_const(0);
    SwEnum *en = &p->enums[p->types[p->decoding_error].ref];
    SwVal error = {.type = en->type_id, .n = sw_type_nvals(p, en->type_id)};
    for (int j = 0; j < error.n; j++) error.w[j] = sw_const(0);
    error.w[0] = sw_const(en->cases[3].value);
    error.w[3] = description.w[0];
    error.w[4] = description.w[1];
    return sw_error_status(p, error, line);
}

static void json_emit_failure(SwiftParser *p, int line) {
    IPCore *core = &g_cf.cores[p->decoding_error_core];
    cf_reset_core(core);
    strcpy(core->name, "__swift_decoding_error");
    core->is_static = core->is_defined = true;
    core->ret_type = (CType){.base = TY_I64};
    core->num_params = 5;
    core->param_offset = cf_reserve_param_types(5);
    for (int i = 0; i < 5; i++) {
        g_cf.param_types[core->param_offset+i] = (CType){.base = TY_I64};
        (void)sw_new_slot(core);
    }
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t obj = sw_read_slot(0), type = sw_read_slot(1), key = sw_read_slot(2);
    uint16_t len = sw_read_slot(3), nested = sw_read_slot(4);
    uint32_t classify = cf_new_label(line), missing = cf_new_label(line), mismatch = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, nested, WIRE_NONE, WIRE_NONE, classify);
    /* A nested decoder has already classified the failure. Prepend the
     * enclosing key to its Context, leaving unrelated thrown errors intact. */
    uint32_t propagate = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, key, WIRE_NONE, WIRE_NONE, propagate);
    uint16_t record = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, nested, sw_const(SW_CANCELLED), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, record, WIRE_NONE, WIRE_NONE, propagate);
    uint16_t tag = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), nested, WIRE_NONE, WIRE_NONE, 16);
    uint16_t same = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(p->decoding_error), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, same, WIRE_NONE, WIRE_NONE, propagate);
    SwEnum *en = &p->enums[p->types[p->decoding_error].ref];
    uint16_t which = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), nested, WIRE_NONE, WIRE_NONE, 24);
    uint16_t offset = sw_const(0);
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, which, sw_const(ec->value), WIRE_NONE, 0);
        offset = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(32 + 8 * ec->field_off[ec->nfields-1]), offset, match, 0);
    }
    uint16_t context = sw_node(OP_ADD, FLAG_PURE, 0, nested, offset, WIRE_NONE, 0);
    uint16_t old = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), context, WIRE_NONE, WIRE_NONE, 0);
    uint16_t count = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), context, WIRE_NONE, WIRE_NONE, 8);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, sw_const(2), WIRE_NONE, 0);
    uint16_t total = sw_node(OP_ADD, FLAG_PURE, 0, words, sw_const(2), WIRE_NONE, 0);
    uint16_t keys = sw_field_arena_alloc_words(p, total, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), keys, WIRE_NONE, key, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), keys, WIRE_NONE, len, 8);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, keys, sw_const(2), line), old, words, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), context, WIRE_NONE, keys, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), context, WIRE_NONE,
            sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1), WIRE_NONE, 0), 8);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, propagate);
    sw_node(OP_RET, 0, 0, nested, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, classify);
    sw_node(OP_BRNZ, 0, 0, obj, WIRE_NONE, WIRE_NONE, mismatch);
    sw_node(OP_BRNZ, 0, 0, key, WIRE_NONE, WIRE_NONE, missing);
    SwVal desc = sw_string_value(p, "Invalid JSON", 12, line);
    sw_node(OP_RET, 0, 0, sw_corrupt_data(p, desc, line), WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, missing);
    SwVal error = {.type = en->type_id, .n = sw_type_nvals(p, en->type_id)};
    desc = sw_string_value(p, "Missing key", 11, line);
    error.w[0] = sw_const(en->cases[0].value);
    error.w[1] = key;
    error.w[2] = len;
    error.w[3] = error.w[4] = sw_const(0);
    error.w[5] = desc.w[0];
    error.w[6] = desc.w[1];
    sw_node(OP_RET, 0, 0, sw_error_status(p, error, line), WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mismatch);
    uint16_t path = sw_field_arena_alloc_words(p, sw_const(2), line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), path, WIRE_NONE, key, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), path, WIRE_NONE, len, 8);
    desc = sw_string_value(p, "Unexpected value", 16, line);
    error.w[0] = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(en->cases[2].value), sw_const(en->cases[1].value),
                         json_is_kind(p, obj, "NSNull"), 0);
    error.w[1] = type;
    error.w[2] = path;
    error.w[3] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, key, sw_const(0), WIRE_NONE, 0);
    error.w[4] = desc.w[0];
    error.w[5] = desc.w[1];
    error.w[6] = sw_const(0);
    sw_node(OP_RET, 0, 0, sw_error_status(p, error, line), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

static SwVal json_read_object(SwiftParser *p, uint16_t obj, int type, uint32_t fail, int line) {
    SwType t = p->types[type];
    SwVal out = {.type = type, .n = sw_type_nvals(p, type)};
    if (t.kind == SW_T_OPTIONAL) {
        uint32_t done = cf_new_label(line);
        unsigned slots[SW_MAX_WIRES];
        slots[0] = sw_new_slot(p->core);
        sw_write_slot(slots[0], sw_const(0));
        for (int j = 1; j < out.n; j++) {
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
    if (t.kind == SW_T_DATA) {
        json_require(json_is_kind(p, obj, "NSString"), fail);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
        uint16_t data = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
        uint16_t args[] = {obj, sw_const(0)};
        data = sw_objc_send(p, NULL, "initWithBase64EncodedString:options:", data, args, 2);
        /* A malformed string is dataCorrupted, distinct from a missing key,
         * a null or a value of the wrong JSON type. */
        if (p->decoding_error) {
            uint32_t valid = cf_new_label(line);
            sw_node(OP_BRNZ, 0, 0, data, WIRE_NONE, WIRE_NONE, valid);
            SwVal desc = sw_string_value(p, "Invalid Base64 data", 19, line);
            sw_write_slot(p->decoding_status, sw_corrupt_data(p, desc, line));
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
        } else json_require(data, fail);
        SwVal bytes = sw_native_bytes_optional(p, data, 0, line);
        sw_objc_reference(p, data, 0);
        return sw_optional_payload(p, bytes, line);
    }
    if (t.kind == SW_T_URL) {
        json_require(json_is_kind(p, obj, "NSString"), fail);
        SwVal parsed = sw_parse_url_object(p, obj, line);
        json_require(parsed.w[0], fail);
        for (int j = 0; j < out.n; j++) out.w[j] = parsed.w[j + 1];
        return out;
    }
    if (t.kind == SW_T_UUID) {
        SwVal text = json_read_object(p, obj, SW_TYPE_STRING, fail, line);
        SwVal parsed = sw_parse_uuid(p, text, line);
        json_require(parsed.w[0], fail);
        out.w[0] = parsed.w[1];
        out.w[1] = parsed.w[2];
        return out;
    }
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
    if (t.kind == SW_T_DATE && p->json_date_reader) {
        uint16_t reader = p->json_date_reader - 1;
        uint32_t standard = cf_new_label(line), done = cf_new_label(line);
        unsigned slot = sw_new_slot(p->core);
        sw_node(OP_BRZ, 0, 0, reader, WIRE_NONE, WIRE_NONE, standard);
        int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
        uint16_t decoder[] = {obj, p->json_config ? p->json_config - 1 : sw_const(0)};
        SwVal date = sw_call_target(p, 0, reader, decoder, 1 + p->json_user_info, result, NULL, 0, line);
        json_check_status(p, date.w[0], fail, line);
        sw_write_slot(slot, date.w[1]);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, standard);
        sw_write_slot(slot, json_read_object(p, obj, SW_TYPE_DOUBLE, fail, line).w[0]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        out.w[0] = sw_read_slot(slot);
        return out;
    }
    if (t.kind == SW_T_INT || t.kind == SW_T_BOOL || t.kind == SW_T_DATE ||
        t.kind == SW_T_DOUBLE || t.kind == SW_T_FLOAT || t.kind == SW_T_INT32 ||
        t.kind == SW_T_INT64 || t.kind == SW_T_UINT64 || t.kind == SW_T_UINT8 || t.kind == SW_T_UINT16 || t.kind == SW_T_UINT32) {
        json_require(json_is_kind(p, obj, "NSNumber"), fail);
        uint16_t encoding = sw_objc_send(p, NULL, "objCType", obj, NULL, 0);
        uint16_t code = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), encoding, WIRE_NONE, WIRE_NONE, 0);
        uint16_t boolean = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, code, sw_const('c'), WIRE_NONE, 0);
        if (t.kind == SW_T_BOOL) {
            json_require(boolean, fail);
            out.w[0] = sw_objc_send(p, NULL, "boolValue", obj, NULL, 0);
        } else {
            sw_node(OP_BRNZ, 0, 0, boolean, WIRE_NONE, WIRE_NONE, fail);
            if (t.kind == SW_T_DATE || t.kind == SW_T_DOUBLE || t.kind == SW_T_FLOAT) {
                /* The default Date strategy uses seconds since 2001-01-01. */
                uint16_t fp = sw_objc_send(p, NULL, "doubleValue", obj, NULL, 0);
                out.w[0] = sw_double_bits(p, fp, 0);
                if (t.kind == SW_T_FLOAT) {
                    out.type = SW_TYPE_DOUBLE;
                    out = sw_float_convert(p, out, type, line);
                }
                uint16_t mask = sw_const(0x7ff0000000000000LL);
                uint16_t exp = sw_node(OP_AND, FLAG_PURE, 0, out.w[0], mask, WIRE_NONE, 0);
                json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, exp, mask, WIRE_NONE, 0), fail);
                return out;
            }
            uint16_t str = sw_objc_send(p, NULL, "stringValue", obj, NULL, 0);
            SwVal text = json_read_object(p, str, SW_TYPE_STRING, fail, line);
            SwVal number = sw_parse_integer_width(p, text, 10, 1, t.kind == SW_T_UINT64, line);
            json_require(number.w[0], fail);
            out.w[0] = number.w[1];
            if (t.kind == SW_T_UINT8 || t.kind == SW_T_UINT16 || t.kind == SW_T_UINT32 || t.kind == SW_T_INT32) {
                int64_t lo = t.kind == SW_T_INT32 ? INT32_MIN : 0;
                int64_t hi = t.kind == SW_T_INT32 ? INT32_MAX : t.kind == SW_T_UINT8 ? UINT8_MAX : t.kind == SW_T_UINT16 ? UINT16_MAX : UINT32_MAX;
                json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, out.w[0], sw_const(lo), WIRE_NONE, 0), fail);
                json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, out.w[0], sw_const(hi), WIRE_NONE, 0), fail);
            }
        }
        return out;
    }
    if (t.kind == SW_T_NSNULL) {
        json_require(json_is_kind(p, obj, "NSNull"), fail);
        out.w[0] = sw_const(0);
        return out;
    }
    if (t.kind == SW_T_STRUCT || t.kind == SW_T_ENUM || t.kind == SW_T_ANY) {
        SwStruct *sd = t.kind == SW_T_STRUCT ? &p->structs[t.ref] : NULL;
        SwEnum *en = t.kind == SW_T_ENUM ? &p->enums[t.ref] : NULL;
        if (t.kind != SW_T_ANY && !(sd ? sd->decodable : en->decodable))
            sw_die(line, "expected Decodable type '%s'", sd ? sd->name : en->name);
        SwInitializer *init = sw_decoder_initializer(p, sd ? sd->initializers : en ? en->initializers : NULL);
        if (init) {
            if (init->failable) sw_die(line, "Decodable requires a non-failable initializer");
            int result = init->throwing ? sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type) : type;
            /* Transfer this reference to the enclosing aggregate. A temporary
             * slot here would be overwritten on each loop iteration. */
            uint16_t decoder[] = {obj, p->json_config ? p->json_config - 1 : sw_const(0)};
            uint16_t call = sw_call_raw(p, init->core, decoder, 1 + p->json_user_info, line);
            SwVal decoded = sw_take_call_result(p, call, result, NULL, 0);
            if (init->throwing) json_check_status(p, decoded.w[0], fail, line);
            for (int j = 0; j < out.n; j++) out.w[j] = decoded.w[j + !!init->throwing];
            return out;
        }
        if (!p->decode_core[type]) {
            if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many JSON decoders");
            p->decode_core[type] = g_cf.core_count++;
        }
        uint16_t storage = sw_stack_buffer(p, 8 * out.n);
        uint16_t args[4] = {obj, storage};
        if (p->json_user_info) args[2 + p->json_custom_dates] = p->json_config ? p->json_config - 1 : sw_const(0);
        if (p->json_custom_dates) args[2] = p->json_date_reader ? p->json_date_reader - 1 : sw_const(0);
        SwVal ok = sw_call_flat(p, p->decode_core[type], args, 2 + p->json_custom_dates + p->json_user_info, SW_TYPE_INT, NULL, 0, line);
        json_check_status(p, ok.w[0], fail, line);
        for (int j = 0; j < out.n; j++)
            out.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), storage, WIRE_NONE, WIRE_NONE, j*8);
        return out;
    }
    if (t.kind == SW_T_ARRAY || t.kind == SW_T_VALUE_ARRAY || t.kind == SW_T_SET || t.kind == SW_T_DICT) {
        int dict = t.kind == SW_T_DICT;
        if (dict && t.ref != SW_TYPE_STRING) sw_die(line, "expected String JSON dictionary key");
        json_require(json_is_kind(p, obj, dict ? "NSDictionary" : "NSArray"), fail);
        uint16_t source = dict ? sw_objc_send(p, NULL, "allKeys", obj, NULL, 0) : obj;
        int elem = t.kind == SW_T_ARRAY ? SW_TYPE_INT : t.inner;
        int stride = sw_type_nvals(p, elem) + (dict ? 2 : 0);
        int managed = sw_managed_type(p, elem);
        if (stride <= 0 || (managed && t.kind != SW_T_VALUE_ARRAY)) sw_die(line, "unsupported decoded array element");
        uint16_t count = sw_objc_send(p, NULL, "count", obj, NULL, 0);
        json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, count,
                             sw_const(SW_FIELD_ARENA_WORDS / stride), WIRE_NONE, 0), fail);
        uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, sw_const(stride), WIRE_NONE, 0);
        words = sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), count, 0);
        out.w[0] = sw_field_arena_alloc_words(p, words, line);
        out.w[1] = count;
        unsigned index = sw_new_slot(p->core);
        sw_write_slot(index, sw_const(0));
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t i = sw_read_slot(index);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, count, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t item = sw_objc_send(p, NULL, "objectAtIndex:", source, &i, 1);
        SwVal key = {0};
        if (dict) {
            key = json_read_object(p, item, SW_TYPE_STRING, fail, line);
            item = sw_objc_send(p, NULL, "objectForKey:", obj, &item, 1);
        }
        uint32_t partial = managed ? cf_new_label(line) : fail;
        SwVal value = json_read_object(p, item, elem, partial, line);
        uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(stride), WIRE_NONE, 0);
        uint16_t dest = sw_array_elem_addr(p, out.w[0], offset, line);
        for (int j = 0; j < key.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, key.w[j], j*8);
        for (int j = 0; j < value.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, value.w[j], (key.n+j)*8);
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        if (managed) {
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, partial);
            SwVal prefix = out;
            prefix.w[1] = sw_read_slot(index);
            sw_release_value(p, prefix, line);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (t.kind == SW_T_SET) {
            out.type = sw_array_type(p, elem, line);
            return sw_make_set(p, type, out, line);
        }
        return out;
    }
    if (t.kind == SW_T_UNKEYED_DECODING) {
        json_require(json_is_kind(p, obj, "NSArray"), fail);
        out.w[0] = obj;
        out.w[1] = sw_const(0);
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

static SwVal json_keyed_result(SwiftParser *p, uint16_t obj, int type, SwEnumCase *key, int line) {
    unsigned saved = p->decoding_status;
    p->decoding_status = sw_new_slot(p->core);
    sw_write_slot(p->decoding_status, sw_const(0));
    int width = sw_type_nvals(p, type);
    if (width >= SW_MAX_WIRES) sw_die(line, "decoded value exceeds the wire limit");
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = width + 1};
    unsigned slots[SW_MAX_WIRES];
    uint32_t fail = cf_new_label(line), done = cf_new_label(line);
    SwVal value = json_read_object(p, obj, type, fail, line);
    slots[0] = sw_new_slot(p->core);
    sw_write_slot(slots[0], sw_const(1));
    for (int j = 1; j < out.n; j++) {
        slots[j] = sw_new_slot(p->core);
        sw_write_slot(slots[j], value.w[j - 1]);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    sw_write_slot(slots[0], json_failure(p, obj, type, key ? key->raw : NULL, key ? key->raw_len : 0, line));
    p->decoding_status = saved;
    for (int j = 1; j < out.n; j++) sw_write_slot(slots[j], sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < out.n; j++) out.w[j] = sw_read_slot(slots[j]);
    sw_owned_result(p, out, line);
    return out;
}

static SwVal json_read_result(SwiftParser *p, uint16_t obj, int type, int line) {
    return json_keyed_result(p, obj, type, NULL, line);
}

static SwVal json_checked_read(SwiftParser *p, uint16_t obj, int type, int line) {
    return sw_effect_result(p, json_read_result(p, obj, type, line), p->try_mode, line);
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
        if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG)) sw_die(line, "keyed JSON decoding requires native macOS");
        return json_checked_read(p, receiver.w[0], type, line);
    }
    int type = -1;
    int contains = !strcmp(field, "contains"), nil = !strcmp(field, "decodeNil");
    if (!strcmp(field, "nestedUnkeyedContainer")) {
        type = sw_type_intern(p, SW_T_UNKEYED_DECODING, 0, 0);
    } else if (!contains && !nil) {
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
    }
    if (!contains) {
        sw_expect_word(p, "forKey");
        sw_expect_sym(p, ":");
    }
    int key_type = p->types[receiver.type].inner;
    SwEnumCase *key = NULL;
    uint16_t obj;
    if (sw_accept_sym(p, ".")) {
        SwEnum *keys = &p->enums[p->types[key_type].ref];
        key = &keys->cases[sw_enum_case_index(p, keys, p->lex.t.text, line)];
        sw_next(&p->lex);
        obj = json_lookup(p, receiver.w[0], key->raw, key->raw_len, line);
    } else {
        SwVal value = sw_convert(p, sw_expr(p, 1), key_type, line);
        uint16_t name = sw_nsstring_object(p, sw_enum_raw_string(p, value, line), line);
        obj = sw_objc_send(p, NULL, "objectForKey:", receiver.w[0], &name, 1);
        sw_objc_reference(p, name, 0);
    }
    sw_expect_sym(p, ")");
    if (contains || nil) {
        uint16_t present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
        if (contains) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {present}};
        int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, SW_TYPE_BOOL);
        SwVal value = {.type = result, .n = 2, .w = {present, json_is_kind(p, obj, "NSNull")}};
        return sw_effect_result(p, value, p->try_mode, line);
    }
    return sw_effect_result(p, json_keyed_result(p, obj, type, key, line), p->try_mode, line);
}

static SwVal json_unkeyed_member(SwiftParser *p, SwVal c, const char *field, int line) {
    uint16_t count = sw_objc_send(p, NULL, "count", c.w[0], NULL, 0);
    if (!strcmp(field, "count"))
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT),
                       .n = 2, .w = {sw_const(1), count}};
    if (!strcmp(field, "currentIndex"))
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {c.w[1]}};
    uint16_t end = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, c.w[1], count, WIRE_NONE, 0);
    if (!strcmp(field, "isAtEnd"))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {end}};
    if (strcmp(field, "decode")) sw_die(line, "unsupported unkeyed decoding member '%s'", field);
    if (!c.lv_var || !c.lv_var->is_var) sw_die(line, "unkeyed decode requires a mutable container");
    sw_expect_sym(p, "(");
    int type = sw_parse_type(p);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "self");
    sw_expect_sym(p, ")");
    unsigned item = sw_new_slot(p->core);
    sw_write_slot(item, sw_const(0));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, end, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(item, sw_objc_send(p, NULL, "objectAtIndex:", c.w[0], &c.w[1], 1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    SwVal value = json_read_result(p, sw_read_slot(item), type, line);
    uint16_t advance = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0), value.w[0], end, 0);
    value.w[0] = advance;
    sw_write_slot(c.lv_var->slots[c.lv_off+1], sw_node(OP_ADD, FLAG_PURE, 0, c.w[1], advance, WIRE_NONE, 0));
    return sw_effect_result(p, value, p->try_mode, line);
}

static void json_decode_struct(SwiftParser *p, SwStruct *sd, uint16_t obj, uint16_t target,
                               uint32_t fail, int line) {
    json_require(json_is_kind(p, obj, "NSDictionary"), fail);
    for (int j = 0; j < sd->nfields; j++) {
        SwField *field = &sd->fields[j];
        SwVal value;
        if ((field->is_let && sd->defaults[j].kind != SW_EOF) ||
            (sd->coding_keys && sd->key_index[j] < 0)) {
            if (sd->defaults[j].kind == SW_EOF && sw_is_optional(p, field->type))
                value = sw_optional_none(p, field->type, line);
            else value = sw_struct_default(p, sd, j, line);
        } else {
            const char *name = field->name;
            int len = (int)strlen(name);
            if (sd->coding_keys) {
                SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
                SwEnumCase *key = &keys->cases[sd->key_index[j]];
                name = key->raw;
                len = key->raw_len;
            }
            uint16_t child = json_lookup(p, obj, name, len, line);
            uint32_t invalid = p->decoding_error ? cf_new_label(line) : fail;
            value = json_read_object(p, child, field->type, invalid, line);
            if (p->decoding_error) {
                uint32_t valid = cf_new_label(line);
                sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, invalid);
                sw_write_slot(p->decoding_status, json_failure(p, child, field->type, name, len, line));
                sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
            }
        }
        for (int k = 0; k < value.n; k++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, value.w[k], (sd->field_off[j]+k)*8);
    }
    sw_node(OP_RET, 0, 0, sw_const(1), WIRE_NONE, WIRE_NONE, 0);
}

static void json_decode_enum(SwiftParser *p, SwEnum *en, uint16_t obj, uint16_t target,
                             uint32_t fail, int line) {
    json_require(json_is_kind(p, obj, en->string_raw ? "NSString" : "NSDictionary"), fail);
    if (!en->string_raw) {
        uint16_t count = sw_objc_send(p, NULL, "count", obj, NULL, 0);
        json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, count, sw_const(1), WIRE_NONE, 0), fail);
        for (int j = 0; j < en->payload_nvals; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, sw_const(0), (1+j)*8);
    }
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        uint32_t next = cf_new_label(line);
        if (en->string_raw) {
            uint16_t key = sw_nsstring_object(p, sw_string_value(p, ec->raw, ec->raw_len, line), line);
            uint16_t match = sw_objc_send(p, NULL, "isEqual:", obj, &key, 1);
            sw_objc_send(p, NULL, "release", key, NULL, 0);
            json_require(match, next);
        } else {
            uint16_t payload = json_lookup(p, obj, ec->name, strlen(ec->name), line);
            json_require(payload, next);
            json_require(json_is_kind(p, payload, "NSDictionary"), fail);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, sw_const(ec->value), 0);
            for (int j = 0; j < ec->nfields; j++) {
                char position[16];
                snprintf(position, sizeof(position), "_%d", j);
                const char *name = ec->field_names[j][0] ? ec->field_names[j] : position;
                uint16_t child = json_lookup(p, payload, name, strlen(name), line);
                SwVal value = json_read_object(p, child, ec->field_types[j], fail, line);
                for (int k = 0; k < value.n; k++)
                    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, value.w[k],
                            (1 + ec->field_off[j] + k)*8);
            }
        }
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, sw_const(ec->value), 0);
        sw_node(OP_RET, 0, 0, sw_const(1), WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    }
}

static void json_decode_any(SwiftParser *p, uint16_t obj, uint16_t target, uint32_t fail, int line) {
    int any = sw_type_intern(p, SW_T_ANY, 0, 0);
    int types[] = {SW_TYPE_STRING, SW_TYPE_BOOL, SW_TYPE_INT, SW_TYPE_DOUBLE,
                   sw_type_intern(p, SW_T_NSNULL, 0, 0), sw_array_type(p, any, line),
                   sw_dict_type(p, SW_TYPE_STRING, any, line)};
    for (unsigned i = 0; i < sizeof(types)/sizeof(types[0]); i++) {
        uint32_t next = cf_new_label(line);
        SwVal child = json_read_object(p, obj, types[i], next, line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, sw_const(types[i]), 0);
        for (int j = 0; j < 2; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE,
                    j < child.n ? child.w[j] : sw_const(0), (1+j)*8);
        sw_node(OP_RET, 0, 0, sw_const(1), WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
}

/* Box the recursive JSON subset of Any. All results belong to the
 * caller's autorelease pool, including partial containers on failure. */
static void json_emit_object(SwiftParser *p, int line) {
    IPCore *core = &g_cf.cores[p->json_object_core];
    cf_reset_core(core);
    strcpy(core->name, "__swift_json_object");
    core->is_static = core->is_defined = true;
    core->ret_type = (CType){.base = TY_I64};
    core->num_params = 3;
    core->param_offset = cf_reserve_param_types(3);
    for (int j = 0; j < 3; j++) {
        g_cf.param_types[core->param_offset+j] = (CType){.base = TY_I64};
        (void)sw_new_slot(core);
    }
    p->core = core;
    core->start_node = g_cf.node_count;
    uint32_t fail = cf_new_label(line);
    uint16_t tag = sw_read_slot(0), first = sw_read_slot(1), second = sw_read_slot(2);
    int any = sw_type_intern(p, SW_T_ANY, 0, 0);
    int types[] = {SW_TYPE_STRING, SW_TYPE_BOOL, SW_TYPE_INT, SW_TYPE_DOUBLE,
                   sw_type_intern(p, SW_T_NSNULL, 0, 0), sw_array_type(p, any, line),
                   sw_dict_type(p, SW_TYPE_STRING, any, line)};
    for (unsigned k = 0; k < sizeof(types)/sizeof(types[0]); k++) {
        uint32_t next = cf_new_label(line);
        int type = types[k];
        uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(type), WIRE_NONE, 0);
        json_require(match, next);
        uint16_t obj;
        if (type == SW_TYPE_STRING) {
            SwVal str = {.type = type, .n = 2, .w = {first, second}};
            obj = sw_nsstring_object(p, str, line);
            obj = sw_objc_send(p, NULL, "autorelease", obj, NULL, 0);
        } else if (p->types[type].kind == SW_T_NSNULL) {
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSNull");
            obj = sw_objc_send(p, "NSNull", "null", cls, NULL, 0);
        } else if (type == SW_TYPE_BOOL || type == SW_TYPE_INT || type == SW_TYPE_DOUBLE) {
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSNumber");
            const char *sel = type == SW_TYPE_INT ? "numberWithLong:" :
                              type == SW_TYPE_BOOL ? "numberWithBool:" : "numberWithDouble:";
            uint16_t number = type == SW_TYPE_DOUBLE ? sw_double_bits(p, first, 1) : first;
            obj = sw_objc_send(p, "NSNumber", sel, cls, &number, 1);
        } else {
            int dict = p->types[type].kind == SW_T_DICT;
            const char *name = dict ? "NSMutableDictionary" : "NSMutableArray";
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
            obj = sw_objc_send(p, name, dict ? "dictionary" : "array", cls, NULL, 0);
            unsigned index = sw_new_slot(core);
            sw_write_slot(index, sw_const(0));
            uint32_t loop = cf_new_label(line), done = cf_new_label(line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
            uint16_t i = sw_read_slot(index);
            json_require(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, second, WIRE_NONE, 0), done);
            uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(dict ? 5 : 3), WIRE_NONE, 0);
            uint16_t addr = sw_array_elem_addr(p, first, offset, line);
            uint16_t args[3];
            for (int j = 0; j < 3; j++)
                args[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, (j + 2*dict)*8);
            uint16_t item = sw_call_raw(p, p->json_object_core, args, 3, line);
            json_require(item, fail);
            if (dict) {
                SwVal key = {.type = SW_TYPE_STRING, .n = 2};
                for (int j = 0; j < 2; j++)
                    key.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, j*8);
                uint16_t pair[] = {item, sw_nsstring_object(p, key, line)};
                json_require(pair[1], fail);
                sw_objc_send(p, NULL, "setObject:forKey:", obj, pair, 2);
                sw_objc_send(p, NULL, "release", pair[1], NULL, 0);
            } else sw_objc_send(p, NULL, "addObject:", obj, &item, 1);
            sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        }
        sw_node(OP_RET, 0, 0, obj, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

int sw_json_options(SwiftParser *p, int writing, int encoder, int line) {
    int options = 0;
    int list = sw_accept_sym(p, "[");
    if (!list || !sw_accept_sym(p, "]")) {
        do {
            sw_expect_sym(p, ".");
            if (!encoder && !strcmp(p->lex.t.text, "fragmentsAllowed")) options |= 4;
            else if (writing && !strcmp(p->lex.t.text, "sortedKeys")) options |= 2;
            else if (writing && !strcmp(p->lex.t.text, "prettyPrinted")) options |= 1;
            else if (writing && !strcmp(p->lex.t.text, "withoutEscapingSlashes")) options |= 8;
            else sw_die(line, "unsupported JSONSerialization option");
            sw_next(&p->lex);
        } while (list && sw_accept_sym(p, ","));
        if (list) sw_expect_sym(p, "]");
    }
    return options;
}

/* Apply formatting once to the complete document, including nested
 * custom Encodable results. Keep unconfigured encoder instances unchanged. */
SwVal sw_json_format_result(SwiftParser *p, SwVal out, uint16_t options, int line) {
    unsigned slots[3];
    for (int i = 0; i < 3; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], out.w[i]);
    }
    uint32_t done = cf_new_label(line), cleanup = cf_new_label(line);
    json_require(options, done);
    json_require(out.w[0], done);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    SwVal input = {.type = p->types[out.type].inner, .n = 2, .w = {out.w[1], out.w[2]}};
    sw_write_slot(slots[0], sw_const(0));
    uint16_t obj = json_parse_options(p, input, 4, line);
    json_require(obj, cleanup);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSJSONSerialization");
    uint16_t flags = sw_node(OP_OR, FLAG_PURE, 0, options, sw_const(4), WIRE_NONE, 0);
    uint16_t args[] = {obj, flags, sw_const(0)};
    uint16_t data = sw_objc_send(p, "NSJSONSerialization", "dataWithJSONObject:options:error:", cls, args, 3);
    json_require(data, cleanup);
    uint16_t count = sw_objc_send(p, NULL, "length", data, NULL, 0);
    uint16_t bytes = sw_objc_send(p, NULL, "bytes", data, NULL, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, count, line);
    sw_unpack_bytes(p, dst, bytes, count, line);
    sw_write_slot(slots[0], sw_const(1));
    sw_write_slot(slots[1], dst);
    sw_write_slot(slots[2], count);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cleanup);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int i = 0; i < 3; i++) out.w[i] = sw_read_slot(slots[i]);
    return out;
}

static uint16_t sw_box_foundation_value(SwiftParser *p, SwVal input, int line) {
    if (!p->json_object_core) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many JSON functions");
        p->json_object_core = g_cf.core_count++;
    }
    input = sw_convert(p, input, sw_type_intern(p, SW_T_ANY, 0, 0), line);
    return sw_call_raw(p, p->json_object_core, input.w, 3, line);
}

static SwVal json_serialized_data(SwiftParser *p, SwVal input, int options, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "JSONSerialization requires native macOS");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    unsigned result = sw_new_slot(p->core);
    sw_write_slot(result, sw_const(0));
    uint32_t done = cf_new_label(line);
    uint16_t obj = sw_box_foundation_value(p, input, line);
    json_require(obj, done);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSJSONSerialization");
    if (!(options & 4))
        json_require(sw_objc_send(p, "NSJSONSerialization", "isValidJSONObject:", cls, &obj, 1), done);
    uint16_t args[] = {obj, sw_const(options), sw_const(0)};
    sw_write_slot(result, sw_objc_send(p, "NSJSONSerialization", "dataWithJSONObject:options:error:", cls, args, 3));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t data = sw_read_slot(result);
    uint16_t count = sw_objc_send(p, NULL, "length", data, NULL, 0);
    uint16_t bytes = sw_objc_send(p, NULL, "bytes", data, NULL, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, count, sw_const(1), count, 0), line);
    sw_unpack_bytes(p, dst, bytes, count, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int type = sw_type_intern(p, SW_T_DATA, 0, 0);
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, data, sw_const(0), WIRE_NONE, 0);
    SwVal out = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type), .n = 3, .w = {valid, dst, count}};
    return sw_effect_result(p, out, p->try_mode, line);
}

static SwVal sw_json_serialization(SwiftParser *p, int line) {
    sw_expect_sym(p, ".");
    int writing = !strcmp(p->lex.t.text, "data");
    sw_expect_word(p, writing ? "data" : "jsonObject");
    sw_expect_sym(p, "(");
    sw_expect_word(p, writing ? "withJSONObject" : "with");
    sw_expect_sym(p, ":");
    SwVal input = sw_expr(p, 1);
    if (!writing && (input.type < 0 || p->types[input.type].kind != SW_T_DATA)) sw_die(line, "expected JSON Data");
    int options = 0;
    if (sw_accept_sym(p, ",")) {
        sw_expect_word(p, "options");
        sw_expect_sym(p, ":");
        options = sw_json_options(p, writing, 0, line);
    }
    sw_expect_sym(p, ")");
    if (writing) return json_serialized_data(p, input, options, line);
    return json_checked_read(p, json_parse_options(p, input, options, line),
                             sw_type_intern(p, SW_T_ANY, 0, 0), line);
}

/* A helper per requested type bounds code growth and allows recursion
 * through arrays. The caller only reads the destination after success. */
void sw_emit_json_decoders(SwiftParser *p) {
    IPCore *saved = p->core;
    if (p->json_object_core) json_emit_object(p, p->lex.t.line);
    unsigned char emitted[SW_MAX_TYPES] = {0};
    for (;;) {
        int type = 0;
        while (type < p->type_count && (!p->decode_core[type] || emitted[type])) type++;
        if (type == p->type_count) break;
        emitted[type] = 1;
        SwType t = p->types[type];
        SwStruct *sd = t.kind == SW_T_STRUCT ? &p->structs[t.ref] : NULL;
        SwEnum *en = t.kind == SW_T_ENUM ? &p->enums[t.ref] : NULL;
        int line = sd ? sd->decl_line : en ? en->decl_line : 0;
        IPCore *core = &g_cf.cores[p->decode_core[type]];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), "__swift_decode_%d", type);
        core->is_static = core->is_defined = true;
        core->ret_type = (CType){.base = TY_I64};
        core->num_params = 2 + p->json_custom_dates + p->json_user_info;
        core->param_offset = cf_reserve_param_types(core->num_params);
        for (unsigned j = 0; j < core->num_params; j++) {
            g_cf.param_types[core->param_offset+j] = (CType){.base = TY_I64};
            (void)sw_new_slot(core);
        }
        p->core = core;
        core->start_node = g_cf.node_count;
        uint32_t fail = cf_new_label(line);
        p->decoding_status = sw_new_slot(core);
        sw_write_slot(p->decoding_status, sw_const(0));
        uint16_t obj = sw_read_slot(0), target = sw_read_slot(1);
        int managed = sw_managed_type(p, type);
        int width = sw_type_nvals(p, type);
        if (managed)
            for (int j = 0; j < width; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), target, WIRE_NONE, sw_const(0), j*8);
        if (p->json_custom_dates) p->json_date_reader = 1 + sw_read_slot(2);
        if (p->json_user_info) p->json_config = 1 + sw_read_slot(2 + p->json_custom_dates);
        if (sd) json_decode_struct(p, sd, obj, target, fail, line);
        else if (en) json_decode_enum(p, en, obj, target, fail, line);
        else json_decode_any(p, obj, target, fail, line);
        p->json_date_reader = p->json_config = 0;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
        if (managed) {
            SwVal partial = {.type = type, .n = width};
            for (int j = 0; j < width; j++)
                partial.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), target, WIRE_NONE, WIRE_NONE, j*8);
            sw_release_value(p, partial, line);
        }
        sw_node(OP_RET, 0, 0, sw_read_slot(p->decoding_status), WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    if (p->decoding_error_core) json_emit_failure(p, 1);
    p->core = saved;
}
