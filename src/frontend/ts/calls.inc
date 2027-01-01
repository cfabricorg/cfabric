/* Member access, function calls and argument defaults. */
static TsValue call_arguments(TsParser *p, TsToken name, uint8_t kind, int id, const TsValue *receiver);

static TsValue throwing_builtin(TsParser *p, CfStr helper, uint8_t type, TsValue *args, uint8_t count) {
    begin_throwing_call(p);
    TsValue result = call_builtin(p, helper, type, args, count);
    end_throwing_call(p);
    return result;
}

#include "globals.inc"
#include "array_callbacks.inc"
#include "collections.inc"
#include "regexp.inc"

static TsValue call_property(TsParser *p, TsValue receiver, TsToken method) {
    TsValue fn = get_property(p, receiver, ascii_literal(p, method.text), method.line);
    TsValue invoke[] = {fn, receiver, argument_array(p)};
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, invoke, 3);
}

static TsValue numeric_method_argument(TsParser *p, int line) {
    TsValue arg = p->lex.token.kind == ')' ? number_value(p, 0) : expression(p, 1);
    if (arg.type != TY_F64) {
        arg = coerce(p, line, TS_TYPE_ANY, arg);
        arg = call_builtin(p, CF_STR_LIT("__cf_ts_number"), TY_F64, &arg, 1);
    }
    take(p, ',');
    expect(p, ')', "')' after numeric argument");
    return arg;
}

static TsValue call_method(TsParser *p, TsValue receiver, TsToken method) {
    if (receiver.class_id) {
        int id = class_method(receiver.class_id, method.text);
        TsValue event;
        if (id < 0 && (has_field(receiver.class_id, method.text) || js_class_file(files[p->file].path))) return call_property(p, receiver, method);
        if (id < 0 && is_dirent_class(receiver.class_id) && file_type_method(p, receiver, method, &event)) return event;
        if (id < 0 && is_emitter_class(receiver.class_id) && event_method(p, receiver, method, &event)) return event;
        if (id < 0 && is_collection_class(receiver.class_id) &&
            collection_method(p, receiver, method, &event, true)) return event;
        if (id < 0) ts_die(method.line, "unknown instance method '%.*s'", CF_STR_FMT(method.text));
        if (cf_str_eq(method.text, CF_STR_LIT("constructor")))
            ts_die(method.line, "use new to invoke a constructor");
        if (p->lex.token.kind == TS_SPREAD) return call_property(p, receiver, method);
        return call_arguments(p, method, OP_CORE_CALL, id, &receiver);
    }
    TsValue args[3];
    CfStr helper;
    uint8_t count = 1, result = TS_TYPE_STRING;
    TsValue event;
    if (cf_str_eq(method.text, CF_STR_LIT("then")) || cf_str_eq(method.text, CF_STR_LIT("catch")) ||
        cf_str_eq(method.text, CF_STR_LIT("finally"))) {
        TsValue chain[] = {coerce(p, method.line, TS_TYPE_ANY, receiver), ascii_literal(p, method.text), argument_array(p)};
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_promise_chain"), TS_TYPE_ANY, chain, 3);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("bind"))) {
        TsValue fn[] = {coerce(p, method.line, TS_TYPE_ANY, receiver), argument_array(p)};
        return call_builtin(p, CF_STR_LIT("__cf_ts_bind"), TS_TYPE_ANY, fn, 2);
    }
    bool apply = cf_str_eq(method.text, CF_STR_LIT("apply"));
    if (receiver.type == TS_TYPE_ANY && (apply || cf_str_eq(method.text, CF_STR_LIT("call")))) {
        args[0] = receiver;
        args[1] = p->lex.token.kind == ')' ? empty_value(p, false) : coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        if (p->lex.token.kind != ')') expect(p, ',', "',' after this argument");
        if (apply && p->lex.token.kind != ')') {
            args[2] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
            take(p, ',');
            expect(p, ')', "')' after apply arguments");
            return throwing_builtin(p, CF_STR_LIT("__cf_ts_apply_arguments"), TS_TYPE_ANY, args, 3);
        }
        args[2] = argument_array(p);
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, args, 3);
    }
    if (receiver.type == TS_TYPE_STRING && cf_str_eq(method.text, CF_STR_LIT("repeat"))) {
        args[0] = receiver;
        args[1] = numeric_method_argument(p, method.line);
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_string_repeat"), TS_TYPE_STRING, args, 2);
    }
    if (text_method(p, receiver, method, &event)) return event;
    if (dirent_class && file_type_method(p, receiver, method, &event)) return event;
    if (collection_method(p, receiver, method, &event, false)) return event;
    if (array_callback(p, receiver, method, &event)) return event;
    if ((emitter_class || uses_process) && event_method(p, receiver, method, &event)) return event;
    if (cf_str_eq(method.text, CF_STR_LIT("on"))) return child_listener(p, receiver, method.line);
    if (cf_str_eq(method.text, CF_STR_LIT("end")) && p->lex.token.kind == ')') {
        expect(p, ')', "')' after child stdin.end");
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        return call_builtin(p, CF_STR_LIT("__cf_ts_child_end"), TY_VOID, args, 1);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("toString"))) {
        if (p->lex.token.kind == TS_STRING) return buffer_to_string(p, receiver, method.line);
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        if (take(p, ')')) return throwing_builtin(p, CF_STR_LIT("__cf_ts_value_text"), TS_TYPE_STRING, args, 1);
        args[1] = coerce(p, method.line, TY_F64, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after radix");
        CfStr text = receiver.type == TS_TYPE_ANY ? CF_STR_LIT("__cf_ts_value_text_arg") :
                                                    CF_STR_LIT("__cf_ts_bigint_text");
        return throwing_builtin(p, text, TS_TYPE_STRING, args, 2);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("flat"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = p->lex.token.kind == ')' ? number_value(p, 1)
            : coerce(p, method.line, TY_F64, expression(p, 1));
        helper = CF_STR_LIT("__cf_ts_flat");
        result = TS_TYPE_ANY;
    } else if ((receiver.type == TS_TYPE_STRING || receiver.type == TS_TYPE_CONCAT) &&
               cf_str_eq(method.text, CF_STR_LIT("indexOf"))) {
        TsValue needle = expression(p, 1);
        bool typed = needle.type == TS_TYPE_STRING || needle.type == TS_TYPE_CONCAT;
        args[0] = coerce(p, method.line, typed ? TS_TYPE_STRING : TS_TYPE_ANY, receiver);
        args[count++] = coerce(p, method.line, typed ? TS_TYPE_STRING : TS_TYPE_ANY, needle);
        args[count++] = take(p, ',') && p->lex.token.kind != ')'
            ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, 0);
        helper = typed ? CF_STR_LIT("__cf_ts_string_index_of") : CF_STR_LIT("__cf_ts_index_of");
        result = TY_F64;
    } else if (receiver.type == TS_TYPE_ANY && cf_str_eq(method.text, CF_STR_LIT("includes"))) {
        args[0] = receiver;
        args[count++] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        args[count++] = take(p, ',') && p->lex.token.kind != ')'
            ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, 0);
        helper = CF_STR_LIT("__cf_ts_includes");
        result = TY_BOOL;
    } else if (cf_str_eq(method.text, CF_STR_LIT("indexOf"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        args[count++] = take(p, ',') && p->lex.token.kind != ')'
            ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, 0);
        helper = CF_STR_LIT("__cf_ts_index_of");
        result = TY_F64;
    } else if (cf_str_eq(method.text, CF_STR_LIT("compare"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        helper = CF_STR_LIT("__cf_ts_buffer_compare");
        result = TY_F64;
    } else if (cf_str_eq(method.text, CF_STR_LIT("slice")) ||
               cf_str_eq(method.text, CF_STR_LIT("subarray"))) {
        bool subarray = cf_str_eq(method.text, CF_STR_LIT("subarray"));
        if (subarray || receiver.type == TS_TYPE_ANY) result = TS_TYPE_ANY;
        args[0] = coerce(p, method.line, result, receiver);
        args[count++] = p->lex.token.kind == ')' ? number_value(p, 0)
            : coerce(p, method.line, TY_F64, expression(p, 1));
        args[count++] = take(p, ',') && p->lex.token.kind != ')'
            ? coerce(p, method.line, TY_F64, expression(p, 1)) : number_value(p, DBL_MAX);
        helper = subarray ? CF_STR_LIT("__cf_ts_buffer_subarray") :
                 result == TS_TYPE_ANY ? CF_STR_LIT("__cf_ts_any_slice") : CF_STR_LIT("__cf_ts_string_slice");
    } else if (cf_str_eq(method.text, CF_STR_LIT("at")) && p->lex.token.kind != TS_SPREAD) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[1] = numeric_method_argument(p, method.line);
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_at"), TS_TYPE_ANY, args, 2);
    } else if (receiver.type == TS_TYPE_ANY && cf_str_eq(method.text, CF_STR_LIT("reverse")) && take(p, ')')) {
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_reverse"), TS_TYPE_ANY, &receiver, 1);
    } else if (receiver.type == TS_TYPE_ANY && p->lex.token.kind == ')' &&
               (cf_str_eq(method.text, CF_STR_LIT("pop")) || cf_str_eq(method.text, CF_STR_LIT("shift")))) {
        args[0] = receiver;
        args[1] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, cf_str_eq(method.text, CF_STR_LIT("shift"))));
        take(p, ')');
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_array_take"), TS_TYPE_ANY, args, 2);
    } else if (receiver.type == TS_TYPE_ANY && (cf_str_eq(method.text, CF_STR_LIT("unshift")) ||
                                                cf_str_eq(method.text, CF_STR_LIT("splice")))) {
        args[0] = receiver;
        args[1] = argument_array(p);
        CfStr insert = cf_str_eq(method.text, CF_STR_LIT("splice")) ? CF_STR_LIT("__cf_ts_splice") :
                                                                      CF_STR_LIT("__cf_ts_unshift_items");
        return throwing_builtin(p, insert, TS_TYPE_ANY, args, 2);
    } else if (cf_str_eq(method.text, CF_STR_LIT("push"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        if (p->lex.token.kind == ')' || p->lex.token.kind == TS_SPREAD) {
            args[1] = argument_array(p);
            return call_builtin(p, CF_STR_LIT("__cf_ts_push_items"), TY_F64, args, 2);
        }
        TsValue first = expression(p, 1);
        if (take(p, ')')) {
            /* The common push(value) avoids building a temporary argument array. */
            if (first.type == TY_BOOL) {
                TsValue push[] = {args[0], first};
                return call_builtin_borrow0(p, CF_STR_LIT("__cf_ts_array_push_bool"), TY_F64, push, 2);
            }
            TsValue push[] = {args[0], coerce(p, method.line, TS_TYPE_ANY, first)};
            return call_builtin_borrow0(p, CF_STR_LIT("__cf_ts_array_push"), TY_F64, push, 2);
        }
        TsValue items = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
        append_array_item(p, items, first, method.line);
        while (take(p, ',') && p->lex.token.kind != ')') {
            if (take(p, TS_SPREAD)) copy_items(p, items, true, method.line);
            else append_array_item(p, items, expression(p, 1), method.line);
        }
        expect(p, ')', "')' after push arguments");
        args[1] = items;
        return call_builtin(p, CF_STR_LIT("__cf_ts_push_items"), TY_F64, args, 2);
    } else if (cf_str_eq(method.text, CF_STR_LIT("join"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        args[count++] = p->lex.token.kind == ')' ? ascii_literal(p, CF_STR_LIT(","))
            : coerce(p, method.line, TS_TYPE_STRING, expression(p, 1));
        helper = CF_STR_LIT("__cf_ts_array_join");
    } else if (cf_str_eq(method.text, CF_STR_LIT("filter"))) {
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        if (variable(p, CF_STR_LIT("Boolean")) || find_binding(p->file, CF_STR_LIT("Boolean")) ||
            !take_word(p, CF_STR_LIT("Boolean")))
            ts_die(method.line, "only filter(Boolean) is supported");
        helper = CF_STR_LIT("__cf_ts_array_filter_boolean");
        result = TS_TYPE_ANY;
    } else if (cf_str_eq(method.text, CF_STR_LIT("toLowerCase")) ||
               cf_str_eq(method.text, CF_STR_LIT("toUpperCase"))) {
        args[0] = coerce(p, method.line, TS_TYPE_STRING, receiver);
        args[count++] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL,
            cf_str_eq(method.text, CF_STR_LIT("toUpperCase"))));
        helper = CF_STR_LIT("__cf_ts_ascii_case");
    } else if (receiver.type == TS_TYPE_ANY && !cf_str_eq(method.text, CF_STR_LIT("trim"))) {
        return call_property(p, receiver, method);
    } else {
        args[0] = coerce(p, method.line, TS_TYPE_STRING, receiver);
        if (cf_str_eq(method.text, CF_STR_LIT("includes"))) {
            args[count++] = coerce(p, method.line, TS_TYPE_STRING, expression(p, 1));
            helper = CF_STR_LIT("__cf_ts_string_includes");
            result = TY_BOOL;
        } else if (cf_str_eq(method.text, CF_STR_LIT("trim"))) {
            helper = CF_STR_LIT("__cf_ts_string_trim");
        } else {
            ts_die(method.line, "unsupported method '%.*s'", CF_STR_FMT(method.text));
        }
    }
    if (count > 1 || result == TS_TYPE_ANY) take(p, ',');
    expect(p, ')', "')' after method arguments");
    return call_builtin_borrow0(p, helper, result, args, count);
}

/* Accessors take the same hidden receiver as methods. Consume the receiver
 * and, for a setter, the assigned value before propagating a thrown error. */
static TsValue call_accessor(TsParser *p, int id, TsValue receiver, TsValue value, int line) {
    id = method_for_receiver(p, id, receiver.class_id);
    TsSignature sig = call_signature(OP_CORE_CALL, id);
    TsValue args[] = {receiver, value};
    if (sig.count == 2)
        args[1] = coerce(p, line, g_cf.param_types[sig.param_offset + 1].base, value);
    begin_throwing_call(p);
    TsValue result = emit_call(p, OP_CORE_CALL, id, sig, args);
    for (unsigned i = 0; i < sig.count; i++) release_value(p, args[i]);
    end_throwing_call(p);
    return result;
}

/* Dense boolean element reads mirror the numeric fast path. */
static TsValue typed_bool_get(TsParser *p, TsValue object, TsValue index) {
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_BOOL);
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
        if (!cached->dense_readonly) branch(p, OP_BRZ, dense, slow);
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
        uint16_t dense_kind = emit(p, OP_MEM_LD, 0, MEM_U8, collection, WIRE_NONE,
                                   (int32_t)offsetof(CfTsCollection, dense_kind));
        uint16_t is_dense = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dense_kind, WIRE_NONE, CF_TS_DENSE_BOOL);
        branch(p, OP_BRZ, is_dense, slow);
        dense = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                     (int32_t)offsetof(CfTsCollection, dense_data));
    }
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    uint16_t boolean = emit(p, OP_MEM_LD, FLAG_BOOL, MEM_U8, dense, i, 0);
    write_slot(p, ts_value(TY_BOOL, boolean), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {object, coerce(p, 0, TY_F64, index)};
    TsValue fallback = runtime_call(p, CF_STR_LIT("__cf_ts_get_bool"), TY_BOOL, args, 2);
    write_slot(p, fallback, out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_BOOL, read_slot(p, TY_BOOL, out));
}

/* Dense numeric element reads have a short branch-free path for the
 * common number[] case. Misses (non-arrays, fractional or exotic indices,
 * non-number slots) fall back to the typed runtime helper for exact errors
 * and prototype semantics. */
static TsValue typed_number_get(TsParser *p, TsValue object, TsValue index) {
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_F64);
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
        if (!cached->dense_readonly) branch(p, OP_BRZ, dense, slow);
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
        uint16_t dense_kind = emit(p, OP_MEM_LD, 0, MEM_U8, collection, WIRE_NONE,
                                   (int32_t)offsetof(CfTsCollection, dense_kind));
        uint16_t is_dense = emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dense_kind, WIRE_NONE, CF_TS_DENSE_NUMBER);
        branch(p, OP_BRZ, is_dense, slow);
        dense = emit(p, OP_MEM_LD, 0, MEM_I64, collection, WIRE_NONE,
                     (int32_t)offsetof(CfTsCollection, dense_data));
    }
    uint16_t in_bounds = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0);
    branch(p, OP_BRZ, in_bounds, slow);
    uint16_t number = emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), dense, i, 0);
    write_slot(p, ts_value(TY_F64, number), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {object, coerce(p, 0, TY_F64, index)};
    TsValue fallback = runtime_call(p, CF_STR_LIT("__cf_ts_get_number"), TY_F64, args, 2);
    write_slot(p, fallback, out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_F64, read_slot(p, TY_F64, out));
}

/* Inline fast path for dense array `.length`: avoids retain/release and the
 * __cf_ts_get_length_number runtime call on every loop iteration. */
static TsValue typed_array_length(TsParser *p, TsValue object, TsToken name) {
    const TsLocal *cached = object.dense_local &&
        p->locals[object.dense_local - 1].dense_base_slot
        ? &p->locals[object.dense_local - 1] : NULL;
    if (cached && cached->dense_readonly)
        return ts_value(TS_TYPE_INT, read_slot(p, TY_I64, cached->dense_len_slot));
    uint32_t slow = label(p), done = label(p);
    uint16_t out = slot(p, TY_F64);
    uint16_t length;
    if (cached) {
        uint16_t dense = read_slot(p, TY_I64, cached->dense_base_slot);
        branch(p, OP_BRZ, dense, slow);
        length = read_slot(p, TY_I64, cached->dense_len_slot);
    } else {
        check_array(p, object.wire, slow);
        length = header_field(p, object.wire, MEM_I64, offsetof(CfTsCollection, length));
    }
    uint16_t length_f = op(p, OP_UTOF, FLAG_FLOAT, length, WIRE_NONE);
    write_slot(p, ts_value(TY_F64, length_f), out);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    TsValue args[] = {object, ascii_literal(p, name.text)};
    TsValue fallback = runtime_call(p, CF_STR_LIT("__cf_ts_get_length_number"), TY_F64, args, 2);
    write_slot(p, fallback, out);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TY_F64, read_slot(p, TY_F64, out));
}

static bool last_member(TsParser *p, int prefix) {
    int k = p->lex.token.kind;
    return prefix && k != '.' && k != '[' && k != TS_OPTIONAL && k != '(';
}

static TsValue member_access(TsParser *p, TsValue value, bool assign, int prefix, uint8_t expected) {
    uint16_t result = WIRE_NONE;
    uint32_t end = 0;
    for (;;) {
        if (take(p, '!')) continue; /* non-null assertion */
        TsToken access = p->lex.token;
        bool optional = take(p, TS_OPTIONAL);
        if (optional) {
            /* A nullish receiver skips the entire remaining chain, including
             * computed keys and method arguments. Parentheses start a new one. */
            if (result == WIRE_NONE) {
                result = slot(p, TS_TYPE_ANY);
                end = label(p);
            }
            value = coerce(p, access.line, TS_TYPE_ANY, value);
            TsValue missing = runtime_call(p, CF_STR_LIT("__cf_ts_nullish"), TY_BOOL, &value, 1);
            uint32_t present = label(p);
            branch(p, OP_BRZ, missing.wire, present);
            release_value(p, value);
            write_slot(p, empty_value(p, false), result);
            branch(p, OP_JMP, WIRE_NONE, end);
            branch(p, OP_LABEL, WIRE_NONE, present);
        }
        if (take(p, '(')) {
            TsValue invoke[] = {coerce(p, access.line, TS_TYPE_ANY, value), empty_value(p, false), argument_array(p)};
            value = throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, invoke, 3);
            continue;
        }
        TsValue key;
        if (take(p, '[')) {
            key = sequence_expression(p);
            int line = p->lex.token.line;
            expect(p, ']', "']' after property index");
            if (take(p, '(')) {
                TsValue self = coerce(p, line, TS_TYPE_ANY, value);
                TsValue fn = get_property(p, self, key, line);
                TsValue invoke[] = {fn, self, argument_array(p)};
                value = throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, invoke, 3);
                continue;
            }
            if (result == WIRE_NONE && (is_update(p->lex.token, line, assign) ||
                (prefix != TS_DELETE && last_member(p, prefix))))
                return update_property(p, value, (TsToken){.line = line}, key, prefix);
        } else if (optional || take(p, '.')) {
            TsToken name = p->lex.token;
            if (name.kind != TS_NAME && !name_start(*name.text.ptr))
                ts_die(name.line, "expected a property name after '.'");
            advance(&p->lex);
            call_type_arguments(p);
            if (take(p, '(')) {
                value = call_method(p, value, name);
                continue;
            }
            if (result == WIRE_NONE && (is_update(p->lex.token, name.line, assign) ||
                (prefix != TS_DELETE && last_member(p, prefix))))
                return update_property(p, value, name, ascii_literal(p, name.text), prefix);
            int getter = class_member(value.class_id, name.text, TS_GETTER);
            if (getter >= 0) {
                value = call_accessor(p, getter, value, ts_value(TY_VOID, WIRE_NONE), name.line);
                continue;
            }
            if (!prefix && value.type == TS_TYPE_ANY &&
                cf_str_eq(name.text, CF_STR_LIT("length")) &&
                (expected == TY_F64 || expected == TS_TYPE_NUM_RHS)) {
                bool borrowed = cancel_local_retain(p, &value, false) || borrow_global_read(p, &value);
                TsElement element = take_element(p, &value);
                TsValue obj = value;
                value = typed_array_length(p, obj, name);
                if (element.taken) release_element(p, element);
                else if (!borrowed) release_value(p, obj);
                continue;
            }
            if (!prefix && (value.type == TS_TYPE_STRING || value.type == TS_TYPE_CONCAT) &&
                cf_str_eq(name.text, CF_STR_LIT("length"))) {
                bool slice_length = false;
                if (value.type == TS_TYPE_STRING && value.wire >= p->core->start_node + 3 &&
                    g_cf.nodes[value.wire].op == OP_EXTERN_CALL &&
                    g_cf.nodes[value.wire].aux == 3 &&
                    g_cf.nodes[value.wire - 1].op == OP_ARG &&
                    g_cf.nodes[value.wire - 2].op == OP_ARG &&
                    g_cf.nodes[value.wire - 3].op == OP_ARG &&
                    cf_str_eq(cf_str_cstr(g_cf.externs[g_cf.nodes[value.wire].imm].name),
                              CF_STR_LIT("__cf_ts_string_slice"))) {
                    TsValue args[3] = {
                        ts_value(TS_TYPE_STRING, g_cf.nodes[value.wire - 3].in0),
                        ts_value(TY_F64, g_cf.nodes[value.wire - 2].in0),
                        ts_value(TY_F64, g_cf.nodes[value.wire - 1].in0)};
                    for (int k = 0; k < 4; k++) {
                        Node *dead = &g_cf.nodes[value.wire - k];
                        dead->op = OP_NOP;
                        dead->flags = FLAG_DEAD;
                    }
                    value = runtime_call(p, CF_STR_LIT("__cf_ts_string_slice_length"), TY_F64, args, 3);
                    slice_length = true;
                }
                if (!slice_length) {
                    uint16_t length = string_length(p, value);
                    value = ts_value(TY_F64, op(p, OP_UTOF, FLAG_FLOAT, length, WIRE_NONE));
                }
                /* Preserve dynamic property semantics unless this read
                 * directly supplies a typed number. */
                int next = p->lex.token.kind;
                bool numeric = expected == TY_F64 || expected == TS_TYPE_NUM_RHS;
                bool operator_next = next == '?' || next == '+' || next == '-' ||
                               next == '*' || next == '/' || next == '%' || next == TS_POWER ||
                               next == '&' || next == '|' || next == '^' ||
                               next == '<' || next == '>' || next == TS_LE || next == TS_GE ||
                               next == TS_EQ || next == TS_NE || next == TS_LOOSE_EQ || next == TS_LOOSE_NE ||
                               next == TS_SHL || next == TS_SHR || next == TS_USHR ||
                               next == TS_AND || next == TS_OR || next == TS_NULLISH;
                bool operand = operator_next || next == ';' || next == '}' || next == ':' || next == ',' ||
                               next == ')' || next == ']';
                if (!(numeric || operator_next) || !operand)
                    value = coerce(p, name.line, TS_TYPE_ANY, value);
                continue;
            }
            key = ascii_literal(p, name.text);
        } else break;
        TsValue object = coerce(p, access.line, TS_TYPE_ANY, value);
        if (prefix == TS_DELETE && last_member(p, prefix)) {
            TsValue args[] = {object, coerce(p, access.line, TS_TYPE_ANY, key)};
            value = throwing_builtin(p, CF_STR_LIT("__cf_ts_delete"), TY_BOOL, args, 2);
            prefix = 0;
            break;
        }
        /* A local string stays alive during the lookup. Dropping its temporary
         * retain also lets rows[i][key] borrow the row across the key read. */
        bool local_key = key.type == TS_TYPE_STRING && inline_counts(p) &&
                         g_cf.global_count <= MAX_GLOBALS / 2 && cancel_local_retain(p, &key, false);
        bool borrowed = borrow_local_read(p, &object);
        if (!borrowed) borrowed = cancel_local_retain(p, &object, false);
        /* Converting any other key can call its toString(). */
        TsElement element = {0};
        if (!borrowed && (key.type == TS_TYPE_STRING || key.type == TY_F64 || key.type == TS_TYPE_INT)) {
            borrowed = borrow_global_read(p, &object);
            if (!borrowed) element = take_element(p, &object);
        }
        bool numeric_index = key.type == TY_F64 || key.type == TS_TYPE_INT;
        /* A typed array element read is already unboxed; keep it in a scalar
         * register through comparisons and arithmetic. */
        if (result == WIRE_NONE && numeric_index && object.elem_type == TY_F64) {
            value = typed_number_get(p, object, key);
        } else if (result == WIRE_NONE && numeric_index && object.elem_type == TY_BOOL) {
            value = typed_bool_get(p, object, key);
        } else if (expected == TY_F64 && numeric_index && result == WIRE_NONE &&
                   (p->lex.token.kind == ';' || p->lex.token.kind == '}')) {
            value = typed_number_get(p, object, key);
        } else if (local_key) {
            TsValue args[] = {object, key, new_property_site(p, sizeof(CfTsKeySite))};
            value = runtime_call(p, CF_STR_LIT("__cf_ts_get_key_at"), TS_TYPE_ANY, args, 3);
        } else value = get_property(p, object, key, access.line);
        if (element.taken) {
            uint32_t first = g_cf.node_count;
            release_element(p, element);
            p->held.element = element;
            p->held.wire = value.type == TS_TYPE_ANY ? value.wire : 0;
            p->held.first = first;
            p->held.end = g_cf.node_count;
        } else {
            p->held.wire = 0;
            if (!borrowed) release_value(p, object);
        }
    }
    if (prefix) ts_die(p->lex.token.line, "invalid update target");
    if (result != WIRE_NONE) {
        write_slot(p, coerce(p, p->lex.token.line, TS_TYPE_ANY, value), result);
        branch(p, OP_LABEL, WIRE_NONE, end);
        return ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, result));
    }
    return value;
}

static TsValue parse_json_call(TsParser *p) {
    TsToken method = name_token(p);
    bool is_parse = cf_str_eq(method.text, CF_STR_LIT("parse"));
    if (!is_parse && !cf_str_eq(method.text, CF_STR_LIT("stringify")))
        ts_die(method.line, "JSON supports parse() and stringify()");
    expect(p, '(', "'(' before JSON argument");
    bool guaranteed_defined = !is_parse &&
        (p->lex.token.kind == '{' || p->lex.token.kind == '[');
    TsValue raw = expression(p, 1);
    if (!is_parse && (raw.type == TS_TYPE_STRING || raw.type == TS_TYPE_CONCAT ||
                      raw.type == TY_F64 || raw.type == TS_TYPE_INT || raw.type == TY_BOOL))
        guaranteed_defined = true;
    uint8_t input = is_parse ? TS_TYPE_STRING : TS_TYPE_ANY;
    TsValue arg = coerce(p, method.line, input, raw);
    take(p, ',');
    expect(p, ')', "')' after the JSON argument");
    CfStr helper = is_parse ? CF_STR_LIT("__cf_ts_json_parse") :
                   guaranteed_defined ? CF_STR_LIT("__cf_ts_json_stringify_text") :
                   CF_STR_LIT("__cf_ts_json_stringify");
    uint8_t ret_type = (!is_parse && guaranteed_defined) ? TS_TYPE_STRING : TS_TYPE_ANY;
    TsValue result = runtime_call(p, helper, ret_type, &arg, 1);
    release_value(p, arg);
    return result;
}

/* Preserve the native signature. An omitted argument is supplied by the
 * caller. An explicitly passed boxed value defaults only for undefined. */
static TsValue default_value(TsParser *p, TsDefault fallback, const TsValue *earlier) {
    if (fallback.initializer) {
        uint32_t id = fallback.initializer - 1;
        begin_throwing_call(p);
        TsValue value = emit_call(p, OP_CORE_CALL, id, call_signature(OP_CORE_CALL, id), earlier);
        end_throwing_call(p);
        return value;
    }
    if (fallback.token.kind == TS_NAME) return retain_value(p, earlier[fallback.parameter]);
    return literal_value(p, fallback.token);
}

static TsValue apply_default(TsParser *p, TsValue arg, TsDefault fallback, const TsValue *earlier) {
    if (arg.type != TS_TYPE_ANY || (!fallback.initializer && fallback.token.kind == TS_UNDEFINED)) return arg;
    TsValue args[] = {arg, empty_value(p, false)};
    TsValue missing = runtime_call(p, CF_STR_LIT("__cf_ts_any_equal"), TY_BOOL, args, 2);
    release_value(p, args[1]);
    uint16_t index = slot(p, TS_TYPE_ANY);
    uint32_t end = label(p);
    write_slot(p, arg, index);
    branch(p, OP_BRZ, missing.wire, end);
    release_value(p, arg);
    write_slot(p, coerce(p, fallback.token.line, TS_TYPE_ANY, default_value(p, fallback, earlier)), index);
    branch(p, OP_LABEL, WIRE_NONE, end);
    return ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
}

static TsValue parse_math_call(TsParser *p) {
    TsToken method = name_token(p);
    if (cf_str_eq(method.text, CF_STR_LIT("random"))) {
        expect(p, '(', "'(' after Math.random");
        expect(p, ')', "')' after Math.random(");
        return runtime_call(p, CF_STR_LIT("__cf_ts_random"), TY_F64, NULL, 0);
    }
    bool absolute = cf_str_eq(method.text, CF_STR_LIT("abs"));
    bool ceil = cf_str_eq(method.text, CF_STR_LIT("ceil"));
    if (absolute || ceil || cf_str_eq(method.text, CF_STR_LIT("floor"))) {
        if (!ceil && (p->lex.token.kind != '(' || peek_kind(p) == TS_SPREAD))
            return intrinsic_value(p, method.text);
        expect(p, '(', "'(' after Math method");
        if (take(p, ')')) return number_value(p, NAN);
        TsValue arg = expression(p, 1);
        while (take(p, ',') && p->lex.token.kind != ')')
            release_value(p, materialize(p, expression(p, 1)));
        expect(p, ')', "')' after Math argument");
        if (arg.type != TY_F64) {
            arg = coerce(p, method.line, TS_TYPE_ANY, arg);
            arg = call_builtin(p, CF_STR_LIT("__cf_ts_number"), TY_F64, &arg, 1);
        }
        /* ceil(x) = -floor(-x), including both signs of zero. */
        uint16_t x = ceil ? op(p, OP_FNEG, FLAG_FLOAT, arg.wire, WIRE_NONE) : arg.wire;
        x = op(p, absolute ? OP_FABS : OP_FFLOOR, FLAG_FLOAT, x, WIRE_NONE);
        return ts_value(TY_F64, ceil ? op(p, OP_FNEG, FLAG_FLOAT, x, WIRE_NONE) : x);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("pow"))) {
        expect(p, '(', "'(' after Math.pow");
        TsValue args[2];
        args[0] = coerce(p, method.line, TY_F64, expression(p, 1));
        expect(p, ',', "',' before exponent");
        args[1] = coerce(p, method.line, TY_F64, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after Math.pow arguments");
        return runtime_call(p, CF_STR_LIT("pow"), TY_F64, args, 2);
    }
    bool maximum = cf_str_eq(method.text, CF_STR_LIT("max"));
    /* AUDIT[RED] TS-11 (verified): Math misses sqrt/PI/etc; Math.pow/ ** return 1 on 1**Infinity */
    if (!maximum && !cf_str_eq(method.text, CF_STR_LIT("min")))
        ts_die(method.line, "unsupported Math method");
    expect(p, '(', "'(' after Math method");
    TsValue direction = ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, maximum));
    TsValue result = number_value(p, maximum ? -INFINITY : INFINITY);
    bool first = true;
    while (p->lex.token.kind != ')') {
        /* Keep scalar arguments on the numeric ABI. Only a spread needs
         * a list for the remaining arguments, whose length is dynamic. */
        if (p->lex.token.kind == TS_SPREAD) {
            TsValue args[] = {result, argument_array(p), direction};
            return call_builtin(p, CF_STR_LIT("__cf_ts_math_list"), TY_F64, args, 3);
        }
        TsValue arg = coerce(p, method.line, TY_F64, expression(p, 1));
        TsValue args[] = {result, arg, direction};
        result = first ? arg : call_builtin(p, CF_STR_LIT("__cf_ts_math_extreme"), TY_F64, args, 3);
        first = false;
        if (!take(p, ',')) break;
    }
    expect(p, ')', "')' after Math arguments");
    return result;
}

#if CF_RT_HTTP
static TsValue ts_http_cstr(TsParser *p, TsValue s) {
    TsValue args[2] = {s, ts_value(TY_U64, constant(p, FLAG_NONNEG, 0))};
    return runtime_call(p, CF_STR_LIT("cf_ts_string_to_utf8"), TS_TYPE_HANDLE, args, 2);
}

static TsValue ts_http_from_cstr(TsParser *p, TsValue cptr) {
    TsValue len = runtime_call(p, CF_STR_LIT("strlen"), TY_U64, &cptr, 1);
    TsValue args[2] = {cptr, len};
    return runtime_call(p, CF_STR_LIT("cf_ts_string_from_utf8"), TS_TYPE_STRING, args, 2);
}

static TsValue parse_cf_http_call(TsParser *p) {
    TsToken method = name_token(p);
    expect(p, '(', "'(' after cf_http method");
    if (cf_str_eq(method.text, CF_STR_LIT("route_match"))) {
        TsValue args[2];
        args[0] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.route_match");
        args[1] = ts_http_cstr(p, expression(p, 1));
        expect(p, ')', "')' after cf_http.route_match");
        TsValue r = runtime_call(p, CF_STR_LIT("cfrt_http_route_match"), TY_I64, args, 2);
        return ts_value(TY_F64, op(p, OP_ITOF, FLAG_FLOAT, r.wire, WIRE_NONE));
    }
    if (cf_str_eq(method.text, CF_STR_LIT("query_get"))) {
        TsValue args[2];
        args[0] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.query_get");
        args[1] = ts_http_cstr(p, expression(p, 1));
        expect(p, ')', "')' after cf_http.query_get");
        return ts_http_from_cstr(p, runtime_call(p, CF_STR_LIT("cfrt_http_query_get"), TS_TYPE_HANDLE, args, 2));
    }
    if (cf_str_eq(method.text, CF_STR_LIT("app"))) {
        expect(p, ')', "')' after cf_http.app");
        return runtime_call(p, CF_STR_LIT("cfrt_http_app_new"), TS_TYPE_HANDLE, NULL, 0);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("route"))) {
        TsValue args[4];
        args[0] = expression(p, 1);
        expect(p, ',', "',' in cf_http.route");
        args[1] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.route");
        args[2] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.route");
        TsToken fn_tok = name_token(p);
        int fn_id = find_function(p->file, fn_tok.text);
        if (fn_id < 0) ts_die(fn_tok.line, "unknown cf_http handler '%.*s'", CF_STR_FMT(fn_tok.text));
        args[3] = ts_value(TS_TYPE_HANDLE, emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, fn_id));
        expect(p, ')', "')' after cf_http.route");
        return runtime_call(p, CF_STR_LIT("cfrt_http_route"), TY_VOID, args, 4);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("dispatch"))) {
        TsValue args[4];
        args[0] = expression(p, 1);
        expect(p, ',', "',' in cf_http.dispatch");
        args[1] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.dispatch");
        args[2] = ts_http_cstr(p, expression(p, 1));
        expect(p, ',', "',' in cf_http.dispatch");
        args[3] = ts_http_cstr(p, expression(p, 1));
        expect(p, ')', "')' after cf_http.dispatch");
        return ts_http_from_cstr(p, runtime_call(p, CF_STR_LIT("cfrt_http_dispatch"), TS_TYPE_HANDLE, args, 4));
    }
    if (cf_str_eq(method.text, CF_STR_LIT("serve"))) {
        TsValue args[3];
        args[0] = expression(p, 1);
        expect(p, ',', "',' in cf_http.serve");
        args[1] = coerce(p, method.line, TY_U64, expression(p, 1));
        expect(p, ',', "',' in cf_http.serve");
        args[2] = coerce(p, method.line, TY_U64, expression(p, 1));
        expect(p, ')', "')' after cf_http.serve");
        return runtime_call(p, CF_STR_LIT("cfrt_http_serve"), TY_U64, args, 3);
    }
    ts_die(method.line, "unknown cf_http method '%.*s'", CF_STR_FMT(method.text));
    return empty_value(p, false);
}
#endif

/* The string in a taken element. Any other value is an error. */
static TsValue lend_string(TsParser *p, TsValue value) {
    uint32_t slow = label(p), done = label(p);
    uint16_t text = slot(p, TS_TYPE_STRING);
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, value.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_STRING), slow);
    write_slot(p, ts_value(TS_TYPE_STRING, emit(p, OP_MEM_LD, 0, MEM_I64, value.wire, WIRE_NONE,
                                                (int32_t)offsetof(CfTsAny, as))), text);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    runtime_call(p, CF_STR_LIT("__cf_ts_any_expect_string"), TS_TYPE_STRING, &value, 1); /* does not return */
    write_slot(p, ts_value(TS_TYPE_STRING, value.wire), text);
    branch(p, OP_LABEL, WIRE_NONE, done);
    return ts_value(TS_TYPE_STRING, read_slot(p, TS_TYPE_STRING, text));
}

/* Expose a plain property projection to the caller's existing shape checks
 * and split-number lowering. The ordinary core still serves indirect calls. */
static CfStr returned_field(int id) {
    const TsFunction *fn = &functions[id];
    const IPCore *core = &g_cf.cores[id];
    if (fn->class_id || fn->async || fn->generator || fn->rest || fn->dynamic ||
        fn->required != 1 || core->num_params != 1 || core->ret_type.base != TS_TYPE_ANY ||
        g_cf.param_types[core->param_offset].base != TS_TYPE_ANY || js_class_file(files[fn->file].path))
        return (CfStr){0};
    TsLexer lex = fn->body;
    if (!lex_take(&lex, '{') || !lex_take(&lex, TS_RETURN) ||
        !cf_str_eq(lex.token.text, g_cf.body_params[core->body_param_offset].name) ||
        !lex_take(&lex, TS_NAME) || !lex_take(&lex, '.') || lex.token.kind != TS_NAME)
        return (CfStr){0};
    CfStr field = lex.token.text;
    advance(&lex);
    lex_take(&lex, ';');
    return lex.token.kind == '}' ? field : (CfStr){0};
}

/* For a class method the first ABI argument is the instance. The caller
 * keeps it for a constructor. Only explicit arguments consume expressions. */
static TsValue call_arguments(TsParser *p, TsToken name, uint8_t kind, int id, const TsValue *receiver) {
    if (receiver) id = method_for_receiver(p, id, receiver->class_id);
    TsSignature sig = call_signature(kind, id);
    const TsFunction *fn = kind == OP_CORE_CALL ? &functions[id] : NULL;
    unsigned required = fn ? fn->required : sig.count;
    bool rest = fn && fn->rest;
    unsigned fixed = sig.count - rest;
    TsValue args[TS_MAX_PARAMS] = {0};
    bool arg_borrowed[TS_MAX_PARAMS] = {0};
    TsElement lent = {0};
    unsigned count = 0;
    if (receiver) args[count++] = *receiver;
    if (rest) args[fixed] = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    if (!take(p, ')')) {
        do {
            if (rest && count == fixed) {
                if (take(p, TS_SPREAD)) copy_items(p, args[fixed], true, name.line);
                else append_array_item(p, args[fixed], expression(p, 1), name.line);
                continue;
            }
            if (count == sig.count)
                ts_die(name.line, "too many arguments to '%.*s'", CF_STR_FMT(name.text));
            TsToken arg_tok = p->lex.token;
            TsValue arg = expression(p, 1);
            uint8_t type = g_cf.param_types[sig.param_offset + count].base;
            /* A property lookup may be undefined even with a string
             * annotation. Rebuild both sides of this private method call
             * with a boxed slot, preserving the external native ABI. */
            if (fn && fn->class_id && g_cf.cores[id].is_static && count < required &&
                type == TS_TYPE_STRING && arg.type == TS_TYPE_ANY &&
                !(boxed_string_params[id] & (1u << count))) {
                boxed_string_params[id] |= 1u << count;
                rebox_methods = true;
            }
            /* Nothing runs between the last argument and a callee that only
             * compares it: lend it the string inside the array or object. */
            if (fn && fn->quiet && !fn->async && count < required && type == TS_TYPE_STRING &&
                p->lex.token.kind == ')' && arg.type == TS_TYPE_ANY && inline_counts(p)) {
                lent = take_element(p, &arg);
                if (lent.taken) {
                    args[count] = lend_string(p, arg);
                    arg_borrowed[count++] = true;
                    continue;
                }
            }
            if (type == TS_TYPE_ANY) arg = own_element(p, arg);
            args[count] = count >= required ? materialize(p, arg)
                : coerce(p, name.line, type == TY_I32 ? TY_F64 : type, arg);
            if (count < required && !p->has_closures && (!fn || !fn->async) &&
                arg_tok.kind == TS_NAME && args[count].wire == arg.wire) {
                const TsLocal *loc = find_local(p, arg_tok.text);
                if (loc && !loc->cell && (loc->borrowed || loc->read_only) &&
                    cancel_local_retain(p, &args[count], false))
                    arg_borrowed[count] = true;
            }
            count++;
        } while (take(p, ',') && p->lex.token.kind != ')');
        expect(p, ')', "')' after arguments");
    }
    if (count < required && fn && js_class_file(files[fn->file].path)) {
        while (count < required && g_cf.param_types[sig.param_offset + count].base == TS_TYPE_ANY)
            args[count++] = empty_value(p, false);
    }
    if (count < required)
        ts_die(name.line, "too few arguments to '%.*s'", CF_STR_FMT(name.text));
    /* Evaluate all explicit arguments before any default expressions. */
    for (unsigned i = required; i < count; i++) {
        TsValue arg = apply_default(p, args[i], defaults[fn->first_default + i - required],
                                    args + (receiver != NULL));
        args[i] = coerce(p, name.line, g_cf.param_types[sig.param_offset + i].base, arg);
    }
    for (; count < fixed; count++) {
        TsDefault fallback = defaults[fn->first_default + count - required];
        uint8_t type = g_cf.param_types[sig.param_offset + count].base;
        args[count] = coerce(p, name.line, type, default_value(p, fallback, args + (receiver != NULL)));
    }
    if (fn && !receiver && !p->has_handlers && inline_counts(p)) {
        CfStr field = returned_field(id);
        if (field.ptr) {
            TsValue result = get_property(p, args[0], ascii_literal(p, field), name.line);
            if (!arg_borrowed[0]) release_value(p, args[0]);
            return result;
        }
    }
    if (fn && fn->async) {
        runtime_call(p, CF_STR_LIT("__cf_ts_guard"), TY_VOID, NULL, 0);
    } else if (kind == OP_CORE_CALL) begin_throwing_call(p);
    TsValue result = emit_call(p, kind, id, sig, args);
    if (fn) result.class_id = fn->result_class;
    bool constructor = receiver && cf_str_eq(fn->name, CF_STR_LIT("constructor"));
    for (unsigned i = constructor ? 1 : 0; i < sig.count; i++)
        if (!arg_borrowed[i]) release_counted(p, args[i]);
    if (lent.taken) release_element(p, lent);
    if (fn && fn->async)
        return runtime_call(p, CF_STR_LIT("__cf_ts_finish_async"), TS_TYPE_ANY, &result, 1);
    if (kind == OP_CORE_CALL) end_throwing_call(p);
    return result;
}

static TsValue number_member(TsParser *p) {
    TsToken method = name_token(p);
    if (cf_str_eq(method.text, CF_STR_LIT("POSITIVE_INFINITY"))) return number_value(p, INFINITY);
    if (cf_str_eq(method.text, CF_STR_LIT("NEGATIVE_INFINITY"))) return number_value(p, -INFINITY);
    if (cf_str_eq(method.text, CF_STR_LIT("MAX_SAFE_INTEGER"))) return number_value(p, 9007199254740991.0);
    if (cf_str_eq(method.text, CF_STR_LIT("MIN_SAFE_INTEGER"))) return number_value(p, -9007199254740991.0);
    if (cf_str_eq(method.text, CF_STR_LIT("NaN"))) return number_value(p, NAN);
    bool safe = cf_str_eq(method.text, CF_STR_LIT("isSafeInteger"));
    bool finite = cf_str_eq(method.text, CF_STR_LIT("isFinite"));
    bool nan = cf_str_eq(method.text, CF_STR_LIT("isNaN"));
    if (!safe && !finite && !nan && !cf_str_eq(method.text, CF_STR_LIT("isInteger")))
        ts_die(method.line, "unsupported Number member '%.*s'", CF_STR_FMT(method.text));
    expect(p, '(', "'(' after Number method");
    TsValue args[2];
    args[0] = p->lex.token.kind == ')' ? empty_value(p, false) : expression(p, 1);
    take(p, ',');
    expect(p, ')', "')' after Number method");
    if (args[0].type == TY_F64) {
        /* floor(x) <= x for finite doubles. Use ordered comparisons so
         * NaN and infinities fail without an out-of-range integer cast. */
        uint16_t x = args[0].wire;
        if (nan) {
            uint16_t ordered = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GE, x, x, 0);
            return ts_value(TY_BOOL, op(p, OP_LNOT, FLAG_BOOL, ordered, WIRE_NONE));
        }
        uint16_t magnitude = op(p, OP_FABS, FLAG_FLOAT, x, WIRE_NONE);
        TsValue limit = number_value(p, safe ? 9007199254740991.0 : DBL_MAX);
        uint16_t bounded = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GE, limit.wire, magnitude, 0);
        if (finite) return ts_value(TY_BOOL, boolean_bit(p, bounded));
        uint16_t floor = op(p, OP_FFLOOR, FLAG_FLOAT, x, WIRE_NONE);
        uint16_t whole = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GE, floor, x, 0);
        return ts_value(TY_BOOL, op(p, OP_AND, FLAG_BOOL, whole, bounded));
    }
    /* AUDIT[BLACK] TS-01 (verified): Number.isInteger/isFinite return false for TS_TYPE_INT loop vars */
    if (args[0].type != TS_TYPE_ANY) {
        release_value(p, args[0]);
        return ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, 0));
    }
    if (finite || nan) {
        args[1] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, nan));
        return call_builtin(p, CF_STR_LIT("__cf_ts_number_test"), TY_BOOL, args, 2);
    }
    args[1] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, safe));
    return call_builtin(p, CF_STR_LIT("__cf_ts_is_integer"), TY_BOOL, args, 2);
}

static uint16_t compare(TsParser *p, int kind, TsValue a, TsValue b);

static TsValue same_value(TsParser *p, int line) {
    expect(p, '(', "'(' after Object.is");
    TsValue args[2];
    for (unsigned i = 0; i < 2; i++) {
        args[i] = p->lex.token.kind == ')' ? empty_value(p, false) : expression(p, 1);
        if (p->lex.token.kind != ')') expect(p, ',', "',' after Object.is argument");
    }
    while (p->lex.token.kind != ')') {
        release_value(p, materialize(p, expression(p, 1)));
        if (!take(p, ',')) break;
    }
    expect(p, ')', "')' after Object.is arguments");
    TsValue a = args[0], b = args[1];
    if (a.type == TY_BOOL && b.type == TY_BOOL)
        return ts_value(TY_BOOL, compare(p, TS_EQ, a, b));
    if (a.type == TY_F64 && b.type == TY_F64) {
        /* Ordered equality misses two NaNs and equates opposite zeroes.
         * Compare reciprocals as well to distinguish their signs. */
        uint16_t same = compare(p, TS_EQ, a, b);
        uint16_t ordered_a = compare(p, TS_GE, a, a);
        uint16_t ordered_b = compare(p, TS_GE, b, b);
        uint16_t ordered = op(p, OP_OR, FLAG_BOOL, ordered_a, ordered_b);
        uint16_t both_nan = op(p, OP_LNOT, FLAG_BOOL, ordered, WIRE_NONE);
        uint16_t one = number_value(p, 1).wire;
        a.wire = op(p, OP_FDIV, FLAG_FLOAT, one, a.wire);
        b.wire = op(p, OP_FDIV, FLAG_FLOAT, one, b.wire);
        same = op(p, OP_AND, FLAG_BOOL, same, compare(p, TS_EQ, a, b));
        return ts_value(TY_BOOL, op(p, OP_OR, FLAG_BOOL, same, both_nan));
    }
    for (unsigned i = 0; i < 2; i++) args[i] = coerce(p, line, TS_TYPE_ANY, args[i]);
    return call_builtin(p, CF_STR_LIT("__cf_ts_same_value"), TY_BOOL, args, 2);
}

static TsValue object_method(TsParser *p) {
    TsToken method = name_token(p);
    if (cf_str_eq(method.text, CF_STR_LIT("is")) && p->lex.token.kind == '(')
        return same_value(p, method.line);
    if (cf_str_eq(method.text, CF_STR_LIT("prototype")))
        return runtime_call(p, CF_STR_LIT("__cf_ts_object_prototype"), TS_TYPE_ANY, NULL, 0);
    if (p->lex.token.kind != '(' &&
        (cf_str_eq(method.text, CF_STR_LIT("assign")) || cf_str_eq(method.text, CF_STR_LIT("create")) ||
         cf_str_eq(method.text, CF_STR_LIT("defineProperty")) ||
         cf_str_eq(method.text, CF_STR_LIT("getOwnPropertyDescriptor"))))
        return intrinsic_value(p, method.text);
    if (cf_str_eq(method.text, CF_STR_LIT("hasOwn")) || cf_str_eq(method.text, CF_STR_LIT("getOwnPropertyNames")))
        return intrinsic_value(p, method.text);
    bool create = cf_str_eq(method.text, CF_STR_LIT("create"));
    bool define = cf_str_eq(method.text, CF_STR_LIT("defineProperty"));
    bool define_many = cf_str_eq(method.text, CF_STR_LIT("defineProperties"));
    bool descriptor = cf_str_eq(method.text, CF_STR_LIT("getOwnPropertyDescriptor"));
    bool parent = cf_str_eq(method.text, CF_STR_LIT("getPrototypeOf"));
    if (create || define || define_many || descriptor || parent) {
        expect(p, '(', "'(' after Object method");
        TsValue args[3];
        args[0] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        if (!parent) {
            if (create && (p->lex.token.kind == ')' || (p->lex.token.kind == ',' && peek_kind(p) == ')'))) {
                args[1] = empty_value(p, false);
            } else {
                expect(p, ',', "',' before Object argument");
                args[1] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
            }
        }
        if (define) {
            expect(p, ',', "',' before property descriptor");
            args[2] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        }
        take(p, ',');
        expect(p, ')', "')' after Object arguments");
        CfStr helper = create ? CF_STR_LIT("__cf_ts_create") : define ? CF_STR_LIT("__cf_ts_define") :
            descriptor ? CF_STR_LIT("__cf_ts_descriptor") : parent ? CF_STR_LIT("__cf_ts_prototype_of") :
            CF_STR_LIT("__cf_ts_define_many");
        return throwing_builtin(p, helper, TS_TYPE_ANY, args, parent ? 1 : define ? 3 : 2);
    }
    int mode = cf_str_eq(method.text, CF_STR_LIT("keys")) ? 1 :
               cf_str_eq(method.text, CF_STR_LIT("values")) ? 2 :
               cf_str_eq(method.text, CF_STR_LIT("entries")) ? 3 : 0;
    bool from = cf_str_eq(method.text, CF_STR_LIT("fromEntries"));
    if (mode || from) {
        expect(p, '(', "'(' after Object method");
        TsValue args[2];
        args[0] = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        args[1] = ts_value(TY_I64, constant(p, FLAG_NONNEG, mode));
        take(p, ',');
        expect(p, ')', "')' after Object argument");
        if (from) return throwing_builtin(p, CF_STR_LIT("__cf_ts_from_entries"), TS_TYPE_ANY, args, 1);
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_object_items"), TS_TYPE_ANY, args, 2);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("assign"))) {
        expect(p, '(', "'(' after Object.assign");
        TsValue target = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        while (take(p, ',') && p->lex.token.kind != ')') copy_items(p, target, false, method.line);
        expect(p, ')', "')' after Object.assign arguments");
        return target;
    }
    bool query = cf_str_eq(method.text, CF_STR_LIT("isFrozen"));
    if (!query && !cf_str_eq(method.text, CF_STR_LIT("freeze")))
        ts_die(method.line, "unsupported Object method '%.*s'", CF_STR_FMT(method.text));
    expect(p, '(', "'(' after Object method");
    TsValue arg = p->lex.token.kind == ')' ? empty_value(p, false) : materialize(p, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after Object method");
    if (query) {
        arg = coerce(p, method.line, TS_TYPE_ANY, arg);
        return call_builtin(p, CF_STR_LIT("__cf_ts_is_frozen"), TY_BOOL, &arg, 1);
    }
    if (arg.type == TS_TYPE_ANY) runtime_call(p, CF_STR_LIT("__cf_ts_freeze"), TY_VOID, &arg, 1);
    return arg;
}

static TsValue bigint_width(TsParser *p) {
    TsToken method = name_token(p);
    bool is_signed = cf_str_eq(method.text, CF_STR_LIT("asIntN"));
    if (!is_signed && !cf_str_eq(method.text, CF_STR_LIT("asUintN")))
        ts_die(method.line, "expected BigInt.asIntN or BigInt.asUintN");
    expect(p, '(', "'(' after BigInt method");
    TsValue args[3];
    args[0] = coerce(p, method.line, TY_F64, expression(p, 1));
    expect(p, ',', "',' after bit width");
    args[1] = expression(p, 1);
    if (args[1].type != TS_TYPE_BIGINT) args[1] = coerce(p, method.line, TS_TYPE_ANY, args[1]);
    take(p, ',');
    expect(p, ')', "')' after BigInt value");
    const CfTsBigInt *b = bigint_constant(args[1]);
    if (b && g_cf.nodes[args[0].wire].op == OP_CONST) {
        double width;
        memcpy(&width, &g_cf.consts[g_cf.nodes[args[0].wire].imm], sizeof(width));
        if (width >= 0 && width <= TS_FOLD_WORDS * 32) {
            fold_used = 0;
            return folded_bigint(p, bi_width(b, (uint64_t)width, is_signed));
        }
    }
    args[2] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, is_signed));
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_bigint_width"), TS_TYPE_BIGINT, args, 3);
}

static TsValue error_value(TsParser *p, TsToken name) {
    expect(p, '(', "'(' after error constructor");
    TsValue message = p->lex.token.kind == ')' ? ascii_literal(p, CF_STR_LIT("")) :
        coerce(p, name.line, TS_TYPE_STRING, expression(p, 1));
    take(p, ',');
    expect(p, ')', "')' after error message");
    TsValue kind = ascii_literal(p, name.text);
    TsValue out = call_builtin(p, CF_STR_LIT("__cf_ts_error_object"), TS_TYPE_ANY, &kind, 1);
    set_property(p, out, ascii_literal(p, CF_STR_LIT("name")), ascii_literal(p, name.text), name.line);
    set_property(p, out, ascii_literal(p, CF_STR_LIT("message")), message, name.line);
    return out;
}

static TsValue class_reference(TsParser *p, uint32_t owner) {
    if (p->lex.token.kind == '.') {
        TsLexer look = p->lex;
        advance(&look);
        TsToken key = look.token;
        int id = class_member(owner, key.text, TS_STATIC_METHOD);
        if (id >= 0) {
            p->lex = look;
            advance(&p->lex);
            call_type_arguments(p);
            if (take(p, '(')) return call_arguments(p, key, OP_CORE_CALL, id, NULL);
            return function_value(p, id);
        }
    }
    return class_value(p, owner);
}

static TsValue parse_call(TsParser *p, TsToken name) {
    check_runtime_binding(p, name);
    uint8_t kind = OP_CORE_CALL;
    int id;
    const TsBinding *binding = find_binding(p->file, name.text);
    if (!binding && error_name(name.text)) return error_value(p, name);
    if (!binding && cf_str_eq(name.text, CF_STR_LIT("BigInt")) && take(p, '.')) return bigint_width(p);
    if (!binding && p->lex.token.kind == '(' &&
        (cf_str_eq(name.text, CF_STR_LIT("BigInt")) || cf_str_eq(name.text, CF_STR_LIT("Number")))) {
        bool big = cf_str_eq(name.text, CF_STR_LIT("BigInt"));
        advance(&p->lex);
        if (!big && take(p, ')')) return number_value(p, 0);
        TsValue arg = p->lex.token.kind == ')' ? empty_value(p, false) : coerce(p, name.line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after conversion argument");
        if (big) return throwing_builtin(p, CF_STR_LIT("__cf_ts_bigint"), TS_TYPE_BIGINT, &arg, 1);
        return call_builtin(p, CF_STR_LIT("__cf_ts_number"), TY_F64, &arg, 1);
    }
    if (binding && binding->kind == TS_BUILTIN) return binding->lower(p, binding->id, name.line);
    if (binding && binding->kind == TS_CLASS_DECL) {
        if (p->lex.token.kind == '.') {
            TsLexer next = p->lex;
            advance(&next);
            if (cf_str_eq(next.token.text, CF_STR_LIT("call")) && p->method_class) {
                p->lex = next;
                return base_constructor_call(p, name, binding->id);
            }
        }
        return class_reference(p, binding->id);
    }
    if (binding && (binding->kind == TS_NAMESPACE || binding->kind == TS_FORWARD_NAMESPACE) && take(p, '.')) {
        TsToken member;
        const TsBinding *item = binding;
        do {
            member = p->lex.token;
            if (!take(p, TS_DEFAULT)) member = name_token(p);
            bool forward = item->kind == TS_FORWARD_NAMESPACE;
            activate_namespace(item->id);
            item = find_export(item->id, member.text);
            /* Function declarations are available after registration. Values
             * and calls in module initializers need runtime cycle handling. */
            if (forward && item && (item->kind != TS_FUNC ||
                (g_cf.main_core_id >= 0 && p->core == &g_cf.cores[g_cf.main_core_id])))
                ts_die(member.line, "circular namespace import requires a deferred function call");
            if (!item) ts_die(member.line, "'%.*s' is not exported by '%.*s'",
                              CF_STR_FMT(member.text), CF_STR_FMT(name.text));
        } while (item->kind == TS_NAMESPACE && take(p, '.'));
        if (item->kind == TS_NAMESPACE && files[item->id].namespace_object) return namespace_value(p, item->id);
        if (item->kind == TS_CLASS_DECL) return class_reference(p, item->id);
        if (item->kind == TS_BUILTIN) return item->lower(p, item->id, member.line);
        if (global_binding(item))
            return retain_value(p, global_value(p, item->id));
        if (item->kind != TS_FUNC) ts_die(member.line, "expected an exported function or constant");
        if (p->lex.token.kind != '(') return function_value(p, item->id);
        name = member;
        id = (int)item->id;
    } else if (take(p, '.')) {
        const TsModule *module = find_module(p->file, name.text);
        if (!binding && cf_str_eq(name.text, CF_STR_LIT("Buffer"))) return parse_buffer_call(p);
        if (!binding && cf_str_eq(name.text, CF_STR_LIT("Number"))) return number_member(p);
        if (!binding && cf_str_eq(name.text, CF_STR_LIT("Promise"))) return promise_method(p);
        if (!binding && cf_str_eq(name.text, CF_STR_LIT("Array"))) return array_static_method(p);
        if (!binding && cf_str_eq(name.text, CF_STR_LIT("Object"))) return object_method(p);
        if (!module && cf_str_eq(name.text, CF_STR_LIT("JSON"))) return parse_json_call(p);
        if (!module && cf_str_eq(name.text, CF_STR_LIT("Math"))) return parse_math_call(p);
#if CF_RT_HTTP
        if (!module && cf_str_eq(name.text, CF_STR_LIT("cf_http"))) return parse_cf_http_call(p);
#endif
        if (!module) ts_die(name.line, "unknown native module '%.*s'", CF_STR_FMT(name.text));
        name = name_token(p);
        id = find_method(module, name);
        if (id < 0) ts_die(name.line, "unknown native method '%.*s'", CF_STR_FMT(name.text));
        kind = OP_EXTERN_CALL;
    } else {
        id = find_function(p->file, name.text);
        if (id < 0) ts_die(name.line, "unknown function '%.*s'", CF_STR_FMT(name.text));
    }
    expect(p, '(', "'(' before arguments");
    if (kind == OP_CORE_CALL && functions[id].dynamic) {
        TsValue args[] = {function_value(p, id), empty_value(p, false), argument_array(p)};
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, args, 3);
    }
    return call_arguments(p, name, kind, id, NULL);
}
