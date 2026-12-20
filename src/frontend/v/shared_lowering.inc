/* A shared argument carries the address of the payload. Keep the rwlock
 * adjacent so calls and workers use the same lock without a second ABI slot. */
enum { V_LOCK_BYTES = (sizeof(pthread_rwlock_t) + 15) & ~15 };

static void shared_lock_call(VParser *p, const char *name, VValue address, bool init) {
    VValue args[] = {address, constant(p, VT_POINTER, 0)};
    VValue status = native_call(p, name, VT_INT, args, init ? 2 : 1, init ? 2 : 1);
    guard_or_panic(p, compare(p, CC_EQ, status, constant(p, VT_INT, 0)).wire, "shared lock operation failed");
}

static void store_shared(VParser *p, VToken name, VValue value) {
    VType target = single_pointer_target(value.type);
    if (record_type(target)) value.type = target;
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
    uint32_t size = array_type(type) ? V_ARRAY_HEADER : record_type(type) ? record_of(type)->size : element_stride(type);
    VValue lock = allocate_application(p, constant(p, VT_USIZE, V_LOCK_BYTES + size), 16, "shared variables", name.line);
    shared_lock_call(p, "pthread_rwlock_init", lock, true);
    VValue data = record_at(p, lock, VT_POINTER, V_LOCK_BYTES);
    if (array_type(type)) {
        VValue owner = application_allocations(p, name.line);
        value = copy_array_value(p, value, owner, V_RECORD_CLONE);
        store_array_binding(p, data, value, owner);
    } else {
        if (borrows_array(type)) value = transfer_array_value(p, value, application_allocations(p, name.line));
        store_field(p, data, &(VField){.type = type}, value);
    }
    write_slot(p, slot, data);
}

static VValue shared_lock_address(VParser *p, int id) {
    VValue address = read_slot(p, VT_POINTER, id);
    address.wire = op(p, OP_SUB, address.wire, constant(p, VT_USIZE, V_LOCK_BYTES).wire);
    return address;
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
        if (implicit) {
            while (next >= 0 && !p->locals[next].shared) next = p->locals[next].previous;
            if (next < 0) break;
            id = next;
            next = p->locals[next].previous;
        } else {
            VToken name = expect(p, V_NAME, "a shared variable");
            id = find_local(p, name.text);
            if (id < 0 || !p->locals[id].shared) cf_die(name.line, "V: lock requires a shared variable");
        }
        if (count == MAX_CALL_ARGS || base + count == V_MAX_DEPTH) cf_die(line(p), "V: too many locks");
        for (unsigned i = 0; i < count; i++)
            if (ids[i] == id) cf_die(line(p), "V: duplicate lock target");
        for (unsigned i = 0; i < base; i++)
            if (p->defers[i].locked_local == id + 1) cf_die(line(p), "V: nested lock on same variable");
        ids[count] = id;
        uint16_t mode = constant(p, VT_BOOL, read).wire;
        VValue address = shared_lock_address(p, id);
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
            .locked_local = ids[i] + 1, .skip_unlock = i ? duplicate + 1 : 0};
    }
    bool exits = block(p, join);
    if (!exits) emit_defers(p, base);
    p->defer_count = base;
    return exits;
}
