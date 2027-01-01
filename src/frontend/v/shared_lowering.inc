/* Shared arguments carry only the payload address. The preceding pointer
 * names the lock, so a boxed interface can use its implementor's lock. */
/* AUDIT[BLACK] V-01 (source): bakes host sizeof(pthread_rwlock_t) into target IR (cross-compile overflow) */
enum { V_LOCK_BYTES = (sizeof(pthread_rwlock_t) + 15) & ~15 };

static void shared_lock_call(VParser *p, const char *name, VValue address, bool init) {
    VValue args[] = {address, constant(p, VT_POINTER, 0)};
    VValue status = native_call(p, name, VT_INT, args, init ? 2 : 1, init ? 2 : 1);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "shared lock operation failed");
}

static VValue payload_lock_slot(VParser *p, VValue data) {
    return (VValue){.type = VT_POINTER, .wire = op(p, OP_SUB, data.wire,
        constant(p, VT_USIZE, cf_type_size(abi_type(VT_POINTER))).wire)};
}

static VValue payload_lock(VParser *p, VValue data) {
    return load_field(p, payload_lock_slot(p, data), &(VField){.type = VT_POINTER});
}

/* A map lookup must see the same version of both backing arrays. Compare
 * lock addresses because a field or alias may already be locked by the
 * surrounding assignment or explicit lock block. */
static VDefer lock_map_operation(VParser *p, VValue map, bool write) {
    if (!map.shared_address) return (VDefer){0};
    VValue lock = payload_lock(p, (VValue){.type = VT_POINTER, .wire = map.shared_address - 1});
    VDefer release = {.unlock = lock.wire + 1};
    for (unsigned i = 0; i < p->defer_count; i++) {
        if (!p->defers[i].unlock) continue;
        VValue held = {.type = VT_POINTER, .wire = p->defers[i].unlock - 1};
        uint16_t same = compare(p, CC_EQ, lock, held).wire;
        if (release.skip_unlock) same = op(p, OP_OR, release.skip_unlock - 1, same);
        release.skip_unlock = same + 1;
    }
    uint32_t done = label(p);
    if (release.skip_unlock) branch(p, OP_BRNZ, release.skip_unlock - 1, done);
    shared_lock_call(p, write ? "pthread_rwlock_wrlock" : "pthread_rwlock_rdlock", lock, false);
    mark(p, done);
    return release;
}

static void unlock_shared(VParser *p, VDefer release) {
    if (!release.unlock) return;
    uint32_t done = label(p);
    if (release.skip_unlock) branch(p, OP_BRNZ, release.skip_unlock - 1, done);
    shared_lock_call(p, "pthread_rwlock_unlock", (VValue){.type = VT_POINTER, .wire = release.unlock - 1}, false);
    mark(p, done);
}

static VValue shared_payload(VParser *p, VValue value, int at) {
    if (value.shared_address)
        return (VValue){.type = VT_POINTER, .wire = value.shared_address - 1};
    VType type = value.type;
    uint32_t size = array_type(type) ? V_ARRAY_HEADER : record_type(type) ? record_of(type)->size : element_stride(type);
    uint32_t alignment = record_type(type) ? storage_alignment(type) : 8;
    if (alignment < 16) alignment = 16;
    uint32_t lock_bytes = value.shared_source ? 0 : V_LOCK_BYTES;
    uint32_t prefix = align_size(lock_bytes + cf_type_size(abi_type(VT_POINTER)), alignment);
    VValue storage = allocate_application(p, constant(p, VT_USIZE, prefix + size), alignment, "shared variables", at);
    VValue lock = storage;
    if (value.shared_source)
        lock = payload_lock(p, (VValue){.type = VT_POINTER, .wire = value.shared_source - 1});
    else
        shared_lock_call(p, "pthread_rwlock_init", lock, true);
    VValue data = record_at(p, storage, VT_POINTER, prefix);
    store_field(p, payload_lock_slot(p, data), &(VField){.type = VT_POINTER}, lock);
    if (array_type(type)) {
        VValue owner = application_allocations(p, at);
        value = copy_array_value(p, value, owner, V_RECORD_CLONE);
        store_array_binding(p, data, value, owner);
    } else {
        if (borrows_array(type)) value = transfer_array_value(p, value, application_allocations(p, at));
        store_field(p, data, &(VField){.type = type}, value);
    }
    return data;
}

static void store_shared(VParser *p, VToken name, VValue value) {
    VType target = single_pointer_target(value.type);
    if (shared_pointer(value.type)) value.shared_address = value.wire + 1;
    if (record_type(target) || array_type(target)) {
        guard_or_panic(p, value.wire, "nil shared reference");
        value.type = target;
    }
    VType type = value.type;
    if (!type || result_type(type) || type == VT_NONE)
        cf_die(name.line, "V: unsupported shared value");
    uint16_t slot = add_local(p, name, VT_POINTER, true);
    VLocal *local = &p->locals[slot];
    local->type = type;
    local->shared = true;
    local->stable_record = local->addressable_record = record_type(type);
    local->borrowed_array = array_type(type);
    local->element_ref = uses_mutable_cell(type);
    write_slot(p, slot, shared_payload(p, value, name.line));
}

static VValue shared_lock_address(VParser *p, int id) {
    return payload_lock(p, read_slot(p, VT_POINTER, id));
}

static bool shared_field_path(VType type, VLexer path, VField *result) {
    if (path.token.kind != '.') return false;
    v_advance(&path);
    VType target = single_pointer_target(type);
    if (target) type = target;
    VField field;
    if (!record_type(type) || !select_field(record_of(type), path.token, &field) || !field.shared) return false;
    if (result) *result = field;
    return true;
}

static bool lock_start(const VParser *p) {
    return kind(p) == V_NAME && (peek(p) == V_NAME || peek(p) == '{') &&
        (cf_str_eq(token(p).text, CF_STR_LIT("lock")) || cf_str_eq(token(p).text, CF_STR_LIT("rlock")));
}

static bool lock_block(VParser *p, VJoin *join) {
    bool read = cf_str_eq(token(p).text, CF_STR_LIT("rlock"));
    v_advance(&p->lex);
    unsigned base = p->defer_count, count = 0;
    VValue locks[MAX_CALL_ARGS];
    int ids[MAX_CALL_ARGS];
    uint32_t offsets[MAX_CALL_ARGS];
    uint16_t modes[MAX_CALL_ARGS];
    bool mixed = false;
    bool implicit = kind(p) == '{';
    int next = p->local;
    do {
        if (!implicit && take(p, ';')) {
            if (!lock_start(p)) cf_die(line(p), "V: expected lock or rlock");
            read = cf_str_eq(token(p).text, CF_STR_LIT("rlock"));
            mixed = true;
            v_advance(&p->lex);
        }
        int id;
        uint32_t offset = 0;
        VValue payload = {0};
        if (implicit) {
            while (next >= 0 && !p->locals[next].shared) next = p->locals[next].previous;
            if (next < 0) break;
            id = next;
            next = p->locals[next].previous;
        } else {
            VToken name = expect(p, V_NAME, "a shared variable");
            id = find_local(p, name.text);
            const VGlobal *global = id < 0 ? find_global(current_module(p), name.text) : NULL;
            if ((id >= 0 || global) && kind(p) == '.') {
                VValue object = global ? global_value(p, global) : local_value(p, id);
                if (global) id = -2 - (int)(global - globals.data);
                while (take(p, '.')) {
                    VToken member = field_selector(p, "a shared field name", NULL);
                    VType type = single_pointer_target(object.type);
                    if (!type) type = object.type;
                    VField field;
                    const VRecord *owner = record_type(type) ? select_field(record_of(type), member, &field) : NULL;
                    if (!owner) cf_die(member.line, "V: unknown lock selector");
                    check_field_access(p, owner, &field, member.line);
                    if (field.shared && kind(p) != '.') {
                        offset = field.offset + 1;
                        payload = load_field(p, object, &(VField){.type = VT_POINTER, .offset = field.offset});
                        break;
                    }
                    object = load_field(p, object, &field);
                    if (array_type(object.type) && shared_pointer(array_of(object.type).element) && take(p, '[')) {
                        VValue index = subscript_expression(p, member.line);
                        expect(p, ']', "']' after shared index");
                        guard_or_panic(p, subscript_in_bounds(p, index, array_length(p, object)), "shared index out of range");
                        payload = load_element(p, object, index);
                        offset = field.offset + 1;
                        break;
                    }
                }
                if (!payload.type) id = -1;
            }
            if (id == -1 && global && global->shared) {
                    payload = load_field(p, global_address(p, global), &(VField){.type = VT_POINTER});
                    id = -2 - (int)(global - globals.data);
            }
            if (!payload.type && (id < 0 || !p->locals[id].shared))
                cf_die(name.line, "V: lock requires a shared variable");
        }
        if (count == MAX_CALL_ARGS || base + count == V_MAX_DEPTH) cf_die(line(p), "V: too many locks");
        for (unsigned i = 0; i < count; i++)
            if (!offset && ids[i] == id && !offsets[i]) cf_die(line(p), "V: duplicate lock target");
        for (unsigned i = 0; i < base; i++)
            /* AUDIT[RED] V-11 (source): uint16_t locked_local wraps negative shared-global IDs -> nested lock deadlock */
            if (p->defers[i].locked_local == id + 1 && p->defers[i].locked_field == offset) cf_die(line(p), "V: nested lock on same variable");
        ids[count] = id;
        offsets[count] = offset;
        uint16_t mode = constant(p, VT_BOOL, read).wire;
        VValue address = payload.type ? payload_lock(p, payload) : shared_lock_address(p, id);
        /* Acquire multiple locks in address order even when two callers
         * pass their arguments in different orders. */
        for (unsigned i = 0; i < count; i++) {
            VValue a = locks[i], b = address;
            uint16_t less = compare(p, CC_LT, a, b).wire;
            uint16_t previous = modes[i];
            modes[i] = emit(p, OP_MUX, FLAG_PURE, 0, previous, mode, less, 0);
            mode = emit(p, OP_MUX, FLAG_PURE, 0, mode, previous, less, 0);
            locks[i].wire = emit(p, OP_MUX, FLAG_PURE, 0, a.wire, b.wire, less, 0);
            address.wire = emit(p, OP_MUX, FLAG_PURE, 0, b.wire, a.wire, less, 0);
        }
        modes[count] = mode;
        locks[count++] = address;
    } while (implicit || kind(p) == ';' || take(p, ','));
    /* Aliased parameters share one acquisition. A writer takes precedence
     * over readers of the same payload. */
    for (unsigned i = count; mixed && i > 1; i--) {
        unsigned j = i - 2;
        uint16_t same = compare(p, CC_EQ, locks[j], locks[j + 1]).wire;
        uint16_t both = op(p, OP_AND, modes[j], modes[j + 1]);
        modes[j] = emit(p, OP_MUX, FLAG_PURE, 0, both, modes[j], same, 0);
    }
    for (unsigned i = 0; i < count; i++) {
        uint16_t duplicate = i ? compare(p, CC_EQ, locks[i - 1], locks[i]).wire : WIRE_NONE;
        uint32_t skip = label(p);
        if (i) branch(p, OP_BRNZ, duplicate, skip);
        if (mixed) {
            uint32_t write = label(p), done = label(p);
            branch(p, OP_BRZ, modes[i], write);
            shared_lock_call(p, "pthread_rwlock_rdlock", locks[i], false);
            jump(p, done);
            mark(p, write);
            shared_lock_call(p, "pthread_rwlock_wrlock", locks[i], false);
            mark(p, done);
        } else {
            shared_lock_call(p, read ? "pthread_rwlock_rdlock" : "pthread_rwlock_wrlock", locks[i], false);
        }
        mark(p, skip);
        p->defers[p->defer_count++] = (VDefer){.unlock = locks[i].wire + 1,
            .locked_local = ids[i] + 1, .locked_field = offsets[i], .skip_unlock = i ? duplicate + 1 : 0};
    }
    bool exits = block(p, join);
    if (!exits) emit_defers(p, base);
    p->defer_count = base;
    return exits;
}
