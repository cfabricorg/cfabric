/* Hosted ARM64 and x86-64 use user addresses below bit 63. Native C
 * function pointers keep their ABI representation. A V closure sets the
 * high bit and points at application storage whose first word is code. */
static const VField closure_code = {.type = VT_POINTER};

/* AUDIT[BLACK] V-02 (source): bit-63 closure tagging breaks higher-half/32-bit; skips check at MAX_CALL_ARGS */
static VValue callback_is_closure(VParser *p, VValue callback) {
    callback.type = VT_I64;
    return compare(p, CC_LT, callback, constant(p, VT_I64, 0));
}

static VValue foreign_callback_value(VParser *p, VValue callback) {
    if (g_cf.nodes[callback.wire].op == OP_CORE_ADDR) return callback;
    VValue captured = callback_is_closure(p, callback);
    uint16_t plain = op(p, OP_LNOT, captured.wire, WIRE_NONE);
    guard_or_panic(p, plain, "a capturing V function cannot cross the C callback ABI");
    return callback;
}

static VValue invoke_v_callback(VParser *p, VValue callback, VType type, const VValue *args, uint8_t count) {
    uint16_t valid = compare(p, CC_NE, callback, constant(p, VT_POINTER, 0)).wire;
    guard_or_panic(p, valid, "cannot call a nil function");
    if (native_parameter_count(type, count, line(p)) == MAX_CALL_ARGS)
        return invoke(p, OP_CALL_IND, callback.wire, type, args, count);

    uint32_t captured = label(p), done = label(p);
    uint16_t result = type ? typed_slot(p, type) : WIRE_NONE;
    branch(p, OP_BRNZ, callback_is_closure(p, callback).wire, captured);
    VValue plain = invoke(p, OP_CALL_IND, callback.wire, type, args, count);
    if (result != WIRE_NONE) write_slot(p, result, plain);
    jump(p, done);
    mark(p, captured);
    VValue mask = constant(p, VT_I64, INT64_MAX);
    VValue context = {.type = VT_POINTER, .wire = op(p, OP_AND, callback.wire, mask.wire)};
    VValue code = load_field(p, context, &closure_code);
    VValue closed = invoke_with_context(p, OP_CALL_IND, code.wire, type, args, count, context);
    if (result != WIRE_NONE) write_slot(p, result, closed);
    mark(p, done);
    return result != WIRE_NONE ? read_slot(p, type, result) : (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static uint32_t read_closure_captures(VParser *p, uint32_t start, uint32_t *alignment,
                                      const VComptimeField **bindings) {
    uint32_t size = 8; /* Code pointer at offset zero. */
    if (kind(p) == '[' && peek(p) == V_NAME) {
        VLexer first = p->lex;
        v_advance(&first);
        if (bound_type(p, first.token.text) && find_local(p, first.token.text) < 0) return size;
    }
    if (!take(p, '[')) return size;
    while (!take(p, ']')) {
        bool shared = kind(p) == V_NAME && peek(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("shared"));
        bool atomic_cell = kind(p) == V_NAME && peek(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("atomic"));
        if (shared || atomic_cell) v_advance(&p->lex);
        bool mutable = shared || atomic_cell || take(p, V_MUT);
        VToken name = expect(p, V_NAME, "a captured variable name");
        int local = find_local(p, name.text);
        if (local < 0 && capture_comptime_binding(p, name, mutable, bindings)) {
            if (!take(p, ',') && kind(p) != ']') cf_die(line(p), "V: expected ',' or ']' after closure capture");
            continue;
        }
        if (local < 0) cf_die(name.line, "V: unknown capture '%.*s'", CF_STR_FMT(name.text));
        if ((shared && !p->locals[local].shared) || (atomic_cell && !p->locals[local].atomic_cell))
            cf_die(name.line, "V: capture modifier does not match '%.*s'", CF_STR_FMT(name.text));
        if (mutable && !p->locals[local].mutable)
            cf_die(name.line, "V: cannot capture immutable '%.*s' as mutable", CF_STR_FMT(name.text));
        for (size_t i = start; i < closure_captures.count; i++)
            if (cf_str_eq(name.text, closure_captures.data[i].name))
                cf_die(name.line, "V: duplicate closure capture '%.*s'", CF_STR_FMT(name.text));
        VType type = p->locals[local].type;
        if (!mutable && option_type(type) && !void_option(type) && p->narrowing &&
            narrowed_option(p, local_value(p, local)))
            type = record_of(type)->fields[0].type;
        bool binding = mutable && array_type(type) && !array_of(type).length;
        bool cell = shared || (mutable && p->locals[local].mutable_parameter && (binding || pointer_type(type)));
        bool borrowed_record = mutable && p->locals[local].borrowed_record;
        uint32_t align = record_type(type) && !borrowed_record ? storage_alignment(type) : 8;
        if (align < 8) align = 8;
        if (align > *alignment) *alignment = align;
        size = align_size(size, align);
        uint32_t bytes = cell ? 8 : binding ? V_ARRAY_HEADER :
            record_type(type) && !borrowed_record ? record_of(type)->size : cf_type_size(abi_type(type));
        if ((uint64_t)size + bytes > INT32_MAX) cf_die(name.line, "V: closure storage is too large");
        if (closure_captures.count == UINT32_MAX) cf_die(name.line, "V: too many closure captures");
        VField *data = V_RESERVE(closure_captures, closure_captures.count + 1, name.line, "V: cannot allocate closure captures");
        data[closure_captures.count++] = (VField){.name = name.text, .type = type, .offset = size,
            .mutable = mutable, .shared = shared, .atomic_cell = atomic_cell, .array_binding = binding, .captured_cell = cell, .borrowed_record = borrowed_record,
            .reference_parameter = p->locals[local].reference_parameter};
        size += bytes;
        if (!take(p, ',') && kind(p) != ']') cf_die(line(p), "V: expected ',' or ']' after closure capture");
    }
    return size;
}

static VValue capture_closure(VParser *p, const VFunction *function, VValue code, int at) {
    if (!function->capture_count) return code;
    VValue size = constant(p, VT_USIZE, function->capture_size);
    VValue context = allocate_application(p, size, function->capture_alignment, "closures", at);
    store_field(p, context, &closure_code, code);
    for (uint16_t i = 0; i < function->capture_count; i++) {
        const VField *capture = &closure_captures.data[function->capture_start + i];
        int local = find_local(p, capture->name);
        if (capture->captured_cell) {
            /* Shared payloads retain their lock. Mutable parameters retain the caller's slot. */
            VValue address = read_slot(p, VT_POINTER, local);
            store_field(p, context, &(VField){.type = VT_POINTER, .offset = capture->offset}, address);
            continue;
        }
        VValue value = local_value(p, local);
        if (option_type(value.type) && value.type != capture->type) value = narrow_option_member(p, value);
        if (capture->borrowed_record) {
            value.type = VT_POINTER;
            store_field(p, context, &(VField){.type = VT_POINTER, .offset = capture->offset}, value);
            continue;
        }
        /* Mutable fixed locals already have application-lifetime storage.
         * Capture their descriptor so both scopes write the same elements. */
        if (capture->mutable && array_type(value.type) && array_of(value.type).length && value.stable_record) {
            store_field(p, context, capture, value);
            continue;
        }
        if (borrows_array(value.type)) {
            VValue owner = application_allocations(p, at);
            value = copy_array_value(p, value, owner, V_RECORD_SHARE);
            if (capture->array_binding) {
                store_array_binding(p, record_at(p, context, capture->type, capture->offset), value, owner);
                continue;
            }
        }
        store_field(p, context, capture, value);
    }
    VValue tag = constant(p, VT_I64, INT64_MIN);
    return (VValue){.type = code.type, .wire = op(p, OP_OR, context.wire, tag.wire),
                    .closure_function = function - functions + 1};
}

static void bind_closure_captures(VParser *p, const VFunction *function) {
    if (!function->capture_count) return;
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    for (uint16_t i = 0; i < function->capture_count; i++) {
        const VField *capture = &closure_captures.data[function->capture_start + i];
        VToken name = {capture->name, V_NAME, line(p)};
        /* The slot holds the address of the capture, even for floating-point values. */
        uint16_t local = add_local(p, name, VT_POINTER, capture->mutable);
        bool heap_reference = capture->borrowed_record && record_of(capture->type)->heap;
        p->locals[local].type = heap_reference ? typed_pointer_tag(capture->type, 1, name.line) : capture->type;
        VValue storage = record_at(p, context, VT_POINTER, capture->offset);
        if ((capture->borrowed_record && !heap_reference) || capture->captured_cell) storage = load_field(p, storage, &closure_code);
        write_slot(p, local, storage);
        VLocal *binding = &p->locals[local];
        binding->addressable_record = record_type(binding->type);
        binding->borrowed_record = capture->borrowed_record && !heap_reference;
        binding->reference_parameter = capture->reference_parameter;
        binding->stable_record = binding->addressable_record;
        binding->shared = capture->shared;
        binding->atomic_cell = capture->atomic_cell;
        binding->mutable_parameter = capture->captured_cell && !capture->shared;
        binding->borrowed_array = capture->array_binding;
        binding->array_binding = capture->array_binding;
        binding->element_ref = !binding->addressable_record && !binding->array_binding;
    }
}

/* Adapter signatures include the receiver. A scalar and a record can
 * expose the same callback but require different native arguments. */
static const VField bound_code = {.type = VT_POINTER, .offset = 8};
static const VField bound_length = {.type = VT_INT, .offset = 24};

static VField bound_receiver(const VCallback *method) {
    VType type = underlying(method->params[0]);
    if (parameter_bit(method->mutable_params, 0) || (!integer_width(type) && !floating(type) && type != VT_BOOL))
        type = VT_POINTER;
    return (VField){.type = type, .offset = 16};
}

static VType bound_callback_type(VCallback method, int at) {
    VParameterMask mutable = {0};
    for (unsigned i = 1; i < method.count; i++)
        if (parameter_bit(method.mutable_params, i)) set_parameter_bit(&mutable, i - 1);
    return callback_tag(method.result, method.params + 1, method.count - 1, mutable, method.variadic, at);
}

static VType callback_parameter(const VCallback *signature, unsigned i) {
    VType type = signature->params[i];
    return parameter_bit(signature->mutable_params, i) && uses_mutable_cell(type) ? VT_POINTER : type;
}

static VValue bind_method(VParser *p, VValue receiver, VValue code, int at) {
    VType type = bound_callback_type(*callback_of(code.type), at);
    VCallback *signature = &callbacks.data[underlying(code.type) - VT_CALLBACK_BASE];
    if (!signature->adapter) {
        if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many bound methods");
        uint16_t id = (uint16_t)g_cf.core_count++;
        signature->adapter = id;
        functions[id] = (VFunction){0};
        IPCore *core = &g_cf.cores[id];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), ".Lcf_v_method_%u", id);
        core->is_static = true;
        VType result = signature->result;
        core->ret_type = abi_type(indirect_result(result) ? VT_VOID : result);
        core->num_params = native_parameter_count(result, signature->count, at);
        core->param_offset = cf_reserve_param_types(core->num_params);
        unsigned first = indirect_result(result);
        for (unsigned i = 0; i < core->num_params; i++) {
            VType param = i >= first && i + 1 < first + signature->count
                ? callback_parameter(signature, i + 1 - first) : VT_POINTER;
            g_cf.param_types[core->param_offset + i] = abi_type(param);
        }
    }
    bool string = signature->params[0] == VT_STRING;
    VValue context = allocate_application(p, constant(p, VT_USIZE, string ? 32 : 24), 8, "bound methods", at);
    if (string) store_field(p, context, &bound_length, collection_length(p, receiver, at));
    VValue adapter = {.type = VT_POINTER, .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0,
        WIRE_NONE, WIRE_NONE, WIRE_NONE, signature->adapter)};
    store_field(p, context, &closure_code, adapter);
    store_field(p, context, &bound_code, code);
    VField field = bound_receiver(signature);
    store_field(p, context, &field, receiver);
    VValue tag = constant(p, VT_I64, INT64_MIN);
    return (VValue){.type = type, .wire = op(p, OP_OR, context.wire, tag.wire)};
}

static void lower_method_adapter(VParser *p, const VCallback *signature) {
    p->core = &g_cf.cores[signature->adapter];
    p->core->start_node = g_cf.node_count;
    /* Forward the caller's hidden result and allocation owner unchanged.
     * Replace the trailing closure context with the leading receiver. */
    VValue args[MAX_CALL_ARGS];
    unsigned first = indirect_result(signature->result);
    if (first) args[0] = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    for (unsigned i = 1; i < signature->count; i++) {
        VType type = callback_parameter(signature, i);
        args[first + i] = read_slot(p, type, typed_slot(p, type));
    }
    uint8_t count = first + signature->count;
    VValue owner = {0};
    if (owns_array_result(signature->result))
        owner = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VField field = bound_receiver(signature);
    args[first] = load_field(p, context, &field);
    /* Builtin string methods receive a length and, for string results,
     * a pointer to a length slot before the optional array owner. */
    if (signature->params[0] == VT_STRING) {
        args[count++] = load_field(p, context, &bound_length);
        if (underlying(signature->result) == VT_STRING)
            args[count++] = stack_value(p, VT_POINTER, reserve_stack(p, 4, 4));
    }
    if (owner.type) args[count++] = owner;
    VValue code = load_field(p, context, &bound_code);
    VType result = first ? VT_VOID : signature->result;
    VValue returned = call(p, OP_CALL_IND, code.wire, result, args, count, count);
    emit(p, OP_RET, 0, 0, result ? returned.wire : WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}
