enum { V_MAX_SELECT_ARMS = 32 };

typedef struct {
    VValue channel, item;
    VToken binding;
    VLexer body, destination;
    uint32_t entry, closed;
    int line;
} VSelectArm;

static VSelectArm read_select_arm(VParser *p) {
    VSelectArm arm = {.line = line(p)};
    if (kind(p) == V_NAME && peek(p) == V_DECLARE) {
        arm.binding = expect(p, V_NAME, "a channel receive binding");
        expect(p, V_DECLARE, "':=' after channel receive binding");
    } else if (kind(p) == V_NAME) {
        VLexer after = p->lex;
        v_advance(&after);
        if (assignment_path(&after) && after.token.kind == '=') {
            arm.destination = p->lex;
            p->lex = after;
            v_advance(&p->lex);
        }
    }
    bool receive = arm.binding.kind || arm.destination.token.kind || kind(p) == V_ARROW;
    if (receive) expect(p, V_ARROW, "'<-' for a select receive");
    arm.channel = expression(p, 2);
    if (!channel_type(arm.channel.type)) {
        if (receive || kind(p) != '{' || !integer_width(underlying(arm.channel.type)))
            cf_die(arm.line, "V: select requires a channel or duration");
        arm.channel = coerce(p, VT_I64, arm.channel, arm.line, false);
    } else if (!receive) {
        expect(p, V_ARROW, "'<-' for a select send");
        VType element = channel_of(arm.channel.type)->element;
        arm.item = coerce(p, element, typed_expression(p, 1, element), arm.line, false);
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected a select arm body");
    arm.body = p->lex;
    skip_block(&p->lex);
    arm.entry = label(p);
    return arm;
}

static void bind_select_receive(VParser *p, const VSelectArm *arm, VValue value) {
    if (arm->binding.kind) store_local(p, arm->binding, false, value);
    else if (arm->destination.token.kind) {
        /* Evaluate the lvalue only once this receive arm has won. */
        p->lex = arm->destination;
        assignment_with_value(p, V_ASSIGN_STATEMENT, value);
    }
}

static bool lower_select_arm(VParser *p, const VSelectArm *arm, uint32_t next, uint32_t done,
                             uint16_t closed_count, uint16_t closed_receive, unsigned index, bool blocking) {
    bool receive = !arm->item.type;
    mark(p, arm->entry);
    VJoin received = {.slot = WIRE_NONE};
    VValue status = try_channel_operation(p, arm->channel, arm->item, receive ? &received : NULL, !blocking, blocking, arm->line);
    uint32_t ready = label(p);
    branch(p, OP_BRZ, status.wire, ready);
    if (closed_count != WIRE_NONE) {
        VValue closed = compare(p, CC_EQ, status, constant(p, channel_state_type, V_CHANNEL_CLOSED));
        branch(p, OP_BRZ, closed.wire, next);
        VValue count = read_slot(p, VT_INT, closed_count);
        write_slot(p, closed_count, int_op(p, OP_ADD, count, constant(p, VT_INT, 1)));
        if (receive && closed_receive != WIRE_NONE) {
            branch(p, OP_BRNZ, read_slot(p, VT_INT, closed_receive).wire, next);
            write_slot(p, closed_receive, constant(p, VT_INT, index + 1));
        }
    }
    jump(p, next);
    if (closed_receive != WIRE_NONE && receive) {
        mark(p, arm->closed);
        VValue empty = default_value(p, channel_of(arm->channel.type)->element);
        store_join_value(p, &received, empty, arm->line);
    }
    mark(p, ready);
    int locals = p->local;
    if (receive) bind_select_receive(p, arm, join_value(p, received));
    p->lex = arm->body;
    bool terminates = block(p, NULL);
    p->local = locals;
    if (!terminates) jump(p, done);
    return terminates;
}

static bool select_statement(VParser *p, bool looping, uint16_t active) {
    bool stop_on_close = looping || active != WIRE_NONE;
    if (active != WIRE_NONE) write_slot(p, active, constant(p, VT_BOOL, 1));
    int at = line(p);
    v_advance(&p->lex);
    expect(p, '{', "'{' after select");
    VSelectArm arms[V_MAX_SELECT_ARMS];
    unsigned count = 0;
    VValue duration = {0};
    VLexer fallback = {0};
    while (kind(p) != V_ELSE && kind(p) != '}') {
        if (count == V_MAX_SELECT_ARMS) cf_die(at, "V: too many select arms");
        VSelectArm arm = read_select_arm(p);
        if (channel_type(arm.channel.type)) arms[count++] = arm;
        else {
            if (duration.type) cf_die(arm.line, "V: duplicate select timeout");
            duration = arm.channel;
            fallback = arm.body;
        }
        take(p, ';');
    }
    bool blocking = !take(p, V_ELSE);
    if (!blocking) {
        if (duration.type) cf_die(at, "V: select cannot combine else and timeout");
        fallback = p->lex;
        if (kind(p) != '{') cf_die(line(p), "V: expected a select else body");
        skip_block(&p->lex);
    }
    expect(p, '}', "'}' after select");
    VLexer after = p->lex;
    if (!count) {
        if (blocking && !duration.type) cf_die(at, "V: select needs a channel arm");
        if (duration.type) {
            VValue start = monotonic_ns(p);
            uint32_t poll = label(p), ready = label(p);
            mark(p, poll);
            branch(p, OP_BRNZ, timeout_expired(p, start, duration).wire, ready);
            channel_pause(p);
            jump(p, poll);
            mark(p, ready);
        }
        p->lex = fallback;
        bool ends = block(p, NULL);
        p->lex = after;
        return ends;
    }
    if (!stop_on_close && blocking && count == 1 && !arms[0].item.type) {
        VSelectArm arm = arms[0];
        uint32_t timeout = label(p), done = label(p);
        VValue value = receive_channel(p, arm.channel, false, arm.line, duration, timeout);
        int locals = p->local;
        bind_select_receive(p, &arm, value);
        p->lex = arm.body;
        bool ends = block(p, NULL);
        p->local = locals;
        if (duration.type) {
            if (!ends) jump(p, done);
            mark(p, timeout);
            p->lex = fallback;
            ends &= block(p, NULL);
            mark(p, done);
        }
        p->lex = after;
        return ends;
    }
    VValue start = duration.type ? monotonic_ns(p) : (VValue){0};
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    VValue limit = constant(p, VT_INT, count);
    uint16_t closed_count = WIRE_NONE, closed_receive = WIRE_NONE;
    if (blocking || stop_on_close) closed_count = typed_slot(p, VT_INT);
    if (blocking && !stop_on_close) {
        closed_receive = typed_slot(p, VT_INT);
        for (unsigned i = 0; i < count; i++) {
            if (!arms[i].item.type) arms[i].closed = label(p);
        }
    }
    uint16_t remaining = typed_slot(p, VT_INT), cursor = typed_slot(p, VT_INT);
    if (count > 1) {
        uint32_t offset = reserve_global_storage(VT_U32, 4, at);
        uint16_t seed = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset);
        uint16_t turn = emit(p, OP_ATOMIC_RMW, 0, MEM_U32, seed, one.wire, WIRE_NONE,
                             ATOMIC_RELAXED | (ATOMIC_RMW_ADD << ATOMIC_ORDER_BITS));
        write_slot(p, cursor, (VValue){.type = VT_INT, .wire = op(p, OP_UMOD, turn, limit.wire)});
    } else {
        write_slot(p, cursor, zero);
    }
    uint32_t scan = label(p), dispatch = label(p), next = label(p), done = label(p);
    mark(p, scan);
    write_slot(p, remaining, limit);
    if (closed_count != WIRE_NONE) write_slot(p, closed_count, zero);
    if (closed_receive != WIRE_NONE) write_slot(p, closed_receive, zero);
    mark(p, dispatch);
    VValue current = read_slot(p, VT_INT, cursor);
    for (unsigned i = 0; i + 1 < count; i++) {
        VValue selected = compare(p, CC_EQ, current, constant(p, VT_INT, i));
        branch(p, OP_BRNZ, selected.wire, arms[i].entry);
    }
    jump(p, arms[count - 1].entry);
    bool terminates = true;
    for (unsigned i = 0; i < count; i++)
        terminates &= lower_select_arm(p, &arms[i], next, done, closed_count, closed_receive, i, blocking);
    mark(p, next);
    VValue offset = int_op(p, OP_ADD, read_slot(p, VT_INT, cursor), one);
    write_slot(p, cursor, int_op(p, OP_SMOD, offset, limit));
    VValue left = int_op(p, OP_SUB, read_slot(p, VT_INT, remaining), one);
    write_slot(p, remaining, left);
    branch(p, OP_BRNZ, left.wire, dispatch);
    if (blocking && !stop_on_close) {
        VValue choice = read_slot(p, VT_INT, closed_receive);
        for (unsigned i = 0; i < count; i++) {
            if (arms[i].item.type) continue;
            VValue selected = compare(p, CC_EQ, choice, constant(p, VT_INT, i + 1));
            branch(p, OP_BRNZ, selected.wire, arms[i].closed);
        }
    }
    if (closed_count != WIRE_NONE) {
        /* A for-select stops after the last channel closes without
         * running a receive arm for a closed channel. */
        VValue all_closed = compare(p, CC_EQ, read_slot(p, VT_INT, closed_count), limit);
        if (active != WIRE_NONE) {
            uint32_t open = label(p);
            branch(p, OP_BRZ, all_closed.wire, open);
            write_slot(p, active, constant(p, VT_BOOL, 0));
            jump(p, done);
            mark(p, open);
        } else {
            branch(p, OP_BRNZ, all_closed.wire, looping ? p->loop->end : done);
        }
    }
    /* AUDIT[ORANGE] V-18 (source): blocking multi-arm select lowers to busy-poll spin loop */
    if (blocking) {
        uint32_t timeout = label(p);
        if (duration.type) branch(p, OP_BRNZ, timeout_expired(p, start, duration).wire, timeout);
        channel_pause(p);
        jump(p, scan);
        if (duration.type) {
            mark(p, timeout);
            p->lex = fallback;
            block(p, NULL);
        }
        terminates = false;
    } else {
        p->lex = fallback;
        terminates &= block(p, NULL);
    }
    p->lex = after;
    mark(p, done);
    return terminates;
}
