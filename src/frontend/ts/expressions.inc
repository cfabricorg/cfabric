/* Expression parsing, operator lowering and string concatenation. */
enum { PREC_EQUAL = 6, PREC_RELATION, PREC_SHIFT, PREC_ADD, PREC_MULTIPLY, PREC_POWER, PREC_UNARY };

static TsValue template_literal(TsParser *p) {
    TsToken part = p->lex.token;
    TsValue value = string_literal(p, part);
    advance(&p->lex);
    while (part.kind != TS_TEMPLATE_END) {
        TsValue item = expression(p, 1);
        /* An object conversion may have side effects. Run it before
         * evaluating the next interpolation, keeping scalar parts unboxed. */
        item = interpolate(p, item);
        value = concatenate(p, value, item, part.line);
        part = p->lex.token;
        if (part.kind != TS_TEMPLATE_END && part.kind != TS_TEMPLATE_MIDDLE)
            ts_die(part.line, "expected '}' in template literal");
        if (part.text.len > 2) value = concatenate(p, value, string_literal(p, part), part.line);
        advance(&p->lex);
    }
    return value;
}

static bool boxed_numeric(TsValue v) {
    return v.type == TS_TYPE_ANY || v.type == TS_TYPE_BIGINT || v.type == TS_TYPE_BIGINT_U64;
}

static bool bigint_u64_wire(TsParser *p, TsValue v, uint16_t *out_wire, uint64_t *out_const, bool *is_const) {
    *is_const = false;
    if (v.type == TS_TYPE_BIGINT_U64) {
        *out_wire = v.wire;
        return true;
    }
    const CfTsBigInt *bi = bigint_constant(v);
    if (bi && !bi->negative && bi->length <= 2) {
        uint64_t w = bi->length == 0 ? 0 : bi->length == 1 ? (uint64_t)bi->words[0] :
                     (((uint64_t)bi->words[1] << 32) | bi->words[0]);
        *out_const = w;
        *is_const = true;
        *out_wire = constant(p, 0, (int64_t)w);
        return true;
    }
    return false;
}

static bool token_is_mask64(TsParser *p, TsToken tok) {
    if (tok.kind == TS_BIGINT &&
        (cf_str_eq(tok.text, CF_STR_LIT("0xffffffffffffffffn")) ||
         cf_str_eq(tok.text, CF_STR_LIT("0xFFFFFFFFFFFFFFFFn")) ||
         cf_str_eq(tok.text, CF_STR_LIT("18446744073709551615n"))))
        return true;
    if (tok.kind == TS_NAME) {
        const TsLocal *loc = find_local(p, tok.text);
        if (loc && loc->const_bi_off) {
            const CfTsBigInt *bi = (const CfTsBigInt *)(g_cf.str_pool + (loc->const_bi_off - 1));
            if (!bi->negative && bi->length == 2 &&
                bi->words[0] == 0xffffffffu && bi->words[1] == 0xffffffffu)
                return true;
        }
    }
    return false;
}

static bool paren_is_u64_masked(TsParser *p) {
    TsLexer saved = p->lex;
    unsigned depth = 1;
    int prev = '(';
    bool safe = true;
    while (p->lex.token.kind && depth) {
        int k = p->lex.token.kind;
        if (k == '(') depth++;
        else if (k == ')') {
            depth--;
            if (!depth) { advance(&p->lex); break; }
        } else {
            if (k == '/' || k == '%' || k == TS_POWER || k == '~' || k == ',' ||
                k == '?' || k == '=' || k == TS_COMPOUND || k == TS_LOGICAL_ASSIGN)
                safe = false;
            if (k == '>' && p->lex.next[0] == '>' && prev != TS_NAME && prev != TS_BIGINT)
                safe = false;
            if (k == '-' && (prev == '(' || prev == '+' || prev == '-' || prev == '*' ||
                             prev == '&' || prev == '|' || prev == '^' || prev == '<' || prev == '>'))
                safe = false;
        }
        prev = k;
        advance(&p->lex);
    }
    bool ok = safe && depth == 0 && p->lex.token.kind == '&';
    if (ok) {
        advance(&p->lex);
        ok = token_is_mask64(p, p->lex.token);
    }
    p->lex = saved;
    return ok;
}

static TsValue numeric_op(TsParser *p, int line, int kind, TsValue lhs, TsValue rhs) {
    if (lhs.type == TS_TYPE_BIGINT_U64 || rhs.type == TS_TYPE_BIGINT_U64) {
        uint16_t lw = WIRE_NONE, rw = WIRE_NONE;
        uint64_t lc = 0, rc = 0;
        bool l_is_c = false, r_is_c = false;
        if (kind == '&' || kind == '|' || kind == '^') {
            if (bigint_u64_wire(p, lhs, &lw, &lc, &l_is_c) &&
                bigint_u64_wire(p, rhs, &rw, &rc, &r_is_c)) {
                if (kind == '&' && r_is_c && rc == UINT64_MAX && lhs.type == TS_TYPE_BIGINT_U64)
                    return lhs;
                if (kind == '&' && l_is_c && lc == UINT64_MAX && rhs.type == TS_TYPE_BIGINT_U64)
                    return rhs;
                uint8_t bop = kind == '&' ? OP_AND : kind == '|' ? OP_OR : OP_XOR;
                return ts_value(TS_TYPE_BIGINT_U64, op(p, bop, 0, lw, rw));
            }
        } else if (kind == 'R' && lhs.type == TS_TYPE_BIGINT_U64) {
            if (bigint_u64_wire(p, rhs, &rw, &rc, &r_is_c) && r_is_c && rc < 64) {
                return ts_value(TS_TYPE_BIGINT_U64, op(p, OP_LSR, 0, lhs.wire, rw));
            }
        } else if (p->u64_mod_depth > 0 && (kind == '+' || kind == '-' || kind == '*' || kind == 'L')) {
            if (bigint_u64_wire(p, lhs, &lw, &lc, &l_is_c) &&
                bigint_u64_wire(p, rhs, &rw, &rc, &r_is_c)) {
                if (kind == 'L') {
                    if (r_is_c && rc < 64)
                        return ts_value(TS_TYPE_BIGINT_U64, op(p, OP_SHL, 0, lw, rw));
                } else {
                    uint8_t aop = kind == '+' ? OP_ADD : kind == '-' ? OP_SUB : OP_MUL;
                    return ts_value(TS_TYPE_BIGINT_U64, op(p, aop, 0, lw, rw));
                }
            }
        }
    }
    const CfTsBigInt *a = bigint_constant(lhs), *b = bigint_constant(rhs);
    bool shift = kind == 'L' || kind == 'R';
    if (a && b && a->length <= TS_FOLD_WORDS && b->length <= TS_FOLD_WORDS &&
        (kind != 'P' || !b->length || (b->length == 1 && (uint64_t)a->length * b->words[0] <= TS_FOLD_WORDS)) &&
        (!shift || !b->length || (b->length == 1 && b->words[0] <= TS_FOLD_WORDS * 32))) {
        fold_used = 0;
        const CfTsBigInt *r = bi_calc(kind, a, b);
        /* Invalid operations in a dead branch must stay runtime checks. */
        if (r) return folded_bigint(p, r);
    }
    bool unary = kind == 'N' || kind == 'A' || kind == 'I' || kind == 'D' || kind == '~';
    TsValue args[3];
    args[0] = coerce(p, line, TS_TYPE_ANY, lhs);
    args[1] = unary ? args[0] : coerce(p, line, TS_TYPE_ANY, rhs);
    bool imm0 = lhs.type == TS_TYPE_BIGINT && g_cf.nodes[lhs.wire].op == OP_STR_ADDR && args[0].wire == lhs.wire;
    bool imm1 = !unary && rhs.type == TS_TYPE_BIGINT && g_cf.nodes[rhs.wire].op == OP_STR_ADDR && args[1].wire == rhs.wire;
    bool safe_borrow = lhs.type == TS_TYPE_BIGINT && (unary || rhs.type == TS_TYPE_BIGINT) &&
                       (kind == '+' || kind == '-' || kind == '*' || kind == '&' ||
                        kind == '|' || kind == '^' || kind == 'N' || kind == '~' ||
                        ((kind == 'L' || kind == 'R') && imm1));
    bool bor0 = safe_borrow && !imm0 && cancel_local_retain(p, &args[0], false);
    if (unary) args[1] = args[0];
    bool bor1 = safe_borrow && !unary && !imm1 && cancel_local_retain(p, &args[1], false);
    args[2] = ts_value(TY_I64, constant(p, FLAG_NONNEG, kind));
    begin_throwing_call(p);
    TsValue result = runtime_call(p, CF_STR_LIT("__cf_ts_arithmetic"), TS_TYPE_ANY, args, 3);
    if (!unary && !imm1 && !bor1) release_value(p, args[1]);
    if (!imm0 && !bor0) release_value(p, args[0]);
    end_throwing_call(p);
    if (lhs.type == TS_TYPE_BIGINT && rhs.type == TS_TYPE_BIGINT) result.type = TS_TYPE_BIGINT;
    return result;
}

static TsValue bitwise_op(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    int kind = token.kind == TS_SHL ? 'L' : token.kind == TS_SHR ? 'R' :
               token.kind == TS_USHR ? 'U' : token.kind;
    if (boxed_numeric(lhs) || boxed_numeric(rhs)) return numeric_op(p, token.line, kind, lhs, rhs);
    int64_t c = 0;
    if (lhs.type == TS_TYPE_INT && kind != '~' && (rhs.type == TS_TYPE_INT || exact_int_const(rhs, &c))) {
        /* The low 32 bits of an integer are what ToInt32() keeps. */
        bool fixed = rhs.type != TS_TYPE_INT;
        uint16_t b = fixed ? constant(p, c >= 0 ? FLAG_NONNEG : 0, c) : rhs.wire;
        if (kind == 'L' || kind == 'R' || kind == 'U')
            b = fixed ? constant(p, FLAG_NONNEG, c & 31) : op(p, OP_AND, 0, b, constant(p, FLAG_NONNEG, 31));
        uint16_t a = kind == 'U' ? op(p, OP_UXTW, 0, lhs.wire, WIRE_NONE) :
                     kind == 'R' ? op(p, OP_SXTW, 0, lhs.wire, WIRE_NONE) : lhs.wire;
        uint8_t code = kind == '&' ? OP_AND : kind == '|' ? OP_OR : kind == '^' ? OP_XOR :
                       kind == 'L' ? OP_SHL : kind == 'R' ? OP_ASR : OP_LSR;
        TsValue result = ts_value(TS_TYPE_INT, op(p, code, 0, a, b));
        result.nonneg = kind == 'U' || (kind == '&' && fixed && c >= 0);
        if (!result.nonneg && kind != 'R') result.wire = op(p, OP_SXTW, 0, result.wire, WIRE_NONE);
        return result;
    }
    TsValue a = coerce(p, token.line, TY_F64, lhs);
    TsValue b = coerce(p, token.line, TY_F64, rhs);
    /* Inline exact int32 fast path for JS bitwise ops (e.g. `(lo + hi) >> 1`).
     * Falls back to __cf_ts_bitwise for NaN, Inf, fractional, or out-of-int32 inputs. */
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_F64);
    uint16_t ai = op(p, OP_FTOI, 0, a.wire, WIRE_NONE);
    uint16_t a32 = op(p, OP_SXTW, 0, ai, WIRE_NONE);
    uint16_t aback = op(p, OP_ITOF, FLAG_FLOAT, a32, WIRE_NONE);
    uint16_t a_ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, aback, a.wire, 0);
    branch(p, OP_BRZ, a_ok, slow);
    uint16_t bi = op(p, OP_FTOI, 0, b.wire, WIRE_NONE);
    uint16_t b32 = op(p, OP_SXTW, 0, bi, WIRE_NONE);
    uint16_t bback = op(p, OP_ITOF, FLAG_FLOAT, b32, WIRE_NONE);
    uint16_t b_ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, bback, b.wire, 0);
    branch(p, OP_BRZ, b_ok, slow);
    uint16_t res_f;
    if (kind == '~') {
        uint16_t neg1 = constant(p, 0, -1);
        uint16_t r = op(p, OP_XOR, 0, a32, neg1);
        uint16_t r32 = op(p, OP_SXTW, 0, r, WIRE_NONE);
        res_f = op(p, OP_ITOF, FLAG_FLOAT, r32, WIRE_NONE);
    } else if (kind == 'R' || kind == 'L' || kind == 'U') {
        uint16_t mask31 = constant(p, FLAG_NONNEG, 31);
        uint16_t sh_w = op(p, OP_AND, 0, b32, mask31);
        if (kind == 'U') {
            uint16_t au = op(p, OP_UXTW, 0, a32, WIRE_NONE);
            uint16_t r = op(p, OP_LSR, 0, au, sh_w);
            res_f = op(p, OP_UTOF, FLAG_FLOAT, r, WIRE_NONE);
        } else {
            uint16_t r = op(p, kind == 'R' ? OP_ASR : OP_SHL, 0, a32, sh_w);
            uint16_t r32 = op(p, OP_SXTW, 0, r, WIRE_NONE);
            res_f = op(p, OP_ITOF, FLAG_FLOAT, r32, WIRE_NONE);
        }
    } else {
        uint8_t bop = kind == '&' ? OP_AND : kind == '|' ? OP_OR : OP_XOR;
        uint16_t r = op(p, bop, 0, a32, b32);
        uint16_t r32 = op(p, OP_SXTW, 0, r, WIRE_NONE);
        res_f = op(p, OP_ITOF, FLAG_FLOAT, r32, WIRE_NONE);
    }
    write_slot(p, ts_value(TY_F64, res_f), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[3] = {a, b, ts_value(TY_I64, constant(p, FLAG_NONNEG, kind))};
    write_slot(p, runtime_call(p, CF_STR_LIT("__cf_ts_bitwise"), TY_F64, args, 3), out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_F64, read_slot(p, TY_F64, out));
}

static TsValue operand(TsParser *p, uint8_t expected) {
    TsToken tok = p->lex.token;
    TsToken local = tok.text.ptr == p->scalar_start ? p->scalar_name : (TsToken){0};
    if (tok.kind == TS_TEMPLATE_HEAD || (tok.kind == TS_TEMPLATE_END && *tok.text.ptr == '`'))
        return template_literal(p);
    if (take(p, '(')) {
        bool masked = paren_is_u64_masked(p);
        if (masked) p->u64_mod_depth++;
        TsValue value = sequence_expression(p);
        if (masked) p->u64_mod_depth--;
        expect(p, ')', "')'");
        return value;
    }
    if (take(p, '{')) return object_literal(p, local);
    if (take(p, '[')) return array_literal(p);
    if (tok.kind == TS_REGEXP || tok.kind == '/') return regexp_literal(p);
    if (take(p, TS_IMPORT)) {
        expect(p, '(', "'(' after import");
        TsValue spec = coerce(p, tok.line, TS_TYPE_ANY, expression(p, 1));
        expect(p, ')', "')' after import path");
        return call_builtin(p, CF_STR_LIT("__cf_ts_import"), TS_TYPE_ANY, &spec, 1);
    }
    if (take(p, '<')) {
        assertion_type(p);
        return expression(p, PREC_UNARY);
    }
    if (take(p, TS_AWAIT)) {
        if (!p->async_body && (g_cf.main_core_id < 0 || p->core != &g_cf.cores[g_cf.main_core_id]))
            ts_die(tok.line, "await requires an async function or module scope");
        p->await_depth++;
        TsValue value = expression(p, PREC_UNARY);
        p->await_depth--;
        return await_value(p, value, tok.line);
    }
    if (take(p, TS_VOID)) {
        release_value(p, materialize(p, expression(p, PREC_UNARY)));
        return empty_value(p, false);
    }
    if (take(p, TS_TYPEOF)) {
        TsToken name = p->lex.token;
        /* Some globals are lowered directly at their call sites. Probing
         * for those constructors must not require a first-class value. */
        int next = name.kind == TS_NAME ? peek_kind(p) : 0;
        if (name.kind == TS_NAME && !find_binding(p->file, name.text) && !find_local(p, name.text) &&
            next != '.' && next != '[' && next != '(' && next != TS_OPTIONAL) {
            bool ctor = cf_str_eq(name.text, CF_STR_LIT("Promise")) || cf_str_eq(name.text, CF_STR_LIT("Number")) ||
                        cf_str_eq(name.text, CF_STR_LIT("Object")) || cf_str_eq(name.text, CF_STR_LIT("BigInt")) ||
                        cf_str_eq(name.text, CF_STR_LIT("RegExp")) || cf_str_eq(name.text, CF_STR_LIT("Buffer"));
            if (ctor || cf_str_eq(name.text, CF_STR_LIT("JSON")) || cf_str_eq(name.text, CF_STR_LIT("Math"))) {
                advance(&p->lex);
                return ascii_literal(p, ctor ? CF_STR_LIT("function") : CF_STR_LIT("object"));
            }
            if (js_class_file(files[p->file].path) && !process_name(name.text) &&
                !known_global(name.text) && !intrinsic_name(name.text)) {
                advance(&p->lex);
                return ascii_literal(p, CF_STR_LIT("undefined"));
            }
        }
        TsValue arg = coerce(p, tok.line, TS_TYPE_ANY, expression(p, PREC_UNARY));
        return call_builtin(p, CF_STR_LIT("__cf_ts_typeof"), TS_TYPE_STRING, &arg, 1);
    }
    /* AUDIT[RED] TS-08 (source): unary +/- and bitwise ops reject string/boolean (+"42", +true) */
    if (take(p, '-') || take(p, '+') || take(p, '!') || take(p, '~')) {
        /* Unary operators bind tighter than every binary operator. */
        TsValue value = expression(p, PREC_UNARY);
        if (tok.kind == '~') return bitwise_op(p, tok, value, value);
        if (tok.kind == '-' && boxed_numeric(value))
            return numeric_op(p, tok.line, 'N', value, value);
        if (tok.kind == '+' && boxed_numeric(value))
            return numeric_op(p, tok.line, 'A', value, value);
        uint8_t type = tok.kind == '!' ? TY_BOOL : TY_F64;
        if (tok.kind == '!') value = to_condition(p, value, tok.line);
        else value = coerce(p, tok.line, type, value);
        if (tok.kind != '+') value.wire = op(p, tok.kind == '!' ? OP_LNOT : OP_FNEG,
                                            value_flags(type), value.wire, WIRE_NONE);
        return value;
    }
    if (literal_type(tok.kind) != TY_VOID) {
        advance(&p->lex);
        return literal_value(p, tok);
    }
    if (take(p, TS_CONSOLE)) {
        expect(p, '.', "'.' after console");
        TsToken method = name_token(p);
        if (!cf_str_eq(method.text, CF_STR_LIT("log")) && !cf_str_eq(method.text, CF_STR_LIT("error")))
            ts_die(method.line, "console supports only log() and error()");
        return intrinsic_value(p, method.text);
    }
    if (take(p, TS_THIS)) {
        if (p->scalar_this) return scalar_member(p, p->scalar_this, TY_F64);
        if (!find_local(p, tok.text) && files[p->file].exports_slot)
            return namespace_value(p, p->file);
        return local_value(p, tok);
    }
    if (take(p, TS_SUPER)) return super_call(p, tok, false);
    if (take(p, TS_NEW)) return construct_instance(p, local, expected);
    if (tok.kind == TS_NAME) {
        TsToken name = name_token(p);
        call_type_arguments(p);
        const TsBinding *binding = find_binding(p->file, name.text);
        if (!binding && !find_local(p, name.text)) {
            if (cf_str_eq(name.text, CF_STR_LIT("NaN"))) return number_value(p, NAN);
            if (cf_str_eq(name.text, CF_STR_LIT("Infinity"))) return number_value(p, INFINITY);
            if (process_name(name.text)) {
                TsValue key = ascii_literal(p, name.text);
                return call_builtin(p, CF_STR_LIT("__cf_ts_process_global"), TS_TYPE_ANY, &key, 1);
            }
            if (cf_str_eq(name.text, CF_STR_LIT("require")) && take(p, '(')) return require_value(p);
            if (cf_str_eq(name.text, CF_STR_LIT("exports")) && files[p->file].exports_slot)
                return namespace_value(p, p->file);
            if (collection_kind(name.text) >= 0 ||
                (intrinsic_name(name.text) && !(cf_str_eq(name.text, CF_STR_LIT("Array")) && p->lex.token.kind == '.')))
                return intrinsic_value(p, name.text);
            if (js_class_file(files[p->file].path) && !known_global(name.text)) return unbound_name(p, name);
        }
        if (p->lex.token.kind == '(' && variable(p, name.text)) {
            advance(&p->lex);
            TsValue args[] = {local_value(p, name), empty_value(p, false), argument_array(p)};
            args[0] = coerce(p, name.line, TS_TYPE_ANY, args[0]);
            return throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, args, 3);
        }
        if (binding && binding->kind == TS_FUNC && !find_local(p, name.text) &&
            p->lex.token.kind != '(') return function_value(p, binding->id);
        if (!binding && !find_local(p, name.text) && cf_str_eq(name.text, CF_STR_LIT("RegExp"))) {
            if (p->lex.token.kind == '(') return regexp_new(p);
            return runtime_call(p, CF_STR_LIT("__cf_ts_regexp_constructor"), TS_TYPE_ANY, NULL, 0);
        }
        if (!binding && !find_local(p, name.text) && error_name(name.text) && p->lex.token.kind != '(') {
            TsValue kind_name = ascii_literal(p, name.text);
            return call_builtin(p, CF_STR_LIT("__cf_ts_error_constructor"), TS_TYPE_ANY, &kind_name, 1);
        }
        if (!binding && !find_local(p, name.text) && p->lex.token.kind != '.' && p->lex.token.kind != '(' &&
            cf_str_eq(name.text, CF_STR_LIT("Object")))
            return runtime_call(p, CF_STR_LIT("__cf_ts_object_constructor"), TS_TYPE_ANY, NULL, 0);
        if (binding && binding->kind == TS_BUILTIN && !find_local(p, name.text))
            return binding->lower(p, binding->id, name.line);
        if (binding && binding->kind == TS_NAMESPACE && files[binding->id].namespace_object &&
            !find_local(p, name.text) && p->lex.token.kind != '.') return namespace_value(p, binding->id);
        if (p->lex.token.kind == '(') return parse_call(p, name);
        if (p->lex.token.kind == '.') {
            const TsLocal *receiver = find_local(p, name.text);
            if (!receiver && !global_binding(binding)) return parse_call(p, name);
            if (receiver && receiver->scalar_count) return scalar_member(p, receiver, expected);
        }
        return local_value(p, name);
    }
    if (tok.kind == TS_FUNCTION) ts_die(tok.line, "function expressions are unsupported");
    if (tok.kind == TS_YIELD) ts_die(tok.line, "unsupported yield expression in native code");
    ts_die(tok.line, "expected an expression");
}

/* Combine shifts only in operator position. Nested types such as
 * Array<Array<bigint>> must still see two separate closing tokens. */
static int binary_kind(TsParser *p) {
    int kind = p->lex.token.kind;
    const char *s = p->lex.next;
    if (kind == '<' && *s == '<') return TS_SHL;
    if (kind == '>' && *s == '>') return s[1] == '>' ? TS_USHR : TS_SHR;
    return kind;
}

static void advance_binary(TsParser *p, int kind) {
    if (kind == TS_SHL || kind == TS_SHR) p->lex.next++;
    if (kind == TS_USHR) p->lex.next += 2;
    advance(&p->lex);
}

static int precedence(int kind) {
    switch (kind) {
    case TS_NULLISH: case TS_OR: return 1;
    case TS_AND: return 2;
    case '|': return 3;
    case '^': return 4;
    case '&': return 5;
    case TS_EQ: case TS_NE: case TS_LOOSE_EQ: case TS_LOOSE_NE: return PREC_EQUAL;
    case TS_IN: case TS_INSTANCEOF:
    case '<': case '>': case TS_LE: case TS_GE: return PREC_RELATION;
    case TS_SHL: case TS_SHR: case TS_USHR: return PREC_SHIFT;
    case '+': case '-': return PREC_ADD;
    case '*': case '/': case '%': return PREC_MULTIPLY;
    case TS_POWER: return PREC_POWER;
    default: return 0;
    }
}

static bool plain_number(TsValue value) {
    return value.type == TY_F64 || value.type == TS_TYPE_INT;
}

static uint16_t compare(TsParser *p, int kind, TsValue a, TsValue b) {
    if (a.type == TY_BOOL)
        return emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, kind == TS_EQ ? CC_EQ : CC_NE,
                    a.wire, b.wire, 0);
    if (a.type == TS_TYPE_INT && b.type == TS_TYPE_INT) {
        uint8_t cc = kind == TS_EQ ? CC_EQ : kind == TS_NE ? CC_NE :
                     kind == '<' ? CC_LT : kind == TS_LE ? CC_LE :
                     kind == '>' ? CC_GT : CC_GE;
        return emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a.wire, b.wire, 0);
    }

    if (kind == '<' || kind == TS_LE) {
        TsValue swap = a;
        a = b;
        b = swap;
    }
    if (kind == TS_EQ || kind == TS_NE)
        return emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, kind == TS_EQ ? CC_EQ : CC_NE,
                    a.wire, b.wire, 0);
    uint8_t cc = (kind == '<' || kind == '>') ? CC_GT : CC_GE;
    /* GE and GT are false for NaN on both native backends. Keep the integer
     * result so a branch on false cannot invert the floating-point comparison. */
    uint16_t ordered = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, cc, a.wire, b.wire, 0);
    return boolean_bit(p, ordered);
}

static bool string_like(TsValue value) {
    return value.type == TS_TYPE_STRING || value.type == TS_TYPE_CONCAT;
}

static void check_string_conversion(TsValue value, int line) {
    if (value.type == TY_VOID) ts_die(line, "cannot convert void to string");
}

static uint32_t part_count(TsValue value) {
    return value.type == TS_TYPE_CONCAT ? concats[value.wire].count : 1;
}

static TsValue concatenate(TsParser *p, TsValue lhs, TsValue rhs, int line) {
    check_string_conversion(lhs, line);
    check_string_conversion(rhs, line);
    uint32_t count = part_count(lhs) + part_count(rhs);
    if (count > MAX_NODES || p->concat_count >= MAX_NODES)
        ts_die(line, "too many concatenation operands");
    uint16_t index = (uint16_t)p->concat_count++;
    concats[index] = (TsConcat){lhs, rhs, count};
    return ts_value(TS_TYPE_CONCAT, index);
}

static uint32_t flatten_parts(TsValue value) {
    uint32_t count = part_count(value);
    uint32_t pending = count;
    concat_parts[--pending] = value;
    for (uint32_t i = 0; i < count; i++) {
        TsValue part = concat_parts[pending++];
        while (part.type == TS_TYPE_CONCAT) {
            const TsConcat *node = &concats[part.wire];
            concat_parts[--pending] = node->right;
            part = node->left;
        }
        concat_parts[i] = part;
    }
    return count;
}

static bool constant_part(TsValue part) {
    return string_is_literal(part) ||
           ((part.type == TY_BOOL || part.type == TY_F64) && g_cf.nodes[part.wire].op == OP_CONST);
}

static TsValue constant_part_string(TsParser *p, TsValue part) {
    if (part.type == TS_TYPE_STRING) return part;
    int64_t bits = g_cf.consts[g_cf.nodes[part.wire].imm];
    if (part.type == TY_BOOL) return ascii_literal(p, bits ? CF_STR_LIT("true") : CF_STR_LIT("false"));
    double number;
    memcpy(&number, &bits, sizeof(number));
    char text[CF_TS_NUMBER_TEXT];
    size_t length = cf_ts_format_number(number, text);
    return ascii_literal(p, cf_str(text, length));
}

static TsValue fold_parts(TsParser *p, uint32_t count) {
    for (uint32_t i = 0; i < count; i++)
        if (!constant_part(concat_parts[i])) return ts_value(TY_VOID, WIRE_NONE);
    if (count == 1) return constant_part_string(p, concat_parts[0]);
    size_t length = 0;
    for (uint32_t i = 0; i < count; i++) {
        concat_parts[i] = constant_part_string(p, concat_parts[i]);
        const CfTsString *part = literal_string((uint32_t)g_cf.nodes[concat_parts[i].wire].imm);
        length += part->length;
    }
    uint32_t offset = allocate_literal(length);
    CfTsString *string = (CfTsString *)(g_cf.str_pool + offset);
    uint16_t *out = string->text;
    for (uint32_t i = 0; i < count; i++) {
        const CfTsString *part = literal_string((uint32_t)g_cf.nodes[concat_parts[i].wire].imm);
        memcpy(out, part->text, part->length * sizeof(*out));
        out += part->length;
    }
    return ts_value(TS_TYPE_STRING, string_address(p, offset));
}

static uint64_t runtime_part_kind(TsValue value) {
    switch (value.type) {
    case TS_TYPE_STRING: return CF_TS_PART_STRING;
    case TY_F64: return CF_TS_PART_NUMBER;
    case TY_BOOL: return CF_TS_PART_BOOLEAN;
    case TS_TYPE_ANY: case TS_TYPE_BIGINT: return CF_TS_PART_ANY;
    }
    ts_die(0, "invalid concatenation operand");
}

static void store_part_word(TsParser *p, uint16_t base, int32_t offset, uint16_t wire, bool number) {
    uint16_t store = emit(p, OP_MEM_ST, number ? FLAG_FLOAT : 0, number ? MEM_F64 : MEM_I64,
                          base, WIRE_NONE, offset);
    g_cf.nodes[store].in2 = wire;
}

static TsValue emit_parts(TsParser *p, uint32_t count, bool log) {
    /* Operands are evaluated before filling the scratch area. Every consumer
     * in this function can reuse the same stack space. */
    uint32_t bytes = count * sizeof(CfTsStringPart);
    if (bytes > p->core->local_mem_bytes) p->core->local_mem_bytes = bytes;
    uint16_t base = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, 0);
    uint64_t borrowed_mask = 0;
    for (uint32_t i = 0; i < count; i++) {
        TsValue part = concat_parts[i];
        if (part.type == TS_TYPE_INT) part = coerce(p, 0, TY_F64, part);
        if (i < 64 && part.type == TS_TYPE_STRING &&
            cancel_local_retain(p, &part, false))
            borrowed_mask |= UINT64_C(1) << i;
        int32_t at = (int32_t)(i * sizeof(CfTsStringPart));
        uint16_t kind = constant(p, FLAG_NONNEG, (int64_t)runtime_part_kind(part));
        store_part_word(p, base, at + offsetof(CfTsStringPart, kind), kind, false);
        store_part_word(p, base, at + offsetof(CfTsStringPart, value), part.wire, part.type == TY_F64);
        concat_parts[i] = part;
    }
    TsValue args[] = {ts_value(TS_TYPE_PARTS, base), ts_value(TY_I64, constant(p, FLAG_NONNEG, count))};
    CfStr name = log ? CF_STR_LIT("__cf_ts_log_parts") : CF_STR_LIT("__cf_ts_join_parts");
    TsValue result = runtime_call(p, name, log ? TY_VOID : TS_TYPE_STRING, args, 2);
    for (uint32_t i = count; i > 0; i--) {
        if (i - 1 < 64 && (borrowed_mask & (UINT64_C(1) << (i - 1)))) continue;
        release_value(p, concat_parts[i - 1]);
    }
    return result;
}

static TsValue materialize(TsParser *p, TsValue value) {
    if (value.type != TS_TYPE_CONCAT) return value;
    uint32_t count = flatten_parts(value);
    TsValue folded = fold_parts(p, count);
    return folded.type == TS_TYPE_STRING ? folded : emit_parts(p, count, false);
}

/* Whether `text`, which is borrowed, equals a literal.  Strings are zero padded
 * and always have 16 readable bytes, so up to eight units are one or two
 * integer comparisons. */
static uint16_t equals_literal(TsParser *p, uint16_t text, TsValue literal) {
    const CfTsString *string = literal_string((uint32_t)g_cf.nodes[literal.wire].imm);
    if (string->length > 2 * CF_TS_WORD_UNITS) {
        TsValue args[2] = {ts_value(TS_TYPE_STRING, text), literal};
        return runtime_call(p, CF_STR_LIT("__cf_ts_string_equal"), TY_BOOL, args, 2).wire;
    }
    p->same.first = g_cf.node_count;
    p->same.text = text;
    p->same.literal = g_cf.nodes[literal.wire].imm;
    uint64_t words[2];
    size_t length = string->length;
    memcpy(words, string->text, sizeof(words));
    uint16_t units = emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, text, WIRE_NONE, offsetof(CfTsString, length));
    uint16_t differ = op(p, OP_XOR, FLAG_PURE, units, constant(p, FLAG_NONNEG, (int64_t)length));
    for (size_t i = 0; i < 2 && (!i || length > CF_TS_WORD_UNITS); i++) {
        uint16_t word = emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, text, WIRE_NONE,
                             (int32_t)(offsetof(CfTsString, text) + i * sizeof(uint64_t)));
        uint16_t other = op(p, OP_XOR, FLAG_PURE, word,
                            constant(p, (int64_t)words[i] >= 0 ? FLAG_NONNEG : 0, (int64_t)words[i]));
        differ = op(p, OP_OR, FLAG_PURE, differ, other);
    }
    uint16_t equal = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, differ, WIRE_NONE, 0);
    p->same.end = g_cf.node_count;
    return equal;
}

/* The same as branches: `miss` unless the text, whose length is `units`, is
 * the literal. Most tests are decided by the length. */
static void match_literal(TsParser *p, uint16_t text, uint16_t units, int32_t offset, uint32_t miss) {
    const CfTsString *string = literal_string((uint32_t)offset);
    size_t length = string->length;
    uint64_t words[2];
    memcpy(words, string->text, sizeof(words));
    branch(p, OP_BRZ, length < 2048
           ? emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, units, WIRE_NONE, (int32_t)length)
           : emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, units, constant(p, FLAG_NONNEG, (int64_t)length), 0), miss);
    if (length > 2 * CF_TS_WORD_UNITS) {
        TsValue args[2] = {ts_value(TS_TYPE_STRING, text), ts_value(TS_TYPE_STRING, string_address(p, (uint32_t)offset))};
        branch(p, OP_BRZ, runtime_call(p, CF_STR_LIT("__cf_ts_string_equal"), TY_BOOL, args, 2).wire, miss);
        return;
    }
    for (size_t i = 0; i * CF_TS_WORD_UNITS < length; i++) {
        uint16_t word = emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, text, WIRE_NONE,
                             (int32_t)(offsetof(CfTsString, text) + i * sizeof(uint64_t)));
        branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, word,
                               constant(p, (int64_t)words[i] >= 0 ? FLAG_NONNEG : 0, (int64_t)words[i]), 0), miss);
    }
}

/* The same for a boxed value, which must hold a string at all. */
static uint16_t box_equals_literal(TsParser *p, uint16_t box, TsValue literal) {
    uint32_t done = label(p);
    uint16_t out = slot(p, TY_BOOL);
    write_slot(p, ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, 0)), out);
    uint16_t tag = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U32, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_STRING), done);
    uint16_t text = emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, as));
    write_slot(p, ts_value(TY_BOOL, equals_literal(p, text, literal)), out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return read_slot(p, TY_BOOL, out);
}

/* Strict equality: only a number equals a number. */
static uint16_t box_equals_number(TsParser *p, uint16_t box, TsValue number) {
    number = coerce(p, 0, TY_F64, number);
    uint32_t done = label(p);
    uint16_t out = slot(p, TY_BOOL);
    write_slot(p, ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, 0)), out);
    uint16_t tag = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U32, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER), done);
    TsValue inside = ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, as)));
    write_slot(p, ts_value(TY_BOOL, boolean_bit(p, compare(p, TS_EQ, inside, number))), out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return read_slot(p, TY_BOOL, out);
}

static TsValue dynamic_binary(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    bool add = token.kind == '+';
    if (!add && plain_number(lhs)) { TsValue swap = lhs; lhs = rhs; rhs = swap; }
    if (!add && lhs.type == TS_TYPE_ANY && plain_number(rhs)) {
        rhs = coerce(p, token.line, TY_F64, rhs);
        bool borrowed = cancel_local_retain(p, &lhs, false);
        TsElement element = {0};
        if (!borrowed) element = take_element(p, &lhs);
        TsValue equal = ts_value(TY_BOOL, box_equals_number(p, lhs.wire, rhs));
        if (element.taken) release_element(p, element);
        else if (!borrowed) release_value(p, lhs);
        if (token.kind == TS_NE) equal.wire = op(p, OP_LNOT, FLAG_BOOL, equal.wire, WIRE_NONE);
        return equal;
    }
    if (!add && string_is_literal(lhs)) { TsValue swap = lhs; lhs = rhs; rhs = swap; }
    if (!add && lhs.type == TS_TYPE_ANY && string_is_literal(rhs)) {
        bool borrowed = cancel_local_retain(p, &lhs, false);
        TsElement element = take_element(p, &lhs);
        TsValue equal = ts_value(TY_BOOL, box_equals_literal(p, lhs.wire, rhs));
        if (element.taken) release_element(p, element);
        else if (!borrowed) release_value(p, lhs);
        if (token.kind == TS_NE) equal.wire = op(p, OP_LNOT, FLAG_BOOL, equal.wire, WIRE_NONE);
        return equal;
    }
    if (add && lhs.type == TS_TYPE_ANY && (rhs.type == TY_F64 || rhs.type == TS_TYPE_INT)) {
        TsValue rf = coerce(p, token.line, TY_F64, rhs);
        uint32_t slow = label(p), done = label(p);
        uint16_t out = slot(p, TS_TYPE_ANY);
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, lhs.wire, WIRE_NONE,
                            (int32_t)offsetof(CfTsAny, tag));
        uint16_t is_num = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER);
        branch(p, OP_BRZ, is_num, slow);
        uint16_t lv = emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, lhs.wire, WIRE_NONE,
                           (int32_t)offsetof(CfTsAny, as));
        TsValue sum = ts_value(TY_F64, op(p, OP_FADD, FLAG_FLOAT, lv, rf.wire));
        TsValue boxed = runtime_call(p, CF_STR_LIT("__cf_ts_any_from_number"), TS_TYPE_ANY, &sum, 1);
        write_slot(p, boxed, out);
        release_value(p, lhs);
        branch(p, OP_JMP, WIRE_NONE, done);
        rare(p, slow);
        TsValue args[2] = {lhs, coerce(p, token.line, TS_TYPE_ANY, rf)};
        write_slot(p, throwing_builtin(p, CF_STR_LIT("__cf_ts_any_add"), TS_TYPE_ANY, args, 2), out);
        branch(p, OP_LABEL, WIRE_NONE, done);
        return ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, out));
    }
    TsValue args[2];
    args[0] = coerce(p, token.line, TS_TYPE_ANY, lhs);
    args[1] = coerce(p, token.line, TS_TYPE_ANY, rhs);
    if (add) return throwing_builtin(p, CF_STR_LIT("__cf_ts_any_add"), TS_TYPE_ANY, args, 2);
    TsValue result = call_builtin(p, CF_STR_LIT("__cf_ts_any_equal"), TY_BOOL, args, 2);
    if (token.kind == TS_NE) result.wire = op(p, OP_LNOT, FLAG_BOOL, result.wire, WIRE_NONE);
    return result;
}

/* x % n for a constant integer n.  Integers 0 <= x < 2^53 divide exactly;
 * negative ones may give -0, and those, fractions and NaN take the call.  The
 * final subtraction keeps the sign of x == -0, which passes the first test. */
static TsValue remainder_by_constant(TsParser *p, TsValue lhs, TsValue rhs, int64_t n) {
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_F64);
    branch(p, OP_BRZ, compare(p, TS_GE, lhs, number_value(p, 0)), slow);
    branch(p, OP_BRZ, compare(p, '<', lhs, number_value(p, 9007199254740992.0)), slow);
    uint16_t whole = op(p, OP_FTOI, 0, lhs.wire, WIRE_NONE);
    uint16_t back = op(p, OP_ITOF, FLAG_FLOAT, whole, WIRE_NONE);
    branch(p, OP_BRZ, emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, lhs.wire, 0), slow);
    uint16_t by = constant(p, FLAG_NONNEG, n);
    uint16_t multiple = op(p, OP_MUL, 0, op(p, OP_UDIV, 0, whole, by), by);
    uint16_t rest = op(p, OP_FSUB, FLAG_FLOAT, lhs.wire, op(p, OP_ITOF, FLAG_FLOAT, multiple, WIRE_NONE));
    write_slot(p, ts_value(TY_F64, rest), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {lhs, rhs};
    write_slot(p, runtime_call(p, CF_STR_LIT("__cf_ts_remainder"), TY_F64, args, 2), out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_F64, read_slot(p, TY_F64, out));
}

static bool positive_integer_constant(TsValue value, int64_t *out) {
    const Node *n = &g_cf.nodes[value.wire];
    if (n->op != OP_CONST) return false;
    if (value.type == TS_TYPE_INT) *out = g_cf.consts[n->imm];
    else if (value.type == TY_F64 && (n->flags & FLAG_FLOAT)) {
        double d;
        memcpy(&d, &g_cf.consts[n->imm], sizeof(d));
        if (!(d >= 1 && d <= 9007199254740991.0)) return false;
        *out = (int64_t)d;
        return (double)*out == d;
    } else return false;
    return *out > 0;
}

/* A variable read once more, if nothing wrote it since: a path that seldom
 * runs then does not keep its old value alive on the others. */
static uint16_t read_again(TsParser *p, uint16_t wire) {
    if (wire < p->core->start_node || g_cf.nodes[wire].op != OP_FFLOP_RD) return wire;
    for (uint32_t k = wire + 1u; k < g_cf.node_count; k++)
        if (g_cf.nodes[k].op == OP_FFLOP_WR && g_cf.nodes[k].imm == g_cf.nodes[wire].imm) return wire;
    return emit(p, OP_FFLOP_RD, g_cf.nodes[wire].flags, 0, WIRE_NONE, WIRE_NONE, g_cf.nodes[wire].imm);
}

/* A number and a boxed value under - * /, or a sum stored in a number: the
 * result is a number or an error, so it needs no box of its own. */
static TsValue number_with_boxed(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    bool boxed_left = lhs.type == TS_TYPE_ANY;
    TsValue number = coerce(p, token.line, TY_F64, boxed_left ? rhs : lhs), box = boxed_left ? lhs : rhs;
    uint32_t slow = label(p), done = label(p);
    bool split = split_taken(&box);
    uint16_t out = slot(p, TY_F64), inside = split ? box.split.number : slot(p, TY_F64);
    uint32_t clean = label(p), first = g_cf.node_count;
    TsElement element = {0};
    if (!split) element = take_element_or_number(p, &box, inside, clean);
    if (split) branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, box.split.box), slow);
    else if (!element.taken) {
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, box.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
        branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER), slow);
        write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, box.wire, WIRE_NONE,
                                            (int32_t)offsetof(CfTsAny, as))), inside);
    } else {
        p->seldom++;
        unbox_number(p, box, inside, slow);
        release_owner(p, element);
        p->seldom--;
        branch(p, OP_LABEL, WIRE_NONE, clean);
    }
    uint16_t other = read_slot(p, TY_F64, inside);
    uint8_t kind = token.kind == '+' ? OP_FADD : token.kind == '-' ? OP_FSUB : token.kind == '*' ? OP_FMUL : OP_FDIV;
    write_slot(p, ts_value(TY_F64, op(p, kind, FLAG_FLOAT, boxed_left ? other : number.wire,
                                      boxed_left ? number.wire : other)), out);
    if (element.taken) release_owners(p, element, element.count - 1u);
    else if (!split) release_value(p, box);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    p->seldom++;
    if (split) box = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, box.split.box));
    if (element.taken) box = own_taken(p, element, box);
    number.wire = read_again(p, number.wire);
    lhs = boxed_left ? box : number;
    rhs = boxed_left ? number : box;
    TsValue result = token.kind == '+' ? dynamic_binary(p, token, lhs, rhs)
                                       : numeric_op(p, token.line, token.kind, lhs, rhs);
    write_slot(p, coerce(p, token.line, TY_F64, result), out);
    p->seldom--;
    branch(p, OP_LABEL, WIRE_NONE, done);
    p->joined.first = first;
    p->joined.slot = out;
    p->joined.read = read_slot(p, TY_F64, out);
    return ts_value(TY_F64, p->joined.read);
}

static TsValue compare_with_boxed(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    bool boxed_left = lhs.type == TS_TYPE_ANY;
    TsValue number = coerce(p, token.line, TY_F64, boxed_left ? rhs : lhs), box = boxed_left ? lhs : rhs;
    uint32_t slow = label(p), done = label(p);
    bool split = split_taken(&box);
    uint16_t out = slot(p, TY_BOOL), inside = split ? box.split.number : slot(p, TY_F64);
    uint32_t clean = label(p);
    TsElement element = {0};
    if (!split) element = take_element_or_number(p, &box, inside, clean);
    if (split) branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, box.split.box), slow);
    else if (!element.taken) {
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, box.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
        branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER), slow);
        write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, box.wire, WIRE_NONE,
                                            (int32_t)offsetof(CfTsAny, as))), inside);
    } else {
        p->seldom++;
        unbox_number(p, box, inside, slow);
        release_owner(p, element);
        p->seldom--;
        branch(p, OP_LABEL, WIRE_NONE, clean);
    }
    TsValue other = ts_value(TY_F64, read_slot(p, TY_F64, inside));
    write_slot(p, ts_value(TY_BOOL, compare(p, token.kind, boxed_left ? other : number, boxed_left ? number : other)), out);
    if (element.taken) release_owners(p, element, element.count - 1u);
    else if (!split) release_value(p, box);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    p->seldom++;
    if (split) box = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, box.split.box));
    if (element.taken) box = own_taken(p, element, box);
    number = coerce(p, token.line, TS_TYPE_ANY, number);
    TsValue args[2] = {boxed_left ? box : number, boxed_left ? number : box};
    TsValue order = call_builtin(p, CF_STR_LIT("__cf_ts_numeric_compare"), TY_F64, args, 2);
    write_slot(p, ts_value(TY_BOOL, compare(p, token.kind, order, number_value(p, 0))), out);
    p->seldom--;
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_BOOL, read_slot(p, TY_BOOL, out));
}

/* + - * / where an operand is of unknown type but likely a number. */
static TsValue likely_numbers(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    bool left = lhs.type == TS_TYPE_ANY, right = rhs.type == TS_TYPE_ANY;
    if (!left) lhs = coerce(p, token.line, TY_F64, lhs);
    if (!right) rhs = coerce(p, token.line, TY_F64, rhs);
    if (right) rhs = split_number(p, rhs);
    if (left) lhs = split_number(p, lhs);
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_F64), box = slot(p, TS_TYPE_ANY);
    write_slot(p, ts_value(TS_TYPE_ANY, constant(p, FLAG_NONNEG, 0)), box);
    if (left) branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, lhs.split.box), slow);
    if (right) branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, rhs.split.box), slow);
    uint8_t kind = token.kind == '+' ? OP_FADD : token.kind == '-' ? OP_FSUB : token.kind == '*' ? OP_FMUL : OP_FDIV;
    write_slot(p, ts_value(TY_F64, op(p, kind, FLAG_FLOAT, left ? read_slot(p, TY_F64, lhs.split.number) : lhs.wire,
                                      right ? read_slot(p, TY_F64, rhs.split.number) : rhs.wire)), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    p->seldom++;
    TsValue args[2] = {left ? box_unless(p, lhs.split.number, lhs.split.box) : coerce(p, token.line, TS_TYPE_ANY, lhs),
                       right ? box_unless(p, rhs.split.number, rhs.split.box) : coerce(p, token.line, TS_TYPE_ANY, rhs)};
    write_slot(p, token.kind == '+' ? throwing_builtin(p, CF_STR_LIT("__cf_ts_any_add"), TS_TYPE_ANY, args, 2)
                                    : numeric_op(p, token.line, token.kind, args[0], args[1]), box);
    p->seldom--;
    branch(p, OP_LABEL, WIRE_NONE, done);
    return split_value(p, out, box);
}

/* Read the left operand now if it is a property or an element, before the
 * right one hides it. Next to a literal it can wait. */
static TsValue split_operand(TsParser *p, int kind, TsValue value) {
    if ((kind != '+' && kind != '-' && kind != '*' && kind != '/' && kind != '<' && kind != '>' &&
         kind != TS_LE && kind != TS_GE) || value.type != TS_TYPE_ANY || value.split.read || !inline_counts(p) ||
        p->core->num_locals + 64 > MAX_LOCALS || p->lex.token.kind == TS_NUM || p->lex.token.kind == TS_STRING ||
        (!is_extern_call(value.wire, 3, CF_STR_LIT("__cf_ts_get_name_at")) &&
         !is_extern_call(value.wire, 3, CF_STR_LIT("__cf_ts_get_key_at")) &&
         !is_extern_call(value.wire, 2, CF_STR_LIT("__cf_ts_get_index")))) return value;
    value = split_number(p, value);
    return split_value(p, value.split.number, value.split.box);
}

static TsValue arithmetic(TsParser *p, TsToken token, TsValue lhs, TsValue rhs) {
    if ((token.kind == '-' || token.kind == '*' || token.kind == '/') &&
        ((plain_number(lhs) && rhs.type == TS_TYPE_ANY) || (lhs.type == TS_TYPE_ANY && plain_number(rhs))))
        return number_with_boxed(p, token, lhs, rhs);
    if (token.kind == '+' && (string_like(lhs) || string_like(rhs))) return concatenate(p, lhs, rhs, token.line);
    if ((token.kind == '+' || token.kind == '-' || token.kind == '*' || token.kind == '/') && inline_counts(p) &&
        p->core->num_locals + 64 <= MAX_LOCALS && (lhs.type == TS_TYPE_ANY || rhs.type == TS_TYPE_ANY) &&
        (lhs.type == TS_TYPE_ANY || plain_number(lhs)) && (rhs.type == TS_TYPE_ANY || plain_number(rhs)))
        return likely_numbers(p, token, lhs, rhs);
    if (token.kind == '+') {
        if (lhs.type == TS_TYPE_ANY || rhs.type == TS_TYPE_ANY) return dynamic_binary(p, token, lhs, rhs);
    }
    if (boxed_numeric(lhs) || boxed_numeric(rhs))
        return numeric_op(p, token.line, token.kind == TS_POWER ? 'P' : token.kind, lhs, rhs);
    int64_t divisor = 0;
    if (token.kind != '%' || !positive_integer_constant(rhs, &divisor)) divisor = 0;
    if (divisor && lhs.type == TS_TYPE_INT && lhs.nonneg) {
        uint16_t by = constant(p, FLAG_NONNEG, divisor);
        uint16_t multiple = op(p, OP_MUL, 0, op(p, OP_UDIV, 0, lhs.wire, by), by);
        TsValue rest = ts_value(TS_TYPE_INT, op(p, OP_SUB, 0, lhs.wire, multiple));
        rest.nonneg = true;
        return rest;
    }
    int64_t addend = 0;
    if ((token.kind == '+' || token.kind == '-') && lhs.type == TS_TYPE_INT && exact_int_const(rhs, &addend)) {
        TsValue sum = ts_value(TS_TYPE_INT, op(p, token.kind == '+' ? OP_ADD : OP_SUB, 0, lhs.wire,
                                               constant(p, addend >= 0 ? FLAG_NONNEG : 0, addend)));
        sum.nonneg = lhs.nonneg && token.kind == '+' && addend >= 0;
        return sum;
    }
    lhs = coerce(p, token.line, TY_F64, lhs);
    rhs = coerce(p, token.line, TY_F64, rhs);
    if (divisor) return remainder_by_constant(p, lhs, rhs, divisor);
    if (token.kind == '%' || token.kind == TS_POWER) {
        TsValue args[] = {lhs, rhs};
        CfStr helper = token.kind == '%' ? CF_STR_LIT("__cf_ts_remainder") : CF_STR_LIT("pow");
        return runtime_call(p, helper, TY_F64, args, 2);
    }
    uint8_t kind = token.kind == '+' ? OP_FADD : token.kind == '-' ? OP_FSUB :
                   token.kind == '*' ? OP_FMUL : OP_FDIV;
    return ts_value(TY_F64, op(p, kind, FLAG_FLOAT, lhs.wire, rhs.wire));
}

/* Logical operators return the selected operand. Each arm transfers one
 * owned value into the result slot, including when its operands differ in type. */
static TsValue short_circuit(TsParser *p, TsToken token, TsValue lhs, int prec) {
    bool nullish = token.kind == TS_NULLISH;
    TsValue test = lhs;
    if (nullish || lhs.type != TY_BOOL) {
        lhs = coerce(p, token.line, TS_TYPE_ANY, lhs);
        CfStr helper = nullish ? CF_STR_LIT("__cf_ts_nullish") : CF_STR_LIT("__cf_ts_any_truthy");
        test = runtime_call(p, helper, TY_BOOL, &lhs, 1);
    }
    uint32_t keep = label(p), end = label(p);
    branch(p, token.kind == TS_OR ? OP_BRNZ : OP_BRZ, test.wire, keep);
    release_value(p, lhs);
    TsValue rhs = expression(p, nullish ? 3 : prec + 1);
    uint8_t type = lhs.type == TY_BOOL && rhs.type == TY_BOOL ? TY_BOOL : TS_TYPE_ANY;
    uint16_t index = slot(p, type);
    write_slot(p, coerce(p, token.line, type, rhs), index);
    branch(p, OP_JMP, WIRE_NONE, end);
    branch(p, OP_LABEL, WIRE_NONE, keep);
    write_slot(p, coerce(p, token.line, type, lhs), index);
    branch(p, OP_LABEL, WIRE_NONE, end);
    return ts_value(type, read_slot(p, type, index));
}

static int right_precedence(int prec, int first, int line) {
    if (prec != PREC_POWER) return prec + 1;
    if (first == '-' || first == '+' || first == '!' || first == '~' ||
        first == TS_TYPEOF || first == TS_VOID || first == TS_AWAIT || first == TS_DELETE)
        ts_die(line, "parenthesize unary expression before '**'");
    return prec; /* Exponentiation is right-associative. */
}

static TsValue expression_for(TsParser *p, int min_precedence, uint8_t expected) {
    enter(p);
    TsToken first = p->lex.token;
    bool assign = min_precedence == 1;
    int prefix = 0;
    if (take(p, TS_INC) || take(p, TS_DEC) || take(p, TS_DELETE)) {
        prefix = first.kind;
        first = p->lex.token;
    }
    TsLexer after = p->lex;
    if (first.kind == TS_NAME) advance(&after);
    TsValue lhs;
    if (assign && first.kind == TS_NAME && cf_str_eq(first.text, CF_STR_LIT("async")) &&
        first.line == after.token.line && (after.token.kind == TS_FUNCTION || arrow_head(after))) {
        p->lex = after;
        if (after.token.kind == TS_FUNCTION && peek_kind(p) == '*')
            ts_die(first.line, "native async generators are unsupported");
        uint32_t id = g_cf.core_count;
        TsValue fn = make_inline_closure(p, true);
        functions[id].async = true;
        p->has_handlers = true;
        lhs = call_builtin(p, CF_STR_LIT("__cf_ts_async_closure"), TS_TYPE_ANY, &fn, 1);
    } else if (assign && assignment_pattern(p->lex)) {
        lhs = pattern_value(p, false, false);
    } else if (first.kind == TS_FUNCTION || (assign && arrow_head(p->lex))) {
        lhs = make_inline_closure(p, true);
    } else if (first.kind == TS_NAME && (is_update(after.token, first.line, assign) ||
               ((prefix == TS_INC || prefix == TS_DEC) && after.token.kind != '.' && after.token.kind != '['))) {
        p->lex = after;
        lhs = update_local(p, first, prefix);
    } else {
        lhs = member_access(p, operand(p, expected), assign, prefix, expected);
    }
    int logical = 0;
    for (;;) {
        if (min_precedence <= PREC_RELATION && (take_word(p, CF_STR_LIT("as")) || take_word(p, CF_STR_LIT("satisfies")))) {
            if (!take(p, TS_CONST)) parse_type(p, false, false, false);
            continue;
        }
        TsToken tok = p->lex.token;
        tok.kind = binary_kind(p);
        int prec = precedence(tok.kind);
        if (prec < min_precedence) break;
        advance_binary(p, tok.kind);
        if (prec <= 2) {
            if (logical && (logical == TS_NULLISH) != (tok.kind == TS_NULLISH))
                ts_die(tok.line, "parenthesize mixed nullish and logical operators");
            logical = tok.kind;
            lhs = short_circuit(p, tok, lhs, prec);
            continue;
        }

        lhs = split_operand(p, tok.kind, lhs);
        uint8_t rhs_expected = TY_VOID;
        if ((lhs.type == TY_F64 || lhs.type == TS_TYPE_INT) &&
            (tok.kind == '+' || tok.kind == '-' || tok.kind == '*' || tok.kind == '/' ||
             tok.kind == '%' || tok.kind == TS_POWER ||
             tok.kind == '<' || tok.kind == '>' || tok.kind == TS_LE || tok.kind == TS_GE ||
             tok.kind == '|' || tok.kind == '&' || tok.kind == '^' ||
             tok.kind == TS_SHL || tok.kind == TS_SHR || tok.kind == TS_USHR))
            rhs_expected = TS_TYPE_NUM_RHS;
        TsValue rhs = expression_for(p, right_precedence(prec, first.kind, tok.line), rhs_expected);
        if (tok.kind == TS_LOOSE_EQ || tok.kind == TS_LOOSE_NE) {
            TsValue args[] = {coerce(p, tok.line, TS_TYPE_ANY, lhs), coerce(p, tok.line, TS_TYPE_ANY, rhs)};
            lhs = call_builtin(p, CF_STR_LIT("__cf_ts_loose_equal"), TY_BOOL, args, 2);
            if (tok.kind == TS_LOOSE_NE) lhs.wire = op(p, OP_LNOT, FLAG_BOOL, lhs.wire, WIRE_NONE);
        } else if (tok.kind == TS_INSTANCEOF || tok.kind == TS_IN) {
            TsValue args[] = {coerce(p, tok.line, TS_TYPE_ANY, lhs), coerce(p, tok.line, TS_TYPE_ANY, rhs)};
            CfStr helper = tok.kind == TS_IN ? CF_STR_LIT("__cf_ts_in") : CF_STR_LIT("__cf_ts_instanceof");
            lhs = throwing_builtin(p, helper, TY_BOOL, args, 2);
        } else if (prec < PREC_EQUAL || prec == PREC_SHIFT) {
            lhs = bitwise_op(p, tok, lhs, rhs);
        } else if (prec >= PREC_ADD) {
            lhs = arithmetic(p, tok, lhs, rhs);
        } else if (bigint_constant(lhs) && bigint_constant(rhs)) {
            int order = bi_compare(bigint_constant(lhs), bigint_constant(rhs));
            bool test = tok.kind == TS_EQ ? order == 0 : tok.kind == TS_NE ? order != 0 :
                        tok.kind == '<' ? order < 0 : tok.kind == '>' ? order > 0 :
                        tok.kind == TS_LE ? order <= 0 : order >= 0;
            lhs = ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, test));
        } else if (prec == PREC_RELATION && string_like(lhs) && string_like(rhs)) {
            TsValue args[2];
            args[0] = materialize(p, lhs);
            args[1] = materialize(p, rhs);
            TsValue order = call_builtin(p, CF_STR_LIT("__cf_ts_string_compare"), TY_F64, args, 2);
            lhs = ts_value(TY_BOOL, compare(p, tok.kind, order, number_value(p, 0)));
        } else if (prec == PREC_RELATION && ((lhs.type == TS_TYPE_ANY && plain_number(rhs)) ||
                                             (rhs.type == TS_TYPE_ANY && plain_number(lhs)))) {
            lhs = compare_with_boxed(p, tok, lhs, rhs);
        } else if (prec == PREC_RELATION && (boxed_numeric(lhs) || boxed_numeric(rhs))) {
            TsValue args[2];
            args[0] = coerce(p, tok.line, TS_TYPE_ANY, lhs);
            args[1] = coerce(p, tok.line, TS_TYPE_ANY, rhs);
            TsValue order = call_builtin(p, CF_STR_LIT("__cf_ts_numeric_compare"), TY_F64, args, 2);
            lhs = ts_value(TY_BOOL, compare(p, tok.kind, order, number_value(p, 0)));
        } else if (prec == PREC_EQUAL && (boxed_numeric(lhs) || boxed_numeric(rhs))) {
            lhs = dynamic_binary(p, tok, lhs, rhs);
        } else if (prec == PREC_EQUAL && string_like(lhs) && string_like(rhs)) {
            TsValue args[2];
            args[0] = materialize(p, lhs);
            args[1] = materialize(p, rhs);
            bool borrowed[2] = {cancel_local_retain(p, &args[0], false), cancel_local_retain(p, &args[1], false)};
            lhs = string_is_literal(args[1]) ? ts_value(TY_BOOL, equals_literal(p, args[0].wire, args[1]))
                : string_is_literal(args[0]) ? ts_value(TY_BOOL, equals_literal(p, args[1].wire, args[0]))
                : runtime_call(p, CF_STR_LIT("__cf_ts_string_equal"), TY_BOOL, args, 2);
            if (!borrowed[1]) release_value(p, args[1]);
            if (!borrowed[0]) release_value(p, args[0]);
            if (tok.kind == TS_NE) lhs.wire = op(p, OP_LNOT, FLAG_BOOL, lhs.wire, WIRE_NONE);
        } else if (prec == PREC_EQUAL && lhs.type != rhs.type &&
                   !((lhs.type == TY_F64 || lhs.type == TS_TYPE_INT) &&
                     (rhs.type == TY_F64 || rhs.type == TS_TYPE_INT))) {
            lhs = dynamic_binary(p, tok, lhs, rhs);
        } else if ((lhs.type == TS_TYPE_INT || rhs.type == TS_TYPE_INT) &&
                   (lhs.type == TS_TYPE_INT || lhs.type == TY_F64) &&
                   (rhs.type == TS_TYPE_INT || rhs.type == TY_F64)) {
            int64_t ci;
            if (lhs.type == TS_TYPE_INT && rhs.type == TS_TYPE_INT) {
                lhs = ts_value(TY_BOOL, compare(p, tok.kind, lhs, rhs));
            } else if (lhs.type == TS_TYPE_INT && exact_int_const(rhs, &ci)) {
                lhs = ts_value(TY_BOOL, compare(p, tok.kind, lhs,
                               ts_value(TS_TYPE_INT, constant(p, 0, ci))));
            } else if (rhs.type == TS_TYPE_INT && exact_int_const(lhs, &ci)) {
                lhs = ts_value(TY_BOOL, compare(p, tok.kind,
                               ts_value(TS_TYPE_INT, constant(p, 0, ci)), rhs));
            } else {
                lhs = coerce(p, tok.line, TY_F64, lhs);
                rhs = coerce(p, tok.line, TY_F64, rhs);
                lhs = ts_value(TY_BOOL, compare(p, tok.kind, lhs, rhs));
            }
        } else {
            uint8_t type = prec == PREC_EQUAL && lhs.type == TY_BOOL ? TY_BOOL : TY_F64;
            lhs = coerce(p, tok.line, type, lhs);
            rhs = coerce(p, tok.line, type, rhs);
            lhs = ts_value(TY_BOOL, compare(p, tok.kind, lhs, rhs));
        }
    }
    if (min_precedence == 1 && take(p, '?')) {
        int line = p->lex.token.line;
        TsValue test = to_condition(p, lhs, line);
        uint32_t otherwise = label(p), end = label(p);
        branch(p, OP_BRZ, test.wire, otherwise);
        TsValue yes = expression_for(p, 1, expected);
        /* Only specialize a known scalar destination. An inferred local
         * initialized from a conditional keeps its dynamic type. */
        uint8_t type = yes.type == expected && (expected == TY_F64 || expected == TY_BOOL)
            ? expected : TS_TYPE_ANY;
        uint16_t index = slot(p, type);
        write_slot(p, coerce(p, line, type, yes), index);
        expect(p, ':', "':' in conditional expression");
        branch(p, OP_JMP, WIRE_NONE, end);
        branch(p, OP_LABEL, WIRE_NONE, otherwise);
        TsValue no = expression_for(p, 1, type);
        if (type != TS_TYPE_ANY && no.type != type) {
            /* Mixed arms still join as any. Box the saved scalar only
             * along its own path, without evaluating either arm twice. */
            uint16_t boxed = slot(p, TS_TYPE_ANY);
            uint32_t join = label(p);
            write_slot(p, coerce(p, line, TS_TYPE_ANY, no), boxed);
            branch(p, OP_JMP, WIRE_NONE, join);
            branch(p, OP_LABEL, WIRE_NONE, end);
            TsValue saved = ts_value(type, read_slot(p, type, index));
            write_slot(p, coerce(p, line, TS_TYPE_ANY, saved), boxed);
            type = TS_TYPE_ANY;
            index = boxed;
            end = join;
        } else write_slot(p, coerce(p, line, type, no), index);
        branch(p, OP_LABEL, WIRE_NONE, end);
        lhs = ts_value(type, read_slot(p, type, index));
    }
    p->depth--;
    return lhs;
}

static TsValue expression(TsParser *p, int min_precedence) {
    return expression_for(p, min_precedence, TY_VOID);
}

/* Consume commas only where the grammar permits a full Expression. */
static TsValue sequence_for(TsParser *p, uint8_t expected) {
    TsValue value = expression_for(p, 1, expected);
    while (take(p, ',')) {
        release_value(p, materialize(p, value));
        value = expression_for(p, 1, expected);
    }
    return value;
}

static TsValue sequence_expression(TsParser *p) {
    return sequence_for(p, TY_VOID);
}
