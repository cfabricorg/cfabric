typedef struct {
    uint16_t callee, thunk;
} VSpawnEntry;

static CF_VEC(VSpawnEntry) spawn_entries;

static VValue active_workers(VParser *p) {
    return (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->workers_offset)};
}

static void count_worker(VParser *p, int delta) {
    VValue address = active_workers(p), change = constant(p, VT_INT, delta);
    emit(p, OP_ATOMIC_RMW, 0, MEM_U32, address.wire, change.wire, WIRE_NONE,
         ATOMIC_ACQ_REL | (ATOMIC_RMW_ADD << ATOMIC_ORDER_BITS));
}

static uint16_t spawn_entry(int callee, int at) {
    for (size_t i = 0; i < spawn_entries.count; i++)
        if (spawn_entries.data[i].callee == callee) return spawn_entries.data[i].thunk;
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions for spawn");
    VSpawnEntry *data = V_RESERVE(spawn_entries, spawn_entries.count + 1, at, "V: cannot collect spawn entry points");
    uint16_t thunk = (uint16_t)g_cf.core_count++;
    data[spawn_entries.count++] = (VSpawnEntry){.callee = (uint16_t)callee, .thunk = thunk};
    functions[thunk] = (VFunction){0};
    IPCore *core = &g_cf.cores[thunk];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_spawn_%u", thunk);
    core->is_static = true;
    core->ret_type = abi_type(VT_POINTER);
    core->num_params = 1;
    core->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[core->param_offset] = abi_type(VT_POINTER);
    return thunk;
}

static bool spawn_value_type(VType type) {
    type = underlying(type);
    if (channel_type(type) || enum_type(type) || c_abi_scalar(type) || type == VT_STRING ||
        callback_type(type) || array_type(type)) return true;
    if (!record_type(type)) return false;
    const VRecord *record = record_of(type);
    if (record->is_union || record->is_interface || record->module == V_C_NAMESPACE) return false;
    if (record->has_array) return true;
    if (record->is_sum) return false;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (!spawn_value_type(record->fields[i].type)) return false;
    return true;
}

static uint32_t spawn_value_size(VType type) {
    return record_type(type) ? (record_of(type)->size + 7u) & ~7u : 8;
}

static void store_spawn_value(VParser *p, VValue base, const VField *field, VValue value, int at) {
    if (borrows_array(value.type)) {
        /* Workers may still be using this snapshot after the spawning
         * function releases its local array storage. */
        VValue copy = copy_array_value(p, value, application_allocations(p, at), V_RECORD_CLONE);
        store_field(p, base, field, copy);
        return;
    }
    if (record_type(value.type)) {
        const VRecord *record = record_of(value.type);
        VValue output = record_at(p, base, value.type, field->offset);
        for (uint32_t i = 0; i < record->field_count; i++) {
            const VField *member = &record->fields[i];
            store_spawn_value(p, output, member, load_field(p, value, member), at);
        }
        return;
    }
    if (underlying(value.type) == VT_STRING) value = clone_string(p, value, at);
    store_field(p, base, field, value);
}

static VType spawn_parameter(const VFunction *function, uint8_t index) {
    /* A spawned method or mutable heap parameter shares the caller's storage. */
    if ((!index && function->receiver) || parameter_bit(function->mutable_params, index)) return VT_POINTER;
    return function->params[index];
}

static VValue spawn_call(VParser *p, int at, bool detached) {
    if ((g_cf.target_os != CF_OS_DARWIN && g_cf.target_os != CF_OS_LINUX) || g_cf.main_core_id < 0)
        cf_die(at, "V: spawn requires a macOS or Linux V application or test entry point");
    VToken name = expect(p, V_NAME, "a function to spawn");
    uint16_t module = current_module(p);
    const VFile *file = &p->program->files[p->file];
    VValue receiver = {0};
    if (take(p, '.')) {
        int local = find_local(p, name.text);
        if (local >= 0) {
            receiver = local_value(p, local);
            VType target = single_pointer_target(receiver.type);
            if (record_type(receiver.type) && receiver.stable_record) target = receiver.type;
            if (!record_type(target)) cf_die(at, "V: a spawned method requires a struct reference");
            receiver.type = target;
        } else {
            int imported = v_find_import(file, name.text, false);
            if (imported < 0) cf_die(at, "V: spawn requires a named function");
            module = (uint16_t)imported;
        }
        name = expect(p, V_NAME, "a function or method to spawn");
    } else if (find_function(p, module, name.text, VT_VOID) < 0) {
        int imported = v_find_import(file, name.text, true);
        if (imported >= 0) module = (uint16_t)imported;
    }
    int id = receiver.type ? find_method(p, receiver, name, true) : find_function(p, module, name.text, VT_VOID);
    if (id < 0 || id == g_cf.main_core_id)
        cf_die(at, "V: unknown spawn function '%.*s'", CF_STR_FMT(name.text));
    const VFunction *function = &functions[id];
    if (module != current_module(p) && !function->public)
        cf_die(at, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    if (function->result != VT_VOID && function->result != VT_STRING)
        cf_die(at, "V: spawn supports functions returning void or string");
    if (receiver.type && parameter_bit(function->mutable_params, 0) && !receiver.writable)
        cf_die(at, "V: method requires a mutable receiver");
    if (function->variadic) cf_die(at, "V: spawn does not support variadic arguments");
    if (function->unsafe_call && !p->unsafe) cf_die(at, "V: spawning an unsafe function requires unsafe");
    report_deprecation(p, function, at);
    uint8_t count = function->param_count;
    uint32_t size = 0;
    for (uint8_t i = 0; i < count; i++) {
        if ((i || !receiver.type) && parameter_bit(function->mutable_params, i) &&
            (!record_type(function->params[i]) || !record_of(function->params[i])->heap))
            cf_die(at, "V: mutable spawn arguments require a heap struct");
        VType type = spawn_parameter(function, i);
        if (!(i == 0 && receiver.type) && !parameter_bit(function->mutable_params, i) && !spawn_value_type(type))
            cf_die(at, "V: cannot pass a value of type '%s' to spawn", type_name(type));
        uint32_t bytes = spawn_value_size(type);
        if (bytes > INT32_MAX - size) cf_die(at, "V: spawn arguments are too large");
        size += bytes;
    }
    expect(p, '(', "'(' after spawn function name");
    uint32_t first_arg = g_cf.node_count;
    VValue args[MAX_CALL_ARGS];
    if (receiver.type) args[0] = (VValue){.type = VT_POINTER, .wire = receiver.wire};
    parse_call_arguments(p, function->params, receiver.type ? 1 : 0, count, function->mutable_params, false, args, function);
    for (uint8_t i = receiver.type ? 1 : 0; i < count; i++) {
        if (!parameter_bit(function->mutable_params, i)) continue;
        if (!args[i].stable_record) cf_die(at, "V: mutable spawn arguments require stable storage");
        args[i].type = VT_POINTER;
    }
    VType thread_type = function->result == VT_STRING ? VT_STRING_THREAD : VT_THREAD;
    if (function->inactive) {
        g_cf.node_count = first_arg;
        return constant(p, thread_type, 0);
    }
    if (p->workers_offset == UINT32_MAX) p->workers_offset = reserve_global_storage(VT_INT, 4, at);
    VValue nil = constant(p, VT_POINTER, 0), context = nil;
    if (count) {
        context = allocate_bytes(p, constant(p, VT_USIZE, size), "cannot allocate V spawn arguments");
        uint32_t offset = 0;
        for (uint8_t i = 0; i < count; i++) {
            VType type = spawn_parameter(function, i);
            store_spawn_value(p, context, &(VField){.type = type, .offset = offset}, args[i], at);
            offset += spawn_value_size(type);
        }
    }
    uint16_t thunk = spawn_entry(id, at);
    VValue entry = {.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, thunk)};
    VValue handle = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    VValue create_args[] = {handle, nil, entry, context};
    count_worker(p, 1);
    VValue status = native_call(p, "pthread_create", VT_INT, create_args, 4, 4);
    VValue ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot create V worker thread");
    VValue thread = load_field(p, handle, &(VField){.type = VT_POINTER});
    if (!detached) return (VValue){.type = thread_type, .wire = thread.wire};
    status = native_call(p, "pthread_detach", VT_INT, &thread, 1, 1);
    ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot detach V worker thread");
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue join_thread(VParser *p, VValue thread) {
    bool returns_string = underlying(thread.type) == VT_STRING_THREAD;
    VValue output = constant(p, VT_POINTER, 0);
    if (returns_string) {
        output = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
        store_field(p, output, &(VField){.type = VT_STRING}, string_constant(p, ""));
    }
    uint32_t done = label(p);
    branch(p, OP_BRZ, thread.wire, done);
    VValue args[] = {{.type = VT_POINTER, .wire = thread.wire}, output};
    VValue status = native_call(p, "pthread_join", VT_INT, args, 2, 2);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "cannot join V worker thread");
    mark(p, done);
    if (returns_string) return load_field(p, output, &(VField){.type = VT_STRING});
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue wait_threads(VParser *p, VValue value) {
    if (array_type(value.type)) {
        uint16_t index = typed_slot(p, VT_INT);
        VValue count = array_length(p, value);
        uint32_t head = label(p), end = label(p);
        write_slot(p, index, constant(p, VT_INT, 0));
        mark(p, head);
        VValue i = read_slot(p, VT_INT, index);
        branch(p, OP_BRZ, compare(p, CC_LT, i, count).wire, end);
        join_thread(p, load_element(p, value, i));
        write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
        jump(p, head);
        mark(p, end);
    } else {
        return join_thread(p, value);
    }
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static void lower_spawn_entry(VParser *p, VSpawnEntry entry) {
    const VFunction *function = &functions[entry.callee];
    p->core = &g_cf.cores[entry.thunk];
    p->core->start_node = g_cf.node_count;
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue args[MAX_CALL_ARGS];
    uint32_t offset = 0;
    for (uint8_t i = 0; i < function->param_count; i++) {
        VType type = spawn_parameter(function, i);
        args[i] = load_field(p, context, &(VField){.type = type, .offset = offset});
        offset += spawn_value_size(type);
    }
    VValue result = invoke(p, OP_CORE_CALL, entry.callee, function->result, args, function->param_count);
    if (function->param_count) native_call(p, "free", VT_VOID, &context, 1, 1);
    count_worker(p, -1);
    if (function->result == VT_VOID) result = constant(p, VT_POINTER, 0);
    emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}
