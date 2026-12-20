/* Control flow, local declarations, assignments and console output. */
static bool statement(TsParser *p);

static bool console_log_start(TsParser *p) {
    expect(p, TS_CONSOLE, "'console'");
    expect(p, '.', "'.' after console");
    TsToken method = name_token(p);
    bool error = cf_str_eq(method.text, CF_STR_LIT("error"));
    if (!error && !cf_str_eq(method.text, CF_STR_LIT("log")))
        ts_die(method.line, "console supports only log() and error()");
    expect(p, '(', "'(' after console method");
    return error;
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
            default: ts_die(literal.line, "unsupported string escape \\%c", c);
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

static void log_c_string(TsParser *p, uint32_t offset, int line) {
    CType pointer = {.base = TY_I8, .ptr_depth = 1};
    int id = register_extern(CF_STR_LIT("puts"), abi_type(cf_target_8086() ? TY_I16 : TY_I32), &pointer, 1, line);
    TsValue text = ts_value(TY_I8, string_address(p, offset));
    TsSignature sig = call_signature(OP_EXTERN_CALL, id);
    sig.result = TY_VOID; /* console.log discards puts' integer result. */
    emit_call(p, OP_EXTERN_CALL, id, sig, &text);
}

static void console_spread(TsParser *p, bool error, TsValue prefix) {
    TsValue args = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    if (prefix.type != TY_VOID) append_array_item(p, args, materialize(p, prefix), p->lex.token.line);
    TsValue join[] = {append_arguments(p, args), ascii_literal(p, CF_STR_LIT(" "))};
    TsValue text = call_builtin(p, CF_STR_LIT("__cf_ts_array_join"), TS_TYPE_STRING, join, 2);
    call_builtin(p, error ? CF_STR_LIT("__cf_ts_console_error") : CF_STR_LIT("__cf_ts_string_log"),
                 TY_VOID, &text, 1);
}

static void console_log(TsParser *p) {
    bool error = console_log_start(p);
    TsToken token = p->lex.token;
    if (token.kind == TS_SPREAD) {
        console_spread(p, error, ts_value(TY_VOID, WIRE_NONE));
        return;
    }
    if (!error && token.kind == TS_STRING) {
        TsLexer next = p->lex;
        advance(&next);
        if (next.token.kind == ')' && plain_log_literal(token)) {
            /* Keep the native puts hook for a single C-compatible literal. */
            p->lex = next;
            console_log_end(p);
            log_c_string(p, store_string(token), token.line);
            return;
        }
    }
    TsValue value = expression(p, 1);
    check_string_conversion(value, token.line);
    while (take(p, ',') && p->lex.token.kind != ')') {
        if (p->lex.token.kind == TS_SPREAD) {
            console_spread(p, error, value);
            return;
        }
        value = concatenate(p, value, ascii_literal(p, CF_STR_LIT(" ")), token.line);
        value = concatenate(p, value, expression(p, 1), token.line);
    }
    console_log_end(p);
    if (error) {
        if (value.type != TS_TYPE_STRING) value = concatenate(p, ascii_literal(p, CF_STR_LIT("")), value, token.line);
        value = materialize(p, value);
        call_builtin(p, CF_STR_LIT("__cf_ts_console_error"), TY_VOID, &value, 1);
        return;
    }
    if (value.type != TS_TYPE_STRING) {
        uint32_t count = flatten_parts(value);
        value = fold_parts(p, count);
        if (value.type != TS_TYPE_STRING) {
            emit_parts(p, count, true);
            return;
        }
    }
    if ((cf_target_dos32() || g_cf.console_only) && string_is_literal(value)) {
        /* Templates and concatenations can fold to a UTF-16 literal. The
         * DOS stub accepts the same byte strings as the puts path above. */
        uint32_t src = g_cf.nodes[value.wire].imm;
        size_t length = literal_string(src)->length;
        uint32_t offset = cf_reserve_literal(length + 1);
        const uint16_t *text = literal_string(src)->text;
        for (size_t i = 0; i < length; i++) {
            if (!text[i] || text[i] > 127)
                ts_die(token.line, "freestanding console.log requires ASCII text without NUL bytes");
            g_cf.str_pool[offset + i] = (char)text[i];
        }
        g_cf.str_pool[offset + length] = 0;
        log_c_string(p, offset, token.line);
        return;
    }
    runtime_call(p, CF_STR_LIT("__cf_ts_string_log"), TY_VOID, &value, 1);
    release_value(p, value);
}

#include "hoisting.inc"
#include "generators.inc"

static void declaration(TsParser *p, bool loop) {
    bool hoisted = p->lex.token.kind == TS_VAR && js_class_file(files[p->file].path);
    bool read_only = take(p, TS_CONST);
    if (!read_only && !take(p, TS_VAR)) expect(p, TS_LET, "'let'");
    do {
        if (p->lex.token.kind == '{' || p->lex.token.kind == '[') {
            release_value(p, pattern_value(p, true, read_only));
            continue;
        }
        TsToken name = name_token(p);
        uint8_t elem = TY_VOID;
        uint8_t type = take(p, ':') ? parse_type_elem(p, false, false, false, &elem) : TY_VOID;
        TsLocal *earlier = find_local(p, name.text);
        if (earlier && (hoisted || (js_class_file(files[p->file].path) && earlier->cell &&
                                    earlier->name.ptr == name.text.ptr))) {
            if (take(p, '=')) assign_local(p, name, local_initializer(p, earlier->type));
            earlier->read_only |= read_only;
            continue;
        }
        /* A recursive arrow captures its own binding before initialization. */
        if (p->has_closures && p->lex.token.kind == '=') {
            TsLexer head = p->lex;
            advance(&head);
            if (head.token.kind == TS_FUNCTION || arrow_head(head)) {
                hoist_variable(p, name);
                p->lex = head;
                assign_local(p, name, expression(p, 1));
                find_local(p, name.text)->read_only = read_only;
                continue;
            }
        }
        TsValue value;
        if (!read_only && p->lex.token.kind != '=') value = empty_value(p, false);
        else {
            expect(p, '=', "'=' in local declaration");
            value = local_initializer(p, type);
            if (value.type == TY_VOID) ts_die(name.line, "a local requires a value");
            value = type == TY_VOID ? materialize(p, value) : coerce(p, name.line, type, value);
        }
        add_local(p, name, value.type, read_only);
        p->locals[p->local_count - 1].elem_type = elem;
        p->locals[p->local_count - 1].class_id = value.class_id;
        write_slot(p, value, p->locals[p->local_count - 1].slot);
        share_local(p, &p->locals[p->local_count - 1]);
    } while (take(p, ','));
    if (loop) expect(p, ';', "';' after for initializer");
    else syntax_end(p);
}

static bool block(TsParser *p) {
    expect(p, '{', "'{'");
    unsigned first = p->local_count, outer = p->scope_start;
    p->scope_start = first;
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
    p->scope_start = outer;
    return returns;
}

static TsValue condition(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' before condition");
    TsValue value = to_condition(p, sequence_expression(p), line);
    expect(p, ')', "')' after condition");
    return value;
}

/* A condition that is a pure && chain of scalar expressions can branch on
 * each test directly. That preserves short-circuit evaluation without
 * materialising booleans or a branchless select for the join. Token scanning
 * first rejects anything that needs the general expression grammar (||, ??,
 * assignment, ternary, comma). */
static bool condition_and_scan(TsParser *p, int stop, bool *has_and) {
    TsLexer scan = p->lex;
    int parens = 0, brackets = 0, braces = 0;
    *has_and = false;
    while (scan.token.kind) {
        int kind = scan.token.kind;
        if (parens == 0 && brackets == 0 && braces == 0) {
            if (kind == stop) return true;
            if (kind == TS_AND) *has_and = true;
            else if (kind == TS_OR || kind == TS_NULLISH || kind == '=' ||
                     kind == TS_COMPOUND || kind == TS_LOGICAL_ASSIGN ||
                     kind == '?' || kind == ':' || kind == ',' ||
                     kind == TS_ARROW || kind == TS_INC || kind == TS_DEC)
                return false;
        }
        if (kind == '(') parens++;
        else if (kind == ')' && parens) parens--;
        else if (kind == '[') brackets++;
        else if (kind == ']' && brackets) brackets--;
        else if (kind == '{') braces++;
        else if (kind == '}' && braces) braces--;
        advance(&scan);
    }
    return false;
}

static void condition_and_into(TsParser *p, int stop, uint32_t false_target) {
    TsValue test = to_condition(p, expression_for(p, 3, TY_VOID), p->lex.token.line);
    branch(p, OP_BRZ, test.wire, false_target);
    while (take(p, TS_AND)) {
        test = to_condition(p, expression_for(p, 3, TY_VOID), p->lex.token.line);
        branch(p, OP_BRZ, test.wire, false_target);
    }
}

static void condition_into(TsParser *p, int stop, uint32_t false_target) {
    int line = p->lex.token.line;
    bool has_and = false;
    if (condition_and_scan(p, stop, &has_and) && has_and) {
        condition_and_into(p, stop, false_target);
        return;
    }
    TsValue value = to_condition(p, sequence_expression(p), line);
    branch(p, OP_BRZ, value.wire, false_target);
}

#include "iteration.inc"

static void lower_loop(TsParser *p, bool counted) {
    unsigned first = p->local_count;
    if (counted) {
        expect(p, '(', "'(' after for");
        if (lower_iteration(p)) return;
        if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST ||
            p->lex.token.kind == TS_VAR) declaration(p, true);
        else if (!take(p, ';')) {
            release_value(p, materialize(p, sequence_expression(p)));
            expect(p, ';', "';' after for initializer");
        }
    }
    uint32_t head = label(p);
    TsControl loop = {.first_local = p->local_count, .step = head, .end = label(p), .outer = p->control};
    branch(p, OP_LABEL, WIRE_NONE, head);
    if (!counted || p->lex.token.kind != ';') {
        if (counted) {
            condition_into(p, ';', loop.end);
        } else {
            expect(p, '(', "'(' before condition");
            condition_into(p, ')', loop.end);
            expect(p, ')', "')' after condition");
        }
    }
    TsLexer increment = {0};
    if (counted) {
        expect(p, ';', "';' after for condition");
        /* Defer the increment so the test falls through to the body and
         * the body falls through to the continue target. */
        if (!take(p, ')')) {
            increment = p->lex;
            loop.step = label(p);
            skip_to_closing(p, '(', ')');
            expect(p, ')', "')' after for increment");
        }
    }
    p->control = &loop;
    bool exits = statement(p);
    p->control = loop.outer;
    if (increment.token.kind) {
        TsLexer after = p->lex;
        branch(p, OP_LABEL, WIRE_NONE, loop.step);
        p->lex = increment;
        release_value(p, materialize(p, sequence_expression(p)));
        expect(p, ')', "')' after for increment");
        p->lex = after;
    }
    if (!exits || increment.token.kind) branch(p, OP_JMP, WIRE_NONE, head);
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
            if (fallback != control.end) ts_die(clause.line, "duplicate default clause");
            fallback = body;
        } else {
            ts_die(clause.line, "expected case or default in switch");
        }
        expect(p, ':', "':' after case or default");
        branch(p, OP_LABEL, WIRE_NONE, body);
        terminal = false;
        while (p->lex.token.kind != TS_CASE && p->lex.token.kind != TS_DEFAULT &&
               p->lex.token.kind != '}') {
            if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST)
                ts_die(p->lex.token.line, "wrap case declarations in a block");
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
        ts_die(tok.line, "expected super() before derived constructor statements");
    if (take(p, TS_SUPER)) {
        release_value(p, super_call(p, tok, true));
        syntax_end(p);
        return false;
    }
    if (tok.kind == TS_FUNCTION) {
        TsLexer start = p->lex;
        advance(&p->lex);
        take(p, '*');
        TsToken name = name_token(p);
        if (js_class_file(files[p->file].path) && find_local(p, name.text)) {
            skip_parameters_and_body(p);
        } else {
            p->lex = start;
            declare_local_function(p, name);
        }
        return false;
    }
    if (tok.kind == TS_VAR) {
        declaration(p, false);
        return false;
    }
    if (tok.kind == '{') return block(p);
    if (take(p, ';')) return false;
    if (tok.kind == TS_CONSOLE) {
        console_log(p);
        syntax_end(p);
        return false;
    }
    if (take(p, TS_YIELD)) {
        release_value(p, yield_expression(p));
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
        if (p->lex.token.kind && p->lex.token.kind != ';' && p->lex.token.kind != '}' &&
            (tok.line == p->lex.token.line || !js_class_file(files[p->file].path))) {
            if (tok.line != p->lex.token.line)
                ts_die(tok.line, "a return value must start on the same line as 'return'");
            uint8_t expected = p->callback ? TY_VOID : p->core->ret_type.base;
            value = take(p, TS_YIELD) ? yield_expression(p) : sequence_for(p, expected);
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
        /* An annotation can name a base class. Only specialize a caller
         * when the actual returned values agree on an exact receiver. */
        if (p->result_class == UINT32_MAX) p->result_class = value.class_id;
        else if (p->result_class != value.class_id) p->result_class = 0;
        syntax_end(p);
        if (p->cleanup && run_cleanups(p, NULL)) return true;
        release_locals(p, 0);
        emit(p, OP_RET, value_flags(value.type), 0,
             value.type == TY_VOID ? WIRE_NONE : value.wire, WIRE_NONE, 0);
        return true;
    }
    if (take(p, TS_IF)) {
        uint32_t otherwise = label(p);
        expect(p, '(', "'(' before condition");
        condition_into(p, ')', otherwise);
        expect(p, ')', "')' after condition");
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
    if (take(p, TS_DO)) {
        uint32_t head = label(p);
        TsControl loop = {.first_local = p->local_count, .step = label(p), .end = label(p), .outer = p->control};
        branch(p, OP_LABEL, WIRE_NONE, head);
        p->control = &loop;
        statement(p);
        p->control = loop.outer;
        branch(p, OP_LABEL, WIRE_NONE, loop.step);
        expect(p, TS_WHILE, "'while' after do body");
        TsValue test = condition(p);
        branch(p, OP_BRNZ, test.wire, head);
        branch(p, OP_LABEL, WIRE_NONE, loop.end);
        syntax_end(p);
        return false;
    }
    if (take(p, TS_WHILE) || take(p, TS_FOR)) {
        lower_loop(p, tok.kind == TS_FOR);
        return false;
    }
    if (take(p, TS_BREAK) || take(p, TS_CONTINUE)) {
        TsControl *target = p->control;
        if (tok.kind == TS_CONTINUE)
            while (target && target->is_switch) target = target->outer;
        if (!target) ts_die(tok.line, "'%.*s' outside loop or switch", CF_STR_FMT(tok.text));
        syntax_end(p);
        if (p->cleanup && run_cleanups(p, target)) return true;
        if (tok.kind == TS_BREAK) target->has_break = true;
        release_locals(p, target->first_local);
        branch(p, OP_JMP, WIRE_NONE, tok.kind == TS_BREAK ? target->end : target->step);
        return true;
    }
    if (tok.kind == TS_DELETE || tok.kind == TS_INC || tok.kind == TS_DEC || tok.kind == TS_NEW ||
        tok.kind == TS_NAME || tok.kind == TS_THIS || tok.kind == TS_STRING || tok.kind == '[' ||
        tok.kind == '(' || tok.kind == TS_VOID || tok.kind == TS_AWAIT) {
        release_value(p, materialize(p, sequence_expression(p)));
        syntax_end(p);
        return false;
    }
    ts_die(tok.line, "unsupported statement");
}

static bool statement(TsParser *p) {
    if (CF_DEBUG) cf_debug_location(files[p->file].path, p->lex.token.line);
    enter(p);
    bool returns = lower_statement(p);
    p->depth--;
    return returns;
}
