enum { V_ERROR_HEADER = 40 };
static const VField error_code_field = {.type = VT_INT, .packed_int = true, .offset = 4};
static const VField error_message_field = {.type = VT_STRING, .offset = 16};
static const VField error_message_method = {.type = VT_POINTER, .offset = 24};
static const VField error_code_method = {.type = VT_POINTER, .offset = 32};

static VValue static_error(VParser *p, VType tag, int32_t code, const char *text, uint32_t size, int at) {
    uint32_t offset = reserve_global_storage(VT_POINTER, V_ERROR_HEADER + size, at);
    uint8_t *data = g_cf.data_arena + offset;
    memcpy(data, &tag, sizeof(tag));
    memcpy(data + error_code_field.offset, &code, sizeof(code));
    cf_record_global_initializer((GlobalInit){offset, MEM_I32, INIT_VALUE, 0, tag, 0});
    if (code) cf_record_global_initializer((GlobalInit){offset + error_code_field.offset,
                                                        MEM_I32, INIT_VALUE, 0, code, 0});
    if (text) {
        memcpy(data + V_ERROR_HEADER, text, size);
        for (uint32_t i = 0; i < size;) {
            uint32_t width = size - i >= 8 ? 8 : 1;
            int64_t bits = 0;
            memcpy(&bits, text + i, width);
            if (bits) cf_record_global_initializer((GlobalInit){offset + V_ERROR_HEADER + i,
                                                                width == 8 ? MEM_I64 : MEM_U8, INIT_VALUE, 0, bits, 0});
            i += width;
        }
    }
    return (VValue){.type = VT_ERROR, .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
}

static VValue cached_error(VParser *p, uint32_t *offset, VType tag, const char *text) {
    if (!*offset) {
        VValue value = static_error(p, tag, 0, text, (uint32_t)strlen(text) + 1, line(p));
        *offset = g_cf.nodes[value.wire].imm + 1;
        return value;
    }
    return (VValue){.type = VT_ERROR, .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, *offset - 1)};
}

static VValue error_sentinel(VParser *p) {
    return cached_error(p, &p->sentinel_offset, VT_ERROR, "error");
}

/* A zero tag compares equal to a nil interface while preserving the explicit
 * none value for stringification. */
static VValue none_error(VParser *p) {
    return cached_error(p, &p->none_error_offset, 0, "");
}

static VValue new_error(VParser *p, VType tag, VValue data, VValue message, VValue code,
                        VValue msg_fn, VValue code_fn, int at) {
    VValue error = allocate_application(p, constant(p, VT_USIZE, V_ERROR_HEADER), 8, "error values", at);
    error.type = VT_ERROR;
    store_field(p, error, &sum_tag_field, constant(p, VT_INT, tag));
    store_field(p, error, &interface_data_field, data);
    store_field(p, error, &error_message_field, message);
    store_field(p, error, &error_code_field, code);
    store_field(p, error, &error_message_method, msg_fn);
    store_field(p, error, &error_code_method, code_fn);
    return error;
}

static VValue message_error(VParser *p, VValue message, VValue code, int at) {
    const Node *literal = &g_cf.nodes[message.wire], *number = &g_cf.nodes[code.wire];
    if (literal->op == OP_STR_ADDR && number->op == OP_CONST) {
        const char *text = g_cf.str_pool + literal->imm;
        return static_error(p, VT_ERROR, (int32_t)g_cf.consts[number->imm], text, (uint32_t)strlen(text) + 1, at);
    }
    VValue nil = constant(p, VT_POINTER, 0);
    return new_error(p, VT_ERROR, nil, message, code, nil, nil, at);
}

static bool error_method(VParser *p, VType type, CfStr name, VType result,
                         bool inherited, int *id) {
    *id = -1;
    while (alias_type(type)) {
        *id = find_function(p, alias_of(type)->module, name, type);
        if (*id >= 0) break;
        type = alias_of(type)->aliased;
    }
    if (*id < 0 && record_type(type)) {
        uint16_t module = record_of(type)->module;
        *id = find_function(p, module, name, type);
        if (*id < 0 && record_of(type)->generic)
            *id = specialize_interface_method(p, module, name, type);
    }
    if (*id < 0) return inherited;
    const VFunction *function = &functions[*id];
    return function->result == result && function->param_count == 1 && !function->variadic &&
           !function->inactive && !function->unsafe_call && !has_mutable_parameters(function->mutable_params);
}

static bool empty_error_record(VType type) {
    const VRecord *record = record_of(type);
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (!field->embedded || !record_type(field->type) || !empty_error_record(field->type)) return false;
    }
    return true;
}

static bool scalar_error_type(VType type) {
    return alias_type(type) && integer_width(underlying(type));
}

static VValue pack_record_error(VParser *p, VValue value, int at) {
    VType tag = interface_tag(value.type);
    VType target = single_pointer_target(value.type);
    if (tag == VT_MESSAGE_ERROR) {
        const VRecord *record = record_of(tag);
        VValue message = load_field(p, value, &record->fields[0]);
        VValue code = load_field(p, value, &record->fields[1]);
        return message_error(p, message, code, at);
    }
    if (scalar_error_type(target)) tag = target;
    if (!record_type(tag) && !scalar_error_type(tag)) return (VValue){0};
    VField embedded = {0};
    bool message = record_type(tag) && select_field(record_of(tag),
        (VToken){CF_STR_LIT("MessageError"), V_NAME, at}, &embedded) &&
        embedded.embedded && embedded.type == VT_MESSAGE_ERROR;
    bool inherited = message || embeds_error(tag);
    int msg, code;
    if (!error_method(p, tag, CF_STR_LIT("msg"), VT_STRING, inherited, &msg) ||
        !error_method(p, tag, CF_STR_LIT("code"), VT_INT, inherited, &code)) return (VValue){0};
    remember_dynamic_tag(&error_tags, tag, at);
    if (scalar_error_type(tag)) {
        /* Integer receivers use the same argument register as the data
         * pointer. Keep all bits, including zero, in the data word. */
        if (target) {
            guard_or_panic(p, value.wire, "cannot box a nil error reference");
            value = load_field(p, value, &(VField){.type = tag});
        }
        value.type = VT_POINTER;
    } else if (record_type(value.type)) {
        uint32_t alignment = storage_alignment(tag);
        if (msg < 0 && code < 0 && alignment <= 8 && empty_error_record(tag))
            return static_error(p, tag, 0, NULL, record_of(tag)->size, at);
        if (borrows_array(value.type))
            value = transfer_array_value(p, value, application_allocations(p, at));
        VValue size = constant(p, VT_USIZE, record_of(tag)->size);
        VValue storage = allocate_application(p, size, alignment, "error values", at);
        copy_record(p, record_at(p, storage, tag, 0), value);
        value = storage;
    } else {
        value.type = VT_POINTER;
    }
    VValue msg_fn = msg < 0 ? constant(p, VT_POINTER, 0) : (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, msg)};
    VValue code_fn = code < 0 ? constant(p, VT_POINTER, 0) : (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, code)};
    if (message) {
        VValue base = load_field(p, value, &embedded);
        const VRecord *record = record_of(VT_MESSAGE_ERROR);
        VValue text = load_field(p, base, &record->fields[0]);
        VValue number = load_field(p, base, &record->fields[1]);
        return new_error(p, tag, value, text, number, msg_fn, code_fn, at);
    }
    return new_error(p, tag, value, string_constant(p, ""), constant(p, VT_INT, 0), msg_fn, code_fn, at);
}

static VValue error_inline_data(VParser *p, VValue error, VValue data) {
    VValue address = record_at(p, error, data.type, V_ERROR_HEADER);
    data.wire = emit(p, OP_MUX, FLAG_PURE, 0, data.wire, address.wire, data.wire, 0);
    return data;
}

static VValue error_value(VParser *p, VValue error, bool message) {
    VType type = message ? VT_STRING : VT_INT;
    VValue empty = message ? string_constant(p, "") : constant(p, VT_INT, 0);
    uint16_t result = typed_slot(p, type);
    uint32_t done = label(p);
    write_slot(p, result, empty);
    branch(p, OP_BRZ, error.wire, done);
    VValue fallback = load_field(p, error, message ? &error_message_field : &error_code_field);
    if (message) fallback = error_inline_data(p, error, fallback);
    write_slot(p, result, fallback);
    VValue callable = load_field(p, error, message ? &error_message_method : &error_code_method);
    branch(p, OP_BRZ, callable.wire, done);
    VValue data = load_field(p, error, &interface_data_field);
    write_slot(p, result, invoke(p, OP_CALL_IND, callable.wire, type, &data, 1));
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue error_tag(VParser *p, VValue error) {
    uint16_t tag = typed_slot(p, VT_INT);
    uint32_t done = label(p);
    write_slot(p, tag, constant(p, VT_INT, 0));
    branch(p, OP_BRZ, error.wire, done);
    write_slot(p, tag, load_field(p, error, &sum_tag_field));
    mark(p, done);
    return read_slot(p, VT_INT, tag);
}

/* Literal errors store their text inline, dynamic errors carry a pointer.
 * Compare the logical MessageError fields across both representations. */
static VValue error_equality(VParser *p, VValue a, VValue b) {
    uint16_t result = typed_slot(p, VT_BOOL);
    uint32_t done = label(p);
    VValue same = compare(p, CC_EQ, a, b);
    write_slot(p, result, same);
    branch(p, OP_BRNZ, same.wire, done);
    VValue message = constant(p, VT_INT, VT_ERROR);
    branch(p, OP_BRZ, compare(p, CC_EQ, error_tag(p, a), message).wire, done);
    branch(p, OP_BRZ, compare(p, CC_EQ, error_tag(p, b), message).wire, done);
    VValue codes = compare(p, CC_EQ, load_field(p, a, &error_code_field), load_field(p, b, &error_code_field));
    branch(p, OP_BRZ, codes.wire, done);
    VValue left = error_value(p, a, true);
    VValue right = error_value(p, b, true);
    write_slot(p, result, compare(p, CC_EQ, left, right));
    mark(p, done);
    return read_slot(p, VT_BOOL, result);
}
