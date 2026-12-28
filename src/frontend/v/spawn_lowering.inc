typedef struct {
    uint16_t callee, thunk;
    VType callback;
    bool detached;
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

static uint16_t spawn_entry(uint16_t callee, VType callback, bool detached, int at) {
    for (size_t i = 0; i < spawn_entries.count; i++)
        if (spawn_entries.data[i].callee == callee && spawn_entries.data[i].callback == callback &&
            spawn_entries.data[i].detached == detached)
            return spawn_entries.data[i].thunk;
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions for spawn");
    VSpawnEntry *data = V_RESERVE(spawn_entries, spawn_entries.count + 1, at, "V: cannot collect spawn entry points");
    uint16_t thunk = (uint16_t)g_cf.core_count++;
    data[spawn_entries.count++] = (VSpawnEntry){.callee = callee, .callback = callback, .thunk = thunk, .detached = detached};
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
    /* Pass references by address, even when the referenced struct owns arrays. */
    VType target = single_pointer_target(type);
    if (array_type(target) || record_type(target)) return true;
    if (option_type(type)) return void_option(type) || spawn_value_type(record_of(type)->fields[0].type);
    if (!record_type(type)) return false;
    const VRecord *record = record_of(type);
    if (record->is_union || record->is_interface || record->module == V_C_NAMESPACE) return false;
    if (record->has_array) return true;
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
    if (option_type(value.type)) {
        VValue output = record_at(p, base, value.type, field->offset);
        VValue tag = load_field(p, value, &sum_tag_field);
        store_field(p, output, &sum_tag_field, tag);
        if (!void_option(value.type)) {
            uint32_t done = label(p);
            branch(p, OP_BRZ, tag.wire, done);
            store_spawn_value(p, output, &record_of(value.type)->fields[0], load_option_payload(p, value), at);
            mark(p, done);
        }
        return;
    }
    if (record_type(value.type)) {
        const VRecord *record = record_of(value.type);
        VValue output = record_at(p, base, value.type, field->offset);
        if (record->is_sum) {
            /* Variants overlap. Copy only the live payload, including any strings. */
            VValue tag = load_field(p, value, &sum_tag_field);
            store_field(p, output, &sum_tag_field, tag);
            uint32_t done = label(p);
            for (uint32_t i = 0; i < record->field_count; i++) {
                uint32_t next = label(p);
                branch(p, OP_BRZ, compare(p, CC_EQ, tag, constant(p, VT_INT, i)).wire, next);
                const VField *member = &record->fields[i];
                store_spawn_value(p, output, member, load_field(p, value, member), at);
                jump(p, done);
                mark(p, next);
            }
            mark(p, done);
            return;
        }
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
    /* A spawned method or mutable parameter shares the caller's storage. */
    if ((!index && function->receiver) || parameter_bit(function->mutable_params, index)) return VT_POINTER;
    return function->params[index];
}

static VType thread_tag(VType result, int at) {
    if (!result) return VT_THREAD;
    for (size_t i = 0; i < threads.count; i++)
        if (threads.data[i].payload == result) return VT_THREAD_BASE + (VType)i;
    VResultType *data = V_RESERVE(threads, threads.count + 1, at, "V: cannot allocate thread types");
    VResultType *thread = &data[threads.count];
    thread->payload = result;
    int n = snprintf(thread->name, sizeof(thread->name), "thread %s", type_name(result));
    if (n < 0 || (size_t)n >= sizeof(thread->name)) cf_die(at, "V: thread type name is too long");
    return VT_THREAD_BASE + (VType)threads.count++;
}

static uint16_t spawn_target(VParser *p, int at, VValue *receiver, VValue *callback) {
    if (take(p, V_FN)) {
        uint16_t id = register_function_literal(p, at, VT_VOID);
        const VFunction *function = &functions[id];
        if (!function->capture_count) {
            expect(p, '(', "'(' after spawn function");
            return id;
        }
        VValue code = function_reference(p, id, (VToken){function->name, V_FN, at});
        *callback = capture_closure(p, function, code, at);
        return 0;
    }
    if (take(p, '(')) {
        *receiver = expression(p, 1);
        expect(p, ')', "')' after spawn receiver");
        expect(p, '.', "'.' after spawn receiver");
        VToken method = expect_member_name(p, "a method to spawn");
        VType target = single_pointer_target(receiver->type);
        if (record_type(target)) {
            receiver->type = target;
            receiver->stable_record = true;
        }
        int id = find_method(p, *receiver, method, true);
        expect(p, '(', "'(' after spawn method");
        return id;
    }
    VToken name = expect(p, V_NAME, "a function to spawn");
    uint16_t module = current_module(p);
    const VFile *file = &p->program->files[p->file];
    int local = find_local(p, name.text);
    if (local >= 0 && (kind(p) == '(' || kind(p) == '[')) {
        *callback = local_value(p, local);
        while (take(p, '[')) *callback = indexed_value(p, *callback, false, at);
        if (!callback_type(callback->type)) cf_die(at, "V: spawn requires a function");
        return 0;
    }
    if (take(p, '.')) {
        if (local >= 0) {
            *receiver = local_value(p, local);
            for (;;) {
                VType target = single_pointer_target(receiver->type);
                if (record_type(target)) {
                    receiver->type = target;
                    receiver->stable_record = receiver->writable = true;
                }
                if (!record_type(receiver->type)) cf_die(at, "V: a spawned method requires a struct receiver");
                if (peek(p) != '.') break;
                VToken member = expect(p, V_NAME, "a receiver field");
                VField field;
                const VRecord *owner = select_field(record_of(receiver->type), member, &field);
                if (!owner) cf_die(at, "V: unknown receiver field '%.*s'", CF_STR_FMT(member.text));
                check_field_access(p, owner, &field, at);
                *receiver = read_selected_field(p, *receiver, field);
                v_advance(&p->lex);
            }
        } else {
            int imported = v_find_import(file, name.text, false);
            const VConstant *constant = imported < 0 ? find_constant(module, name.text) : NULL;
            if (constant) {
                VToken method = expect_member_name(p, "a method to spawn");
                *callback = method_value(p, constant_value(p, constant), method, -1, false);
                if (!callback->type) cf_die(at, "V: unknown method to spawn");
                return 0;
            }
            if (imported < 0) cf_die(at, "V: spawn requires a named function");
            module = (uint16_t)imported;
        }
        name = expect(p, V_NAME, "a function or method to spawn");
    } else if (find_function(p, module, name.text, VT_VOID) < 0) {
        int imported = v_find_import(file, name.text, true);
        if (imported >= 0) module = (uint16_t)imported;
    }
    if (interface_type(receiver->type)) {
        const VRecord *iface = record_of(receiver->type);
        int slot = field_index(iface, name.text);
        if (slot < 0 || iface->fields[slot].interface_field) cf_die(at, "V: unknown interface method");
        const VField *field = &iface->fields[slot];
        if (field->unsafe_call && !p->unsafe) cf_die(at, "V: spawning an unsafe method requires unsafe");
        if (field->mutable && !receiver->writable) cf_die(at, "V: method requires a mutable receiver");
        VValue code = interface_method_code(p, *receiver, field);
        VValue data = interface_receiver(p, *receiver, field);
        *callback = bind_method(p, data, code, at);
        *receiver = (VValue){0};
        return 0;
    }
    int id = receiver->type ? find_method(p, *receiver, name, true) : find_function(p, module, name.text, VT_VOID);
    bool explicit_types = kind(p) == '[';
    if (id < 0 && !receiver->type && explicit_types)
        id = specialize_function(p, module, name, VT_VOID, true);
    expect(p, '(', "'(' after spawn function name");
    if (id < 0 && !receiver->type && !explicit_types)
        id = specialize_function(p, module, name, VT_VOID, false);
    if (id < 0 || id == g_cf.main_core_id)
        cf_die(at, "V: unknown spawn function '%.*s'", CF_STR_FMT(name.text));
    const VFunction *function = &functions[id];
    if (module != current_module(p) && !function->public)
        cf_die(at, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    return (uint16_t)id;
}

static const VFunction *spawn_signature(uint16_t id, VType callback, VFunction *storage) {
    if (!callback) return &functions[id];
    const VCallback *signature = callback_of(callback);
    *storage = (VFunction){.result = signature->result, .param_count = signature->count,
        .mutable_params = signature->mutable_params, .variadic = signature->variadic};
    memcpy(storage->params, signature->params, signature->count * sizeof(VType));
    return storage;
}

static void detach_thread(VParser *p, VValue thread) {
    thread.type = VT_POINTER;
    VValue status = native_call(p, "pthread_detach", VT_INT, &thread, 1, 1);
    VValue ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot detach V worker thread");
}

static void discard_spawn(VParser *p, VValue value, int at) {
    if (!value.spawn_site || !thread_type(value.type)) return;
    /* Select the dropping worker before code generation. Each creation
     * has a private address node even when its thunk is shared. */
    for (uint32_t i = value.spawn_site; i;) {
        VSpawnSite site = spawn_sites.data[i - 1];
        g_cf.nodes[site.address].imm = spawn_entry(site.callee, site.callback, true, at);
        i = site.next;
    }
    detach_thread(p, value);
}

static VValue spawn_call(VParser *p, int at, bool detached) {
    if ((g_cf.target_os != CF_OS_DARWIN && g_cf.target_os != CF_OS_LINUX) || !has_runtime())
        cf_die(at, "V: spawn requires the V runtime on macOS or Linux");
    VValue receiver = {0}, callback = {0};
    uint16_t id = spawn_target(p, at, &receiver, &callback);
    if (callback.type) expect(p, '(', "'(' after spawn callback");
    VFunction signature;
    const VFunction *function = spawn_signature(id, callback.type, &signature);
    if (receiver.type && parameter_bit(function->shared_params, 0) && !receiver.shared)
        cf_die(at, "V: method requires a shared receiver");
    if (receiver.type && parameter_bit(function->mutable_params, 0) && !receiver.writable)
        cf_die(at, "V: method requires a mutable receiver");
    if (receiver.type && !receiver.stable_record) {
        if (parameter_bit(function->mutable_params, 0) || !spawn_value_type(receiver.type))
            cf_die(at, "V: spawned method requires stable receiver storage");
        receiver = retain_record_storage(p, receiver, at);
    }
    if (function->variadic) cf_die(at, "V: spawn does not support variadic arguments");
    if (function->unsafe_call && !p->unsafe) cf_die(at, "V: spawning an unsafe function requires unsafe");
    report_deprecation(p, function, at);
    uint8_t count = function->param_count;
    /* An indirect worker carries its callable before the argument snapshot. */
    uint32_t size = callback.type ? 8 : 0;
    for (uint8_t i = 0; i < count; i++) {
        VType type = spawn_parameter(function, i);
        if (!(i == 0 && receiver.type) && !parameter_bit(function->mutable_params, i) && !spawn_value_type(type))
            cf_die(at, "V: cannot pass a value of type '%s' to spawn", type_name(type));
        uint32_t bytes = spawn_value_size(type);
        if (bytes > INT32_MAX - size) cf_die(at, "V: spawn arguments are too large");
        size += bytes;
    }
    uint32_t first_arg = g_cf.node_count;
    VValue args[MAX_CALL_ARGS];
    if (receiver.type) args[0] = (VValue){.type = VT_POINTER, .wire = receiver.wire};
    parse_call_arguments(p, function->params, receiver.type ? 1 : 0, count, function->mutable_params,
                         false, args, function, V_CALL_SPAWN);
    for (uint8_t i = receiver.type ? 1 : 0; i < count; i++) {
        if (!parameter_bit(function->mutable_params, i)) continue;
        if (!args[i].stable_record) {
            /* A mutable reference may already point to an application allocation
             * even when its declared record type lacks the heap attribute. */
            if (!record_type(args[i].type)) cf_die(at, "V: mutable spawn arguments require stable storage");
            uint32_t stable = label(p), invalid = label(p);
            VValue address = args[i].boxed_argument ? load_field(p, args[i], &interface_data_field) : args[i];
            branch_on_application_address(p, address, stable, invalid, at);
            mark(p, invalid);
            guard_or_panic(p, constant(p, VT_BOOL, 0).wire, "mutable spawn argument has unstable storage");
            mark(p, stable);
            if (args[i].boxed_argument) args[i] = retain_record_storage(p, args[i], at);
        }
        args[i].type = VT_POINTER;
    }
    VType thread_type = thread_tag(function->result, at);
    if (function->inactive) {
        g_cf.node_count = first_arg;
        return constant(p, thread_type, 0);
    }
    if (p->workers_offset == UINT32_MAX) p->workers_offset = reserve_global_storage(VT_INT, 4, at);
    VValue nil = constant(p, VT_POINTER, 0), context = nil;
    if (size) {
        context = allocate_bytes(p, constant(p, VT_USIZE, size), "cannot allocate V spawn arguments");
        uint32_t offset = 0;
        if (callback.type) {
            store_field(p, context, &(VField){.type = callback.type}, callback);
            offset = 8;
        }
        for (uint8_t i = 0; i < count; i++) {
            VType type = spawn_parameter(function, i);
            store_spawn_value(p, context, &(VField){.type = type, .offset = offset}, args[i], at);
            offset += spawn_value_size(type);
        }
    }
    uint16_t thunk = spawn_entry(id, callback.type, detached, at);
    VValue entry = {.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, thunk)};
    VValue handle = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    /* Darwin's default pthread stack is smaller than V's worker stack.
     * Reserve enough opaque attribute storage for both supported hosts. */
    uint32_t attr_size = sizeof(pthread_attr_t) < 128 ? 128 : sizeof(pthread_attr_t);
    VValue attr = stack_value(p, VT_POINTER, reserve_stack(p, attr_size, 16));
    VValue status = native_call(p, "pthread_attr_init", VT_INT, &attr, 1, 1);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "cannot initialize thread attributes");
    VValue stack_args[] = {attr, constant(p, VT_USIZE, 8 * 1024 * 1024)};
    status = native_call(p, "pthread_attr_setstacksize", VT_INT, stack_args, 2, 2);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "cannot set thread stack size");
    VValue create_args[] = {handle, attr, entry, context};
    count_worker(p, 1);
    status = native_call(p, "pthread_create", VT_INT, create_args, 4, 4);
    native_call(p, "pthread_attr_destroy", VT_INT, &attr, 1, 1);
    VValue ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot create V worker thread");
    VValue thread = load_field(p, handle, &(VField){.type = VT_POINTER});
    if (!detached) {
        VSpawnSite *sites = V_RESERVE(spawn_sites, spawn_sites.count + 1, at, "V: cannot collect spawn sites");
        sites[spawn_sites.count++] = (VSpawnSite){.address = entry.wire, .callee = id, .callback = callback.type};
        return (VValue){.type = thread_type, .wire = thread.wire, .spawn_site = spawn_sites.count};
    }
    detach_thread(p, thread);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue join_thread(VParser *p, VValue thread) {
    VType type = thread_result(thread.type);
    VValue output = constant(p, VT_POINTER, 0);
    if (type) {
        output = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
        guard_or_panic(p, thread.wire, "cannot wait for an uninitialized thread");
    }
    uint32_t done = label(p);
    branch(p, OP_BRZ, thread.wire, done);
    VValue args[] = {{.type = VT_POINTER, .wire = thread.wire}, output};
    VValue status = native_call(p, "pthread_join", VT_INT, args, 2, 2);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "cannot join V worker thread");
    mark(p, done);
    if (type) {
        VValue storage = load_field(p, output, &(VField){.type = VT_POINTER});
        if (indirect_result(type)) {
            storage.type = type;
            return storage;
        }
        return load_field(p, storage, &(VField){.type = type});
    }
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue wait_threads(VParser *p, VValue value) {
    if (!array_type(value.type)) return join_thread(p, value);
    int at = line(p);
    VType type = thread_result(array_of(value.type).element);
    bool optional = option_type(type), fallible = result_type(type);
    VType element = optional ? record_of(type)->fields[0].type : fallible ? result_payload_type(type) : type;
    VValue count = array_length(p, value);
    VValue results = {.type = VT_VOID, .wire = WIRE_NONE};
    if (element) {
        results = allocate_array(p, array_tag(element, 0, at), count, count, p->array_scope);
        p->array_scope_used = true;
    }
    VValue output = results;
    if (optional) output = pack_option(p, option_tag(p, results.type, at), results, at);
    if (fallible) {
        output = new_result(p, result_tag(results.type, at));
        store_field(p, output, &result_error_field, constant(p, VT_ERROR, 0));
        if (element) store_result_payload(p, output, results);
    }
    uint16_t index = typed_slot(p, VT_INT);
    uint32_t head = label(p), step = label(p), end = label(p);
    write_slot(p, index, constant(p, VT_INT, 0));
    mark(p, head);
    VValue i = read_slot(p, VT_INT, index);
    branch(p, OP_BRZ, compare(p, CC_LT, i, count).wire, end);
    /* Always join every worker, retaining only the first failure. */
    VValue thread = load_element(p, value, i);
    if (type) {
        /* Preallocated handle arrays may contain empty slots. Keep their indices. */
        uint32_t started = label(p);
        branch(p, OP_BRNZ, thread.wire, started);
        if (element) store_field(p, element_address(p, results, i), &(VField){.type = element}, default_value(p, element));
        jump(p, step);
        mark(p, started);
    }
    VValue item = join_thread(p, thread);
    if (optional) {
        branch(p, OP_BRZ, load_field(p, output, &sum_tag_field).wire, step);
        VValue present = load_field(p, item, &sum_tag_field);
        store_field(p, output, &sum_tag_field, present);
        branch(p, OP_BRZ, present.wire, step);
        if (element) item = load_option_payload(p, item);
    } else if (fallible) {
        branch(p, OP_BRNZ, load_field(p, output, &result_error_field).wire, step);
        VValue error = load_field(p, item, &result_error_field);
        store_field(p, output, &result_error_field, error);
        branch(p, OP_BRNZ, error.wire, step);
        if (element) item = load_result_payload(p, item);
    }
    if (element) store_field(p, element_address(p, results, i), &(VField){.type = element}, item);
    mark(p, step);
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, head);
    mark(p, end);
    return output;
}

/* Queue record traversal like record copies. A record can contain an
 * array of its own type, so expanding the traversal inline would recurse
 * in the compiler even for an empty array. */
static bool spawn_droppable(VType type) {
    while (array_type(type)) type = array_of(type).element;
    return record_type(type) || thread_type(type) || result_type(type);
}

static void drop_spawn_value(VParser *p, VValue value) {
    VType type = value.type;
    if (!spawn_droppable(type)) return;
    if (record_type(type) || array_type(type)) {
        uint16_t id = record_helper(type, V_SPAWN_DROP, line(p));
        call(p, OP_CORE_CALL, id, VT_VOID, &value, 1, 1);
    } else if (thread_type(type)) {
        uint32_t done = label(p);
        branch(p, OP_BRZ, value.wire, done);
        drop_spawn_value(p, join_thread(p, value));
        mark(p, done);
    } else if (result_type(type) && spawn_droppable(result_payload_type(type))) {
        uint32_t done = label(p);
        branch(p, OP_BRNZ, load_field(p, value, &result_error_field).wire, done);
        drop_spawn_value(p, load_result_payload(p, value));
        mark(p, done);
    }
}

static void lower_spawn_drop(VParser *p, VValue value) {
    if (array_type(value.type)) {
        uint16_t index = slot(p);
        VValue length = array_length(p, value);
        write_slot(p, index, constant(p, VT_INT, 0));
        uint32_t loop = label(p), done = label(p);
        mark(p, loop);
        VValue i = read_slot(p, VT_INT, index);
        branch(p, OP_BRZ, compare(p, CC_LT, i, length).wire, done);
        drop_spawn_value(p, load_element(p, value, i));
        write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
        jump(p, loop);
        mark(p, done);
        return;
    }
    const VRecord *record = record_of(value.type);
    if (record->is_union || record->module == V_C_NAMESPACE) return;
    if (record->is_option) {
        uint32_t done = label(p);
        branch(p, OP_BRZ, load_field(p, value, &sum_tag_field).wire, done);
        if (record->field_count && spawn_droppable(record->fields[0].type))
            drop_spawn_value(p, load_option_payload(p, value));
        mark(p, done);
        return;
    }
    if (record->is_interface || record->is_sum) {
        VValue tag = load_field(p, value, &sum_tag_field);
        uint32_t done = label(p);
        if (record->is_interface) {
            /* A boxed pointer still belongs to the caller. */
            VValue identity = load_field(p, value, &interface_identity_field);
            branch(p, OP_BRNZ, op(p, OP_AND, identity.wire, constant(p, VT_INT, V_BOXED_POINTER).wire), done);
        }
        size_t count = record->is_interface ? interface_tags.count : record->field_count;
        for (size_t i = 0; i < count; i++) {
            VType type = record->is_interface ? interface_tags.data[i] : record->fields[i].type;
            if (!spawn_droppable(type)) continue;
            uint32_t next = label(p);
            VValue expected = constant(p, VT_INT, record->is_interface ? type : i);
            branch(p, OP_BRNZ, compare(p, CC_NE, tag, expected).wire, next);
            VValue payload = load_field(p, value, record->is_interface ? &interface_data_field : &record->fields[i]);
            payload.type = type;
            drop_spawn_value(p, payload);
            jump(p, done);
            mark(p, next);
        }
        mark(p, done);
        return;
    }
    if (!record->is_map && !record->is_tuple) {
        VToken drop = {CF_STR_LIT("drop"), V_NAME, line(p)};
        value.writable = true;
        int id = find_method(p, value, drop, false);
        if (id >= 0 && functions[id].param_count == 1 && functions[id].result == VT_VOID &&
            parameter_bit(functions[id].mutable_params, 0)) {
            invoke(p, OP_CORE_CALL, id, VT_VOID, &value, 1);
            return;
        }
    }
    for (uint32_t i = record->field_count; i; i--) {
        const VField *field = &record->fields[i - 1];
        if (!field->shared && spawn_droppable(field->type))
            drop_spawn_value(p, load_field(p, value, field));
    }
}

static void lower_spawn_entry(VParser *p, VSpawnEntry entry) {
    VFunction signature;
    const VFunction *function = spawn_signature(entry.callee, entry.callback, &signature);
    p->core = &g_cf.cores[entry.thunk];
    p->core->start_node = g_cf.node_count;
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue args[MAX_CALL_ARGS];
    uint32_t offset = entry.callback ? 8 : 0;
    for (uint8_t i = 0; i < function->param_count; i++) {
        VType type = spawn_parameter(function, i);
        args[i] = load_field(p, context, &(VField){.type = type, .offset = offset});
        offset += spawn_value_size(type);
    }
    /* pthread_join transports one pointer. Keep both the result and any
     * returned collections alive after the worker stack is released. */
    VType type = function->result;
    if (owns_array_result(type)) p->array_scope = application_allocations(p, line(p));
    VValue value;
    if (entry.callback) {
        VValue callback = load_field(p, context, &(VField){.type = entry.callback});
        value = invoke_v_callback(p, callback, type, args, function->param_count);
    } else value = invoke(p, OP_CORE_CALL, entry.callee, type, args, function->param_count);
    VValue result = constant(p, VT_POINTER, 0);
    if (entry.detached) drop_spawn_value(p, value);
    else if (type) {
        uint32_t alignment = 8, size = 8;
        if (result_type(type)) size = result_storage_size(type, &alignment);
        else if (record_type(type)) {
            size = record_of(type)->size;
            alignment = record_of(type)->alignment;
        }
        result = allocate_application(p, constant(p, VT_USIZE, size), alignment, "thread results", line(p));
        if (indirect_result(type)) copy_bytes(p, result, value, size);
        else store_field(p, result, &(VField){.type = type}, value);
    }
    if (offset) native_call(p, "free", VT_VOID, &context, 1, 1);
    count_worker(p, -1);
    emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}
