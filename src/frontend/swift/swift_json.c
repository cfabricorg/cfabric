#include "swift_internal.h"

/* Data uses one word per byte like the frontend's strings, but has its own
 * arena allocation. Reserve the largest representation before writing. */
static int json_capacity(SwiftParser *p, int type, int line) {
    SwType t = p->types[type];
    switch (t.kind) {
    case SW_T_INT: return 20;
    case SW_T_UUID: return 38;
    case SW_T_BOOL: return 5;
    case SW_T_STRUCT: {
        SwStruct *sd = &p->structs[t.ref];
        if (!sd->codable) sw_die(line, "JSONEncoder requires a Codable struct");
        int size = 2;
        for (int i = 0; i < sd->nfields; i++) {
            size += (i != 0) + 3 + (int)strlen(sd->fields[i].name);
            size += json_capacity(p, sd->fields[i].type, line);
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

static void json_write(SwiftParser *p, SwVal *data, SwVal v, int line) {
    SwType t = p->types[v.type];
    if (t.kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t.ref];
        json_text(p, data, "{", line);
        for (int i = 0; i < sd->nfields; i++) {
            char key[64];
            snprintf(key, sizeof(key), "%s\"%s\":", i ? "," : "", sd->fields[i].name);
            json_text(p, data, key, line);
            int ft = sd->fields[i].type;
            SwVal field = {.type = ft, .n = sw_type_nvals(p, ft)};
            for (int j = 0; j < field.n; j++) field.w[j] = v.w[sd->field_off[i] + j];
            json_write(p, data, field, line);
        }
        json_text(p, data, "}", line);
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
    int capacity = json_capacity(p, value.type, line);
    int type = sw_type_intern(p, SW_T_DATA, 0, 0);
    SwVal data = {.type = type, .n = 2};
    data.w[0] = sw_alloc_words(p, capacity, "encoded JSON", line);
    data.w[1] = sw_const(0);
    json_write(p, &data, value, line);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = 3, .w = {sw_const(1), data.w[0], data.w[1]}};
    return sw_effect_result(p, out, p->try_mode, line);
}
