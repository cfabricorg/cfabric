/* A native generator has a factory and a resumable callback. Its callback
 * borrows the previous frame, an empty next frame and the input to next().
 * Frame element zero is the continuation number, followed by the live
 * locals in slot order, including shared cells and hidden loop iterators. */
static void save_frame(TsParser *p, TsValue frame, uint32_t state) {
    int line = p->lex.token.line;
    append_array_item(p, frame, number_value(p, state), line);
    for (unsigned i = 0; i < p->local_count; i++) {
        TsLocal local = p->locals[i];
        if (local.type == TS_TYPE_HANDLE) ts_die(line, "cannot suspend a borrowed NativeHandle");
        uint8_t type = local.cell ? TS_TYPE_ANY : local.type;
        TsValue value = ts_value(type, read_slot(p, type, local.slot));
        append_array_item(p, frame, retain_value(p, value), line);
    }
}

static TsValue generator_factory(TsParser *p) {
    uint32_t id = callback_core(p, p->lex, 0);
    closures[id].resume = true;
    functions[id].has_var = functions[p->core - g_cf.cores].has_var;
    functions[id].has_closures = p->has_closures;
    functions[id].class_id = p->method_class;
    if (p->local_count > sizeof(captures)/sizeof(*captures) - capture_count)
        ts_die(p->lex.token.line, "too many captured bindings");
    memcpy(captures + capture_count, p->locals, p->local_count * sizeof(*captures));
    closures[id].count = p->local_count;
    capture_count += p->local_count;
    TsValue frame = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    save_frame(p, frame, 0);
    uint16_t code = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)id);
    TsValue args[] = {ts_value(TS_TYPE_ANY, code), frame};
    TsValue result = runtime_call(p, CF_STR_LIT("__cf_ts_generator"), TS_TYPE_ANY, args, 2);
    release_value(p, frame);
    return result;
}

/* Interleave the dispatch tests and continuations. A failed test jumps
 * straight to the next test, bypassing all earlier body side effects. */
static void resume_frame(TsParser *p) {
    int line = p->lex.token.line;
    if (p->resume_index) branch(p, OP_LABEL, WIRE_NONE, p->resume_label);
    TsValue state = coerce(p, line, TY_F64, callback_item(p, 0, 0));
    uint16_t match = compare(p, TS_EQ, state, number_value(p, p->resume_index++));
    p->resume_label = label(p);
    branch(p, OP_BRZ, match, p->resume_label);
    for (unsigned i = 0; i < p->local_count; i++) {
        TsLocal local = p->locals[i];
        uint8_t type = local.cell ? TS_TYPE_ANY : local.type;
        write_slot(p, coerce(p, line, type, callback_item(p, 0, i+1)), local.slot);
    }
}

static void suspend_generator(TsParser *p, TsValue value) {
    if (!p->generator_body) ts_die(p->lex.token.line, "yield outside a generator");
    if (p->cleanup || p->callback) ts_die(p->lex.token.line, "cannot suspend across a cleanup or callback");
    value = coerce(p, p->lex.token.line, TS_TYPE_ANY, value);
    save_frame(p, ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 1)), p->resume_index);
    release_locals(p, 0);
    emit(p, OP_RET, 0, 0, value.wire, WIRE_NONE, 0);
    resume_frame(p);
}

/* Unlike for-of, yield* must preserve the delegate's completion value.
 * Use the same next(input) result as an explicit iterator call. */
static TsValue delegate_yield(TsParser *p) {
    int line = p->lex.token.line;
    TsValue source = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    TsValue iterator = throwing_builtin(p, CF_STR_LIT("__cf_ts_iterator"), TS_TYPE_ANY, &source, 1);
    uint16_t index = slot(p, TS_TYPE_ANY), sent = slot(p, TS_TYPE_ANY);
    write_slot(p, iterator, index);
    p->locals[p->local_count++] = (TsLocal){.slot = index, .type = TS_TYPE_ANY, .read_only = true};
    write_slot(p, empty_value(p, false), sent);
    uint32_t step = label(p), end = label(p);
    branch(p, OP_LABEL, WIRE_NONE, step);
    TsValue args[] = {ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index)),
                      ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, sent))};
    begin_throwing_call(p);
    TsValue value = runtime_call(p, CF_STR_LIT("__cf_ts_iterator_next"), TS_TYPE_ANY, args, 2);
    release_value(p, args[1]);
    end_throwing_call(p);
    TsValue done = runtime_call(p, CF_STR_LIT("__cf_ts_iterator_done"), TY_BOOL, args, 1);
    branch(p, OP_BRNZ, done.wire, end);
    suspend_generator(p, value);
    write_slot(p, retain_value(p, ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 2))), sent);
    branch(p, OP_JMP, WIRE_NONE, step);
    branch(p, OP_LABEL, WIRE_NONE, end);
    release_locals(p, p->local_count-1);
    p->local_count--;
    return value;
}

/* Suspend only at boundaries where no temporary expression values need
 * to survive the return to the caller. */
static TsValue yield_expression(TsParser *p) {
    bool same_line = p->lex.previous_line == p->lex.token.line;
    if (same_line && take(p, '*')) return delegate_yield(p);
    int next = p->lex.token.kind;
    bool bare = !same_line || !next || next == ';' || next == '}' || next == ',';
    suspend_generator(p, bare ? empty_value(p, false) : expression(p, 1));
    return retain_value(p, ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 2)));
}

static TsValue local_initializer(TsParser *p, uint8_t expected) {
    if (!take(p, TS_YIELD)) return expression_for(p, 1, expected);
    return yield_expression(p);
}
