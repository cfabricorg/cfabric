/* A buffered host operation invokes its handler inside the caller. Captured
 * locals keep their original slots. Return and loop control stay inside the
 * callback; the returned value of an event listener is discarded. */
static void emit_listener(TsParser *p, TsValue arg) {
    TsToken param = {0};
    uint8_t type = TS_TYPE_ANY;
    if (take(p, '(')) {
        if (p->lex.token.kind != ')') {
            param = name_token(p);
            if (take(p, ':')) type = parse_type(p, false, false, false);
            take(p, ',');
        }
        expect(p, ')', "')' after callback parameter");
        if (take(p, ':')) parse_type(p, true, false, false);
    } else {
        param = name_token(p);
        if (p->lex.token.kind != TS_ARROW) {
            int id = find_function(p->file, param.text);
            if (id < 0) cf_die(param.line, "TypeScript: expected a function or arrow callback");
            TsSignature sig = call_signature(OP_CORE_CALL, id);
            if (sig.count > 1) cf_die(param.line, "TypeScript: listener takes at most one argument");
            if (functions[id].rest) {
                TsValue list = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
                append_array_item(p, list, arg, param.line);
                arg = list;
            } else if (sig.count) arg = coerce(p, param.line, g_cf.param_types[sig.param_offset].base, arg);
            begin_throwing_call(p);
            TsValue result = emit_call(p, OP_CORE_CALL, id, sig, &arg);
            release_value(p, arg);
            end_throwing_call(p);
            release_value(p, result);
            return;
        }
    }
    expect(p, TS_ARROW, "'=>' after callback parameter");
    enter(p);
    TsControl callback = {.first_local = p->local_count, .end = label(p), .outer = p->callback};
    TsControl *loop = p->control;
    p->control = NULL;
    p->callback = &callback;
    if (param.kind) {
        arg = coerce(p, param.line, type, arg);
        add_local(p, param, type, false);
        write_slot(p, arg, p->locals[p->local_count - 1].slot);
    } else release_value(p, arg);
    bool returns = false;
    if (p->lex.token.kind == '{') returns = block(p);
    else if (p->lex.token.kind == TS_CONSOLE) console_log(p);
    else release_value(p, materialize(p, expression(p, 1)));
    if (!returns) release_locals(p, callback.first_local);
    branch(p, OP_LABEL, WIRE_NONE, callback.end);
    p->local_count = callback.first_local;
    p->callback = callback.outer;
    p->control = loop;
    p->depth--;
}
