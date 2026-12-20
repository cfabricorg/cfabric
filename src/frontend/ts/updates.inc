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

static TsValue updated_value(TsParser *p, TsValue old, TsValue *result, int prefix,
                             uint8_t rhs_expected) {
    TsValue value;
    if (prefix) {
        int line = p->lex.token.line;
        if (boxed_numeric(old)) value = numeric_op(p, line, prefix == TS_INC ? 'I' : 'D', old, old);
        else {
            TsToken op = {.line = line, .kind = prefix == TS_INC ? '+' : '-'};
            value = arithmetic(p, op, coerce(p, line, TY_F64, old), number_value(p, 1));
        }
    } else if (old.type == TY_VOID) {
        value = expression_for(p, 1, rhs_expected);
    } else {
        TsToken op = p->lex.token;
        advance(&p->lex);
        bool postfix = op.kind == TS_INC || op.kind == TS_DEC;
        if (postfix && boxed_numeric(old)) {
            *result = retain_value(p, old);
            return numeric_op(p, op.line, op.kind == TS_INC ? 'I' : 'D', old, old);
        }
        if (postfix) *result = old = coerce(p, op.line, TY_F64, old);
        uint8_t expected = old.type == TY_F64 ? TY_F64 : rhs_expected;
        TsValue rhs = postfix ? number_value(p, 1) : expression_for(p, 1, expected);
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

/* In-place boolean element writes store a pointer to an immortal box. */
static void typed_bool_set(TsParser *p, TsValue object, TsValue index, TsValue value) {
    uint32_t slow = label(p), done = label(p), no_refs = label(p);
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, object.wire, WIRE_NONE,
                        (int32_t)offsetof(CfTsAny, tag));
    uint16_t tag_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY);
    branch(p, OP_BRZ, tag_ok, slow);
    uint16_t i = op(p, OP_FTOU, 0, index.wire, WIRE_NONE);
    uint16_t back = op(p, OP_UTOF, FLAG_FLOAT, i, WIRE_NONE);
    uint16_t integral = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, index.wire, 0);
    branch(p, OP_BRZ, integral, slow);
    uint16_t collection = emit(p, OP_MEM_LD, 0, MEM_I64, object.wire, WIRE_NONE,
                               (int32_t)offsetof(CfTsAny, as));
    uint16_t length = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                           (int32_t)offsetof(CfTsCollection, length));
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    uint16_t frozen = emit(p, OP_MEM_LD, 0, MEM_U8, object.wire, WIRE_NONE,
                           (int32_t)offsetof(TsAggregate, frozen));
    uint16_t unfrozen = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, frozen, WIRE_NONE, 0);
    branch(p, OP_BRZ, unfrozen, slow);
    uint16_t entries = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                            (int32_t)offsetof(CfTsCollection, entries));
    uint16_t twice = emit(p, OP_SHL_IMM, FLAG_PURE, 1, i, WIRE_NONE, 0);
    uint16_t stride3 = op(p, OP_ADD, 0, i, twice);
    uint16_t old = emit(p, OP_MEM_LD, 0, MEM_AUX(MEM_I64, 3), entries, stride3,
                        (int32_t)offsetof(CfTsProperty, value));
    uint16_t old_zero = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, old, WIRE_NONE, 0);
    branch(p, OP_BRNZ, old_zero, no_refs);
    uint16_t refs = emit(p, OP_MEM_LD, 0, MEM_I64, old, WIRE_NONE,
                         (int32_t)offsetof(CfTsAny, lifetime));
    uint16_t old_zero_refs = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, refs, WIRE_NONE, 0);
    branch(p, OP_BRZ, old_zero_refs, slow);
    branch(p, OP_LABEL, WIRE_NONE, no_refs);
    uint16_t new_value = bool_box_pointer(p, value.wire);
    uint16_t store = emit(p, OP_MEM_ST, 0, MEM_AUX(MEM_I64, 3), entries, stride3,
                          (int32_t)offsetof(CfTsProperty, value));
    g_cf.nodes[store].in2 = new_value;
    branch(p, OP_JMP, WIRE_NONE, done);
    branch(p, OP_LABEL, WIRE_NONE, slow);
    TsValue args[] = {object, index, value};
    runtime_call(p, CF_STR_LIT("__cf_ts_set_bool_index"), TY_VOID, args, 3);
    branch(p, OP_LABEL, WIRE_NONE, done);
}

/* In-place numeric element writes reuse the dense number[] fast path. */
static void typed_number_set(TsParser *p, TsValue object, TsValue index, TsValue value) {
    uint32_t slow = label(p), done = label(p);
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, object.wire, WIRE_NONE,
                        (int32_t)offsetof(CfTsAny, tag));
    uint16_t tag_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY);
    branch(p, OP_BRZ, tag_ok, slow);
    uint16_t i = op(p, OP_FTOU, 0, index.wire, WIRE_NONE);
    uint16_t back = op(p, OP_UTOF, FLAG_FLOAT, i, WIRE_NONE);
    uint16_t integral = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, index.wire, 0);
    branch(p, OP_BRZ, integral, slow);
    uint16_t collection = emit(p, OP_MEM_LD, 0, MEM_I64, object.wire, WIRE_NONE,
                               (int32_t)offsetof(CfTsAny, as));
    uint16_t length = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                           (int32_t)offsetof(CfTsCollection, length));
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    uint16_t frozen = emit(p, OP_MEM_LD, 0, MEM_U8, object.wire, WIRE_NONE,
                           (int32_t)offsetof(TsAggregate, frozen));
    uint16_t unfrozen = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, frozen, WIRE_NONE, 0);
    branch(p, OP_BRZ, unfrozen, slow);
    uint16_t entries = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                            (int32_t)offsetof(CfTsCollection, entries));
    uint16_t twice = emit(p, OP_SHL_IMM, FLAG_PURE, 1, i, WIRE_NONE, 0);
    uint16_t stride3 = op(p, OP_ADD, 0, i, twice);
    uint16_t old = emit(p, OP_MEM_LD, 0, MEM_AUX(MEM_I64, 3), entries, stride3,
                        (int32_t)offsetof(CfTsProperty, value));
    uint16_t old_tag = emit(p, OP_MEM_LD, 0, MEM_U32, old, WIRE_NONE,
                            (int32_t)offsetof(CfTsAny, tag));
    uint16_t is_number = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, old_tag, WIRE_NONE, CF_TS_NUMBER);
    branch(p, OP_BRZ, is_number, slow);
    uint16_t refs = emit(p, OP_MEM_LD, 0, MEM_I64, old, WIRE_NONE,
                         (int32_t)offsetof(CfTsAny, lifetime));
    uint16_t unique = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, refs, WIRE_NONE, 1);
    branch(p, OP_BRZ, unique, slow);
    emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_F64, old, WIRE_NONE,
         (int32_t)offsetof(CfTsAny, as));
    (void)0;
    /* fill the store value wire (in2) after emitting the base node */
    g_cf.nodes[g_cf.node_count - 1].in2 = value.wire;
    branch(p, OP_JMP, WIRE_NONE, done);
    branch(p, OP_LABEL, WIRE_NONE, slow);
    TsValue args[] = {object, index, value};
    runtime_call(p, CF_STR_LIT("__cf_ts_set_number"), TY_VOID, args, 3);
    branch(p, OP_LABEL, WIRE_NONE, done);
}

static TsValue update_property(TsParser *p, TsValue object, TsToken name, TsValue key, int prefix) {
    object = coerce(p, name.line, TS_TYPE_ANY, object);
    bool borrowed_object = false;
    int getter = -1, setter = -1;
    if (name.text.ptr) {
        if (class_read_only(object.class_id, name.text))
            ts_die(name.line, "read-only prototype property '%.*s'", CF_STR_FMT(name.text));
        getter = class_member(object.class_id, name.text, TS_GETTER);
        setter = class_member(object.class_id, name.text, TS_SETTER);
        if (getter >= 0 && setter < 0)
            ts_die(name.line, "cannot assign to getter '%.*s'", CF_STR_FMT(name.text));
    } else if (key.type != TS_TYPE_STRING && key.type != TY_F64) {
        key = materialize(p, concatenate(p, ascii_literal(p, CF_STR_LIT("")), key, name.line));
    }
    bool numeric = key.type == TY_F64;
    TsValue result, old = ts_value(TY_VOID, WIRE_NONE);
    if (prefix || !take(p, '=')) {
        if (getter >= 0) {
            old = call_accessor(p, getter, retain_value(p, object), old, name.line);
        } else if (numeric && object.elem_type == TY_F64) {
            old = typed_number_get(p, object, key);
        } else if (numeric && object.elem_type == TY_BOOL) {
            old = typed_bool_get(p, object, key);
        } else {
            TsValue args[] = {object, key};
            old = runtime_call(p, numeric ? CF_STR_LIT("__cf_ts_get_index") :
                                             CF_STR_LIT("__cf_ts_get_name"),
                               TS_TYPE_ANY, args, 2);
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
    uint8_t value_expected = TY_VOID;
    if (numeric && old.type == TY_VOID) {
        if (object.elem_type == TY_F64) value_expected = TY_F64;
        else if (object.elem_type == TY_BOOL) value_expected = TY_BOOL;
    }
    TsValue value = updated_value(p, old, &result, prefix, value_expected);
    if (!prefix && !logical && old.type == TY_VOID)
        borrowed_object = cancel_local_retain(p, &object, false);
    if (logical) write_slot(p, coerce(p, name.line, TS_TYPE_ANY, result), index);
    if (setter >= 0) release_value(p, call_accessor(p, setter, retain_value(p, object), value, name.line));
    else if (numeric && object.elem_type == TY_F64 && value.type == TY_F64) {
        typed_number_set(p, object, key, value);
    } else if (numeric && object.elem_type == TY_BOOL && value.type == TY_BOOL) {
        typed_bool_set(p, object, key, value);
    } else if (numeric) {
        TsValue args[] = {object, key, coerce(p, name.line, TS_TYPE_ANY, value)};
        runtime_call(p, CF_STR_LIT("__cf_ts_set_index"), TY_VOID, args, 3);
        release_value(p, args[2]);
    } else set_property(p, object, key, value, name.line);
    if (logical) {
        branch(p, OP_LABEL, WIRE_NONE, keep);
        result = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
    }
    if (!borrowed_object) release_value(p, object);
    release_value(p, key);
    return result;
}

static void assign_local(TsParser *p, TsToken name, TsValue value) {
    TsLocal *local = find_local(p, name.text);
    const TsBinding *global = local ? NULL : find_binding(p->file, name.text);
    if (!local && !global_binding(global))
        ts_die(name.line, "unknown variable '%.*s'", CF_STR_FMT(name.text));
    if (local ? local->read_only : global->kind != TS_MUTABLE)
        ts_die(name.line, "cannot assign to const '%.*s'", CF_STR_FMT(name.text));
    /* A Map lookup or optional local has no fixed receiver. Storing an
     * instance there is safe, but it does not specialize later reads. */
    uint32_t known = global ? global_classes[global->id] : local->class_id;
    if (!js_class_file(files[p->file].path) && known && value.class_id != known)
        ts_die(name.line, "assignment changes the instance type");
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
    TsValue value = updated_value(p, old, &result, prefix, TY_VOID);
    assign_local(p, name, value);
    return result;
}
