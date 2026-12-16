/* A class value is a stable callable with a shared prototype. Direct calls
 * still use typed cores. Computed and extracted methods use the callback ABI. */
static TsValue class_value(TsParser *p, uint32_t id) {
    return retain_value(p, global_value(p, classes[id].constructor));
}

static TsValue dynamic_constructor(TsParser *p, uint32_t id) {
    TsValue self = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 1));
    uint32_t parent = classes[id].base;
    int ctor = own_member(id, CF_STR_LIT("constructor"), TS_METHOD);
    if (classes[id].builtin_error) {
        TsValue args[] = {self, ascii_literal(p, classes[id].name), ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 2))};
        runtime_call(p, CF_STR_LIT("__cf_ts_error_init"), TY_VOID, args, 3);
        release_value(p, args[1]);
    } else if (id == emitter_class)
        runtime_call(p, CF_STR_LIT("__cf_ts_events_init"), TY_VOID, &self, 1);
    else if (id == dirent_class) {
        TsValue args[] = {self, ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, 2))};
        runtime_call(p, CF_STR_LIT("__cf_ts_dirent_init"), TY_VOID, args, 2);
    } else {
        if (parent && ctor < 0) dynamic_constructor(p, parent);
        if (!parent || ctor < 0) initialize_fields(p, self, id);
        if (ctor >= 0) invoke_named_callback(p, (uint32_t)ctor);
    }
    return ts_value(TY_VOID, WIRE_NONE);
}

static void initialize_class(TsParser *p, uint32_t id) {
    TsClass *info = &classes[id];
    p->file = info->file;
    if (info->builtin_error) {
        TsValue name = ascii_literal(p, info->name);
        TsValue ctor = call_builtin(p, CF_STR_LIT("__cf_ts_error_constructor"), TS_TYPE_ANY, &name, 1);
        store_part_word(p, global_address(p, info->constructor), 0, ctor.wire, false);
        TsValue args[] = {retain_value(p, ctor), coerce(p, 0, TS_TYPE_ANY, ascii_literal(p, CF_STR_LIT("prototype")))};
        TsValue proto = call_builtin(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
        store_part_word(p, global_address(p, info->prototype), 0, proto.wire, false);
        return;
    }
    TsValue prototype = object_with_prototype(p, info->base);
    store_part_word(p, global_address(p, info->prototype), 0, prototype.wire, false);
    uint32_t cb = callback_core(p, p->lex, 0);
    closures[cb].constructor = id;
    TsValue ctor = closure_value(p, cb, empty_value(p, false));
    store_part_word(p, global_address(p, info->constructor), 0, ctor.wire, false);
    set_property(p, ctor, ascii_literal(p, CF_STR_LIT("name")), ascii_literal(p, info->name), 0);
    set_property(p, ctor, ascii_literal(p, CF_STR_LIT("prototype")), retain_value(p, prototype), 0);
    TsValue args[] = {prototype, ascii_literal(p, CF_STR_LIT("constructor")), ctor,
                      ts_value(TY_I64, constant(p, FLAG_NONNEG, TS_METHOD))};
    runtime_call(p, CF_STR_LIT("__cf_ts_install_member"), TY_VOID, args, 4);
    for (uint32_t i = info->first_method; i < info->end_method; i++) {
        const TsFunction *fn = &functions[i];
        bool is_static = fn->static_owner == id;
        if (!is_static && (fn->class_id != id || fn->member_kind == TS_EXPR_INIT ||
                           cf_str_eq(fn->name, CF_STR_LIT("constructor")))) continue;
        args[0] = is_static ? ctor : prototype;
        args[1] = ascii_literal(p, fn->name);
        args[2] = function_value(p, i);
        args[3] = ts_value(TY_I64, constant(p, FLAG_NONNEG, is_static ? TS_METHOD : fn->member_kind));
        runtime_call(p, CF_STR_LIT("__cf_ts_install_member"), TY_VOID, args, 4);
        release_value(p, args[2]);
    }
}
