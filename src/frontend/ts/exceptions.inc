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
    if (p->lex.token.line != tok.line) ts_die(tok.line, "line break after throw");
    TsValue value = coerce(p, tok.line, TS_TYPE_ANY, expression(p, 1));
    syntax_end(p);
    TsValue args[] = {value, ts_value(TY_BOOL, constant(p, FLAG_BOOL, p->handler != NULL))};
    runtime_call(p, CF_STR_LIT("__cf_ts_raise"), TY_VOID, args, 2);
    propagate_throw(p);
}

static bool lower_catch(TsParser *p) {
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
            ts_die(name.line, "expected any or unknown for a catch binding");
        expect(p, ')', "')' after catch binding");
        unsigned outer = p->scope_start;
        p->scope_start = p->local_count;
        add_local(p, name, TS_TYPE_ANY, false);
        p->scope_start = outer;
        write_slot(p, error, p->locals[p->local_count - 1].slot);
    } else release_value(p, error);
    bool caught_returns = block(p);
    if (!caught_returns) release_locals(p, handler.first_local);
    p->local_count = handler.first_local;
    if (!returns) branch(p, OP_LABEL, WIRE_NONE, done);
    return returns && caught_returns;
}

typedef struct TsFinally {
    TsLexer body;
    TsControl *handler, *control;
    unsigned first;
    struct TsFinally *outer;
} TsFinally;

/* Return, break and continue bypass the normal join. Replay only the
 * finalizers whose protected regions the transfer actually leaves. */
/* AUDIT[RED] TS-10 (source): finally early return/throw/break leaks try-scope locals & error */
static bool run_cleanups(TsParser *p, const TsControl *target) {
    for (TsFinally *f = p->cleanup; f; f = f->outer) {
        if (target) {
            TsControl *outer = f->control;
            while (outer && outer != target) outer = outer->outer;
            if (!outer) break;
        }
        TsParser copy = *p;
        copy.lex = f->body;
        copy.handler = f->handler;
        copy.control = f->control;
        copy.cleanup = f->outer;
        copy.local_count = f->first;
        if (block(&copy)) return true;
    }
    return false;
}

static bool lower_try(TsParser *p) {
    TsLexer start = p->lex;
    skip_body(p);
    bool caught = take(p, TS_CATCH);
    if (caught) {
        if (take(p, '(')) {
            skip_to_closing(p, '(', ')');
            expect(p, ')', "')' after catch binding");
        }
        skip_body(p);
    }
    bool cleanup = take(p, TS_FINALLY);
    TsFinally f = {p->lex, p->handler, p->control, p->local_count, p->cleanup};
    p->lex = start;
    if (!cleanup) return lower_catch(p);

    TsControl handler = {.first_local = p->local_count, .end = label(p), .outer = p->handler};
    p->cleanup = &f;
    p->handler = &handler;
    bool returns = caught ? lower_catch(p) : block(p);
    p->handler = f.handler;
    p->cleanup = f.outer;
    expect(p, TS_FINALLY, "'finally' after protected block");
    uint32_t normal = label(p);
    if (!returns) branch(p, OP_JMP, WIRE_NONE, normal);
    branch(p, OP_LABEL, WIRE_NONE, handler.end);
    TsValue error = runtime_call(p, CF_STR_LIT("__cf_ts_catch"), TS_TYPE_ANY, NULL, 0);
    if (!block(p)) {
        TsValue args[] = {error, ts_value(TY_BOOL, constant(p, FLAG_BOOL, p->handler != NULL))};
        runtime_call(p, CF_STR_LIT("__cf_ts_raise"), TY_VOID, args, 2);
        propagate_throw(p);
    }
    if (returns) return true;
    branch(p, OP_LABEL, WIRE_NONE, normal);
    p->lex = f.body;
    return block(p);
}
