/* Only execSync uses a shell. The spawn helpers pass an argv vector. */
enum TsChildMethod { CHILD_EXEC_SYNC, CHILD_SPAWN_SYNC, CHILD_SPAWN };
static const char *const child_methods[] = {
    [CHILD_EXEC_SYNC] = "execSync", [CHILD_SPAWN_SYNC] = "spawnSync", [CHILD_SPAWN] = "spawn",
};

static TsValue parse_child_call(TsParser *p, uint32_t method, int line) {
    TsValue args[5];
    expect(p, '(', "'(' before child_process arguments");
    args[0] = coerce(p, line, TS_TYPE_STRING, expression(p, 1));
    for (unsigned i = 1; i < 3; i++) {
        if ((i == 1 && method == CHILD_EXEC_SYNC) || !take(p, ',') || p->lex.token.kind == ')')
            args[i] = empty_value(p, false);
        else args[i] = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    }
    take(p, ',');
    expect(p, ')', "')' after child_process arguments");
    args[3] = (TsValue){TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, method == CHILD_EXEC_SYNC)};
    args[4] = (TsValue){TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, method != CHILD_SPAWN)};
    if (method == CHILD_EXEC_SYNC) begin_throwing_call(p);
    TsValue result = call_builtin(p, CF_STR_LIT("__cf_ts_child_run"), TS_TYPE_ANY, args, 5);
    if (method == CHILD_EXEC_SYNC) end_throwing_call(p);
    return result;
}

static void emit_listener(TsParser *p, TsValue arg);

static TsValue child_listener(TsParser *p, TsValue receiver, int line) {
    TsValue args[2];
    args[0] = coerce(p, line, TS_TYPE_ANY, receiver);
    args[1] = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    expect(p, ',', "',' before event listener");
    TsValue data = runtime_call(p, CF_STR_LIT("__cf_ts_child_event"), TS_TYPE_ANY, args, 2);
    release_value(p, args[1]);
    TsValue check[] = {data, empty_value(p, false)};
    TsValue absent = runtime_call(p, CF_STR_LIT("__cf_ts_any_equal"), TY_BOOL, check, 2);
    uint32_t done = label(p);
    /* Undefined is immortal. A present payload is consumed by the listener. */
    branch(p, OP_BRNZ, absent.wire, done);
    emit_listener(p, data);
    branch(p, OP_LABEL, WIRE_NONE, done);
    take(p, ',');
    expect(p, ')', "')' after listener");
    return args[0];
}
