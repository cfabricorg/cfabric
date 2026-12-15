/* Control flow, local declarations, assignments and console output. */
static bool statement(TsParser *p);

static void console_log_start(TsParser *p) {
    expect(p, TS_CONSOLE, "'console'");
    expect(p, '.', "'.' after console");
    TsToken method = name_token(p);
    if (!cf_str_eq(method.text, CF_STR_LIT("log")))
        cf_die(method.line, "TypeScript: console supports only log()");
    expect(p, '(', "'(' after console.log");
}

static void console_log_end(TsParser *p) {
    expect(p, ')', "')' after console.log argument");
}

static uint32_t store_string(TsToken literal) {
    /* Copy the interior and its closing quote, which leaves room for NUL. */
    uint32_t offset = cf_store_literal(literal.text.ptr + 1, literal.text.len - 1);
    char *start = g_cf.str_pool + offset, *out = start;
    const char *end = start + literal.text.len - 2;
    for (const char *s = start; s < end; s++) {
        char c = *s;
        if (c == '\\') {
            switch (c = *++s) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case '\\': case '\'': case '"': break;
            default: cf_die(literal.line, "TypeScript: unsupported string escape \\%c", c);
            }
        }
        *out++ = c;
    }
    *out = '\0';
    g_cf.str_used = offset + (uint32_t)(out - start) + 1;
    return offset;
}

static bool plain_log_literal(TsToken token) {
    for (size_t i = 1; i < token.text.len - 1; i++) {
        unsigned char c = (unsigned char)token.text.ptr[i];
        if (c >= 0x80) return false;
        if (c == '\\' && !strchr("nrt\\'\"", token.text.ptr[++i])) return false;
    }
    return true;
}

static void console_log(TsParser *p) {
    console_log_start(p);
    TsToken token = p->lex.token;
    if (token.kind == TS_STRING) {
        TsLexer next = p->lex;
        advance(&next);
        if (next.token.kind == ')' && plain_log_literal(token)) {
            /* Keep the native puts hook for a single C-compatible literal. */
            p->lex = next;
            console_log_end(p);
            CType pointer = {.base = TY_I8, .ptr_depth = 1};
            int id = register_extern(CF_STR_LIT("puts"), abi_type(TY_I32), &pointer, 1, token.line);
            TsValue text = ts_value(TY_I8, string_address(p, store_string(token)));
            emit_call(p, OP_EXTERN_CALL, id, call_signature(OP_EXTERN_CALL, id), &text);
            return;
        }
    }
    TsValue value = expression(p, 1);
    check_string_conversion(value, token.line);
    console_log_end(p);
    if (value.type != TS_TYPE_STRING) {
        uint32_t count = flatten_parts(value);
        value = fold_parts(p, count);
        if (value.type != TS_TYPE_STRING) {
            emit_parts(p, count, true);
            return;
        }
    }
    runtime_call(p, CF_STR_LIT("__cf_ts_string_log"), TY_VOID, &value, 1);
    release_value(p, value);
}

static void declaration(TsParser *p, bool loop) {
    bool read_only = take(p, TS_CONST);
    if (!read_only && !take(p, TS_VAR)) expect(p, TS_LET, "'let'");
    do {
        TsToken name = name_token(p);
        uint8_t type = take(p, ':') ? parse_type(p, false, false, false) : TY_VOID;
        TsValue value;
        if (!read_only && p->lex.token.kind != '=') value = empty_value(p, false);
        else {
            expect(p, '=', "'=' in local declaration");
            value = expression(p, 1);
            if (value.type == TY_VOID) cf_die(name.line, "TypeScript: a local requires a value");
            value = type == TY_VOID ? materialize(p, value) : coerce(p, name.line, type, value);
        }
        add_local(p, name, value.type, read_only);
        p->locals[p->local_count - 1].class_id = value.class_id;
        write_slot(p, value, p->locals[p->local_count - 1].slot);
    } while (take(p, ','));
    if (loop) expect(p, ';', "';' after for initializer");
    else syntax_end(p);
}

static bool block(TsParser *p) {
    expect(p, '{', "'{'");
    unsigned first = p->local_count;
    bool returns = false;
    while (p->lex.token.kind && p->lex.token.kind != '}') {
        if (p->lex.token.kind == TS_CONST || p->lex.token.kind == TS_LET || p->lex.token.kind == TS_VAR)
            declaration(p, false);
        else
            returns |= statement(p);
    }
    expect(p, '}', "'}'");
    if (!returns) release_locals(p, first);
    p->local_count = first;
    return returns;
}

static TsValue condition(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' before condition");
    TsValue value = to_condition(p, expression(p, 1), line);
    expect(p, ')', "')' after condition");
    return value;
}

static TsValue compound_update(TsParser *p, TsToken name, TsValue lhs) {
    TsToken update = p->lex.token;
    bool unit = update.kind == TS_INC || update.kind == TS_DEC;
    if ((!unit && update.kind != TS_ADD_ASSIGN && update.kind != TS_SUB_ASSIGN) ||
        (unit && name.line != update.line))
        cf_die(update.line, "TypeScript: expected a local assignment or update");
    advance(&p->lex);
    TsValue rhs = unit ? number_value(p, 1) : expression(p, 1);
    if (unit) lhs = coerce(p, update.line, TY_F64, lhs);
    update.kind = update.kind == TS_INC || update.kind == TS_ADD_ASSIGN ? '+' : '-';
    return arithmetic(p, update, lhs, rhs);
}

static bool update_property(TsParser *p, TsToken receiver) {
    TsLexer saved = p->lex;
    if (!take(p, '.')) return false;
    TsToken name = p->lex.token;
    if (!name_start(*name.text.ptr)) {
        p->lex = saved;
        return false;
    }
    advance(&p->lex);
    int kind = p->lex.token.kind;
    if (kind != '=' && kind != TS_INC && kind != TS_DEC && kind != TS_ADD_ASSIGN && kind != TS_SUB_ASSIGN) {
        p->lex = saved;
        return false;
    }
    TsValue object = coerce(p, receiver.line, TS_TYPE_ANY, local_value(p, receiver));
    if (class_read_only(object.class_id, name.text))
        cf_die(name.line, "TypeScript: read-only prototype property '%.*s'", CF_STR_FMT(name.text));
    int getter = class_member(object.class_id, name.text, TS_GETTER);
    int setter = class_member(object.class_id, name.text, TS_SETTER);
    if (getter >= 0 && setter < 0)
        cf_die(name.line, "TypeScript: cannot assign to getter '%.*s'", CF_STR_FMT(name.text));
    TsValue key = ascii_literal(p, name.text);
    TsValue value;
    if (take(p, '=')) value = expression(p, 1);
    else if (getter >= 0) {
        TsValue lhs = call_accessor(p, getter, retain_value(p, object), ts_value(TY_VOID, WIRE_NONE), name.line);
        value = compound_update(p, name, lhs);
    } else {
        TsValue args[] = {object, coerce(p, name.line, TS_TYPE_ANY, key)};
        TsValue lhs = runtime_call(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
        release_value(p, args[1]);
        value = compound_update(p, name, lhs);
    }
    if (setter >= 0) release_value(p, call_accessor(p, setter, object, value, name.line));
    else {
        set_property(p, object, key, value, name.line);
        release_value(p, object);
    }
    return true;
}

static void update_local(TsParser *p, TsToken name) {
    TsLocal *local = find_local(p, name.text);
    const TsBinding *global = local ? NULL : find_binding(p->file, name.text);
    if (!local && !global_binding(global))
        cf_die(name.line, "TypeScript: unknown variable '%.*s'", CF_STR_FMT(name.text));
    if (local ? local->read_only : global->kind != TS_MUTABLE)
        cf_die(name.line, "TypeScript: cannot assign to const '%.*s'", CF_STR_FMT(name.text));
    TsValue value = take(p, '=') ? expression(p, 1) : compound_update(p, name, local_value(p, name));
    if (value.class_id != (global ? global_classes[global->id] : local->class_id))
        cf_die(name.line, "TypeScript: assignment changes the instance type");
    if (global) {
        value = coerce(p, name.line, TS_TYPE_ANY, value);
        release_value(p, global_value(p, global->id));
        store_part_word(p, global_address(p, global->id), 0, value.wire, false);
        return;
    }
    value = coerce(p, name.line, local->type, value);
    if (managed_type(local->type))
        release_value(p, ts_value(local->type, read_slot(p, local->type, local->slot)));
    write_slot(p, value, local->slot);
}

static void lower_loop(TsParser *p, bool counted) {
    unsigned first = p->local_count;
    if (counted) {
        expect(p, '(', "'(' after for");
        if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST ||
            p->lex.token.kind == TS_VAR) declaration(p, true);
        else if (!take(p, ';')) {
            do { update_local(p, name_token(p)); } while (take(p, ','));
            expect(p, ';', "';' after for initializer");
        }
    }
    uint32_t head = label(p);
    TsControl loop = {.first_local = p->local_count, .step = head, .end = label(p), .outer = p->control};
    branch(p, OP_LABEL, WIRE_NONE, head);
    if (!counted || p->lex.token.kind != ';') {
        int line = p->lex.token.line;
        TsValue test = counted ? to_condition(p, expression(p, 1), line) : condition(p);
        branch(p, OP_BRZ, test.wire, loop.end);
    }
    if (counted) {
        expect(p, ';', "';' after for condition");
        /* Lay out the increment before the body to parse the header once.
         * Only fallthrough and continue execute it, never the first test. */
        if (!take(p, ')')) {
            uint32_t body = label(p);
            loop.step = label(p);
            branch(p, OP_JMP, WIRE_NONE, body);
            branch(p, OP_LABEL, WIRE_NONE, loop.step);
            do { update_local(p, name_token(p)); } while (take(p, ','));
            expect(p, ')', "')' after for increment");
            branch(p, OP_JMP, WIRE_NONE, head);
            branch(p, OP_LABEL, WIRE_NONE, body);
        }
    }
    p->control = &loop;
    if (!statement(p)) branch(p, OP_JMP, WIRE_NONE, loop.step);
    p->control = loop.outer;
    branch(p, OP_LABEL, WIRE_NONE, loop.end);
    release_locals(p, first);
    p->local_count = first;
}

static bool lower_switch(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' after switch");
    TsValue subject = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    expect(p, ')', "')' after switch value");
    expect(p, '{', "'{' before cases");

    /* A hidden local owns the discriminant until the switch exits. Returns
     * and continues to an enclosing loop use the normal local cleanup. */
    unsigned first = p->local_count;
    uint16_t index = slot(p, TS_TYPE_ANY);
    write_slot(p, subject, index);
    p->locals[p->local_count++] = (TsLocal){.slot = index, .type = TS_TYPE_ANY, .read_only = true};
    TsControl control = {.first_local = p->local_count, .end = label(p), .outer = p->control,
                         .is_switch = true};
    p->control = &control;
    uint32_t test = label(p), fallback = control.end;
    branch(p, OP_JMP, WIRE_NONE, test);
    bool terminal = true;
    while (!take(p, '}')) {
        TsToken clause = p->lex.token;
        uint32_t body = label(p);
        /* Dispatch tests are interleaved with bodies in source order. A
         * fallthrough bypasses the next test and all of its side effects. */
        if (!terminal) branch(p, OP_JMP, WIRE_NONE, body);
        if (take(p, TS_CASE)) {
            branch(p, OP_LABEL, WIRE_NONE, test);
            TsValue key = expression(p, 1);
            TsValue value = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
            TsToken equality = {.kind = TS_EQ, .line = clause.line};
            TsValue match = dynamic_binary(p, equality, retain_value(p, value), key);
            test = label(p);
            branch(p, OP_BRZ, match.wire, test);
        } else if (take(p, TS_DEFAULT)) {
            if (fallback != control.end) cf_die(clause.line, "TypeScript: duplicate default clause");
            fallback = body;
        } else {
            cf_die(clause.line, "TypeScript: expected case or default in switch");
        }
        expect(p, ':', "':' after case or default");
        branch(p, OP_LABEL, WIRE_NONE, body);
        terminal = false;
        while (p->lex.token.kind != TS_CASE && p->lex.token.kind != TS_DEFAULT &&
               p->lex.token.kind != '}') {
            if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST)
                cf_die(p->lex.token.line, "TypeScript: wrap case declarations in a block");
            terminal |= statement(p);
        }
    }
    if (!terminal) branch(p, OP_JMP, WIRE_NONE, control.end);
    branch(p, OP_LABEL, WIRE_NONE, test);
    branch(p, OP_JMP, WIRE_NONE, fallback);
    branch(p, OP_LABEL, WIRE_NONE, control.end);
    bool exits = terminal && fallback != control.end && !control.has_break;
    if (!exits) release_locals(p, first);
    p->local_count = first;
    p->control = control.outer;
    return exits;
}

static bool lower_statement(TsParser *p) {
    TsToken tok = p->lex.token;
    if (p->needs_super && tok.kind != '{' && tok.kind != ';' && tok.kind != TS_SUPER)
        cf_die(tok.line, "TypeScript: expected super() before derived constructor statements");
    if (take(p, TS_SUPER)) {
        release_value(p, super_call(p, tok, true));
        syntax_end(p);
        return false;
    }
    if (tok.kind == '{') return block(p);
    if (take(p, ';')) return false;
    if (tok.kind == TS_CONSOLE) {
        console_log(p);
        syntax_end(p);
        return false;
    }
    if (take(p, TS_TRY)) return lower_try(p);
    if (take(p, TS_THROW)) {
        lower_throw(p, tok);
        return true;
    }
    if (take(p, TS_RETURN)) {
        TsValue value = ts_value(TY_VOID, WIRE_NONE);
        if (p->lex.token.kind && p->lex.token.kind != ';' && p->lex.token.kind != '}') {
            if (tok.line != p->lex.token.line)
                cf_die(tok.line, "TypeScript: a return value must start on the same line as 'return'");
            value = expression(p, 1);
        }
        if (p->callback) {
            syntax_end(p);
            release_value(p, materialize(p, value));
            release_locals(p, p->callback->first_local);
            branch(p, OP_JMP, WIRE_NONE, p->callback->end);
            return true;
        }
        if (value.type == TY_VOID && p->core->ret_type.base == TS_TYPE_ANY)
            value = empty_value(p, false);
        value = coerce(p, tok.line, p->core->ret_type.base, value);
        syntax_end(p);
        release_locals(p, 0);
        emit(p, OP_RET, value_flags(value.type), 0,
             value.type == TY_VOID ? WIRE_NONE : value.wire, WIRE_NONE, 0);
        return true;
    }
    if (take(p, TS_IF)) {
        TsValue test = condition(p);
        uint32_t otherwise = label(p);
        branch(p, OP_BRZ, test.wire, otherwise);
        bool then_returns = statement(p);
        if (!take(p, TS_ELSE)) {
            branch(p, OP_LABEL, WIRE_NONE, otherwise);
            return false;
        }
        uint32_t end = then_returns ? otherwise : label(p);
        if (!then_returns) branch(p, OP_JMP, WIRE_NONE, end);
        branch(p, OP_LABEL, WIRE_NONE, otherwise);
        bool else_returns = statement(p);
        if (!then_returns) branch(p, OP_LABEL, WIRE_NONE, end);
        return then_returns && else_returns;
    }
    if (take(p, TS_SWITCH)) return lower_switch(p);
    if (take(p, TS_WHILE) || take(p, TS_FOR)) {
        lower_loop(p, tok.kind == TS_FOR);
        return false;
    }
    if (take(p, TS_BREAK) || take(p, TS_CONTINUE)) {
        TsControl *target = p->control;
        if (tok.kind == TS_CONTINUE)
            while (target && target->is_switch) target = target->outer;
        if (!target) cf_die(tok.line, "TypeScript: '%.*s' outside loop or switch", CF_STR_FMT(tok.text));
        syntax_end(p);
        if (tok.kind == TS_BREAK) target->has_break = true;
        release_locals(p, target->first_local);
        branch(p, OP_JMP, WIRE_NONE, tok.kind == TS_BREAK ? target->end : target->step);
        return true;
    }
    if (tok.kind == TS_STRING || tok.kind == '[') {
        release_value(p, materialize(p, expression(p, 1)));
        syntax_end(p);
        return false;
    }
    if (tok.kind == TS_NAME || tok.kind == TS_THIS) {
        TsToken name = tok;
        advance(&p->lex);
        if ((p->lex.token.kind == '.' || p->lex.token.kind == TS_OPTIONAL) && variable(p, name.text)) {
            if (!update_property(p, name)) release_value(p, member_access(p, local_value(p, name)));
        } else if (p->lex.token.kind == '(' || p->lex.token.kind == '.') {
            release_value(p, parse_call(p, name));
        } else {
            update_local(p, name);
        }
        syntax_end(p);
        return false;
    }
    cf_die(tok.line, "TypeScript: unsupported statement");
}

static bool statement(TsParser *p) {
    enter(p);
    bool returns = lower_statement(p);
    p->depth--;
    return returns;
}
