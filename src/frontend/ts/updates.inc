/* Updates share the same evaluation order in statements and expressions.
 * A postfix update returns the old number. Assignments return the RHS even
 * when a setter changes the value it stores. */
static bool is_update(TsToken token, int line, bool assign) {
    int op = token.kind;
    if (op == TS_INC || op == TS_DEC) return token.line == line;
    return assign && (op == '=' || op == TS_COMPOUND || op == TS_LOGICAL_ASSIGN);
}

/* Test the original value once. A short circuit skips the RHS and setter. */
static void keep_logical_value(TsParser *p, char op, TsValue old, uint32_t keep) {
    TsValue test = old;
    if (old.type != TY_BOOL) {
        CfStr helper = op == '?' ? CF_STR_LIT("__cf_ts_nullish") : CF_STR_LIT("__cf_ts_any_truthy");
        test = runtime_call(p, helper, TY_BOOL, &old, 1);
    }
    branch(p, op == '|' ? OP_BRNZ : OP_BRZ, test.wire, keep);
    release_value(p, old);
}

static TsValue updated_value(TsParser *p, TsValue old, TsValue *result, int prefix) {
    TsValue value;
    if (prefix) {
        int line = p->lex.token.line;
        if (boxed_numeric(old)) value = numeric_op(p, line, prefix == TS_INC ? 'I' : 'D', old, old);
        else {
            TsToken op = {.line = line, .kind = prefix == TS_INC ? '+' : '-'};
            value = arithmetic(p, op, coerce(p, line, TY_F64, old), number_value(p, 1));
        }
    } else if (old.type == TY_VOID) {
        value = expression(p, 1);
    } else {
        TsToken op = p->lex.token;
        advance(&p->lex);
        bool postfix = op.kind == TS_INC || op.kind == TS_DEC;
        if (postfix && boxed_numeric(old)) {
            *result = retain_value(p, old);
            return numeric_op(p, op.line, op.kind == TS_INC ? 'I' : 'D', old, old);
        }
        if (postfix) *result = old = coerce(p, op.line, TY_F64, old);
        TsValue rhs = postfix ? number_value(p, 1) : expression(p, 1);
        op.kind = op.text.ptr[0];
        if (op.kind == '*' && op.text.len == 3) op.kind = TS_POWER;
        if (op.kind == '<') op.kind = TS_SHL;
        if (op.kind == '>') op.kind = op.text.len == 4 ? TS_USHR : TS_SHR;
        value = precedence(op.kind) >= PREC_ADD ? arithmetic(p, op, old, rhs) :
                                                bitwise_op(p, op, old, rhs);
        if (postfix) return value;
    }
    value = materialize(p, value);
    *result = retain_value(p, value);
    return value;
}

static TsValue update_property(TsParser *p, TsValue object, TsToken name, TsValue key, int prefix) {
    object = coerce(p, name.line, TS_TYPE_ANY, object);
    int getter = -1, setter = -1;
    if (name.text.ptr) {
        if (class_read_only(object.class_id, name.text))
            cf_die(name.line, "TypeScript: read-only prototype property '%.*s'", CF_STR_FMT(name.text));
        getter = class_member(object.class_id, name.text, TS_GETTER);
        setter = class_member(object.class_id, name.text, TS_SETTER);
        if (getter >= 0 && setter < 0)
            cf_die(name.line, "TypeScript: cannot assign to getter '%.*s'", CF_STR_FMT(name.text));
    } else if (key.type != TS_TYPE_STRING) {
        key = materialize(p, concatenate(p, ascii_literal(p, CF_STR_LIT("")), key, name.line));
    }
    TsValue result, old = ts_value(TY_VOID, WIRE_NONE);
    if (prefix || !take(p, '=')) {
        if (getter >= 0) {
            old = call_accessor(p, getter, retain_value(p, object), old, name.line);
        } else {
            TsValue args[] = {object, coerce(p, name.line, TS_TYPE_ANY, retain_value(p, key))};
            old = runtime_call(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
            release_value(p, args[1]);
        }
    }
    char logical = *p->lex.token.text.ptr;
    if (!take(p, TS_LOGICAL_ASSIGN)) logical = 0;
    uint32_t keep = 0;
    uint16_t index = 0;
    if (logical) {
        keep = label(p);
        index = slot(p, TS_TYPE_ANY);
        old = coerce(p, name.line, TS_TYPE_ANY, old);
        write_slot(p, old, index);
        keep_logical_value(p, logical, old, keep);
        old = ts_value(TY_VOID, WIRE_NONE);
    }
    TsValue value = updated_value(p, old, &result, prefix);
    if (logical) write_slot(p, coerce(p, name.line, TS_TYPE_ANY, result), index);
    if (setter >= 0) release_value(p, call_accessor(p, setter, retain_value(p, object), value, name.line));
    else set_property(p, object, key, value, name.line);
    if (logical) {
        branch(p, OP_LABEL, WIRE_NONE, keep);
        result = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
    }
    release_value(p, object);
    release_value(p, key);
    return result;
}

static void assign_local(TsParser *p, TsToken name, TsValue value) {
    TsLocal *local = find_local(p, name.text);
    const TsBinding *global = local ? NULL : find_binding(p->file, name.text);
    if (!local && !global_binding(global))
        cf_die(name.line, "TypeScript: unknown variable '%.*s'", CF_STR_FMT(name.text));
    if (local ? local->read_only : global->kind != TS_MUTABLE)
        cf_die(name.line, "TypeScript: cannot assign to const '%.*s'", CF_STR_FMT(name.text));
    /* A Map lookup or optional local has no fixed receiver. Storing an
     * instance there is safe, but it does not specialize later reads. */
    uint32_t known = global ? global_classes[global->id] : local->class_id;
    if (!js_class_file(files[p->file].path) && known && value.class_id != known)
        cf_die(name.line, "TypeScript: assignment changes the instance type");
    if (global) {
        value = coerce(p, name.line, TS_TYPE_ANY, value);
        release_value(p, global_value(p, global->id));
        store_part_word(p, global_address(p, global->id), 0, value.wire, false);
        return;
    }
    value = coerce(p, name.line, local->type, value);
    if (local->cell) {
        TsValue args[] = {ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, local->slot)),
                          coerce(p, name.line, TS_TYPE_ANY, value)};
        runtime_call(p, CF_STR_LIT("__cf_ts_write_cell"), TY_VOID, args, 2);
        release_value(p, args[1]);
        return;
    }
    if (managed_type(local->type))
        release_value(p, ts_value(local->type, read_slot(p, local->type, local->slot)));
    write_slot(p, value, local->slot);
}

static TsValue update_local(TsParser *p, TsToken name, int prefix) {
    TsValue result;
    TsValue old = !prefix && take(p, '=') ? ts_value(TY_VOID, WIRE_NONE) : local_value(p, name);
    char logical = *p->lex.token.text.ptr;
    if (take(p, TS_LOGICAL_ASSIGN)) {
        uint8_t type = old.type == TY_BOOL && logical != '?' ? TY_BOOL : TS_TYPE_ANY;
        uint16_t index = slot(p, type);
        uint32_t keep = label(p);
        old = coerce(p, name.line, type, old);
        write_slot(p, old, index);
        keep_logical_value(p, logical, old, keep);
        TsValue replacement = coerce(p, name.line, type, expression(p, 1));
        write_slot(p, retain_value(p, replacement), index);
        assign_local(p, name, replacement);
        branch(p, OP_LABEL, WIRE_NONE, keep);
        return ts_value(type, read_slot(p, type, index));
    }
    TsValue value = updated_value(p, old, &result, prefix);
    assign_local(p, name, value);
    return result;
}
