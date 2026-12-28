#include "swift_internal.h"

/* Collection lengths are dynamic. Stage one synchronous encoding per
 * writer, then copy its exact byte count into immutable Data. */
static uint16_t json_buffer(SwiftParser *p) {
    int actor = !!p->in_actor_method;
    if (!p->json_ready[actor]) {
        const char *name = actor ? "__cf_swift_actor_json" : "__cf_swift_json";
        p->json_off[actor] = sw_global_alloc(p, name, SW_FIELD_ARENA_WORDS * 8, 8,
                                             (CType){.base = TY_I64});
        p->json_ready[actor] = 1;
    }
    return sw_glob_addr(p->json_off[actor]);
}

static void json_room(uint16_t pos, uint16_t count, int line) {
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, pos, count, WIRE_NONE, 0);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, end,
                            sw_const(SW_FIELD_ARENA_WORDS), WIRE_NONE, 0);
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

static void json_text(SwiftParser *p, SwVal *data, const char *text, int line) {
    json_room(data->w[1], sw_const(strlen(text)), line);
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
    json_room(at, sw_node(OP_MUX, FLAG_PURE, 0, sw_const(6), sw_const(1), escape, 0), line);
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

/* The default strategy writes reference seconds as a JSON number.
 * 17 significant digits round-trip a finite binary64 value. */
static void json_double(SwiftParser *p, SwVal *data, SwVal v, unsigned success, int line) {
    if (g_cf.cli_flags & CLI_VERILOG) sw_die(line, "encoding Float, Double or Date requires native macOS");
    uint16_t buf = sw_stack_buffer(p, 32);
    CType params[] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_U64},
                      {.base = TY_I8, .ptr_depth = 1}};
    int id = sw_extern_id(p, "snprintf", (CType){.base = TY_I32}, 3, params);
    g_cf.externs[id].is_variadic = 1;
    uint16_t fmt = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                           v.type == SW_TYPE_FLOAT ? cf_store_literal("%.9g", sizeof("%.9g")) :
                           cf_store_literal("%.17g", sizeof("%.17g")));
    uint16_t args[] = {buf, sw_const(32), fmt, sw_double_bits(p, v.w[0], 1)};
    for (int i = 0; i < 4; i++) {
        uint16_t arg = sw_node(OP_ARG, i == 3 ? FLAG_FLOAT : 0, i, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[arg].next = i == 3 ? 0 : UINT16_MAX;
    }
    uint16_t len = sw_node(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[len].next = 1;
    p->core->has_calls = true;

    uint16_t mask = sw_const(0x7ff0000000000000LL);
    uint16_t exp = sw_node(OP_AND, FLAG_PURE, 0, v.w[0], mask, WIRE_NONE, 0);
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, exp, mask, WIRE_NONE, 0);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, len, sw_const(32), WIRE_NONE, 0);
    uint16_t positive = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, len, sw_const(0), WIRE_NONE, 0);
    valid = sw_node(OP_AND, FLAG_PURE, 0, valid, fits, WIRE_NONE, 0);
    valid = sw_node(OP_AND, FLAG_PURE, 0, valid, positive, WIRE_NONE, 0);
    sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), valid, WIRE_NONE, 0));
    len = sw_node(OP_MUX, FLAG_PURE, 0, len, sw_const(0), valid, 0);

    uint16_t dst = sw_array_elem_addr(p, data->w[0], data->w[1], line);
    json_room(data->w[1], len, line);
    sw_unpack_bytes(p, dst, buf, len, line);
    data->w[1] = sw_node(OP_ADD, FLAG_PURE, 0, data->w[1], len, WIRE_NONE, 0);
}

SwVal sw_decoder_info(SwiftParser *p, SwVal decoder, int line) {
    int key = sw_type_intern(p, SW_T_USER_INFO_KEY, 0, 0);
    int type = sw_dict_type(p, key, sw_type_intern(p, SW_T_ANY, 0, 0), line);
    uint16_t base = decoder.w[decoder.n - 1];
    SwVal info = {.type = type, .n = 2, .lv_base = base, .lv_byte_off = 8, .lv_mem = 1};
    unsigned slots[] = {sw_new_slot(p->core), sw_new_slot(p->core)};
    uint32_t done = cf_new_label(line);
    for (int j = 0; j < 2; j++) sw_write_slot(slots[j], sw_const(0));
    sw_node(OP_BRZ, 0, 0, base, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < 2; j++)
        sw_write_slot(slots[j], sw_node(OP_MEM_LD, 0, MEM_I64, base, WIRE_NONE, WIRE_NONE, 8 + 8*j));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < 2; j++) info.w[j] = sw_read_slot(slots[j]);
    if (p->types[decoder.type].kind == SW_T_DECODER) info.lv_mem = 0;
    return info;
}

SwVal sw_new_json_encoder(SwiftParser *p, int line) {
    int type = sw_type_intern(p, SW_T_JSON_ENCODER, 0, 0);
    if (!p->json_date_strategy && !p->json_formatting) return (SwVal){.type = type, .n = 1, .w = {sw_const(0)}};
    uint16_t config = sw_field_arena_alloc_words(p, sw_const(p->json_formatting ? 2 : 1), line);
    if (p->json_formatting) sw_node(OP_MEM_ST, 0, MEM_I64, config, WIRE_NONE, sw_const(0), 8);
    sw_node(OP_MEM_ST, 0, MEM_I64, config, WIRE_NONE, sw_const(0), 0);
    return (SwVal){.type = type, .n = 1, .w = {config}};
}

void sw_json_date_strategy(SwiftParser *p, SwVal encoder, int line) {
    sw_expect_sym(p, ".");
    if (strcmp(p->lex.t.text, "custom")) sw_die(line, "expected custom date strategy");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwToken first = p->lex.t;
    if (first.kind != SW_ID) sw_die(line, "expected date strategy function");
    sw_next(&p->lex);
    char name[SW_FUNCTION_NAME_SIZE];
    snprintf(name, sizeof(name), "%s", first.text);
    if (sw_accept_sym(p, ".")) {
        sw_static_name(name, sizeof(name), first.text, &p->lex.t);
        sw_next(&p->lex);
    }
    sw_expect_sym(p, ")");
    SwFunc *f = sw_func(p, name);
    if (p->types[encoder.type].kind == SW_T_JSON_DECODER) {
        int date = sw_type_intern(p, SW_T_DATE, 0, 0);
        if (!f || f->nparams != 1 || f->inout_mask || f->main_actor || f->isolated_param ||
            p->types[f->ptypes[0]].kind != SW_T_DECODER ||
            f->ret_type != sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, date))
            sw_die(line, "expected (Decoder) throws -> Date");
    } else if (!f || f->nparams != 2 || f->inout_mask || f->main_actor || f->isolated_param ||
        p->types[f->ptypes[0]].kind != SW_T_DATE || p->types[f->ptypes[1]].kind != SW_T_ENCODER ||
        f->ret_type != sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, sw_type_intern(p, SW_T_UNIT, 0, 0)))
        sw_die(line, "expected (Date, Encoder) throws -> Void");
    uint16_t target = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, f->core);
    sw_node(OP_MEM_ST, 0, MEM_I64, encoder.w[0], WIRE_NONE, target, 0);
}

SwVal sw_base64_string(SwiftParser *p, SwVal bytes, int line) {
    SwVal alphabet = sw_string_value(p, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", 64, line);
    uint16_t groups = sw_node(OP_UDIV, FLAG_PURE, 0,
        sw_node(OP_ADD, FLAG_PURE, 0, bytes.w[1], sw_const(2), WIRE_NONE, 0), sw_const(3), WIRE_NONE, 0);
    uint16_t count = sw_node(OP_MUL, FLAG_PURE, 0, groups, sw_const(4), WIRE_NONE, 0);
    uint16_t out = sw_field_arena_alloc_words(p, count, line);
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, groups, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t start = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(3), WIRE_NONE, 0);
    uint16_t remaining = sw_node(OP_SUB, FLAG_PURE, 0, bytes.w[1], start, WIRE_NONE, 0);
    uint16_t word = sw_const(0), present[3];
    for (int j = 0; j < 3; j++) {
        present[j] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, remaining, sw_const(j), WIRE_NONE, 0);
        /* Clamp absent tail bytes before loading, then zero their bits. */
        uint16_t at = sw_node(OP_ADD, FLAG_PURE, 0, start, sw_const(j), WIRE_NONE, 0);
        at = sw_node(OP_MUX, FLAG_PURE, 0, at, start, present[j], 0);
        uint16_t addr = sw_array_elem_addr(p, bytes.w[0], at, line);
        uint16_t byte = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        byte = sw_node(OP_MUX, FLAG_PURE, 0, byte, sw_const(0), present[j], 0);
        word = sw_node(OP_SHL, FLAG_PURE, 0, word, sw_const(8), WIRE_NONE, 0);
        word = sw_node(OP_OR, FLAG_PURE, 0, word, byte, WIRE_NONE, 0);
    }
    uint16_t dst = sw_array_elem_addr(p, out, sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(4), WIRE_NONE, 0), line);
    for (int j = 0; j < 4; j++) {
        uint16_t digit = sw_node(OP_UDIV, FLAG_PURE, 0, word, sw_const(1 << (18 - 6*j)), WIRE_NONE, 0);
        digit = sw_node(OP_AND, FLAG_PURE, 0, digit, sw_const(63), WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, alphabet.w[0], digit, line);
        uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        if (j >= 2) ch = sw_node(OP_MUX, FLAG_PURE, 0, ch, sw_const('='), present[j-1], 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, ch, j * 8);
    }
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {out, count}};
}

/* Evaluate receiver?.method() ?? fallback lazily. A thrown error fails
 * the enclosing encode, whereas a missing receiver uses the stored field. */
static void json_method_field(SwiftParser *p, SwStruct *sd, int i, SwVal value,
                              SwVal *field, unsigned success, int line) {
    SwFunc *m = sd->encode_method[i];
    SwVal opt = sw_struct_field(p, value, sd->encode_receiver[i]);
    unsigned slots[SW_MAX_WIRES];
    for (int j = 0; j < field->n; j++) {
        slots[j] = sw_new_slot(p->core);
        sw_write_slot(slots[j], field->w[j]);
    }
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, opt.w[0], WIRE_NONE, WIRE_NONE, done);
    SwVal self = {.type = p->types[opt.type].inner, .n = opt.n - 1};
    for (int j = 0; j < self.n; j++) self.w[j] = opt.w[j + 1];
    uint16_t args[MAX_CALL_ARGS];
    unsigned n = sw_value_args(p, &self, args, line);
    SwVal result = sw_call_flat(p, m->core, args, n, m->ret_type, NULL, 0, line);
    int tagged = p->types[m->ret_type].kind == SW_T_EFFECT_RESULT;
    if (tagged) {
        sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), sw_effect_success(result.w[0]), WIRE_NONE, 0));
        sw_node(OP_BRZ, 0, 0, sw_effect_success(result.w[0]), WIRE_NONE, WIRE_NONE, done);
    }
    for (int j = 0; j < field->n; j++) sw_write_slot(slots[j], result.w[j + tagged]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < field->n; j++) field->w[j] = sw_read_slot(slots[j]);
}

static void json_call_encoder(SwiftParser *p, SwVal *data, SwVal v, unsigned success, uint16_t strategy, int line) {
    int header = p->json_date_strategy ? 3 : 2;
    if (!p->json_core[v.type]) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many encoding functions");
        p->json_core[v.type] = g_cf.core_count++;
    }
    uint16_t args[MAX_CALL_ARGS] = {data->w[0], data->w[1]};
    if (p->json_date_strategy) args[2] = strategy == WIRE_NONE ? sw_const(0) : strategy;
    unsigned count = sw_pack_value(p, &v, args + header, v.n + header > MAX_CALL_ARGS, line);
    uint16_t end = sw_call_flat(p, p->json_core[v.type], args, count + header, SW_TYPE_INT, NULL, 0, line).w[0];
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, end, sw_const(0), WIRE_NONE, 0);
    sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), valid, WIRE_NONE, 0));
    data->w[1] = sw_node(OP_MUX, FLAG_PURE, 0, end, data->w[1], valid, 0);
}

static void json_write(SwiftParser *p, SwVal *data, SwVal v, unsigned success, uint16_t strategy, int line) {
    SwType t = p->types[v.type];
    if (t.kind == SW_T_URL) {
        json_string(p, data, sw_url_member(p, v, "absoluteString", line), line);
        return;
    }
    if (t.kind == SW_T_DATA) {
        json_string(p, data, sw_base64_string(p, v, line), line);
        return;
    }
    if (t.kind == SW_T_DATE && strategy != WIRE_NONE) {
        uint32_t standard = cf_new_label(line), done = cf_new_label(line);
        unsigned pos = sw_new_slot(p->core);
        sw_node(OP_BRZ, 0, 0, strategy, WIRE_NONE, WIRE_NONE, standard);
        /* The callback writes into this writer at the current byte offset. */
        uint16_t context = sw_field_arena_alloc_words(p, sw_const(3), line);
        sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, data->w[0], 0);
        sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, data->w[1], 8);
        sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, sw_const(0), 16);
        uint16_t args[] = {v.w[0], context};
        int ret = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, sw_type_intern(p, SW_T_UNIT, 0, 0));
        SwVal status = sw_call_target(p, 0, strategy, args, 2, ret, NULL, 0, line);
        uint16_t end = sw_node(OP_MEM_LD, 0, MEM_I64, context, WIRE_NONE, WIRE_NONE, 8);
        sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, sw_const(0), 0);
        uint16_t wrote = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, end, data->w[1], WIRE_NONE, 0);
        uint16_t valid = sw_node(OP_AND, FLAG_PURE, 0, status.w[0], wrote, WIRE_NONE, 0);
        sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), valid, WIRE_NONE, 0));
        sw_write_slot(pos, end);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, standard);
        json_double(p, data, v, success, line);
        sw_write_slot(pos, data->w[1]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        data->w[1] = sw_read_slot(pos);
        return;
    }
    if (t.kind == SW_T_DATE || t.kind == SW_T_DOUBLE || t.kind == SW_T_FLOAT) {
        json_double(p, data, v, success, line);
        return;
    }
    if (t.kind == SW_T_ARRAY || t.kind == SW_T_VALUE_ARRAY || t.kind == SW_T_SET || t.kind == SW_T_DICT) {
        int dict = t.kind == SW_T_DICT;
        if (dict && t.ref != SW_TYPE_STRING)
            sw_die(line, "JSONEncoder requires String dictionary keys");
        int elem = t.kind == SW_T_ARRAY ? SW_TYPE_INT : t.inner;
        SwVal item = {.type = elem, .n = sw_type_nvals(p, elem)};
        int keys = dict ? 2 : 0;
        json_text(p, data, dict ? "{" : "[", line);
        unsigned index = sw_new_slot(p->core), pos = sw_new_slot(p->core);
        sw_write_slot(index, sw_const(0));
        sw_write_slot(pos, data->w[1]);
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t i = sw_read_slot(index);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, v.w[1], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t start = sw_read_slot(pos);
        data->w[1] = start;
        json_text(p, data, ",", line);
        data->w[1] = sw_node(OP_MUX, FLAG_PURE, 0, data->w[1], start, i, 0);
        uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(keys + item.n), WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, v.w[0], offset, line);
        if (dict) {
            SwVal key = {.type = SW_TYPE_STRING, .n = 2};
            for (int j = 0; j < keys; j++)
                key.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, j * 8);
            json_string(p, data, key, line);
            json_text(p, data, ":", line);
        }
        for (int j = 0; j < item.n; j++)
            item.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, (keys + j) * 8);
        json_write(p, data, item, success, strategy, line);
        sw_write_slot(pos, data->w[1]);
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        data->w[1] = sw_read_slot(pos);
        json_text(p, data, dict ? "}" : "]", line);
        return;
    }
    if (t.kind == SW_T_OPTIONAL) {
        unsigned pos = sw_new_slot(p->core);
        uint32_t none = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, none);
        SwVal payload = {.type = t.inner, .n = v.n - 1};
        for (int j = 0; j < payload.n; j++) payload.w[j] = v.w[j + 1];
        uint16_t start = data->w[1];
        json_write(p, data, payload, success, strategy, line);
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
        if (!p->structs[t.ref].codable) sw_die(line, "JSONEncoder requires a Codable struct");
        json_call_encoder(p, data, v, success, strategy, line);
        return;
    }
    if (t.kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[t.ref];
        if (!en->codable) sw_die(line, "JSONEncoder requires a Codable string enum");
        if (en->encoder) {
            uint16_t context = sw_field_arena_alloc_words(p, sw_const(3), line);
            sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, data->w[0], 0);
            sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, data->w[1], 8);
            sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, strategy == WIRE_NONE ? sw_const(0) : strategy, 16);
            uint16_t args[MAX_CALL_ARGS];
            unsigned count = sw_value_args(p, &v, args, line);
            if (count >= MAX_CALL_ARGS) sw_die(line, "too many encoding arguments");
            args[count++] = context;
            SwFunc *m = en->encoder;
            SwVal result = sw_call_flat(p, m->core, args, count, m->ret_type, NULL, 0, line);
            uint16_t end = sw_node(OP_MEM_LD, 0, MEM_I64, context, WIRE_NONE, WIRE_NONE, 8);
            sw_node(OP_MEM_ST, 0, MEM_I64, context, WIRE_NONE, sw_const(0), 0);
            uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, end, data->w[1], WIRE_NONE, 0);
            if (p->types[m->ret_type].kind == SW_T_EFFECT_RESULT)
                valid = sw_node(OP_AND, FLAG_PURE, 0, sw_effect_success(result.w[0]), valid, WIRE_NONE, 0);
            sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), valid, WIRE_NONE, 0));
            data->w[1] = end;
            return;
        }
        if (!en->string_raw) {
            json_call_encoder(p, data, v, success, strategy, line);
            return;
        }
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
        int is_unsigned = t.kind == SW_T_UINT8 || t.kind == SW_T_UINT16 || t.kind == SW_T_UINT32 || t.kind == SW_T_UINT64;
        if (!is_unsigned && t.kind != SW_T_INT && t.kind != SW_T_INT32 && t.kind != SW_T_INT64) {
            char name[96];
            sw_type_display(p, v.type, name, sizeof(name));
            sw_die(line, "unsupported JSONEncoder field type '%s'", name);
        }
        text = sw_int_to_string(p, v.w[0], is_unsigned, line);
    }
    uint16_t dst = sw_array_elem_addr(p, data->w[0], data->w[1], line);
    json_room(data->w[1], text.w[1], line);
    sw_array_copy_dynamic(p, dst, text.w[0], text.w[1], line);
    data->w[1] = sw_node(OP_ADD, FLAG_PURE, 0, data->w[1], text.w[1], WIRE_NONE, 0);
    if (t.kind == SW_T_UUID) json_text(p, data, "\"", line);
}

SwVal sw_single_encode(SwiftParser *p, SwVal container, const char *name, int line) {
    int nil = !strcmp(name, "encodeNil");
    if (!nil && strcmp(name, "encode")) sw_die(line, "expected single value encode");
    sw_expect_sym(p, "(");
    SwVal value = nil ? (SwVal){0} : sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (value.type < 0) sw_die(line, "expected a typed value");
    uint16_t base = sw_node(OP_MEM_LD, 0, MEM_I64, container.w[0], WIRE_NONE, WIRE_NONE, 0);
    /* A container may write once and only during the callback. */
    uint32_t live = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, base, WIRE_NONE, WIRE_NONE, live);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, live);
    sw_node(OP_MEM_ST, 0, MEM_I64, container.w[0], WIRE_NONE, sw_const(0), 0);
    uint16_t pos = sw_node(OP_MEM_LD, 0, MEM_I64, container.w[0], WIRE_NONE, WIRE_NONE, 8);
    SwVal data = {.n = 2, .w = {base, pos}};
    unsigned success = sw_new_slot(p->core);
    sw_write_slot(success, sw_const(1));
    if (nil) json_text(p, &data, "null", line);
    else {
        uint16_t strategy = sw_node(OP_MEM_LD, 0, MEM_I64, container.w[0], WIRE_NONE, WIRE_NONE, 16);
        json_write(p, &data, value, success, strategy, line);
    }
    sw_node(OP_MEM_ST, 0, MEM_I64, container.w[0], WIRE_NONE, data.w[1], 8);
    int ret = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, sw_type_intern(p, SW_T_UNIT, 0, 0));
    SwVal status = {.type = ret, .n = 2, .w = {sw_read_slot(success), sw_const(0)}};
    return sw_effect_result(p, status, p->try_mode, line);
}

SwVal sw_json_encode(SwiftParser *p, SwVal encoder, int line) {
    sw_expect_sym(p, "(");
    SwVal value = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (value.type < 0) sw_die(line, "expected an encodable value");
    int type = sw_type_intern(p, SW_T_DATA, 0, 0);
    SwVal data = {.type = type, .n = 2};
    data.w[0] = json_buffer(p);
    data.w[1] = sw_const(0);
    unsigned success = sw_new_slot(p->core);
    sw_write_slot(success, sw_const(1));
    uint16_t strategy = p->json_date_strategy ?
        sw_node(OP_MEM_LD, 0, MEM_I64, encoder.w[0], WIRE_NONE, WIRE_NONE, 0) : WIRE_NONE;
    json_write(p, &data, value, success, strategy, line);
    uint16_t size = sw_node(OP_MUX, FLAG_PURE, 0, data.w[1], sw_const(1), data.w[1], 0);
    uint16_t bytes = sw_field_arena_alloc_words(p, size, line);
    sw_array_copy_dynamic(p, bytes, data.w[0], data.w[1], line);
    data.w[0] = bytes;
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = 3, .w = {sw_read_slot(success), data.w[0], data.w[1]}};
    if (p->json_formatting) {
        uint16_t options = sw_node(OP_MEM_LD, 0, MEM_I64, encoder.w[0], WIRE_NONE, WIRE_NONE, 8);
        out = sw_json_format_result(p, out, options, line);
    }
    return sw_effect_result(p, out, p->try_mode, line);
}

static void json_write_struct(SwiftParser *p, SwVal *data, SwVal v, unsigned success, uint16_t strategy, int line) {
    SwStruct *sd = &p->structs[p->types[v.type].ref];
    if (sd->raw_init && !sd->encoder_body.line) {
        json_write(p, data, sw_struct_field(p, v, 0), success, strategy, line);
        return;
    }
    unsigned before = 0;
    uint32_t rejected = 0;
    if (sd->encode_guard) {
        before = sw_new_slot(p->core);
        sw_write_slot(before, data->w[1]);
        rejected = cf_new_label(line);
        uint16_t tag = v.w[sd->field_off[sd->encode_guard - 1]];
        uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(0), WIRE_NONE, 0);
        sw_write_slot(success, sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(success), valid, WIRE_NONE, 0));
        sw_node(OP_BRZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, rejected);
    }
    if (sd->encode_getter) {
        SwVal payload = sw_value_call_method(p, v.type, sd->name, sd->encode_getter, v, line);
        json_write(p, data, payload, success, strategy, line);
    } else if (sd->encode_single) {
        json_write(p, data, sw_struct_field(p, v, sd->encode_single - 1), success, strategy, line);
    } else {
        json_text(p, data, "{", line);
        uint16_t start = data->w[1];
        int emitted = 0, definite = 0;
        int count = sd->encoder_body.line ? sd->encode_count : sd->nfields;
        for (int write = 0; write < count; write++) {
            int i = sd->encoder_body.line ? sd->encode_order[write] : write;
            int key_index = i < 0 ? -i - 1 : sd->key_index[i];
            if (sd->coding_keys && key_index < 0) continue;
            int ft = i < 0 ? SW_TYPE_INT : sd->fields[i].type;
            int offset = i < 0 ? 0 : sd->field_off[i];
            int condition = i < 0 ? SW_ENCODE_ALWAYS : sd->encode_if[i];
            int omit_nil = sw_is_optional(p, ft) && !sd->encode_nil[i];
            unsigned pos = 0;
            uint32_t skip = 0;
            if (omit_nil || condition) {
                pos = sw_new_slot(p->core);
                skip = cf_new_label(line);
                sw_write_slot(pos, data->w[1]);
                sw_node(OP_BRZ, 0, 0, v.w[offset + (condition == SW_ENCODE_NONEMPTY)], WIRE_NONE, WIRE_NONE, skip);
            }
            if (omit_nil) {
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
            if (!omit_nil && !condition) definite = 1;
            if (sd->coding_keys) {
                SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
                SwEnumCase *key = &keys->cases[key_index];
                json_string(p, data, sw_string_value(p, key->raw, key->raw_len, line), line);
                json_text(p, data, ":", line);
            } else {
                char key[64];
                snprintf(key, sizeof(key), "\"%s\":", sd->fields[i].name);
                json_text(p, data, key, line);
            }
            SwVal field = {.type = ft, .n = sw_type_nvals(p, ft)};
            if (i < 0) field.w[0] = sw_const(sd->encode_integer[key_index]);
            else {
                for (int j = 0; j < field.n; j++) field.w[j] = v.w[offset + j];
                if (sd->encode_method[i]) json_method_field(p, sd, i, v, &field, success, line);
            }
            json_write(p, data, field, success, strategy, line);
            if (omit_nil || condition) {
                sw_write_slot(pos, data->w[1]);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
                data->w[1] = sw_read_slot(pos);
            }
        }
        json_text(p, data, "}", line);
    }
    if (sd->encode_guard) {
        sw_write_slot(before, data->w[1]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, rejected);
        data->w[1] = sw_read_slot(before);
    }
}

/* Pass buffer and position down the tree. Each recursive call returns the
 * next position or -1 on encoding failure. Fields can enqueue further types. */
void sw_emit_json_encoders(SwiftParser *p) {
    IPCore *saved = p->core;
    int emitted[SW_MAX_TYPES] = {0};
    for (;;) {
        int i = 0;
        while (i < p->type_count && (!p->json_core[i] || emitted[i])) i++;
        if (i == p->type_count) break;
        emitted[i] = 1;
        SwType t = p->types[i];
        SwEnum *en = t.kind == SW_T_ENUM ? &p->enums[t.ref] : NULL;
        int line = en ? en->decl_line : p->structs[t.ref].decl_line;
        IPCore *core = &g_cf.cores[p->json_core[i]];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), "__swift_json_%d", i);
        core->is_static = core->is_defined = true;
        core->ret_type = (CType){.base = TY_I64};
        int header = p->json_date_strategy ? 3 : 2;
        SwVal v = {.type = i, .n = sw_type_nvals(p, i)};
        int indirect = v.n + header > MAX_CALL_ARGS;
        core->num_params = (indirect ? 1 : v.n) + header;
        core->param_offset = cf_reserve_param_types(core->num_params);
        for (int j = 0; j < core->num_params; j++) {
            g_cf.param_types[core->param_offset + j] = (CType){.base = TY_I64};
            (void)sw_new_slot(core);
        }
        p->core = core;
        core->start_node = g_cf.node_count;
        unsigned success = sw_new_slot(core);
        sw_write_slot(success, sw_const(1));
        uint16_t base = indirect ? sw_read_slot(header) : WIRE_NONE;
        for (int j = 0; j < v.n; j++)
            v.w[j] = indirect ? sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, j * 8)
                              : sw_read_slot(header + j);
        if (!en) {
            SwVal data = {.n = 2, .w = {sw_read_slot(0), sw_read_slot(1)}};
            json_write_struct(p, &data, v, success, p->json_date_strategy ? sw_read_slot(2) : WIRE_NONE, line);
            uint16_t end = sw_node(OP_MUX, FLAG_PURE, 0, data.w[1], sw_const(-1), sw_read_slot(success), 0);
            sw_node(OP_RET, 0, 0, end, WIRE_NONE, WIRE_NONE, 0);
        } else {
            uint16_t tag = v.w[0];
            for (int j = 0; j < en->ncases; j++) {
                SwEnumCase *ec = &en->cases[j];
                uint32_t next = cf_new_label(line);
                uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(j), WIRE_NONE, 0);
                sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
                SwVal data = {.n = 2, .w = {sw_read_slot(0), sw_read_slot(1)}};
                char key[64];
                snprintf(key, sizeof(key), "{\"%s\":{", ec->name);
                json_text(p, &data, key, line);
                uint16_t start = data.w[1];
                for (int k = 0; k < ec->nfields; k++) {
                    int type = ec->field_types[k];
                    int at = 1 + ec->field_off[k];
                    int optional = sw_is_optional(p, type);
                    unsigned pos = 0;
                    uint32_t skip = 0;
                    if (optional) {
                        pos = sw_new_slot(core);
                        skip = cf_new_label(line);
                        sw_write_slot(pos, data.w[1]);
                        sw_node(OP_BRZ, 0, 0, v.w[at++], WIRE_NONE, WIRE_NONE, skip);
                        type = p->types[type].inner;
                    }
                    if (k) {
                        uint16_t empty = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, data.w[1], start, WIRE_NONE, 0);
                        json_text(p, &data, ",", line);
                        data.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, start, data.w[1], empty, 0);
                    }
                    if (ec->field_names[k][0])
                        snprintf(key, sizeof(key), "\"%s\":", ec->field_names[k]);
                    else snprintf(key, sizeof(key), "\"_%d\":", k);
                    json_text(p, &data, key, line);
                    SwVal value = {.type = type, .n = sw_type_nvals(p, type)};
                    for (int n = 0; n < value.n; n++) value.w[n] = v.w[at + n];
                    json_write(p, &data, value, success, p->json_date_strategy ? sw_read_slot(2) : WIRE_NONE, line);
                    if (optional) {
                        sw_write_slot(pos, data.w[1]);
                        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
                        data.w[1] = sw_read_slot(pos);
                    }
                }
                json_text(p, &data, "}}", line);
                uint16_t end = sw_node(OP_MUX, FLAG_PURE, 0, data.w[1], sw_const(-1), sw_read_slot(success), 0);
                sw_node(OP_RET, 0, 0, end, WIRE_NONE, WIRE_NONE, 0);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
            }
            sw_node(OP_RET, 0, 0, sw_const(-1), WIRE_NONE, WIRE_NONE, 0);
        }
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    p->core = saved;
}
