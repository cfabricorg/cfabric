/* Each iteration gets fresh bindings. The iterator is a hidden owning local
 * outside the loop body, including across continue and exceptional exits. */
static void iteration_binding(TsParser *p, TsToken name, TsValue item, bool read_only) {
    add_local(p, name, TS_TYPE_ANY, read_only);
    TsLocal *local = &p->locals[p->local_count - 1];
    write_slot(p, item, local->slot);
    share_local(p, local);
}

static bool lower_iteration(TsParser *p, bool async) {
    TsLexer start = p->lex;
    bool read_only = take(p, TS_CONST);
    bool declare = read_only || take(p, TS_LET) || take(p, TS_VAR);
    if (!declare && p->lex.token.kind != TS_NAME) return false;
    TsLexer names = p->lex;
    if (p->lex.token.kind == '[' || p->lex.token.kind == '{') skip_pattern(p);
    else take(p, TS_NAME);
    bool keys = !async && take(p, TS_IN);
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
    TsLoopSites sites = reserve_sites(p);
    TsControl loop = {.first_local = p->local_count, .step = label(p), .end = label(p), .outer = p->control, .sites = sites};
    branch(p, OP_LABEL, WIRE_NONE, loop.step);
    iterator = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
    begin_throwing_call(p);
    TsValue item = runtime_call(p, CF_STR_LIT("__cf_ts_advance"), TS_TYPE_ANY, &iterator, 1);
    end_throwing_call(p);
    branch(p, OP_BRZ, item.wire, loop.end);
    if (async) item = await_value(p, item, names.token.line);

    TsLexer body = p->lex;
    p->lex = names;
    if (p->lex.token.kind == '[' || p->lex.token.kind == '{') {
        bind_pattern(p, item, declare, read_only);
        release_value(p, item);
    } else if (start.token.kind == TS_VAR && find_local(p, names.token.text)) assign_local(p, names.token, item);
    else if (declare) iteration_binding(p, name_token(p), item, read_only);
    else assign_local(p, name_token(p), item);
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
