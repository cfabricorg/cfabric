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
                             uint8_t rhs_expected, bool discard, bool number_target) {
    TsValue value;
    if (prefix) {
        int line = p->lex.token.line;
        if (old.type == TS_TYPE_INT) {
            uint16_t one = constant(p, FLAG_NONNEG, 1);
            value = ts_value(TS_TYPE_INT, op(p, prefix == TS_INC ? OP_ADD : OP_SUB, 0, old.wire, one));
        } else if (boxed_numeric(old)) value = numeric_op(p, line, prefix == TS_INC ? 'I' : 'D', old, old);
        else {
            TsToken op = {.line = line, .kind = prefix == TS_INC ? '+' : '-'};
            value = arithmetic(p, op, coerce(p, line, TY_F64, old), number_value(p, 1));
        }
    } else if (old.type == TY_VOID) {
        value = expression_for(p, 1, rhs_expected);
    } else {
        TsToken op_tok = p->lex.token;
        advance(&p->lex);
        bool postfix = op_tok.kind == TS_INC || op_tok.kind == TS_DEC;
        if (old.type == TS_TYPE_INT) {
            if (postfix) {
                *result = old;
                uint16_t one = constant(p, FLAG_NONNEG, 1);
                return ts_value(TS_TYPE_INT, op(p, op_tok.kind == TS_INC ? OP_ADD : OP_SUB,
                                                0, old.wire, one));
            }
            char c = op_tok.text.ptr[0];
            if ((c == '+' || c == '-') && op_tok.text.len == 2) {
                TsValue rhs = expression_for(p, 1, TY_F64);
                int64_t ci;
                if (rhs.type == TS_TYPE_INT) {
                    value = ts_value(TS_TYPE_INT, op(p, c == '+' ? OP_ADD : OP_SUB, 0, old.wire, rhs.wire));
                    *result = discard ? ts_value(TY_VOID, WIRE_NONE) : value;
                    return value;
                }
                if (exact_int_const(rhs, &ci)) {
                    value = ts_value(TS_TYPE_INT, op(p, c == '+' ? OP_ADD : OP_SUB, 0, old.wire, constant(p, 0, ci)));
                    *result = discard ? ts_value(TY_VOID, WIRE_NONE) : value;
                    return value;
                }
                op_tok.kind = c;
                value = arithmetic(p, op_tok, old, rhs);
                *result = discard ? ts_value(TY_VOID, WIRE_NONE) : value;
                return value;
            }
        }
        TsToken op = op_tok;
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
        value = number_target && op.kind == '+' && rhs.type == TS_TYPE_ANY ? number_with_boxed(p, op, old, rhs) :
                precedence(op.kind) >= PREC_ADD ? arithmetic(p, op, old, rhs) :
                                                bitwise_op(p, op, old, rhs);
        if (postfix) return value;
    }
    value = materialize(p, value);
    *result = discard ? ts_value(TY_VOID, WIRE_NONE) : retain_value(p, value);
    return value;
}

static void invalidate_dense_caches(TsParser *p) {
    uint16_t zero = WIRE_NONE;
    for (unsigned k = 0; k < p->local_count; k++) {
        if (!p->locals[k].dense_base_slot) continue;
        if (zero == WIRE_NONE) zero = constant(p, 0, 0);
        write_slot(p, ts_value(TY_I64, zero), p->locals[k].dense_base_slot);
    }
}

/* In-place boolean element writes store directly into packed dense_data. */
static void typed_bool_set(TsParser *p, TsValue object, TsValue index, TsValue value) {
    uint32_t slow = label(p), done = label(p);
    const TsLocal *cached = object.dense_local &&
        p->locals[object.dense_local - 1].dense_kind_cached == CF_TS_DENSE_BOOL
        ? &p->locals[object.dense_local - 1] : NULL;
    uint16_t i;
    if (index.type == TS_TYPE_INT) {
        i = index.wire;
    } else {
        i = op(p, OP_FTOU, 0, index.wire, WIRE_NONE);
        uint16_t back = op(p, OP_UTOF, FLAG_FLOAT, i, WIRE_NONE);
        uint16_t integral = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, index.wire, 0);
        branch(p, OP_BRZ, integral, slow);
    }
    uint16_t dense, length;
    if (cached && cached->dense_base_slot) {
        dense = read_slot(p, TY_I64, cached->dense_base_slot);
        branch(p, OP_BRZ, dense, slow);
        length = read_slot(p, TY_I64, cached->dense_len_slot);
    } else {
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, object.wire, WIRE_NONE,
                            (int32_t)offsetof(CfTsAny, tag));
        uint16_t tag_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY);
        branch(p, OP_BRZ, tag_ok, slow);
        uint16_t collection = emit(p, OP_MEM_LD, 0, MEM_I64, object.wire, WIRE_NONE,
                                   (int32_t)offsetof(CfTsAny, as));
        length = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                      (int32_t)offsetof(CfTsCollection, length));
        uint16_t frozen = emit(p, OP_MEM_LD, 0, MEM_U8, object.wire, WIRE_NONE,
                               (int32_t)offsetof(TsAggregate, collection.frozen));
        uint16_t unfrozen = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, frozen, WIRE_NONE, 0);
        branch(p, OP_BRZ, unfrozen, slow);
        uint16_t dense_kind = emit(p, OP_MEM_LD, 0, MEM_U8, collection, WIRE_NONE,
                                   (int32_t)offsetof(CfTsCollection, dense_kind));
        uint16_t is_dense = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dense_kind, WIRE_NONE, CF_TS_DENSE_BOOL);
        branch(p, OP_BRZ, is_dense, slow);
        dense = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                     (int32_t)offsetof(CfTsCollection, dense_data));
    }
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    uint16_t store = emit(p, OP_MEM_ST, 0, MEM_U8, dense, i, 0);
    g_cf.nodes[store].in2 = value.wire;
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {object, coerce(p, 0, TY_F64, index), value};
    runtime_call(p, CF_STR_LIT("__cf_ts_set_bool_index"), TY_VOID, args, 3);
    invalidate_dense_caches(p);
    branch(p, OP_LABEL, WIRE_NONE, done);
}

/* In-place numeric element writes reuse the dense number[] fast path. */
static void typed_number_set(TsParser *p, TsValue object, TsValue index, TsValue value) {
    uint32_t slow = label(p), done = label(p);
    const TsLocal *cached = object.dense_local &&
        p->locals[object.dense_local - 1].dense_kind_cached == CF_TS_DENSE_NUMBER
        ? &p->locals[object.dense_local - 1] : NULL;
    uint16_t i;
    if (index.type == TS_TYPE_INT) {
        i = index.wire;
    } else {
        i = op(p, OP_FTOU, 0, index.wire, WIRE_NONE);
        uint16_t back = op(p, OP_UTOF, FLAG_FLOAT, i, WIRE_NONE);
        uint16_t integral = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, index.wire, 0);
        branch(p, OP_BRZ, integral, slow);
    }
    uint16_t dense, length;
    if (cached && cached->dense_base_slot) {
        dense = read_slot(p, TY_I64, cached->dense_base_slot);
        branch(p, OP_BRZ, dense, slow);
        length = read_slot(p, TY_I64, cached->dense_len_slot);
    } else {
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, object.wire, WIRE_NONE,
                            (int32_t)offsetof(CfTsAny, tag));
        uint16_t tag_ok = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY);
        branch(p, OP_BRZ, tag_ok, slow);
        uint16_t collection = emit(p, OP_MEM_LD, 0, MEM_I64, object.wire, WIRE_NONE,
                                   (int32_t)offsetof(CfTsAny, as));
        length = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                      (int32_t)offsetof(CfTsCollection, length));
        uint16_t frozen = emit(p, OP_MEM_LD, 0, MEM_U8, object.wire, WIRE_NONE,
                               (int32_t)offsetof(TsAggregate, collection.frozen));
        uint16_t unfrozen = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, frozen, WIRE_NONE, 0);
        branch(p, OP_BRZ, unfrozen, slow);
        uint16_t dense_kind = emit(p, OP_MEM_LD, 0, MEM_U8, collection, WIRE_NONE,
                                   (int32_t)offsetof(CfTsCollection, dense_kind));
        uint16_t is_dense = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dense_kind, WIRE_NONE, CF_TS_DENSE_NUMBER);
        branch(p, OP_BRZ, is_dense, slow);
        dense = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                     (int32_t)offsetof(CfTsCollection, dense_data));
    }
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), dense, i, 0);
    g_cf.nodes[g_cf.node_count - 1].in2 = value.wire;
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {object, coerce(p, 0, TY_F64, index), value};
    runtime_call(p, CF_STR_LIT("__cf_ts_set_number"), TY_VOID, args, 3);
    invalidate_dense_caches(p);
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
    } else if (key.type != TS_TYPE_STRING && key.type != TY_F64 && key.type != TS_TYPE_INT) {
        key = materialize(p, concatenate(p, ascii_literal(p, CF_STR_LIT("")), key, name.line));
    }
    bool numeric = key.type == TY_F64 || key.type == TS_TYPE_INT;
    TsValue result, old = ts_value(TY_VOID, WIRE_NONE);
    if (prefix || !take(p, '=')) {
        if (getter >= 0) {
            old = call_accessor(p, getter, retain_value(p, object), old, name.line);
        } else if (numeric && object.elem_type == TY_F64) {
            old = typed_number_get(p, object, key);
        } else if (numeric && object.elem_type == TY_BOOL) {
            old = typed_bool_get(p, object, key);
        } else {
            TsValue args[] = {object, numeric ? coerce(p, name.line, TY_F64, key) : key};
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
    TsValue value = updated_value(p, old, &result, prefix, value_expected, false, false);
    if (!prefix && !logical && old.type == TY_VOID)
        borrowed_object = cancel_local_retain(p, &object, false);
    if (logical) write_slot(p, coerce(p, name.line, TS_TYPE_ANY, result), index);
    if (setter >= 0) release_value(p, call_accessor(p, setter, retain_value(p, object), value, name.line));
    else if (numeric && object.elem_type == TY_F64 && (value.type == TY_F64 || value.type == TS_TYPE_INT)) {
        typed_number_set(p, object, key, coerce(p, name.line, TY_F64, value));
    } else if (numeric && object.elem_type == TY_BOOL && value.type == TY_BOOL) {
        typed_bool_set(p, object, key, value);
    } else if (numeric) {
        TsValue args[] = {object, coerce(p, name.line, TY_F64, key), coerce(p, name.line, TS_TYPE_ANY, value)};
        runtime_call(p, CF_STR_LIT("__cf_ts_set_index"), TY_VOID, args, 3);
        release_value(p, args[2]);
        invalidate_dense_caches(p);
    } else {
        set_property(p, object, key, value, name.line);
        invalidate_dense_caches(p);
    }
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
    uint32_t inferred = global ? global->id + 1 : local->global;
    uint8_t type = global ? global_types[global->id] : local->type;
    if (inferred && type != TS_TYPE_ANY && type != TS_TYPE_INT) {
        value = materialize(p, value);
        if (value.type == TS_TYPE_INT) value = coerce(p, name.line, TY_F64, value);
        if (value.type != type) restart_with(&global_dynamic[inferred - 1]);
    }
    if (global && unboxed_global(global->id)) {
        /* Assigning before the initializer ran is an error, too. */
        if (!global_ready[global->id] || p->core != &g_cf.cores[g_cf.main_core_id])
            unboxed_global_value(p, global->id);
        store_part_word(p, global_address(p, global->id), 0, value.wire, type == TY_F64);
        return;
    }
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
    if (local->type == TY_F64 && p->joined.read && value.wire == p->joined.read &&
        p->joined.read == g_cf.node_count - 1) {
        /* Compute the number in the variable itself. Both operands were read
         * before `first`, or again on the other path. */
        for (uint32_t k = p->joined.first; k < g_cf.node_count; k++) {
            Node *n = &g_cf.nodes[k];
            if ((n->op == OP_FFLOP_WR || n->op == OP_FFLOP_RD) && n->imm == p->joined.slot) n->imm = local->slot;
        }
        p->joined.read = 0;
        return;
    }
    write_slot(p, value, local->slot);
}

static TsValue update_local_mode(TsParser *p, TsToken name, int prefix, bool discard) {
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
    TsValue value = updated_value(p, old, &result, prefix, TY_VOID, discard,
                                  old.type == TY_F64 && !js_class_file(files[p->file].path));
    assign_local(p, name, value);
    return result;
}

static TsValue update_local(TsParser *p, TsToken name, int prefix) {
    return update_local_mode(p, name, prefix, false);
}
