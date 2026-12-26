static TsValue callback_argument(TsParser *p, unsigned i, bool rest) {
    if (!rest) return callback_item(p, 2, i);
    TsValue args[] = {ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 2)), number_value(p, i), number_value(p, DBL_MAX)};
    return runtime_call(p, CF_STR_LIT("__cf_ts_any_slice"), TS_TYPE_ANY, args, 3);
}

static TsValue invoke_named_callback(TsParser *p, uint32_t id) {
    TsFunction *fn = &functions[id];
    TsSignature sig = call_signature(OP_CORE_CALL, id);
    TsValue args[TS_MAX_PARAMS];
    unsigned first = fn->class_id ? 1 : 0;
    if (first) args[0] = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 1));
    for (unsigned i = first; i < sig.count; i++) {
        bool rest = fn->rest && i + 1 == sig.count;
        TsValue value = callback_argument(p, i-first, rest);
        if (!rest && i >= fn->required)
            value = apply_default(p, value, defaults[fn->first_default+i-fn->required], args+first);
        args[i] = coerce(p, p->lex.token.line, g_cf.param_types[sig.param_offset+i].base, value);
    }
    if (fn->async) runtime_call(p, CF_STR_LIT("__cf_ts_guard"), TY_VOID, NULL, 0);
    TsValue result = emit_call(p, OP_CORE_CALL, id, sig, args);
    for (unsigned i = first; i < sig.count; i++) release_value(p, args[i]);
    if (fn->async) return runtime_call(p, CF_STR_LIT("__cf_ts_finish_async"), TS_TYPE_ANY, &result, 1);
    end_throwing_call(p);
    return result;
}

static void bind_receiver(TsParser *p, bool arguments) {
    for (unsigned i = 1; i <= (arguments ? 2 : 1); i++) {
        TsToken name = {i == 1 ? CF_STR_LIT("this") : CF_STR_LIT("arguments"), TS_NAME, p->lex.token.line};
        add_local(p, name, TS_TYPE_ANY, true);
        TsValue value = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, i));
        write_slot(p, retain_value(p, value), p->locals[p->local_count-1].slot);
    }
}

static void lower_resume(TsParser *p, TsClosure info) {
    p->generator_body = true;
    p->resume_index = 0;
    for (unsigned i = 0; i < info.count; i++) {
        TsLocal local = captures[info.first+i];
        local.slot = slot(p, local.cell ? TS_TYPE_ANY : local.type);
        p->locals[p->local_count++] = local;
    }
    resume_frame(p);
    hoist_js_locals(p);
    if (!block(p)) release_locals(p, 0);
    branch(p, OP_LABEL, WIRE_NONE, p->resume_label);
    emit(p, OP_RET, 0, 0, empty_value(p, false).wire, WIRE_NONE, 0);
    p->generator_body = false;
}

static void lower_closure(TsParser *p, uint32_t id) {
    TsClosure info = closures[id];
    for (unsigned i = 0; i < 3; i++) slot(p, TS_TYPE_ANY);
    TsValue result = ts_value(TY_VOID, WIRE_NONE);
    bool returns = false;
    if (info.resume) {
        lower_resume(p, info);
        returns = true;
    }
    else if (info.constructor) result = dynamic_constructor(p, info.constructor);
    else if (info.named) result = invoke_named_callback(p, info.named-1);
    else {
        TsToken inner = {0};
        bool ordinary = take(p, TS_FUNCTION) || p->lex.token.kind == '*';
        bool generator = ordinary && take(p, '*');
        if (ordinary) {
            if (p->lex.token.kind == TS_NAME) inner = name_token(p);
            bind_receiver(p, true);
        }
        type_parameters(p, true);
        bool parens = take(p, '(');
        unsigned count = 0;
        if (!parens || p->lex.token.kind != ')') {
            do {
                bool rest = take(p, TS_SPREAD);
                if (p->lex.token.kind == '{' || p->lex.token.kind == '[') {
                    TsValue arg = callback_argument(p, count++, false);
                    bind_pattern(p, arg, true, false);
                    release_value(p, arg);
                    if (take(p, ':')) parse_type(p, false, false, false);
                    continue;
                }
                TsToken param = name_token(p);
                bool optional = parens && !rest && take(p, '?');
                uint8_t type = take(p, ':') ? parse_type(p, false, false, false) : TS_TYPE_ANY;
                if (optional) {
                    if (type == TS_TYPE_HANDLE || p->lex.token.kind == '=')
                        ts_die(param.line, "invalid optional callback parameter");
                    type = TS_TYPE_ANY;
                }
                TsValue arg = callback_argument(p, count++, rest);
                arg = expression_default(p, arg);
                add_local(p, param, type, false);
                TsLocal *local = &p->locals[p->local_count-1];
                write_slot(p, coerce(p, param.line, type, arg), local->slot);
                share_local(p, local);
                if (!parens || rest) break;
            } while (take(p, ',') && p->lex.token.kind != ')');
        }
        if (parens) expect(p, ')', "')' after callback parameters");
        if (take(p, ':')) parse_type(p, true, false, false);
        if (info.expression_name && !find_local(p, inner.text)) {
            add_local(p, inner, TS_TYPE_ANY, true);
            TsValue fn = runtime_call(p, CF_STR_LIT("__cf_ts_current_function"), TS_TYPE_ANY, NULL, 0);
            write_slot(p, fn, p->locals[p->local_count-1].slot);
        }
        if (!ordinary) expect(p, TS_ARROW, "'=>' after callback parameters");
        for (unsigned i = 0; i < info.count; i++) {
            TsLocal local = captures[info.first+i];
            if (find_local(p, local.name)) continue;
            uint8_t type = local.cell ? TS_TYPE_ANY : local.type;
            add_local(p, (TsToken){local.name, TS_NAME, p->lex.token.line}, type, local.read_only);
            local.slot = p->locals[p->local_count-1].slot;
            p->locals[p->local_count-1] = local;
            write_slot(p, coerce(p, p->lex.token.line, type, callback_item(p, 0, i)), local.slot);
        }
        if (generator) result = generator_factory(p);
        else if (p->lex.token.kind == '{') {
            hoist_js_locals(p);
            returns = block(p);
        }
        else if (p->lex.token.kind == TS_CONSOLE) console_log(p);
        else result = expression(p, 1);
    }
    if (!returns) {
        if (result.type == TY_VOID) result = empty_value(p, false);
        result = coerce(p, p->lex.token.line, TS_TYPE_ANY, result);
        release_locals(p, 0);
        emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, 0);
    }
    p->local_count = 0;
    p->core->end_node = g_cf.node_count;
}
