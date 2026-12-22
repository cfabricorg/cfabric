/* A fresh numeric record has no observable identity if every use reads one
 * of its fields or calls a method consisting only of such reads and arithmetic.
 * Keep its fields in ordinary FP locals, including across branches. */
static int scalar_index(const CfStr *keys, unsigned count, CfStr name) {
    for (unsigned i = 0; i < count; i++)
        if (cf_str_eq(keys[i], name)) return (int)i;
    return -1;
}

/* Validate before substituting the receiver. No lookups in the caller's
 * lexical scope, calls, assignments or implicit conversions are allowed. */
static bool scalar_method(int id, const CfStr *keys, unsigned count) {
    if (id < 0) return false;
    const TsFunction *fn = &functions[id];
    const IPCore *core = &g_cf.cores[id];
    if (fn->async || fn->generator || core->num_params != 1 ||
        (core->ret_type.base != TY_F64 && core->ret_type.base != TS_TYPE_ANY)) return false;
    TsLexer lex = fn->body;
    if (!lex_take(&lex, '{') || !lex_take(&lex, TS_RETURN)) return false;
    bool operand = true;
    unsigned depth = 0;
    for (unsigned n = 0; n < 64; n++) {
        if (operand) {
            if (lex_take(&lex, '(')) { depth++; continue; }
            if (lex_take(&lex, '+') || lex_take(&lex, '-')) continue;
            if (lex_take(&lex, TS_THIS)) {
                if (!lex_take(&lex, '.') || lex.token.kind != TS_NAME ||
                    scalar_index(keys, count, lex.token.text) < 0) return false;
                advance(&lex);
            } else if (!lex_take(&lex, TS_NUM)) return false;
            operand = false;
        } else if (depth && lex_take(&lex, ')')) depth--;
        else if (lex_take(&lex, '+') || lex_take(&lex, '-') ||
                 lex_take(&lex, '*') || lex_take(&lex, '/')) operand = true;
        else {
            lex_take(&lex, ';');
            return !depth && lex.token.kind == '}';
        }
    }
    return false;
}

static bool scalar_uses(TsLexer lex, CfStr name, uint32_t id, const CfStr *keys, unsigned count) {
    /* Only commit at the end of the initializer. On a line break allow
     * statement starters that cannot continue the expression. */
    if (!lex_take(&lex, ';')) {
        int k = lex.token.kind;
        if (lex.token.line == lex.previous_line ||
            (k != TS_RETURN && k != TS_IF && k != TS_CONST && k != TS_LET && k != TS_CONSOLE &&
             (k != TS_NAME || cf_str_eq(lex.token.text, CF_STR_LIT("as"))))) return false;
    }
    unsigned depth = 0;
    int previous = 0;
    for (unsigned n = 0; n < 512; n++) {
        int kind = lex.token.kind;
        if (kind == '}' && !depth) return true;
        if (kind == '{') depth++;
        if (kind == '}') depth--;
        /* Don't guess where a regexp ends, or cross a capture boundary. */
        if (!kind || kind == '/' || kind == TS_ARROW || kind == TS_FUNCTION || kind == TS_CLASS ||
            (kind == '{' && previous == ')'))
            return false;
        if (kind == TS_NAME && cf_str_eq(lex.token.text, name)) {
            if (previous == TS_INC || previous == TS_DEC || previous == TS_DELETE || previous == TS_NEW)
                return false;
            advance(&lex);
            if (!lex_take(&lex, '.') || lex.token.kind != TS_NAME) return false;
            TsToken key = lex.token;
            advance(&lex);
            if (lex_take(&lex, '(')) {
                if (!lex_take(&lex, ')') || !scalar_method(class_method(id, key.text), keys, count))
                    return false;
            } else if (scalar_index(keys, count, key.text) < 0 ||
                       is_update(lex.token, key.line, true)) return false;
            previous = TS_NAME;
            continue;
        }
        previous = kind;
        advance(&lex);
    }
    return false;
}

static void scalar_fields(TsParser *p, TsLocal *local, uint32_t id, const CfStr *keys,
                          const TsValue *values, unsigned count) {
    local->type = TS_TYPE_SCALAR;
    local->class_id = id;
    local->scalar_count = (uint8_t)count;
    for (unsigned i = 0; i < count; i++) {
        uint16_t at = i ? slot(p, TY_F64) : local->slot;
        p->scalar_keys[at] = keys[i];
        write_slot(p, values[i], at);
    }
}

static bool scalar_local(TsParser *p, TsToken name, uint32_t id, const CfStr *keys,
                         const TsValue *values, unsigned count) {
    if (!name.text.ptr || !ts_inferring || p->core->num_locals + count + 32 > MAX_LOCALS) return false;
    for (unsigned i = 0; i < count; i++)
        if (!keys[i].ptr || values[i].type != TY_F64) return false;
    if (!scalar_uses(p->lex, name.text, id, keys, count)) return false;
    add_local(p, name, TY_F64, true);
    scalar_fields(p, &p->locals[p->local_count - 1], id, keys, values, count);
    return true;
}

static TsValue scalar_member(TsParser *p, const TsLocal *local, uint8_t expected) {
    expect(p, '.', "'.' before field");
    TsToken key = name_token(p);
    if (!take(p, '(')) {
        int i = scalar_index(p->scalar_keys + local->slot, local->scalar_count, key.text);
        if (i < 0) ts_die(key.line, "unknown scalar field");
        TsValue value = ts_value(TY_F64, read_slot(p, TY_F64, local->slot + i));
        if (expected == TY_F64 || expected == TS_TYPE_NUM_RHS) return value;
        return coerce(p, key.line, TS_TYPE_ANY, value);
    }
    expect(p, ')', "')' after method");
    int id = class_method(local->class_id, key.text);
    TsLexer caller = p->lex;
    p->lex = functions[id].body;
    expect(p, '{', "'{' before method");
    expect(p, TS_RETURN, "return");
    p->scalar_this = local;
    TsValue value = expression(p, 1);
    p->scalar_this = NULL;
    p->lex = caller;
    if (expected == TY_F64 || expected == TS_TYPE_NUM_RHS) return value;
    return coerce(p, key.line, g_cf.cores[id].ret_type.base, value);
}

/* Follow field declaration order for enumeration, then parameter properties,
 * then ordinary this.key = parameter statements. Only skip initializers whose
 * evaluation has no side effects. */
static unsigned numeric_layout(TsParser *p, uint32_t id, TsNumericLayout *layout) {
    const TsClass *info = &classes[id];
    if (info->base || info->function_constructor || info->builtin_base || p->defines_properties ||
        js_class_file(files[info->file].path) || js_class_file(files[p->file].path)) return 0;
    int ctor = own_member(id, CF_STR_LIT("constructor"), TS_METHOD);
    if (ctor < 0) return 0;
    const IPCore *core = &g_cf.cores[ctor];
    const TsFunction *fn = &functions[ctor];
    if (fn->rest || fn->required != core->num_params || fn->generator || fn->async) return 0;
    layout->num_params = core->num_params;
    CfStr *keys = layout->keys, params[TS_MAX_PARAMS];
    uint8_t *source = layout->source;
    unsigned count = 0;
    for (uint32_t j = info->first_field; j < info->end_field; j++) {
        const TsField *field = &fields[j];
        if (count == TS_MAX_PARAMS || field->computed || field->initializer ||
            scalar_index(keys, count, field->key.text) >= 0) return 0;
        source[count] = 0;
        keys[count++] = field->key.text;
    }
    for (unsigned i = 1; i < core->num_params; i++) {
        if (g_cf.param_types[core->param_offset + i].base != TY_F64) return 0;
        params[i] = g_cf.body_params[core->body_param_offset + i].name;
        if (!(fn->parameter_properties & (1u << (i - 1)))) continue;
        if (count == TS_MAX_PARAMS || scalar_index(keys, count, params[i]) >= 0) return 0;
        keys[count] = params[i];
        source[count++] = i;
    }
    TsLexer lex = fn->body;
    if (!lex_take(&lex, '{')) return 0;
    while (lex.token.kind != '}') {
        if (lex_take(&lex, ';')) continue;
        if (!lex_take(&lex, TS_THIS) || !lex_take(&lex, '.') || lex.token.kind != TS_NAME) return 0;
        CfStr key = lex.token.text;
        advance(&lex);
        if (!lex_take(&lex, '=') || lex.token.kind != TS_NAME) return 0;
        int param = scalar_index(params + 1, core->num_params - 1, lex.token.text);
        if (param < 0) return 0;
        int i = scalar_index(keys, count, key);
        if (i < 0) {
            if (count == TS_MAX_PARAMS) return 0;
            i = count++;
            keys[i] = key;
        }
        source[i] = param + 1;
        int line = lex.token.line;
        advance(&lex);
        if (lex.token.kind != ';' && lex.token.kind != '}' && lex.token.line == line) return 0;
    }
    for (unsigned i = 0; i < count; i++)
        if (!source[i] || class_member(id, keys[i], TS_GETTER) >= 0 ||
            class_member(id, keys[i], TS_SETTER) >= 0) return 0;

    return count;
}

static bool numeric_instance(TsParser *p, uint32_t id, TsToken name, TsToken local,
                             uint8_t expected, TsValue *out) {
    TsNumericLayout layout;
    unsigned count = numeric_layout(p, id, &layout);
    if (!count) return false;
    const CfStr *keys = layout.keys;
    TsValue args[TS_MAX_PARAMS], values[TS_MAX_PARAMS], names[TS_MAX_PARAMS];
    for (unsigned i = 1; i < layout.num_params; i++) {
        if (p->lex.token.kind == ')') ts_die(name.line, "too few arguments to '%.*s'", CF_STR_FMT(name.text));
        args[i] = coerce(p, name.line, TY_F64, expression(p, 1));
        if (i + 1 < layout.num_params && !take(p, ','))
            ts_die(name.line, "too few arguments to '%.*s'", CF_STR_FMT(name.text));
    }
    take(p, ',');
    if (!take(p, ')')) ts_die(name.line, "too many arguments to '%.*s'", CF_STR_FMT(name.text));
    for (unsigned i = 0; i < count; i++) values[i] = args[layout.source[i]];
    if (scalar_local(p, local, id, keys, values, count)) {
        *out = ts_value(TS_TYPE_SCALAR, WIRE_NONE);
        return true;
    }

    /* A method called directly on the result of new has no other users. */
    TsLexer next = p->lex;
    if (p->core->num_locals + count + 32 <= MAX_LOCALS &&
        lex_take(&next, '.') && next.token.kind == TS_NAME) {
        int method = class_method(id, next.token.text);
        advance(&next);
        if (lex_take(&next, '(') && next.token.kind == ')' && scalar_method(method, keys, count)) {
            TsLocal receiver = {.slot = slot(p, TY_F64)};
            scalar_fields(p, &receiver, id, keys, values, count);
            *out = scalar_member(p, &receiver, expected);
            return true;
        }
    }

    /* Escaping instances keep the ordinary object layout and prototype. */
    for (unsigned i = 0; i < count; i++) names[i] = ascii_literal(p, keys[i]);
    bool created = false;
    flush_object_literal(p, out, &created, names, values, count);
    out->class_id = id;
    TsValue prototype = retain_value(p, global_value(p, classes[id].prototype));
    store_literal_word(p, out->wire, offsetof(TsAggregate, prototype), MEM_I64, prototype.wire);
    return true;
}
