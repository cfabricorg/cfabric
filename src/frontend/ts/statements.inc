/* Control flow, local declarations, assignments and console output. */
static void discard_sequence(TsParser *p) {
    do {
        if (p->lex.token.kind == TS_NAME) {
            TsLexer saved = p->lex;
            TsToken name = p->lex.token;
            advance(&p->lex);
            if (p->lex.token.kind == '=' || p->lex.token.kind == TS_COMPOUND) {
                release_value(p, update_local_mode(p, name, 0, true));
                continue;
            }
            p->lex = saved;
        }
        drop_result(p, materialize(p, expression(p, 1)));
    } while (take(p, ','));
}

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

/* Check whether a mutable local bigint initialized to a u64 constant is only
 * ever updated via u64-closed operations (`& mask64` or `^=`/`&=`/`|=`). */
static bool scan_bigint_u64_local(TsParser *p, CfStr target) {
    TsLexer saved = p->lex;
    uint64_t mask_names = 0;
    unsigned depth = 1;
    bool saw_assign = false;
    int prev = 0;
    while (p->lex.token.kind && depth) {
        TsToken tok = p->lex.token;
        int k = tok.kind;
        if (k == '{') depth++;
        else if (k == '}') {
            depth--;
            if (!depth) break;
        } else if (k == TS_CONST) {
            /* Recognize `const mask = (1n << 64n) - 1n` or `0xffffffffffffffffn`. */
            TsLexer csave = p->lex;
            advance(&p->lex);
            if (p->lex.token.kind == TS_NAME) {
                CfStr cname = p->lex.token.text;
                advance(&p->lex);
                if (p->lex.token.kind == '=') {
                    advance(&p->lex);
                    if (token_is_mask64(p, p->lex.token)) {
                        mask_names |= capture_bit(cname);
                    } else if (p->lex.token.kind == '(') {
                        advance(&p->lex);
                        bool ok = p->lex.token.kind == TS_BIGINT && cf_str_eq(p->lex.token.text, CF_STR_LIT("1n"));
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == '<';
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == '<';
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == TS_BIGINT && cf_str_eq(p->lex.token.text, CF_STR_LIT("64n"));
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == ')';
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == '-';
                        advance(&p->lex);
                        ok = ok && p->lex.token.kind == TS_BIGINT && cf_str_eq(p->lex.token.text, CF_STR_LIT("1n"));
                        if (ok) mask_names |= capture_bit(cname);
                    }
                }
            }
            p->lex = csave;
        } else if (k == TS_NAME && cf_str_eq(tok.text, target)) {
            if (prev == TS_INC || prev == TS_DEC) { p->lex = saved; return false; }
            TsLexer ahead = p->lex;
            advance(&ahead);
            int nk = ahead.token.kind;
            if (nk == TS_INC || nk == TS_DEC || nk == TS_LOGICAL_ASSIGN) {
                p->lex = saved;
                return false;
            }
            if (nk == TS_COMPOUND) {
                char c0 = ahead.token.text.ptr[0];
                if (ahead.token.text.len != 2 || (c0 != '^' && c0 != '&' && c0 != '|')) {
                    p->lex = saved;
                    return false;
                }
                saw_assign = true;
                advance(&ahead);
                int stmt_line = ahead.token.line;
                while (ahead.token.kind && ahead.token.kind != ';' && ahead.token.kind != '}' &&
                       ahead.token.line == stmt_line) {
                    int rk = ahead.token.kind;
                    if (rk != TS_NAME && rk != TS_BIGINT && rk != '(' && rk != ')' &&
                        rk != '&' && rk != '|' && rk != '^') {
                        p->lex = saved;
                        return false;
                    }
                    advance(&ahead);
                }
            } else if (nk == '=') {
                saw_assign = true;
                advance(&ahead);
                int stmt_line = ahead.token.line;
                if (ahead.token.kind != '(') { p->lex = saved; return false; }
                unsigned pd = 1;
                int rprev = '(';
                advance(&ahead);
                while (ahead.token.kind && pd) {
                    int rk = ahead.token.kind;
                    if (rk == '(') pd++;
                    else if (rk == ')') {
                        pd--;
                        if (!pd) { advance(&ahead); break; }
                    } else {
                        if (rk == '/' || rk == '%' || rk == TS_POWER || rk == '~' || rk == ',' ||
                            rk == '?' || rk == '=' || rk == TS_COMPOUND || rk == TS_LOGICAL_ASSIGN) {
                            p->lex = saved;
                            return false;
                        }
                        if (rk == '>' && ahead.next[0] == '>' && rprev != TS_NAME && rprev != TS_BIGINT) {
                            p->lex = saved;
                            return false;
                        }
                        if (rk == '-' && (rprev == '(' || rprev == '+' || rprev == '-' || rprev == '*' ||
                                          rprev == '&' || rprev == '|' || rprev == '^' ||
                                          rprev == '<' || rprev == '>')) {
                            p->lex = saved;
                            return false;
                        }
                    }
                    rprev = rk;
                    advance(&ahead);
                }
                if (pd != 0 || ahead.token.kind != '&') { p->lex = saved; return false; }
                advance(&ahead);
                TsToken mtok = ahead.token;
                bool is_m = token_is_mask64(p, mtok) ||
                            (mtok.kind == TS_NAME && (mask_names & capture_bit(mtok.text)) != 0);
                if (!is_m) { p->lex = saved; return false; }
                advance(&ahead);
                if (ahead.token.kind && ahead.token.kind != ';' && ahead.token.kind != '}' &&
                    ahead.token.line == stmt_line) {
                    p->lex = saved;
                    return false;
                }
            }
        }
        prev = k;
        advance(&p->lex);
    }
    p->lex = saved;
    return saw_assign;
}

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
            if (!loop && !hoisted && inline_counts(p) && !p->has_closures && !p->in_closure &&
                !p->generator_body && !p->callback && !js_class_file(files[p->file].path) &&
                (type == TY_VOID || type == TS_TYPE_ANY) &&
                (p->lex.token.kind == TS_NEW || p->lex.token.kind == '{')) {
                p->scalar_start = p->lex.token.text.ptr;
                p->scalar_name = name;
            }
            value = local_initializer(p, type);
            p->scalar_start = NULL;
            if (value.type == TS_TYPE_SCALAR) continue; /* already bound by scalar_local */
            if (value.type == TY_VOID) ts_die(name.line, "a local requires a value");
            if (type == TY_VOID || type == TS_TYPE_ANY) value = own_element(p, value);
            value = type == TY_VOID ? materialize(p, value) : coerce(p, name.line, type, value);
            /* A later assignment may store a fraction. */
            if (value.type == TS_TYPE_INT && (!read_only || p->has_closures)) value = coerce(p, name.line, TY_F64, value);
        }
        uint32_t const_bi_off = 0;
        if (value.type == TS_TYPE_BIGINT && !p->has_closures) {
            const CfTsBigInt *bi = bigint_constant(value);
            if (bi && !bi->negative && bi->length <= 2) {
                if (read_only) {
                    const_bi_off = (uint32_t)g_cf.nodes[value.wire].imm + 1;
                } else if (!loop && (type == TY_VOID || type == TS_TYPE_BIGINT) &&
                           scan_bigint_u64_local(p, name.text)) {
                    uint64_t w = bi->length == 0 ? 0 : bi->length == 1 ? (uint64_t)bi->words[0] :
                                 (((uint64_t)bi->words[1] << 32) | bi->words[0]);
                    value = ts_value(TS_TYPE_BIGINT_U64, constant(p, 0, (int64_t)w));
                }
            }
        }
        add_local(p, name, value.type, read_only);
        p->locals[p->local_count - 1].elem_type = elem;
        p->locals[p->local_count - 1].nonneg = value.type == TS_TYPE_INT && value.nonneg;
        p->locals[p->local_count - 1].class_id = value.class_id;
        p->locals[p->local_count - 1].const_bi_off = const_bi_off;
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

static void branch_unless(TsParser *p, TsValue test, uint32_t target) {
    if (p->same.end == g_cf.node_count && p->same.end && test.wire == p->same.end - 1) {
        uint32_t first = p->same.first;
        p->same.end = 0;
        kill_nodes(first, g_cf.node_count - first);
        match_literal(p, p->same.text, emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, p->same.text, WIRE_NONE,
                                            offsetof(CfTsString, length)), p->same.literal, target);
        return;
    }
    branch(p, OP_BRZ, test.wire, target);
}

static void condition_and_into(TsParser *p, int stop, uint32_t false_target) {
    TsValue test = to_condition(p, expression_for(p, 3, TY_VOID), p->lex.token.line);
    branch_unless(p, test, false_target);
    while (take(p, TS_AND)) {
        test = to_condition(p, expression_for(p, 3, TY_VOID), p->lex.token.line);
        branch_unless(p, test, false_target);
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
    branch_unless(p, value, false_target);
}

#include "iteration.inc"

/* Scan the remainder of a loop (condition, optional increment, and body) to
 * check whether it is call-free and track which locals are referenced/assigned.
 * Only call-free loops hoist dense array base/length pointers into slots. */
enum {
    LF_USED     = 1 << 0,
    LF_WRITTEN  = 1 << 1,
    LF_NON_STEP = 1 << 2,
    LF_HDR_STEP = 1 << 3,
    LF_HDR_RHS  = 1 << 4,
    LF_CMP      = 1 << 5,
    LF_DOWN     = 1 << 6, /* a step may be negative */
    LF_INDEXED  = 1 << 7
};

typedef struct {
    uint8_t lf[MAX_LOCALS];
    bool all_written;
    bool has_return_or_labeled;
    bool has_subscript_write;
    bool has_calls, has_loops;
    unsigned token_count;
} TsLoopScan;

static void loop_mark(TsParser *p, TsLoopScan *s, CfStr name, uint8_t flag) {
    TsLocal *loc = find_local(p, name);
    if (loc) s->lf[loc - p->locals] |= flag;
}

static bool quiet_function(TsParser *p, CfStr name) {
    int id = find_local(p, name) ? -1 : find_function(p->file, name);
    return id >= 0 && functions[id].quiet;
}

static bool is_small_int_tok(TsToken t) {
    if (t.kind != TS_NUM || t.text.len == 0 || t.text.len > 6) return false;
    for (size_t i = 0; i < t.text.len; i++) {
        char c = t.text.ptr[i];
        if (c < '0' || c > '9') return false;
    }
    return true;
}

static bool scan_loop_stmt(TsParser *p, TsLoopScan *s) {
    int prev = 0;
    CfStr prev_name = {0};
    unsigned paren = 0, brace = 0;
    bool in_header = false;
    bool started = false;
    while (p->lex.token.kind) {
        int k = p->lex.token.kind;
        s->token_count++;
        /* A constructor prevents hoisting array storage, but the loop index
         * can still use the checked integer version like other call arguments. */
        if (k == TS_NEW) {
            TsLexer next = p->lex;
            advance(&next);
            const TsBinding *item = find_binding(p->file, next.token.text);
            TsNumericLayout layout;
            if (!item || item->kind != TS_CLASS_DECL || find_local(p, next.token.text) ||
                !numeric_layout(p, item->id, &layout)) return false;
            s->has_calls = true;
        }
        if (k == TS_DELETE || k == TS_YIELD || k == TS_AWAIT ||
            k == TS_THROW || k == TS_TRY || k == TS_FUNCTION || k == TS_ARROW ||
            k == TS_CLASS || k == TS_SWITCH)
            return false;
        if (k == TS_RETURN) s->has_return_or_labeled = true;
        if ((prev == TS_BREAK || prev == TS_CONTINUE) && k == TS_NAME)
            s->has_return_or_labeled = true;
        if (k == TS_FOR || k == TS_WHILE || k == TS_DO) s->has_loops = true;
        if (k == '(' && (prev == TS_NAME || prev == ']' || prev == ')'))
            s->has_calls |= prev != TS_NAME || !quiet_function(p, prev_name);
        if (k == '[' && prev == TS_NAME) loop_mark(p, s, prev_name, LF_INDEXED);
        if (k == '<' || k == '>' || k == TS_LE || k == TS_GE) {
            if (prev == TS_NAME) {
                TsLexer pk = p->lex;
                advance(&pk);
                if (pk.token.kind == TS_NAME) {
                    loop_mark(p, s, prev_name, LF_CMP);
                    loop_mark(p, s, pk.token.text, LF_CMP);
                } else if (is_small_int_tok(pk.token)) {
                    loop_mark(p, s, prev_name, LF_CMP);
                }
            }
        }
        if (k == TS_NAME) {
            loop_mark(p, s, p->lex.token.text, LF_USED);
            if (prev == TS_INC || prev == TS_DEC)
                loop_mark(p, s, p->lex.token.text, prev == TS_DEC ? LF_WRITTEN | LF_DOWN : LF_WRITTEN);
        }
        if (k == '=' || k == TS_COMPOUND || k == TS_LOGICAL_ASSIGN) {
            if (prev == TS_NAME) {
                if (cf_str_eq(prev_name, CF_STR_LIT("length"))) return false;
                loop_mark(p, s, prev_name, LF_WRITTEN | (p->lex.token.text.ptr[0] == '+' ? 0 : LF_DOWN));
                bool ok_step = false;
                if (k == TS_COMPOUND && p->lex.token.text.len == 2 &&
                    (p->lex.token.text.ptr[0] == '+' || p->lex.token.text.ptr[0] == '-')) {
                    TsLexer pk = p->lex;
                    advance(&pk);
                    if (is_small_int_tok(pk.token)) {
                        TsLexer pk2 = pk;
                        advance(&pk2);
                        if (pk2.token.kind == ';' || pk2.token.kind == ')' || pk2.token.kind == ',')
                            ok_step = true;
                    }
                }
                if (!ok_step) loop_mark(p, s, prev_name, LF_NON_STEP);
            } else if (prev == ']') {
                s->has_subscript_write = true;
            } else if (prev == '}') {
                s->all_written = true;
            }
        } else if ((k == TS_INC || k == TS_DEC) && prev == TS_NAME) {
            loop_mark(p, s, prev_name, k == TS_DEC ? LF_WRITTEN | LF_DOWN : LF_WRITTEN);
        }
        if (k == '{') { brace++; started = true; }
        else if (k == '}') {
            if (!brace) return true;
            brace--;
            if (!brace && !paren && !in_header) return true;
        } else if (k == '(') {
            paren++;
        } else if (k == ')') {
            if (!paren) return false;
            paren--;
            if (!paren && in_header) in_header = false;
        } else if (k == TS_IF || k == TS_WHILE || k == TS_FOR) {
            if (!brace && !paren) in_header = true;
            started = true;
        } else if (k == ';' && !brace && !paren && !in_header) {
            return true;
        } else {
            started = true;
        }
        prev = k;
        if (k == TS_NAME) prev_name = p->lex.token.text;
        advance(&p->lex);
        if (!brace && !paren && !in_header && started &&
            p->lex.token.kind && p->lex.token.kind != TS_ELSE &&
            prev == ';')
            return true;
    }
    return false;
}

static bool scan_loop_hoistable(TsParser *p, bool counted, TsLoopScan *s) {
    TsLexer saved = p->lex;
    memset(s->lf, 0, p->local_count);
    s->all_written = false;
    s->has_return_or_labeled = false;
    s->has_subscript_write = s->has_calls = s->has_loops = false;
    s->token_count = 0;
    int prev = 0;
    CfStr prev_name = {0};
    unsigned paren = 0;
    bool in_for_inc = false;
    if (!counted) {
        if (p->lex.token.kind != '(') { p->lex = saved; return false; }
        advance(&p->lex);
        paren = 1;
    } else {
        paren = 1;
    }
    while (p->lex.token.kind && paren) {
        int k = p->lex.token.kind;
        s->token_count++;
        if (k == TS_NEW || k == TS_DELETE || k == TS_YIELD || k == TS_AWAIT ||
            k == TS_THROW || k == TS_FUNCTION || k == TS_ARROW) {
            p->lex = saved;
            return false;
        }
        if (k == '(' && (prev == TS_NAME || prev == ']' || prev == ')'))
            s->has_calls |= prev != TS_NAME || !quiet_function(p, prev_name);
        if (k == '[' && prev == TS_NAME) loop_mark(p, s, prev_name, LF_INDEXED);
        if (counted && k == ';' && paren == 1) in_for_inc = true;
        if (k == '<' || k == '>' || k == TS_LE || k == TS_GE) {
            if (prev == TS_NAME) {
                TsLexer pk = p->lex;
                advance(&pk);
                if (pk.token.kind == TS_NAME) {
                    loop_mark(p, s, prev_name, LF_CMP);
                    loop_mark(p, s, pk.token.text, LF_CMP);
                } else if (is_small_int_tok(pk.token)) {
                    loop_mark(p, s, prev_name, LF_CMP);
                }
            }
        }
        if (k == TS_NAME) {
            loop_mark(p, s, p->lex.token.text, LF_USED);
            if (prev == TS_INC || prev == TS_DEC)
                loop_mark(p, s, p->lex.token.text, prev == TS_DEC ? LF_WRITTEN | LF_DOWN : LF_WRITTEN);
        }
        if ((k == '=' || k == TS_COMPOUND || k == TS_LOGICAL_ASSIGN) && prev == TS_NAME) {
            loop_mark(p, s, prev_name, LF_WRITTEN | (p->lex.token.text.ptr[0] == '+' ? 0 : LF_DOWN));
            bool ok_step = false;
            if (k == TS_COMPOUND && p->lex.token.text.len == 2 &&
                (p->lex.token.text.ptr[0] == '+' || p->lex.token.text.ptr[0] == '-')) {
                TsLexer pk = p->lex;
                advance(&pk);
                TsLexer pk2 = pk;
                advance(&pk2);
                bool delim = pk2.token.kind == ')' || pk2.token.kind == ',' || pk2.token.kind == ';';
                if (delim && is_small_int_tok(pk.token)) {
                    ok_step = true;
                } else if (delim && in_for_inc && pk.token.kind == TS_NAME) {
                    ok_step = true;
                    loop_mark(p, s, prev_name, LF_HDR_STEP | LF_DOWN);
                    loop_mark(p, s, pk.token.text, LF_HDR_RHS);
                }
            }
            if (!ok_step) loop_mark(p, s, prev_name, LF_NON_STEP);
        } else if ((k == TS_INC || k == TS_DEC) && prev == TS_NAME) {
            loop_mark(p, s, prev_name, k == TS_DEC ? LF_WRITTEN | LF_DOWN : LF_WRITTEN);
        }
        if (k == '(') paren++;
        else if (k == ')') paren--;
        prev = k;
        if (k == TS_NAME) prev_name = p->lex.token.text;
        advance(&p->lex);
    }
    if (paren) { p->lex = saved; return false; }
    bool ok = scan_loop_stmt(p, s);
    p->lex = saved;
    return ok;
}

/* `i < a.length;` with an integer `i` and the length in a slot goes straight to
 * the body while that is known and larger. The test itself follows, for the
 * end of the loop and everything else. */
static const TsLocal *length_test(TsParser *p, const TsLocal **array) {
    TsLexer look = p->lex;
    if (look.token.kind != TS_NAME) return NULL;
    const TsLocal *i = find_local(p, look.token.text);
    advance(&look);
    if (!i || i->type != TS_TYPE_INT || i->cell || look.token.kind != '<') return NULL;
    advance(&look);
    if (look.token.kind != TS_NAME) return NULL;
    *array = find_local(p, look.token.text);
    advance(&look);
    if (!*array || !(*array)->view_length || look.token.kind != '.') return NULL;
    advance(&look);
    if (look.token.kind != TS_NAME || !cf_str_eq(look.token.text, CF_STR_LIT("length"))) return NULL;
    advance(&look);
    return look.token.kind == ';' ? i : NULL;
}

static void emit_loop_core(TsParser *p, bool counted) {
    TsLoopSites sites = reserve_sites(p);
    uint32_t head = label(p);
    TsControl loop = {.first_local = p->local_count, .step = head, .end = label(p), .outer = p->control, .sites = sites};
    branch(p, OP_LABEL, WIRE_NONE, head);
    const TsLocal *array = NULL, *index = counted ? length_test(p, &array) : NULL;
    refresh_views(p, index ? array : NULL);
    if (!counted || p->lex.token.kind != ';') {
        if (counted) {
            uint32_t body = label(p), unknown = label(p);
            if (index) {
                branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, read_slot(p, TY_I64, index->slot),
                                       read_slot(p, TY_I64, array->view_length), 0), unknown);
                branch(p, OP_JMP, WIRE_NONE, body);
                rare(p, unknown);
                p->seldom++;
                refresh_view(p, array);
            }
            condition_into(p, ';', loop.end);
            if (index) {
                p->seldom--;
                branch(p, OP_LABEL, WIRE_NONE, body);
            }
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
        discard_sequence(p);
        expect(p, ')', "')' after for increment");
        p->lex = after;
    }
    if (!exits || increment.token.kind) branch(p, OP_JMP, WIRE_NONE, head);
    branch(p, OP_LABEL, WIRE_NONE, loop.end);
}

static bool ts_simd_enabled(void) {
    static int no_simd = -1;
    if (no_simd < 0) no_simd = getenv("CF_NO_SIMD") ? 1 : 0;
    if (no_simd || (g_cf.cli_flags & CLI_VERILOG)) return false;
    return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64;
}

static uint16_t vec_slot(TsParser *p) {
    if (p->core->num_locals >= MAX_LOCALS)
        ts_die(p->lex.token.line, "too many local slots");
    cf_flop_count(p->core, true);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = 1, .is_vec = 1});
}

/* Emit a 4x-unrolled 128-bit f64x2 SIMD reduction (8 doubles / 64B per iter)
 * for canonical dense number[] sum loops:
 *   for (let i = ...; i < bound; i++) { [const tmp = a[i];] s += a[i] | tmp; }
 * Updates `s` and advances `i` to the last multiple-of-8 boundary, then falls
 * through to the scalar fast loop for the remaining 0..7 tail elements. */
static void try_emit_ts_simd_array_sum(TsParser *p, bool counted) {
    if (!counted || !ts_simd_enabled() || p->core->num_locals + 10 >= MAX_LOCALS) return;
    TsLexer lex = p->lex;
    /* Condition: iv < bnd  OR  iv < arr.length */
    if (lex.token.kind != TS_NAME) return;
    CfStr iv_name = lex.token.text;
    advance(&lex);
    if (lex.token.kind != '<') return;
    advance(&lex);
    if (lex.token.kind != TS_NAME) return;
    CfStr bnd_name = lex.token.text;
    advance(&lex);
    bool bnd_is_len = false;
    if (lex.token.kind == '.') {
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("length"))) return;
        bnd_is_len = true;
        advance(&lex);
    }
    if (lex.token.kind != ';') return;
    advance(&lex);
    /* Increment: iv++  OR  ++iv  OR  iv += 1 */
    if (lex.token.kind == TS_INC) {
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
    } else if (lex.token.kind == TS_NAME && cf_str_eq(lex.token.text, iv_name)) {
        advance(&lex);
        if (lex.token.kind == TS_INC) {
            advance(&lex);
        } else if (lex.token.kind == TS_COMPOUND && cf_str_eq(lex.token.text, CF_STR_LIT("+="))) {
            advance(&lex);
            if (lex.token.kind != TS_NUM || !cf_str_eq(lex.token.text, CF_STR_LIT("1"))) return;
            advance(&lex);
        } else return;
    } else return;
    if (lex.token.kind != ')') return;
    advance(&lex);
    /* Body: optional `{ ... }`, either `s += a[i];` or `const t [: number] = a[i]; s += t;` */
    bool braced = false;
    if (lex.token.kind == '{') { braced = true; advance(&lex); }
    CfStr tmp_name = {0}, arr_name = {0}, acc_name = {0};
    if (lex.token.kind == TS_CONST || lex.token.kind == TS_LET) {
        advance(&lex);
        if (lex.token.kind != TS_NAME) return;
        tmp_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind == ':') {
            advance(&lex);
            if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("number"))) return;
            advance(&lex);
        }
        if (lex.token.kind != '=') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME) return;
        arr_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind != '[') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
        if (lex.token.kind != ']') return;
        advance(&lex);
        if (lex.token.kind == ';') advance(&lex);
    }
    if (lex.token.kind != TS_NAME) return;
    acc_name = lex.token.text;
    advance(&lex);
    if (lex.token.kind != TS_COMPOUND || !cf_str_eq(lex.token.text, CF_STR_LIT("+="))) return;
    advance(&lex);
    if (tmp_name.len) {
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, tmp_name)) return;
        advance(&lex);
    } else {
        if (lex.token.kind != TS_NAME) return;
        arr_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind != '[') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
        if (lex.token.kind != ']') return;
        advance(&lex);
    }
    if (lex.token.kind == ';') advance(&lex);
    if (braced) {
        if (lex.token.kind != '}') return;
    }

    TsLocal *iv_loc = find_local(p, iv_name);
    TsLocal *arr_loc = find_local(p, arr_name);
    TsLocal *acc_loc = find_local(p, acc_name);
    if (!iv_loc || iv_loc->type != TS_TYPE_INT || iv_loc->cell) return;
    if (!arr_loc || !arr_loc->dense_base_slot || !arr_loc->dense_readonly ||
        arr_loc->dense_kind_cached != CF_TS_DENSE_NUMBER) return;
    if (!acc_loc || acc_loc->type != TY_F64 || acc_loc->cell) return;
    uint16_t bnd_slot = 0;
    if (bnd_is_len) {
        if (!cf_str_eq(bnd_name, arr_name)) return;
        bnd_slot = arr_loc->dense_len_slot;
    } else {
        TsLocal *bnd_loc = find_local(p, bnd_name);
        if (!bnd_loc || bnd_loc->type != TS_TYPE_INT || bnd_loc->cell) return;
        bnd_slot = bnd_loc->slot;
    }

    /* Runtime guard: iv >= 0 && bnd <= dense_len && (bnd - iv) >= 8 */
    uint32_t lbl_vec = label(p), lbl_done = label(p);
    uint16_t iv0 = read_slot(p, TY_I64, iv_loc->slot);
    uint16_t bnd = read_slot(p, TY_I64, bnd_slot);
    uint16_t zero = constant(p, FLAG_NONNEG, 0);
    uint16_t ge0 = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, iv0, zero, 0);
    branch(p, OP_BRZ, ge0, lbl_done);
    if (!bnd_is_len) {
        uint16_t dlen = read_slot(p, TY_I64, arr_loc->dense_len_slot);
        uint16_t in_len = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, bnd, dlen, 0);
        branch(p, OP_BRZ, in_len, lbl_done);
    }
    uint16_t rem = op(p, OP_SUB, 0, bnd, iv0);
    uint16_t k8 = constant(p, FLAG_NONNEG, 8);
    uint16_t has8 = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, rem, k8, 0);
    branch(p, OP_BRZ, has8, lbl_done);

    /* lim = iv0 + ((bnd - iv0) & ~7) */
    uint16_t mask = constant(p, 0, -8);
    uint16_t nvec = op(p, OP_AND, 0, rem, mask);
    uint16_t lim = op(p, OP_ADD, 0, iv0, nvec);
    uint16_t base = read_slot(p, TY_I64, arr_loc->dense_base_slot);
    uint16_t sh3 = constant(p, FLAG_NONNEG, 3);
    uint16_t p_start = op(p, OP_ADD, 0, base, op(p, OP_SHL, 0, iv0, sh3));
    uint16_t p_end = op(p, OP_ADD, 0, base, op(p, OP_SHL, 0, lim, sh3));

    uint16_t va0_sl = vec_slot(p);
    uint16_t va1_sl = vec_slot(p);
    uint16_t va2_sl = vec_slot(p);
    uint16_t va3_sl = vec_slot(p);
    uint16_t ptr_sl = slot(p, TY_I64);
    uint16_t end_sl = slot(p, TY_I64);

    uint16_t zf = constant(p, FLAG_FLOAT, 0);
    uint16_t vz = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, zf, WIRE_NONE, 0);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va0_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va1_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va2_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va3_sl);
    write_slot(p, ts_value(TY_I64, p_start), ptr_sl);
    write_slot(p, ts_value(TY_I64, p_end), end_sl);

    branch(p, OP_LABEL, WIRE_NONE, lbl_vec);
    {
        uint16_t ptr = read_slot(p, TY_I64, ptr_sl);
        uint16_t ac0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
        uint16_t ac1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
        uint16_t ac2 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va2_sl);
        uint16_t ac3 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va3_sl);
        uint16_t v0 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ptr, WIRE_NONE, 0);
        uint16_t v1 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ptr, WIRE_NONE, 16);
        uint16_t v2 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ptr, WIRE_NONE, 32);
        uint16_t v3 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ptr, WIRE_NONE, 48);
        ac0 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac0, v0, 0);
        ac1 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac1, v1, 0);
        ac2 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac2, v2, 0);
        ac3 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac3, v3, 0);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, (int32_t)va0_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, (int32_t)va1_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac2, WIRE_NONE, (int32_t)va2_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac3, WIRE_NONE, (int32_t)va3_sl);
        uint16_t k64 = constant(p, FLAG_NONNEG, 64);
        uint16_t nptr = op(p, OP_ADD, 0, ptr, k64);
        write_slot(p, ts_value(TY_I64, nptr), ptr_sl);
        uint16_t ep = read_slot(p, TY_I64, end_sl);
        uint16_t more = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nptr, ep, 0);
        branch(p, OP_BRNZ, more, lbl_vec);
    }
    /* Horizontal fold: acc += hsum((va0 + va1) + (va2 + va3)); iv = lim; */
    {
        uint16_t ac0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
        uint16_t ac1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
        uint16_t ac2 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va2_sl);
        uint16_t ac3 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va3_sl);
        uint16_t s01 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac0, ac1, 0);
        uint16_t s23 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac2, ac3, 0);
        uint16_t sall = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, s01, s23, 0);
        uint16_t hsum = emit(p, OP_VHSUM, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, sall, WIRE_NONE, 0);
        uint16_t cur = read_slot(p, TY_F64, acc_loc->slot);
        uint16_t upd = op(p, OP_FADD, FLAG_FLOAT, cur, hsum);
        write_slot(p, ts_value(TY_F64, upd), acc_loc->slot);
        uint16_t ep = read_slot(p, TY_I64, end_sl);
        uint16_t b2 = read_slot(p, TY_I64, arr_loc->dense_base_slot);
        uint16_t diff = op(p, OP_SUB, 0, ep, b2);
        uint16_t new_iv = emit(p, OP_LSR_IMM, FLAG_PURE, 0, diff, WIRE_NONE, 3);
        write_slot(p, ts_value(TY_I64, new_iv), iv_loc->slot);
    }
    branch(p, OP_LABEL, WIRE_NONE, lbl_done);
}

/* Recognize `for (let i = init; i < / <= bnd; i++) arr.push(false|true);` on a
 * typed boolean[] local and replace the N runtime calls with one bulk dense fill
 * (falling back to the scalar loop on non-integer or huge bounds). */
static bool try_emit_ts_push_fill_bool(TsParser *p, bool counted, unsigned first) {
    if (!counted || p->in_closure || p->local_count != first + 1) return false;
    TsLocal *iv_loc = &p->locals[first];
    if (iv_loc->type != TY_F64 || iv_loc->cell) return false;
    TsLexer lex = p->lex;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_loc->name)) return false;
    advance(&lex);
    bool inclusive = false;
    if (lex.token.kind == '<') inclusive = false;
    else if (lex.token.kind == TS_LE) inclusive = true;
    else return false;
    advance(&lex);
    if (lex.token.kind != TS_NAME) return false;
    CfStr bnd_name = lex.token.text;
    advance(&lex);
    if (lex.token.kind != ';') return false;
    advance(&lex);
    /* iv++ or ++iv */
    if (lex.token.kind == TS_INC) {
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_loc->name)) return false;
        advance(&lex);
    } else if (lex.token.kind == TS_NAME && cf_str_eq(lex.token.text, iv_loc->name)) {
        advance(&lex);
        if (lex.token.kind != TS_INC) return false;
        advance(&lex);
    } else return false;
    if (lex.token.kind != ')') return false;
    advance(&lex);
    bool braced = false;
    if (lex.token.kind == '{') { braced = true; advance(&lex); }
    if (lex.token.kind != TS_NAME) return false;
    CfStr arr_name = lex.token.text;
    advance(&lex);
    if (lex.token.kind != '.') return false;
    advance(&lex);
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("push"))) return false;
    advance(&lex);
    if (lex.token.kind != '(') return false;
    advance(&lex);
    bool fill_val = false;
    if (lex.token.kind == TS_TRUE) fill_val = true;
    else if (lex.token.kind == TS_FALSE) fill_val = false;
    else return false;
    advance(&lex);
    if (lex.token.kind != ')') return false;
    advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    if (braced) {
        if (lex.token.kind != '}') return false;
        advance(&lex);
    }
    TsLocal *bnd_loc = find_local(p, bnd_name);
    TsLocal *arr_loc = find_local(p, arr_name);
    if (!bnd_loc || (bnd_loc->type != TY_F64 && bnd_loc->type != TS_TYPE_INT) || bnd_loc->cell) return false;
    if (!arr_loc || arr_loc->type != TS_TYPE_ANY || arr_loc->cell || arr_loc->elem_type != TY_BOOL) return false;

    /* Guard: iv0 and bnd0 are exact int32s and count = bnd0 - iv0 + inclusive <= 100000000. */
    uint32_t slow = label(p), done = label(p);
    uint16_t iv_f = read_slot(p, TY_F64, iv_loc->slot);
    uint16_t iv_i = op(p, OP_SXTW, 0, op(p, OP_FTOI, 0, iv_f, WIRE_NONE), WIRE_NONE);
    uint16_t iv_ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                          op(p, OP_ITOF, FLAG_FLOAT, iv_i, WIRE_NONE), iv_f, 0);
    branch(p, OP_BRZ, iv_ok, slow);
    uint16_t bnd_i;
    if (bnd_loc->type == TS_TYPE_INT) {
        bnd_i = read_slot(p, TY_I64, bnd_loc->slot);
    } else {
        uint16_t bnd_f = read_slot(p, TY_F64, bnd_loc->slot);
        bnd_i = op(p, OP_SXTW, 0, op(p, OP_FTOI, 0, bnd_f, WIRE_NONE), WIRE_NONE);
        uint16_t bnd_ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               op(p, OP_ITOF, FLAG_FLOAT, bnd_i, WIRE_NONE), bnd_f, 0);
        branch(p, OP_BRZ, bnd_ok, slow);
    }
    uint16_t count_i = op(p, OP_SUB, 0, bnd_i, iv_i);
    if (inclusive) count_i = op(p, OP_ADD, 0, count_i, constant(p, FLAG_NONNEG, 1));
    uint16_t cap = constant(p, FLAG_NONNEG, 100000000);
    uint16_t in_cap = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, count_i, cap, 0);
    branch(p, OP_BRZ, in_cap, slow);
    uint16_t count_f = op(p, OP_ITOF, FLAG_FLOAT, count_i, WIRE_NONE);
    TsValue args[3] = {
        ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, arr_loc->slot)),
        ts_value(TY_F64, count_f),
        ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, fill_val ? 1 : 0))
    };
    runtime_call(p, CF_STR_LIT("__cf_ts_array_push_fill_bool"), TY_VOID, args, 3);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    emit_loop_core(p, counted);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return true;
}

/* Emit a 128-bit NEON/SSE2 loop for dense boolean[] constant fill (64B/iter)
 * or zero/nonzero count (`if (!a[i]) count++`, 32B/iter via OP_VCMPEQZ+OP_VPADAL). */
static void try_emit_ts_simd_bool_loop(TsParser *p, bool counted) {
    if (!counted || !ts_simd_enabled() || p->core->num_locals + 10 >= MAX_LOCALS) return;
    TsLexer lex = p->lex;
    if (lex.token.kind != TS_NAME) return;
    CfStr iv_name = lex.token.text;
    advance(&lex);
    bool inclusive = false;
    if (lex.token.kind == '<') inclusive = false;
    else if (lex.token.kind == TS_LE) inclusive = true;
    else return;
    advance(&lex);
    if (lex.token.kind != TS_NAME) return;
    CfStr bnd_name = lex.token.text;
    advance(&lex);
    bool bnd_is_len = false;
    if (lex.token.kind == '.') {
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("length"))) return;
        bnd_is_len = true;
        advance(&lex);
    }
    if (lex.token.kind != ';') return;
    advance(&lex);
    if (lex.token.kind == TS_INC) {
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
    } else if (lex.token.kind == TS_NAME && cf_str_eq(lex.token.text, iv_name)) {
        advance(&lex);
        if (lex.token.kind != TS_INC) return;
        advance(&lex);
    } else return;
    if (lex.token.kind != ')') return;
    advance(&lex);
    bool braced = false;
    if (lex.token.kind == '{') { braced = true; advance(&lex); }

    bool is_fill = false, is_count = false, fill_val = false, neg_cond = false;
    CfStr arr_name = {0}, acc_name = {0};
    if (lex.token.kind == TS_IF && g_cf.target_arch == ARCH_ARM64) {
        advance(&lex);
        if (lex.token.kind != '(') return;
        advance(&lex);
        if (lex.token.kind == '!') { neg_cond = true; advance(&lex); }
        if (lex.token.kind != TS_NAME) return;
        arr_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind != '[') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
        if (lex.token.kind != ']') return;
        advance(&lex);
        if (lex.token.kind != ')') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME) return;
        acc_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind != TS_INC) return;
        advance(&lex);
        if (lex.token.kind == ';') advance(&lex);
        if (braced && lex.token.kind != '}') return;
        is_count = true;
    } else if (lex.token.kind == TS_NAME) {
        arr_name = lex.token.text;
        advance(&lex);
        if (lex.token.kind != '[') return;
        advance(&lex);
        if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iv_name)) return;
        advance(&lex);
        if (lex.token.kind != ']') return;
        advance(&lex);
        if (lex.token.kind != '=') return;
        advance(&lex);
        if (lex.token.kind == TS_TRUE) fill_val = true;
        else if (lex.token.kind == TS_FALSE) fill_val = false;
        else return;
        advance(&lex);
        if (lex.token.kind == ';') advance(&lex);
        if (braced && lex.token.kind != '}') return;
        is_fill = true;
    } else return;

    TsLocal *iv_loc = find_local(p, iv_name);
    TsLocal *arr_loc = find_local(p, arr_name);
    if (!iv_loc || iv_loc->type != TS_TYPE_INT || iv_loc->cell) return;
    if (!arr_loc || !arr_loc->dense_base_slot ||
        arr_loc->dense_kind_cached != CF_TS_DENSE_BOOL) return;
    if (is_count && !arr_loc->dense_readonly) return;
    TsLocal *acc_loc = is_count ? find_local(p, acc_name) : NULL;
    if (is_count && (!acc_loc || acc_loc->type != TS_TYPE_INT || acc_loc->cell)) return;
    uint16_t bnd_slot = 0;
    if (bnd_is_len) {
        if (!cf_str_eq(bnd_name, arr_name)) return;
        bnd_slot = arr_loc->dense_len_slot;
    } else {
        TsLocal *bnd_loc = find_local(p, bnd_name);
        if (!bnd_loc || bnd_loc->type != TS_TYPE_INT || bnd_loc->cell) return;
        bnd_slot = bnd_loc->slot;
    }

    uint32_t lbl_vec = label(p), lbl_done = label(p);
    uint16_t iv0 = read_slot(p, TY_I64, iv_loc->slot);
    uint16_t bnd = read_slot(p, TY_I64, bnd_slot);
    if (inclusive) bnd = op(p, OP_ADD, 0, bnd, constant(p, FLAG_NONNEG, 1));
    uint16_t zero = constant(p, FLAG_NONNEG, 0);
    branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, iv0, zero, 0), lbl_done);
    uint16_t dlen = read_slot(p, TY_I64, arr_loc->dense_len_slot);
    branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, bnd, dlen, 0), lbl_done);
    uint16_t rem = op(p, OP_SUB, 0, bnd, iv0);
    int64_t step = is_fill ? 64 : 32;
    branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, rem, constant(p, FLAG_NONNEG, step), 0), lbl_done);

    uint16_t nvec = op(p, OP_AND, 0, rem, constant(p, 0, -step));
    uint16_t lim = op(p, OP_ADD, 0, iv0, nvec);
    uint16_t base = read_slot(p, TY_I64, arr_loc->dense_base_slot);
    uint16_t ptr_sl = slot(p, TY_I64), end_sl = slot(p, TY_I64);
    write_slot(p, ts_value(TY_I64, op(p, OP_ADD, 0, base, iv0)), ptr_sl);
    write_slot(p, ts_value(TY_I64, op(p, OP_ADD, 0, base, lim)), end_sl);

    if (is_fill) {
        uint16_t fv = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                           constant(p, FLAG_NONNEG, fill_val ? 1 : 0), WIRE_NONE, 0);
        uint16_t fv_sl = vec_slot(p);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, fv, WIRE_NONE, (int32_t)fv_sl);
        branch(p, OP_LABEL, WIRE_NONE, lbl_vec);
        uint16_t ptr = read_slot(p, TY_I64, ptr_sl);
        uint16_t vv = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)fv_sl);
        for (int off = 0; off < 64; off += 16) {
            uint16_t st = emit(p, OP_VSTORE, 0, VEC_I8x16, ptr, WIRE_NONE, off);
            g_cf.nodes[st].in2 = vv;
        }
        uint16_t nptr = op(p, OP_ADD, 0, ptr, constant(p, FLAG_NONNEG, 64));
        write_slot(p, ts_value(TY_I64, nptr), ptr_sl);
        branch(p, OP_BRNZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nptr, read_slot(p, TY_I64, end_sl), 0), lbl_vec);
    } else {
        uint16_t z32 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I32x4, zero, WIRE_NONE, 0);
        uint16_t v1 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, constant(p, FLAG_NONNEG, 1), WIRE_NONE, 0);
        uint16_t va0_sl = vec_slot(p), va1_sl = vec_slot(p), v1_sl = vec_slot(p);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, (int32_t)va0_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, (int32_t)va1_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v1, WIRE_NONE, (int32_t)v1_sl);
        branch(p, OP_LABEL, WIRE_NONE, lbl_vec);
        uint16_t ptr = read_slot(p, TY_I64, ptr_sl);
        uint16_t ac0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
        uint16_t ac1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
        uint16_t b0 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ptr, WIRE_NONE, 0);
        uint16_t b1 = emit(p, OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ptr, WIRE_NONE, 16);
        if (neg_cond) {
            uint16_t ones = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v1_sl);
            b0 = emit(p, OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, emit(p, OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, b0, WIRE_NONE, 0), ones, 0);
            b1 = emit(p, OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, emit(p, OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, b1, WIRE_NONE, 0), ones, 0);
        }
        ac0 = emit(p, OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, b0, 0);
        ac1 = emit(p, OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, b1, 0);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, (int32_t)va0_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, (int32_t)va1_sl);
        uint16_t nptr = op(p, OP_ADD, 0, ptr, constant(p, FLAG_NONNEG, 32));
        write_slot(p, ts_value(TY_I64, nptr), ptr_sl);
        branch(p, OP_BRNZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nptr, read_slot(p, TY_I64, end_sl), 0), lbl_vec);
        uint16_t f0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
        uint16_t f1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
        uint16_t hcnt = emit(p, OP_VHSUM, FLAG_PURE, VEC_I32x4,
                             emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_I32x4, f0, f1, 0), WIRE_NONE, 0);
        write_slot(p, ts_value(TY_I64, op(p, OP_ADD, 0, read_slot(p, TY_I64, acc_loc->slot), hcnt)), acc_loc->slot);
    }
    write_slot(p, ts_value(TY_I64, op(p, OP_SUB, 0, read_slot(p, TY_I64, end_sl), read_slot(p, TY_I64, arr_loc->dense_base_slot))), iv_loc->slot);
    branch(p, OP_LABEL, WIRE_NONE, lbl_done);
}

static bool match_tok_str(TsLexer *lex, int kind, const char *s) {
    if (lex->token.kind != kind) return false;
    if (s && !cf_str_eq(lex->token.text, cf_str_cstr(s))) return false;
    advance(lex);
    return true;
}

static bool match_unit_increment(TsLexer *lex, CfStr name) {
    bool prefix = lex_take(lex, TS_INC);
    if (!cf_str_eq(lex->token.text, name) || !lex_take(lex, TS_NAME)) return false;
    return prefix || lex_take(lex, TS_INC);
}

/* A loop with no other work can add an invariant in one step when every
 * partial sum is exact. The triangle bound covers the product and every
 * intermediate integer, even if the addend and initial sum have opposite
 * signs. Keep the original doubles for the arithmetic to preserve -0. */
static void emit_repeated_sum(TsParser *p, const TsLocal *iv, const TsLocal *acc,
                              const TsLocal *term, CfStr key, uint16_t bound, uint16_t count) {
    uint32_t scalar = label(p);
    /* Leave short and empty loops alone, including nullish receivers. */
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_GE, count, WIRE_NONE, 8), scalar);
    TsValue step = ts_value(term->type, read_slot(p, term->type, term->slot));
    if (key.ptr) {
        TsValue args[] = {step, ascii_literal(p, key)};
        step = runtime_call(p, CF_STR_LIT("__cf_ts_own_number"), TY_F64, args, 2);
    }
    TsValue initial = ts_value(TY_F64, read_slot(p, TY_F64, acc->slot));
    /* floor(x) >= x rejects fractions and NaN. The bound below rejects infinities. */
    TsValue whole = ts_value(TY_F64, op(p, OP_FFLOOR, FLAG_FLOAT, step.wire, WIRE_NONE));
    branch(p, OP_BRZ, compare(p, TS_GE, whole, step), scalar);
    whole.wire = op(p, OP_FFLOOR, FLAG_FLOAT, initial.wire, WIRE_NONE);
    branch(p, OP_BRZ, compare(p, TS_GE, whole, initial), scalar);
    uint16_t trips = op(p, OP_ITOF, FLAG_FLOAT, count, WIRE_NONE);
    uint16_t delta = op(p, OP_FMUL, FLAG_FLOAT, trips, step.wire);
    uint16_t magnitude = op(p, OP_FADD, FLAG_FLOAT,
                            op(p, OP_FABS, FLAG_FLOAT, initial.wire, WIRE_NONE),
                            op(p, OP_FABS, FLAG_FLOAT, delta, WIRE_NONE));
    branch(p, OP_BRZ, compare(p, '<', ts_value(TY_F64, magnitude), number_value(p, 0x1p53)), scalar);
    write_slot(p, ts_value(TY_F64, op(p, OP_FADD, FLAG_FLOAT, initial.wire, delta)), acc->slot);
    write_slot(p, ts_value(TY_I64, bound), iv->slot);
    branch(p, OP_LABEL, WIRE_NONE, scalar);
}

/* Match a single addition and a unit increment. The integer version of
 * the loop has already checked the counter and bound. */
static void try_emit_ts_count_sum(TsParser *p, bool counted) {
    if ((g_cf.cli_flags & CLI_VERILOG) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64)) return;
    TsLexer lex = p->lex;
    if (!counted && !lex_take(&lex, '(')) return;
    if (lex.token.kind != TS_NAME) return;
    CfStr iv_name = lex.token.text;
    advance(&lex);
    if (!lex_take(&lex, '<')) return;
    TsToken limit = lex.token;
    if (!lex_take(&lex, TS_NAME) && !lex_take(&lex, TS_NUM)) return;
    if (counted && (!lex_take(&lex, ';') || !match_unit_increment(&lex, iv_name))) return;
    if (!lex_take(&lex, ')')) return;
    bool braced = lex_take(&lex, '{');
    if (!counted && !braced) return;
    CfStr acc_name = lex.token.text;
    if (!lex_take(&lex, TS_NAME) || !match_tok_str(&lex, TS_COMPOUND, "+=")) return;
    CfStr rhs = lex.token.text, key = {0};
    if (!lex_take(&lex, TS_NAME)) return;
    if (lex_take(&lex, '(')) {
        int fn = find_function(p->file, rhs);
        if (fn < 0 || find_local(p, rhs) || p->has_handlers || functions[fn].mutable_slot) return;
        key = returned_field(fn);
        rhs = lex.token.text;
        if (!key.ptr || !lex_take(&lex, TS_NAME) || !lex_take(&lex, ')')) return;
    } else if (lex_take(&lex, '.')) {
        key = lex.token.text;
        if (!lex_take(&lex, TS_NAME)) return;
    }
    /* Reject trailing operators and additional statements. */
    bool terminated = lex_take(&lex, ';');
    if (counted && !terminated && lex.token.kind != '}' && lex.token.kind) return;
    if (!counted) {
        if (!terminated && lex.token.kind != TS_NAME) return;
        if (!match_unit_increment(&lex, iv_name)) return;
        lex_take(&lex, ';');
    }
    if (braced && lex.token.kind != '}') return;

    const TsLocal *iv_loc = find_local(p, iv_name);
    const TsLocal *acc_loc = find_local(p, acc_name);
    const TsLocal *term = find_local(p, rhs);
    if (!iv_loc || iv_loc->type != TS_TYPE_INT || iv_loc->cell ||
        !acc_loc || acc_loc->type != TY_F64 || acc_loc->cell ||
        !term || term->cell || term == acc_loc) return;
    if (term == iv_loc) {
        if (key.ptr || limit.kind != TS_NAME || !ts_simd_enabled() || p->core->num_locals + 10 >= MAX_LOCALS)
            return;
    } else if (key.ptr) {
        if (term->type != TS_TYPE_ANY || term->class_id) return;
    } else if (term->type != TY_F64) return;

    uint16_t bnd;
    if (limit.kind == TS_NAME) {
        const TsLocal *bound = find_local(p, limit.text);
        if (!bound || bound->type != TS_TYPE_INT || bound->cell || bound == iv_loc) return;
        bnd = read_slot(p, TY_I64, bound->slot);
    } else {
        double n = decimal_literal(limit);
        if (!(n >= 0 && n <= INT32_MAX && n == (int32_t)n)) return;
        bnd = constant(p, FLAG_NONNEG, (int64_t)n);
    }
    uint16_t iv0 = read_slot(p, TY_I64, iv_loc->slot);
    uint16_t rem = op(p, OP_SUB, 0, bnd, iv0);
    if (term != iv_loc) {
        emit_repeated_sum(p, iv_loc, acc_loc, term, key, bnd, rem);
        return;
    }

    /* Sum the counter itself with a 2x-unrolled f64x2 NEON/SSE2 loop. */
    uint32_t lbl_vec = label(p), lbl_done = label(p);
    branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, rem, constant(p, FLAG_NONNEG, 4), 0), lbl_done);

    uint16_t nvec = op(p, OP_AND, 0, rem, constant(p, 0, -4));
    uint16_t lim = op(p, OP_ADD, 0, iv0, nvec);
    uint16_t iv0_f = op(p, OP_ITOF, FLAG_FLOAT, iv0, WIRE_NONE);
    uint16_t iv1_f = op(p, OP_FADD, FLAG_FLOAT, iv0_f, number_value(p, 1.0).wire);
    uint16_t v_i0 = emit(p, OP_VPACK2, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, iv0_f, iv1_f, 0);
    uint16_t v_2 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, number_value(p, 2.0).wire, WIRE_NONE, 0);
    uint16_t v_i1 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, v_i0, v_2, 0);
    uint16_t vz = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, constant(p, FLAG_FLOAT, 0), WIRE_NONE, 0);

    uint16_t va0_sl = vec_slot(p), va1_sl = vec_slot(p);
    uint16_t vi0_sl = vec_slot(p), vi1_sl = vec_slot(p);
    uint16_t k_sl = slot(p, TY_I64), lim_sl = slot(p, TY_I64);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va0_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, (int32_t)va1_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_i0, WIRE_NONE, (int32_t)vi0_sl);
    emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_i1, WIRE_NONE, (int32_t)vi1_sl);
    write_slot(p, ts_value(TY_I64, iv0), k_sl);
    write_slot(p, ts_value(TY_I64, lim), lim_sl);

    branch(p, OP_LABEL, WIRE_NONE, lbl_vec);
    {
        uint16_t ac0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
        uint16_t ac1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
        uint16_t ci0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)vi0_sl);
        uint16_t ci1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)vi1_sl);
        uint16_t v_4 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, number_value(p, 4.0).wire, WIRE_NONE, 0);
        ac0 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac0, ci0, 0);
        ac1 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ac1, ci1, 0);
        ci0 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ci0, v_4, 0);
        ci1 = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, ci1, v_4, 0);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, (int32_t)va0_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, (int32_t)va1_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ci0, WIRE_NONE, (int32_t)vi0_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, ci1, WIRE_NONE, (int32_t)vi1_sl);
        uint16_t nk = op(p, OP_ADD, 0, read_slot(p, TY_I64, k_sl), constant(p, FLAG_NONNEG, 4));
        write_slot(p, ts_value(TY_I64, nk), k_sl);
        branch(p, OP_BRNZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nk, read_slot(p, TY_I64, lim_sl), 0), lbl_vec);
    }
    uint16_t f0 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va0_sl);
    uint16_t f1 = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)va1_sl);
    uint16_t hsum = emit(p, OP_VHSUM, FLAG_PURE | FLAG_FLOAT, VEC_F64x2,
                         emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, f0, f1, 0), WIRE_NONE, 0);
    write_slot(p, ts_value(TY_F64, op(p, OP_FADD, FLAG_FLOAT, read_slot(p, TY_F64, acc_loc->slot), hsum)), acc_loc->slot);
    write_slot(p, ts_value(TY_I64, read_slot(p, TY_I64, lim_sl)), iv_loc->slot);
    branch(p, OP_LABEL, WIRE_NONE, lbl_done);
}

/* Bit-exact 2-wide f64x2 NEON/SSE2 vectorization for independent Mandelbrot-style
 * escape-time loops: processes x and x+1 in parallel lanes with identical IEEE-754
 * fmul/fadd/fsub operations (no FMA contraction, no reassociation). */
static void try_emit_ts_simd_mandelbrot(TsParser *p, bool counted) {
    if (!counted || !ts_simd_enabled() || p->core->num_locals + 12 >= MAX_LOCALS) return;
    TsLexer lex = p->lex;
    /* Header: x < width; x++ ) { */
    if (lex.token.kind != TS_NAME) return;
    CfStr x_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '<', NULL)) return;
    if (lex.token.kind != TS_NAME) return;
    CfStr w_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, ';', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, x_name)) return;
    advance(&lex);
    if (!match_tok_str(&lex, TS_INC, NULL)) return;
    if (!match_tok_str(&lex, ')', NULL)) return;
    if (!match_tok_str(&lex, '{', NULL)) return;
    /* const cr = <scale> * x / width - <off>; */
    if (lex.token.kind != TS_CONST && lex.token.kind != TS_LET) return;
    advance(&lex);
    if (lex.token.kind != TS_NAME) return;
    CfStr cr_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL)) return;
    if (lex.token.kind != TS_NUM) return;
    char sbuf[64];
    double scale = strtod(cf_str_terminate(sbuf, cf_str_clip(lex.token.text, 63)).ptr, NULL);
    advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, x_name)) return;
    advance(&lex);
    if (!match_tok_str(&lex, '/', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, w_name)) return;
    advance(&lex);
    if (!match_tok_str(&lex, '-', NULL)) return;
    if (lex.token.kind != TS_NUM) return;
    double offset = strtod(cf_str_terminate(sbuf, cf_str_clip(lex.token.text, 63)).ptr, NULL);
    advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    /* let zr = 0; let zi = 0; let iter = 0; */
    CfStr zr_name, zi_name, iter_name;
    if (!match_tok_str(&lex, TS_LET, NULL) || lex.token.kind != TS_NAME) return;
    zr_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL) || !match_tok_str(&lex, TS_NUM, "0")) return;
    if (lex.token.kind == ';') advance(&lex);
    if (!match_tok_str(&lex, TS_LET, NULL) || lex.token.kind != TS_NAME) return;
    zi_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL) || !match_tok_str(&lex, TS_NUM, "0")) return;
    if (lex.token.kind == ';') advance(&lex);
    if (!match_tok_str(&lex, TS_LET, NULL) || lex.token.kind != TS_NAME) return;
    iter_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL) || !match_tok_str(&lex, TS_NUM, "0")) return;
    if (lex.token.kind == ';') advance(&lex);
    /* while (iter < maxIter && zr * zr + zi * zi <= 4.0) { */
    if (!match_tok_str(&lex, TS_WHILE, NULL) || !match_tok_str(&lex, '(', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iter_name)) return;
    advance(&lex);
    if (!match_tok_str(&lex, '<', NULL) || lex.token.kind != TS_NAME) return;
    CfStr max_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, TS_AND, NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '+', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, TS_LE, NULL) || lex.token.kind != TS_NUM) return;
    double escape_lim = strtod(cf_str_terminate(sbuf, cf_str_clip(lex.token.text, 63)).ptr, NULL);
    advance(&lex);
    if (!match_tok_str(&lex, ')', NULL) || !match_tok_str(&lex, '{', NULL)) return;
    /* const next = zr * zr - zi * zi + cr; */
    if (lex.token.kind != TS_CONST && lex.token.kind != TS_LET) return;
    advance(&lex);
    if (lex.token.kind != TS_NAME) return;
    CfStr next_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '-', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '+', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, cr_name)) return; advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    /* zi = 2.0 * zr * zi + ci; */
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL) || lex.token.kind != TS_NUM) return;
    double two_val = strtod(cf_str_terminate(sbuf, cf_str_clip(lex.token.text, 63)).ptr, NULL);
    if (two_val != 2.0) return;
    advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '*', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zi_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '+', NULL) || lex.token.kind != TS_NAME) return;
    CfStr ci_name = lex.token.text; advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    /* zr = next; iter++; } sum += iter; } */
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, zr_name)) return; advance(&lex);
    if (!match_tok_str(&lex, '=', NULL)) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, next_name)) return; advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iter_name)) return; advance(&lex);
    if (!match_tok_str(&lex, TS_INC, NULL)) return;
    if (lex.token.kind == ';') advance(&lex);
    if (!match_tok_str(&lex, '}', NULL)) return;
    if (lex.token.kind != TS_NAME) return;
    CfStr sum_name = lex.token.text; advance(&lex);
    if (!match_tok_str(&lex, TS_COMPOUND, "+=")) return;
    if (lex.token.kind != TS_NAME || !cf_str_eq(lex.token.text, iter_name)) return; advance(&lex);
    if (lex.token.kind == ';') advance(&lex);
    if (!match_tok_str(&lex, '}', NULL)) return;

    TsLocal *x_loc = find_local(p, x_name);
    TsLocal *w_loc = find_local(p, w_name);
    TsLocal *max_loc = find_local(p, max_name);
    TsLocal *ci_loc = find_local(p, ci_name);
    TsLocal *sum_loc = find_local(p, sum_name);
    if (!x_loc || x_loc->type != TS_TYPE_INT || x_loc->cell) return;
    if (!w_loc || (w_loc->type != TS_TYPE_INT && w_loc->type != TY_F64) || w_loc->cell) return;
    if (!max_loc || (max_loc->type != TS_TYPE_INT && max_loc->type != TY_F64) || max_loc->cell) return;
    if (!ci_loc || ci_loc->type != TY_F64 || ci_loc->cell) return;
    if (!sum_loc || sum_loc->type != TY_F64 || sum_loc->cell) return;

    uint32_t lbl_x = label(p), lbl_in = label(p), lbl_in_end = label(p), lbl_done = label(p);
    uint16_t w_i = w_loc->type == TS_TYPE_INT ? read_slot(p, TY_I64, w_loc->slot)
                                              : op(p, OP_FTOI, 0, read_slot(p, TY_F64, w_loc->slot), WIRE_NONE);
    uint16_t max_i = max_loc->type == TS_TYPE_INT ? read_slot(p, TY_I64, max_loc->slot)
                                                  : op(p, OP_FTOI, 0, read_slot(p, TY_F64, max_loc->slot), WIRE_NONE);
    uint16_t w_f = w_loc->type == TS_TYPE_INT ? op(p, OP_ITOF, FLAG_FLOAT, w_i, WIRE_NONE)
                                              : read_slot(p, TY_F64, w_loc->slot);
    uint16_t x0 = read_slot(p, TY_I64, x_loc->slot);
    uint16_t rem = op(p, OP_SUB, 0, w_i, x0);
    branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, rem, constant(p, FLAG_NONNEG, 2), 0), lbl_done);
    uint16_t lim = op(p, OP_ADD, 0, x0, op(p, OP_AND, 0, rem, constant(p, 0, -2)));

    uint16_t lim_sl = slot(p, TY_I64), max_sl = slot(p, TY_I64), k_sl = slot(p, TY_I64);
    uint16_t wf_sl = slot(p, TY_F64);
    uint16_t v_zr_sl = vec_slot(p), v_zi_sl = vec_slot(p), v_cnt_sl = vec_slot(p), v_act_sl = vec_slot(p);
    uint16_t v_cr_sl = vec_slot(p);
    write_slot(p, ts_value(TY_I64, lim), lim_sl);
    write_slot(p, ts_value(TY_I64, max_i), max_sl);
    write_slot(p, ts_value(TY_F64, w_f), wf_sl);

    branch(p, OP_LABEL, WIRE_NONE, lbl_x);
    {
        uint16_t x = read_slot(p, TY_I64, x_loc->slot);
        uint16_t xf0 = op(p, OP_ITOF, FLAG_FLOAT, x, WIRE_NONE);
        uint16_t xf1 = op(p, OP_ITOF, FLAG_FLOAT, op(p, OP_ADD, 0, x, constant(p, FLAG_NONNEG, 1)), WIRE_NONE);
        uint16_t sc = number_value(p, scale).wire;
        uint16_t off = number_value(p, offset).wire;
        uint16_t wf = read_slot(p, TY_F64, wf_sl);
        uint16_t cr0 = op(p, OP_FSUB, FLAG_FLOAT, op(p, OP_FDIV, FLAG_FLOAT, op(p, OP_FMUL, FLAG_FLOAT, sc, xf0), wf), off);
        uint16_t cr1 = op(p, OP_FSUB, FLAG_FLOAT, op(p, OP_FDIV, FLAG_FLOAT, op(p, OP_FMUL, FLAG_FLOAT, sc, xf1), wf), off);
        uint16_t v_cr = emit(p, OP_VPACK2, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, cr0, cr1, 0);
        uint16_t v_zero = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, constant(p, FLAG_FLOAT, 0), WIRE_NONE, 0);
        uint16_t v_all1 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, constant(p, 0, -1), WIRE_NONE, 0);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_cr, WIRE_NONE, (int32_t)v_cr_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_zero, WIRE_NONE, (int32_t)v_zr_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_zero, WIRE_NONE, (int32_t)v_zi_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_zero, WIRE_NONE, (int32_t)v_cnt_sl);
        emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, v_all1, WIRE_NONE, (int32_t)v_act_sl);
        write_slot(p, ts_value(TY_I64, constant(p, FLAG_NONNEG, 0)), k_sl);

        branch(p, OP_LABEL, WIRE_NONE, lbl_in);
        {
            uint16_t k = read_slot(p, TY_I64, k_sl);
            branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, k, read_slot(p, TY_I64, max_sl), 0), lbl_in_end);
            uint16_t zr = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_zr_sl);
            uint16_t zi = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_zi_sl);
            uint16_t zr2 = emit(p, OP_VMUL, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, zr, zr, 0);
            uint16_t zi2 = emit(p, OP_VMUL, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, zi, zi, 0);
            uint16_t mag = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, zr2, zi2, 0);
            uint16_t v4 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, number_value(p, escape_lim).wire, WIRE_NONE, 0);
            uint16_t in_set = emit(p, OP_VFCMP_LE, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, mag, v4, 0);
            uint16_t act = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_act_sl);
            act = emit(p, OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, act, in_set, 0);
            uint16_t any = emit(p, OP_VANY, FLAG_PURE, VEC_I64x2, act, WIRE_NONE, 0);
            branch(p, OP_BRZ, any, lbl_in_end);
            emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, act, WIRE_NONE, (int32_t)v_act_sl);
            uint16_t cnt = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_cnt_sl);
            cnt = emit(p, OP_VSUB, FLAG_PURE | FLAG_FLOAT, VEC_I64x2, cnt, act, 0);
            emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, cnt, WIRE_NONE, (int32_t)v_cnt_sl);
            uint16_t cr = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_cr_sl);
            uint16_t ci = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, read_slot(p, TY_F64, ci_loc->slot), WIRE_NONE, 0);
            uint16_t v2 = emit(p, OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, number_value(p, 2.0).wire, WIRE_NONE, 0);
            uint16_t nzr = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2,
                                emit(p, OP_VSUB, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, zr2, zi2, 0), cr, 0);
            uint16_t nzi = emit(p, OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_F64x2,
                                emit(p, OP_VMUL, FLAG_PURE | FLAG_FLOAT, VEC_F64x2,
                                     emit(p, OP_VMUL, FLAG_PURE | FLAG_FLOAT, VEC_F64x2, v2, zr, 0), zi, 0), ci, 0);
            emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, nzr, WIRE_NONE, (int32_t)v_zr_sl);
            emit(p, OP_FFLOP_WR, FLAG_FLOAT, 0, nzi, WIRE_NONE, (int32_t)v_zi_sl);
            write_slot(p, ts_value(TY_I64, op(p, OP_ADD, 0, k, constant(p, FLAG_NONNEG, 1))), k_sl);
            branch(p, OP_JMP, WIRE_NONE, lbl_in);
        }
        branch(p, OP_LABEL, WIRE_NONE, lbl_in_end);
        uint16_t fcnt = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, (int32_t)v_cnt_sl);
        uint16_t hcnt = emit(p, OP_VHSUM, FLAG_PURE, VEC_I64x2, fcnt, WIRE_NONE, 0);
        uint16_t hcnt_f = op(p, OP_ITOF, FLAG_FLOAT, hcnt, WIRE_NONE);
        write_slot(p, ts_value(TY_F64, op(p, OP_FADD, FLAG_FLOAT, read_slot(p, TY_F64, sum_loc->slot), hcnt_f)), sum_loc->slot);
        uint16_t nx = op(p, OP_ADD, 0, x, constant(p, FLAG_NONNEG, 2));
        write_slot(p, ts_value(TY_I64, nx), x_loc->slot);
        branch(p, OP_BRNZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nx, read_slot(p, TY_I64, lim_sl), 0), lbl_x);
    }
    branch(p, OP_LABEL, WIRE_NONE, lbl_done);
}

static void lower_loop(TsParser *p, bool counted) {
    unsigned first = p->local_count;
    if (counted) {
        expect(p, '(', "'(' after for");
        if (lower_iteration(p)) return;
        if (p->lex.token.kind == TS_LET || p->lex.token.kind == TS_CONST ||
            p->lex.token.kind == TS_VAR) declaration(p, true);
        else if (!take(p, ';')) {
            discard_sequence(p);
            expect(p, ';', "';' after for initializer");
        }
        if (try_emit_ts_push_fill_bool(p, counted, first) ||
            try_emit_ts_parallel_loop(p, first)) {
            release_locals(p, first);
            p->local_count = first;
            return;
        }
    }
    unsigned hoisted_idx[8];
    unsigned hoisted_cnt = 0;
    TsLoopScan scan = {0};
    bool hoistable = !p->in_closure && scan_loop_hoistable(p, counted, &scan);
    if (hoistable && !scan.has_calls && !scan.all_written) {
        for (unsigned i = 0; i < p->local_count && hoisted_cnt < 8; i++) {
            TsLocal *loc = &p->locals[i];
            if (loc->type != TS_TYPE_ANY || loc->cell || loc->dense_base_slot) continue;
            if (loc->elem_type != TY_F64 && loc->elem_type != TY_BOOL) continue;
            if (!(scan.lf[i] & LF_USED) || (scan.lf[i] & LF_WRITTEN)) continue;
            uint8_t want = loc->elem_type == TY_F64 ? CF_TS_DENSE_NUMBER : CF_TS_DENSE_BOOL;
            uint16_t bslot = slot(p, TY_I64);
            uint16_t lslot = slot(p, TY_I64);
            uint16_t zero = constant(p, 0, 0);
            write_slot(p, ts_value(TY_I64, zero), bslot);
            write_slot(p, ts_value(TY_I64, zero), lslot);
            uint32_t skip = label(p);
            uint16_t obj = read_slot(p, TS_TYPE_ANY, loc->slot);
            uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, obj, WIRE_NONE,
                                (int32_t)offsetof(CfTsAny, tag));
            uint16_t tag_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY);
            branch(p, OP_BRZ, tag_ok, skip);
            uint16_t frozen = emit(p, OP_MEM_LD, 0, MEM_U8, obj, WIRE_NONE,
                                   (int32_t)offsetof(TsAggregate, collection.frozen));
            uint16_t unfrozen = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, frozen, WIRE_NONE, 0);
            branch(p, OP_BRZ, unfrozen, skip);
            uint16_t coll = emit(p, OP_MEM_LD, 0, MEM_I64, obj, WIRE_NONE,
                                 (int32_t)offsetof(CfTsAny, as));
            uint16_t dk = emit(p, OP_MEM_LD, 0, MEM_U8, coll, WIRE_NONE,
                               (int32_t)offsetof(CfTsCollection, dense_kind));
            uint16_t dk_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dk, WIRE_NONE, want);
            branch(p, OP_BRZ, dk_ok, skip);
            uint16_t base = emit(p, OP_MEM_LD, 0, MEM_I64, coll, WIRE_NONE,
                                 (int32_t)offsetof(CfTsCollection, dense_data));
            uint16_t len = emit(p, OP_MEM_LD, 0, MEM_I64, coll, WIRE_NONE,
                                (int32_t)offsetof(CfTsCollection, length));
            write_slot(p, ts_value(TY_I64, base), bslot);
            write_slot(p, ts_value(TY_I64, len), lslot);
            branch(p, OP_LABEL, WIRE_NONE, skip);
            loc->dense_base_slot = bslot;
            loc->dense_len_slot = lslot;
            loc->dense_kind_cached = want;
            hoisted_idx[hoisted_cnt++] = i;
        }
    }
    unsigned viewed_idx[4], viewed_cnt = 0;
    if (hoistable && !scan.has_calls && !scan.all_written && !scan.has_subscript_write &&
        p->core->num_locals + 64 < MAX_LOCALS) {
        for (unsigned i = 0; i < p->local_count && viewed_cnt < 4; i++) {
            TsLocal *loc = &p->locals[i];
            if (loc->type != TS_TYPE_ANY || loc->cell || loc->dense_base_slot || loc->view_length ||
                loc->elem_type != TY_VOID || !loc->name.len) continue;
            if (!(scan.lf[i] & LF_INDEXED) || (scan.lf[i] & LF_WRITTEN)) continue;
            loc->view_entries = slot(p, TY_I64);
            loc->view_length = slot(p, TY_I64);
            uint16_t zero = constant(p, FLAG_NONNEG, 0);
            write_slot(p, ts_value(TY_I64, zero), loc->view_entries);
            write_slot(p, ts_value(TY_I64, zero), loc->view_length);
            viewed_idx[viewed_cnt++] = i;
        }
    }
    /* Speculatively specialize small call-free, return-free loops whose index
     * variables are exact 32-bit integers into an unboxed int64_t fast path,
     * falling back to the general IEEE-754 double loop on fractional/NaN/large inputs. */
    unsigned iv_idx[4], bnd_idx[4];
    unsigned iv_cnt = 0, bnd_cnt = 0;
    bool can_version = hoistable && !scan.all_written && p->version_depth < 2 &&
                       !scan.has_return_or_labeled && !(scan.has_calls && scan.has_loops) &&
                       scan.token_count <= 160 && p->core->num_locals + 12 < MAX_LOCALS;
    if (can_version) {
        bool hdr_rhs_ok = true;
        for (unsigned i = 0; i < p->local_count; i++) {
            if ((scan.lf[i] & LF_HDR_RHS) &&
                ((scan.lf[i] & LF_WRITTEN) ||
                 (p->locals[i].type != TY_F64 && p->locals[i].type != TS_TYPE_INT) ||
                 p->locals[i].cell))
                hdr_rhs_ok = false;
        }
        for (unsigned i = 0; i < p->local_count; i++) {
            const TsLocal *loc = &p->locals[i];
            if (loc->type != TY_F64 || loc->cell) continue;
            uint8_t fl = scan.lf[i];
            if ((fl & LF_WRITTEN) && !(fl & LF_NON_STEP)) {
                if ((fl & LF_HDR_STEP) && !hdr_rhs_ok) continue;
                if (iv_cnt < 4) iv_idx[iv_cnt++] = i;
            } else if ((fl & LF_USED) && !(fl & LF_WRITTEN) &&
                       ((fl & LF_CMP) || (fl & LF_HDR_RHS))) {
                if (bnd_cnt < 4) bnd_idx[bnd_cnt++] = i;
            }
        }
    }
    if (can_version && iv_cnt > 0) {
        uint32_t slow_loop = label(p), after_loop = label(p);
        uint16_t iv_orig[4], iv_slot[4], bnd_orig[4], bnd_slot[4];
        bool iv_nonneg[4];
        for (unsigned k = 0; k < hoisted_cnt; k++) {
            uint16_t base = read_slot(p, TY_I64, p->locals[hoisted_idx[k]].dense_base_slot);
            branch(p, OP_BRZ, base, slow_loop);
        }
        for (unsigned k = 0; k < iv_cnt; k++) {
            TsLocal *loc = &p->locals[iv_idx[k]];
            iv_orig[k] = loc->slot;
            iv_slot[k] = slot(p, TY_I64);
            uint16_t fv = read_slot(p, TY_F64, loc->slot);
            uint16_t iv = op(p, OP_FTOI, 0, fv, WIRE_NONE);
            uint16_t iv32 = op(p, OP_SXTW, 0, iv, WIRE_NONE);
            uint16_t back = op(p, OP_ITOF, FLAG_FLOAT, iv32, WIRE_NONE);
            uint16_t ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, fv, 0);
            branch(p, OP_BRZ, ok, slow_loop);
            write_slot(p, ts_value(TY_I64, iv32), iv_slot[k]);
            iv_nonneg[k] = !(scan.lf[iv_idx[k]] & LF_DOWN);
            if (iv_nonneg[k])
                branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, iv32,
                                       constant(p, FLAG_NONNEG, 0), 0), slow_loop);
        }
        for (unsigned k = 0; k < bnd_cnt; k++) {
            TsLocal *loc = &p->locals[bnd_idx[k]];
            bnd_orig[k] = loc->slot;
            bnd_slot[k] = slot(p, TY_I64);
            uint16_t fv = read_slot(p, TY_F64, loc->slot);
            uint16_t bv = op(p, OP_FTOI, 0, fv, WIRE_NONE);
            uint16_t bv32 = op(p, OP_SXTW, 0, bv, WIRE_NONE);
            uint16_t back = op(p, OP_ITOF, FLAG_FLOAT, bv32, WIRE_NONE);
            uint16_t ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, fv, 0);
            branch(p, OP_BRZ, ok, slow_loop);
            write_slot(p, ts_value(TY_I64, bv32), bnd_slot[k]);
        }
        TsLexer saved_lex = p->lex;
        for (unsigned k = 0; k < hoisted_cnt; k++)
            p->locals[hoisted_idx[k]].dense_readonly = !scan.has_subscript_write;
        for (unsigned k = 0; k < iv_cnt; k++) {
            p->locals[iv_idx[k]].slot = iv_slot[k];
            p->locals[iv_idx[k]].type = TS_TYPE_INT;
            p->locals[iv_idx[k]].nonneg = iv_nonneg[k];
        }
        for (unsigned k = 0; k < bnd_cnt; k++) {
            p->locals[bnd_idx[k]].slot = bnd_slot[k];
            p->locals[bnd_idx[k]].type = TS_TYPE_INT;
        }
        p->version_depth++;
        try_emit_ts_simd_array_sum(p, counted);
        try_emit_ts_simd_bool_loop(p, counted);
        try_emit_ts_count_sum(p, counted);
        try_emit_ts_simd_mandelbrot(p, counted);
        emit_loop_core(p, counted);
        p->version_depth--;
        for (unsigned k = 0; k < iv_cnt; k++) {
            p->locals[iv_idx[k]].slot = iv_orig[k];
            p->locals[iv_idx[k]].type = TY_F64;
            p->locals[iv_idx[k]].nonneg = false;
            if (iv_idx[k] < first) {
                uint16_t v = read_slot(p, TY_I64, iv_slot[k]);
                write_slot(p, ts_value(TY_F64, op(p, OP_ITOF, FLAG_FLOAT, v, WIRE_NONE)), iv_orig[k]);
            }
        }
        for (unsigned k = 0; k < bnd_cnt; k++) {
            p->locals[bnd_idx[k]].slot = bnd_orig[k];
            p->locals[bnd_idx[k]].type = TY_F64;
        }
        for (unsigned k = 0; k < hoisted_cnt; k++)
            p->locals[hoisted_idx[k]].dense_readonly = false;
        branch(p, OP_JMP, WIRE_NONE, after_loop);
        branch(p, OP_LABEL, WIRE_NONE, slow_loop);
        p->lex = saved_lex;
        emit_loop_core(p, counted);
        branch(p, OP_LABEL, WIRE_NONE, after_loop);
    } else {
        emit_loop_core(p, counted);
    }
    for (unsigned k = 0; k < viewed_cnt; k++)
        p->locals[viewed_idx[k]].view_entries = p->locals[viewed_idx[k]].view_length = 0;
    for (unsigned k = 0; k < hoisted_cnt; k++) {
        p->locals[hoisted_idx[k]].dense_base_slot = 0;
        p->locals[hoisted_idx[k]].dense_len_slot = 0;
        p->locals[hoisted_idx[k]].dense_kind_cached = 0;
        p->locals[hoisted_idx[k]].dense_readonly = false;
    }
    release_locals(p, first);
    p->local_count = first;
}

/* Whether all cases of the switch body at `lex` are plain literals: testing
 * them runs no code that could change the value tested. */
static bool literal_cases(TsLexer lex, bool *strings) {
    unsigned depth = 0;
    *strings = true;
    do {
        int kind = lex.token.kind;
        if (kind == '{') depth++;
        else if (kind == '}') depth--;
        else if (!kind) return false;
        advance(&lex);
        if (kind != TS_CASE || depth != 1) continue;
        if (lex.token.kind == '-') advance(&lex);
        if ((lex.token.kind != TS_NUM && lex.token.kind != TS_STRING) || lex.token.text.ptr[0] == '`') return false;
        *strings &= lex.token.kind == TS_STRING;
        advance(&lex);
        if (lex.token.kind != ':') return false;
    } while (depth);
    return true;
}

static bool lower_switch(TsParser *p) {
    int line = p->lex.token.line;
    expect(p, '(', "'(' after switch");
    TsValue subject = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    expect(p, ')', "')' after switch value");
    TsElement element = {0};
    uint16_t tested = WIRE_NONE;
    bool strings, literals = literal_cases(p->lex, &strings);
    if (literals) element = take_element(p, &subject);
    if (element.taken && element.count == 1 && !element.arrays) {
        /* Test the value in place. The hidden local below gets the owner. */
        tested = slot(p, TS_TYPE_ANY);
        write_slot(p, subject, tested);
        subject.wire = read_slot(p, TS_TYPE_ANY, element.owners[0]);
    } else if (element.taken) subject = own_taken(p, element, subject);
    expect(p, '{', "'{' before cases");

    /* A hidden local owns the discriminant until the switch exits. Returns
     * and continues to an enclosing loop use the normal local cleanup. */
    unsigned first = p->local_count;
    uint16_t index = slot(p, TS_TYPE_ANY);
    write_slot(p, subject, index);
    p->locals[p->local_count++] = (TsLocal){.slot = index, .type = TS_TYPE_ANY, .read_only = true,
                                           .optional = tested != WIRE_NONE};
    if (tested == WIRE_NONE) tested = index;
    TsLoopSites sites = reserve_sites(p);
    TsControl control = {.first_local = p->local_count, .end = label(p), .outer = p->control,
                         .is_switch = true, .sites = sites};
    p->control = &control;
    uint32_t test = label(p), fallback = control.end, other = label(p);
    uint16_t text = 0, units = 0;
    if ((strings &= literals)) {
        /* Only a string equals a string: look at the box once. */
        text = slot(p, TY_I64);
        units = slot(p, TY_I64);
        uint16_t box = read_slot(p, TS_TYPE_ANY, tested);
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
        branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_STRING), other);
        uint16_t string = emit(p, OP_MEM_LD, 0, MEM_I64, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, as));
        write_slot(p, ts_value(TY_I64, string), text);
        write_slot(p, ts_value(TY_I64, emit(p, OP_MEM_LD, 0, MEM_I64, string, WIRE_NONE, offsetof(CfTsString, length))), units);
    }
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
            if (strings) {
                test = label(p);
                match_literal(p, read_slot(p, TY_I64, text), read_slot(p, TY_I64, units),
                              g_cf.nodes[key.wire].imm, test);
                goto matched;
            }
            TsValue value = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, tested));
            TsToken equality = {.kind = TS_EQ, .line = clause.line};
            TsValue match = string_is_literal(key) ? ts_value(TY_BOOL, box_equals_literal(p, value.wire, key))
                : plain_number(key) ? ts_value(TY_BOOL, box_equals_number(p, value.wire, key))
                                                   : dynamic_binary(p, equality, retain_value(p, value), key);
            test = label(p);
            branch(p, OP_BRZ, match.wire, test);
        } else if (take(p, TS_DEFAULT)) {
            if (fallback != control.end) ts_die(clause.line, "duplicate default clause");
            fallback = body;
        } else {
            ts_die(clause.line, "expected case or default in switch");
        }
    matched:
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
    branch(p, OP_LABEL, WIRE_NONE, other);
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
        TsLoopSites sites = reserve_sites(p);
        uint32_t head = label(p);
        TsControl loop = {.first_local = p->local_count, .step = label(p), .end = label(p), .outer = p->control, .sites = sites};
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
        discard_sequence(p);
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
