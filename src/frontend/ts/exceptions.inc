/* A throw branches directly to a local catch. Calls crossing a try boundary
 * guard their dynamic extent, so intervening TS functions can release their
 * locals and return to the handler without unwinding native stack frames. */
static bool block(TsParser *p);

static void propagate_throw(TsParser *p) {
    if (p->handler) {
        release_locals(p, p->handler->first_local);
        branch(p, OP_JMP, WIRE_NONE, p->handler->end);
    } else {
        release_locals(p, 0);
        uint8_t type = p->core->ret_type.base;
        uint16_t dummy = type == TY_VOID ? WIRE_NONE : constant(p, value_flags(type), 0);
        emit(p, OP_RET, value_flags(type), 0, dummy, WIRE_NONE, 0);
    }
}

static void begin_throwing_call(TsParser *p) {
    if (p->handler) runtime_call(p, CF_STR_LIT("__cf_ts_guard"), TY_VOID, NULL, 0);
}

static void end_throwing_call(TsParser *p) {
    if (!p->has_handlers) return;
    TsValue guarded = ts_value(TY_BOOL, constant(p, FLAG_BOOL, p->handler != NULL));
    TsValue pending = runtime_call(p, CF_STR_LIT("__cf_ts_pending"), TY_BOOL, &guarded, 1);
    uint32_t ok = label(p);
    branch(p, OP_BRZ, pending.wire, ok);
    propagate_throw(p);
    branch(p, OP_LABEL, WIRE_NONE, ok);
}

static void lower_throw(TsParser *p, TsToken tok) {
    if (p->lex.token.line != tok.line) cf_die(tok.line, "TypeScript: line break after throw");
    TsValue value;
    bool construct = take(p, TS_NEW);
    if (construct || (cf_str_eq(p->lex.token.text, CF_STR_LIT("Error")) &&
                      !variable(p, CF_STR_LIT("Error")) && !find_binding(p->file, CF_STR_LIT("Error")))) {
        if (variable(p, CF_STR_LIT("Error")) || find_function(p->file, CF_STR_LIT("Error")) >= 0)
            cf_die(tok.line, "TypeScript: throw requires the built-in Error");
        expect_word(p, "Error");
        expect(p, '(', "'(' after Error");
        TsValue message = p->lex.token.kind == ')' ? ascii_literal(p, CF_STR_LIT("")) :
                          coerce(p, tok.line, TS_TYPE_STRING, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after error message");
        if (!p->has_handlers) {
            syntax_end(p);
            runtime_call(p, CF_STR_LIT("__cf_ts_throw_error"), TY_VOID, &message, 1);
            return;
        }
        value = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
        set_property(p, value, ascii_literal(p, CF_STR_LIT("name")), ascii_literal(p, CF_STR_LIT("Error")), tok.line);
        set_property(p, value, ascii_literal(p, CF_STR_LIT("message")), message, tok.line);
    } else value = coerce(p, tok.line, TS_TYPE_ANY, expression(p, 1));
    syntax_end(p);
    TsValue args[] = {value, ts_value(TY_BOOL, constant(p, FLAG_BOOL, p->handler != NULL))};
    runtime_call(p, CF_STR_LIT("__cf_ts_raise"), TY_VOID, args, 2);
    propagate_throw(p);
}

static bool lower_try(TsParser *p) {
    TsControl handler = {.first_local = p->local_count, .end = label(p), .outer = p->handler};
    p->handler = &handler;
    bool returns = block(p);
    p->handler = handler.outer;
    uint32_t done = label(p);
    if (!returns) branch(p, OP_JMP, WIRE_NONE, done);
    branch(p, OP_LABEL, WIRE_NONE, handler.end);
    expect(p, TS_CATCH, "'catch' after try block");
    TsValue error = runtime_call(p, CF_STR_LIT("__cf_ts_catch"), TS_TYPE_ANY, NULL, 0);
    if (take(p, '(')) {
        TsToken name = name_token(p);
        if (take(p, ':') && !take_word(p, CF_STR_LIT("any")) && !take_word(p, CF_STR_LIT("unknown")))
            cf_die(name.line, "TypeScript: expected any or unknown for a catch binding");
        expect(p, ')', "')' after catch binding");
        add_local(p, name, TS_TYPE_ANY, false);
        write_slot(p, error, p->locals[p->local_count - 1].slot);
    } else release_value(p, error);
    bool caught_returns = block(p);
    if (!caught_returns) release_locals(p, handler.first_local);
    p->local_count = handler.first_local;
    if (p->lex.token.kind == TS_FINALLY) cf_die(p->lex.token.line, "TypeScript: finally is unsupported");
    if (!returns) branch(p, OP_LABEL, WIRE_NONE, done);
    return returns && caught_returns;
}
