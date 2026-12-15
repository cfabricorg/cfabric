/* Each iteration gets fresh bindings. The iterator is a hidden owning local
 * outside the loop body, including across continue and exceptional exits. */
static void iteration_binding(TsParser *p, TsToken name, TsValue item, bool read_only) {
    add_local(p, name, TS_TYPE_ANY, read_only);
    TsLocal *local = &p->locals[p->local_count - 1];
    write_slot(p, item, local->slot);
    share_local(p, local);
}

static bool lower_iteration(TsParser *p) {
    TsLexer start = p->lex;
    bool read_only = take(p, TS_CONST);
    if (!read_only && !take(p, TS_LET) && !take(p, TS_VAR)) return false;
    TsLexer names = p->lex;
    bool unpack = take(p, '[');
    if (unpack) {
        skip_to_closing(p, '[', ']');
        expect(p, ']', "']' after loop bindings");
    } else take(p, TS_NAME);
    bool keys = take(p, TS_IN);
    if (!keys && !take_word(p, CF_STR_LIT("of"))) {
        p->lex = start;
        return false;
    }
    TsValue source = coerce(p, names.token.line, TS_TYPE_ANY, expression(p, 1));
    expect(p, ')', "')' after iterable");
    if (keys) source = call_builtin(p, CF_STR_LIT("__cf_ts_for_keys"), TS_TYPE_ANY, &source, 1);
    TsValue iterator = throwing_builtin(p, CF_STR_LIT("__cf_ts_iterator"), TS_TYPE_ANY, &source, 1);
    unsigned first = p->local_count;
    uint16_t index = slot(p, TS_TYPE_ANY);
    write_slot(p, iterator, index);
    p->locals[p->local_count++] = (TsLocal){.slot = index, .type = TS_TYPE_ANY, .read_only = true};
    TsControl loop = {.first_local = p->local_count, .step = label(p), .end = label(p), .outer = p->control};
    branch(p, OP_LABEL, WIRE_NONE, loop.step);
    iterator = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
    TsValue item = runtime_call(p, CF_STR_LIT("__cf_ts_advance"), TS_TYPE_ANY, &iterator, 1);
    branch(p, OP_BRZ, item.wire, loop.end);

    TsLexer body = p->lex;
    p->lex = names;
    if (take(p, '[')) {
        unsigned i = 0;
        while (!take(p, ']')) {
            if (take(p, ',')) { i++; continue; }
            TsToken name = name_token(p);
            TsValue args[] = {item, coerce(p, name.line, TS_TYPE_ANY, number_value(p, i++))};
            TsValue value = runtime_call(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
            release_value(p, args[1]);
            iteration_binding(p, name, value, read_only);
            if (!take(p, ',')) {
                expect(p, ']', "']' after loop bindings");
                break;
            }
        }
        release_value(p, item);
    } else iteration_binding(p, name_token(p), item, read_only);
    p->lex = body;
    p->control = &loop;
    if (!statement(p)) {
        release_locals(p, loop.first_local);
        branch(p, OP_JMP, WIRE_NONE, loop.step);
    }
    p->control = loop.outer;
    branch(p, OP_LABEL, WIRE_NONE, loop.end);
    p->local_count = loop.first_local;
    release_locals(p, first);
    p->local_count = first;
    return true;
}
