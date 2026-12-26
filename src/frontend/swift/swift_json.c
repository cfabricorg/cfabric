#include "swift_internal.h"

/* Data uses one word per byte like the frontend's strings, but has its own
 * arena allocation. Reserve the largest representation before writing. */
static int json_capacity(SwiftParser *p, int type, uint16_t *words, uint16_t *chars, int line) {
    SwType t = p->types[type];
    switch (t.kind) {
    case SW_T_OPTIONAL: {
        int inner = json_capacity(p, t.inner, words + 1, chars, line);
        return inner < 4 ? 4 : inner;
    }
    case SW_T_STRING:
        *chars = sw_node(OP_ADD, FLAG_PURE, 0, *chars, words[1], WIRE_NONE, 0);
        return 2;
    case SW_T_ENUM: {
        SwEnum *en = &p->enums[t.ref];
        if (!en->codable) sw_die(line, "JSONEncoder requires a Codable string enum");
        int longest = 0;
        for (int i = 0; i < en->ncases; i++)
            if (en->cases[i].raw_len > longest) longest = en->cases[i].raw_len;
        return 2 + longest * 6;
    }
    case SW_T_INT: return 20;
    case SW_T_UUID: return 38;
    case SW_T_BOOL: return 5;
    case SW_T_STRUCT: {
        SwStruct *sd = &p->structs[t.ref];
        if (!sd->codable) sw_die(line, "JSONEncoder requires a Codable struct");
        int size = 2, emitted = 0;
        for (int i = 0; i < sd->nfields; i++) {
            if (sd->coding_keys && sd->key_index[i] < 0) continue;
            size += (emitted++ != 0) + 3;
            if (sd->coding_keys) {
                SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
                SwEnumCase *key = &keys->cases[sd->key_index[i]];
                for (int j = 0; j < key->raw_len; j++) {
                    unsigned char c = key->raw[j];
                    size += (c < 32 || c == '"' || c == 92) ? 6 : 1;
                }
            } else size += (int)strlen(sd->fields[i].name);
            size += json_capacity(p, sd->fields[i].type, words + sd->field_off[i], chars, line);
            if (size > SW_ARENA_WORDS) sw_die(line, "JSON object exceeds the Swift arena");
        }
        return size;
    }
    default: sw_die(line, "unsupported JSONEncoder field type");
    }
    return 0;
}

static void json_text(SwiftParser *p, SwVal *data, const char *text, int line) {
    uint16_t dst = sw_array_elem_addr(p, data->w[0], data->w[1], line);
    int i = 0;
    for (; text[i]; i++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE,
                sw_const((unsigned char)text[i]), i * 8);
    data->w[1] = sw_node(OP_ADD, FLAG_PURE, 0, data->w[1], sw_const(i), WIRE_NONE, 0);
}

static void json_string(SwiftParser *p, SwVal *data, SwVal v, int line) {
    json_text(p, data, "\"", line);
    SwVal hex = sw_string_value(p, "0123456789abcdef", 16, line);
    unsigned index = sw_new_slot(p->core), pos = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    sw_write_slot(pos, data->w[1]);
    uint32_t loop = cf_new_label(line), plain = cf_new_label(line);
    uint32_t next = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, v.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = sw_array_elem_addr(p, v.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, 0);
    uint16_t escape = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ch, sw_const(32), WIRE_NONE, 0);
    for (int j = 0; j < 2; j++) {
        uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch,
                                 sw_const(j ? '\\' : '"'), WIRE_NONE, 0);
        escape = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, escape, match, WIRE_NONE, 0);
    }
    uint16_t at = sw_read_slot(pos);
    uint16_t dst = sw_array_elem_addr(p, data->w[0], at, line);
    sw_node(OP_BRZ, 0, 0, escape, WIRE_NONE, WIRE_NONE, plain);
    data->w[1] = at;
    json_text(p, data, "\\u00", line);
    for (int j = 0; j < 2; j++) {
        uint16_t nibble = sw_node(j ? OP_AND : OP_UDIV, FLAG_PURE, 0,
                                  ch, sw_const(j ? 15 : 16), WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, hex.w[0], nibble, line);
        uint16_t digit = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, digit, (4 + j) * 8);
    }
    sw_write_slot(pos, sw_node(OP_ADD, FLAG_PURE, 0, at, sw_const(6), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, plain);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, ch, 0);
    sw_write_slot(pos, sw_node(OP_ADD, FLAG_PURE, 0, at, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    data->w[1] = sw_read_slot(pos);
    json_text(p, data, "\"", line);
}

static void json_write(SwiftParser *p, SwVal *data, SwVal v, int line) {
    SwType t = p->types[v.type];
    if (t.kind == SW_T_OPTIONAL) {
        unsigned pos = sw_new_slot(p->core);
        uint32_t none = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, none);
        SwVal payload = {.type = t.inner, .n = v.n - 1};
        for (int j = 0; j < payload.n; j++) payload.w[j] = v.w[j + 1];
        uint16_t start = data->w[1];
        json_write(p, data, payload, line);
        sw_write_slot(pos, data->w[1]);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, none);
        data->w[1] = start;
        json_text(p, data, "null", line);
        sw_write_slot(pos, data->w[1]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        data->w[1] = sw_read_slot(pos);
        return;
    }
    if (t.kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t.ref];
        json_text(p, data, "{", line);
        uint16_t start = data->w[1];
        int emitted = 0, definite = 0;
        for (int i = 0; i < sd->nfields; i++) {
            if (sd->coding_keys && sd->key_index[i] < 0) continue;
            int ft = sd->fields[i].type, offset = sd->field_off[i];
            int omit_nil = sw_is_optional(p, ft) && !sd->encode_nil[i];
            unsigned pos = 0;
            uint32_t skip = 0;
            if (omit_nil) {
                pos = sw_new_slot(p->core);
                skip = cf_new_label(line);
                sw_write_slot(pos, data->w[1]);
                sw_node(OP_BRZ, 0, 0, v.w[offset], WIRE_NONE, WIRE_NONE, skip);
                ft = p->types[ft].inner;
                offset++;
            }
            if (definite) json_text(p, data, ",", line);
            else if (emitted) {
                /* Until a required field is written the object may still be empty. */
                uint16_t empty = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                         data->w[1], start, WIRE_NONE, 0);
                json_text(p, data, ",", line);
                data->w[1] = sw_node(OP_MUX, FLAG_PURE, 0, start, data->w[1], empty, 0);
            }
            emitted++;
            if (!omit_nil) definite = 1;
            if (sd->coding_keys) {
                SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
                SwEnumCase *key = &keys->cases[sd->key_index[i]];
                json_string(p, data, sw_string_value(p, key->raw, key->raw_len, line), line);
                json_text(p, data, ":", line);
            } else {
                char key[64];
                snprintf(key, sizeof(key), "\"%s\":", sd->fields[i].name);
                json_text(p, data, key, line);
            }
            SwVal field = {.type = ft, .n = sw_type_nvals(p, ft)};
            for (int j = 0; j < field.n; j++) field.w[j] = v.w[offset + j];
            json_write(p, data, field, line);
            if (omit_nil) {
                sw_write_slot(pos, data->w[1]);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
                data->w[1] = sw_read_slot(pos);
            }
        }
        json_text(p, data, "}", line);
        return;
    }
    if (t.kind == SW_T_ENUM) {
        json_string(p, data, sw_enum_raw_string(p, v, line), line);
        return;
    }
    if (t.kind == SW_T_STRING) {
        json_string(p, data, v, line);
        return;
    }
    SwVal text;
    if (t.kind == SW_T_UUID) {
        json_text(p, data, "\"", line);
        text = sw_uuid_string(p, v, line);
    } else if (t.kind == SW_T_BOOL) {
        SwVal yes = sw_string_value(p, "true", 4, line);
        SwVal no = sw_string_value(p, "false", 5, line);
        text = yes;
        for (int i = 0; i < 2; i++)
            text.w[i] = sw_node(OP_MUX, FLAG_PURE, 0, yes.w[i], no.w[i], v.w[0], 0);
    } else {
        text = sw_int_to_string(p, v.w[0], line);
    }
    uint16_t dst = sw_array_elem_addr(p, data->w[0], data->w[1], line);
    sw_array_copy_dynamic(p, dst, text.w[0], text.w[1], line);
    data->w[1] = sw_node(OP_ADD, FLAG_PURE, 0, data->w[1], text.w[1], WIRE_NONE, 0);
    if (t.kind == SW_T_UUID) json_text(p, data, "\"", line);
}

SwVal sw_json_encode(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, ".");
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "encode"))
        sw_die(line, "expected JSONEncoder().encode");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwVal value = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (value.type < 0) sw_die(line, "expected an encodable value");
    uint16_t chars = sw_const(0);
    int fixed = json_capacity(p, value.type, value.w, &chars, line);
    /* A single ASCII control character may need six bytes. The number of
     * strings is bounded by the flattened struct width. */
    uint16_t escaped = sw_node(OP_MUL, FLAG_PURE, 0, chars, sw_const(6), WIRE_NONE, 0);
    uint16_t capacity = sw_node(OP_ADD, FLAG_PURE, 0, escaped, sw_const(fixed), WIRE_NONE, 0);
    int type = sw_type_intern(p, SW_T_DATA, 0, 0);
    SwVal data = {.type = type, .n = 2};
    sw_ensure_arena(p);
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, capacity, WIRE_NONE, WIRE_NONE, 0);
    uint16_t args[] = {sw_glob_addr(p->arena_off), bytes, sw_const(SW_ARENA_WORDS * 8)};
    data.w[0] = sw_cap_call_checked(p, CF_RT_CAP_POOL8_ALLOC, args, 3, line);
    data.w[1] = sw_const(0);
    json_write(p, &data, value, line);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = 3, .w = {sw_const(1), data.w[0], data.w[1]}};
    return sw_effect_result(p, out, p->try_mode, line);
}
