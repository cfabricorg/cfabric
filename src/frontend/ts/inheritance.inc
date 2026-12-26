/* Specialize an inherited method only for receiver classes that call it.
 * The lexical owner still determines super, while calls through this use
 * the derived receiver. No runtime method table is needed. */
static int method_for_receiver(TsParser *p, int id, uint32_t receiver) {
    TsFunction *source = &functions[id];
    if (source->receiver_class == receiver) return id;
    for (uint32_t i = source->next_variant; i; i = functions[i].next_variant)
        if (functions[i].receiver_class == receiver) return (int)i;
    if (g_cf.core_count == MAX_CORES)
        ts_die(p->lex.token.line, "too many inherited methods");
    uint32_t variant = g_cf.core_count++;
    functions[variant] = *source;
    functions[variant].receiver_class = receiver;
    functions[variant].result_class = 0;
    source->next_variant = variant;

    /* Only share immutable signature and source data. The ordinary lowering
     * pass will allocate fresh local slots and emit the method body. */
    const IPCore *original = &g_cf.cores[id];
    IPCore *core = &g_cf.cores[variant];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_ts_fn_%u", variant);
    cf_core_origin(core, original->origin_file, original->origin_line, "%s (copy for %.*s)",
                   original->origin ? original->origin : original->name,
                   CF_STR_FMT(classes[receiver].name));
    core->is_static = true;
    core->no_fp_contract = true;
    core->ret_type = original->ret_type;
    core->num_params = original->num_params;
    core->param_offset = original->param_offset;
    core->body_param_offset = original->body_param_offset;
    return (int)variant;
}

static void initialize_fields(TsParser *p, TsValue instance, uint32_t id) {
    const TsClass *info = &classes[id];
    for (uint32_t i = info->first_field; i < info->end_field; i++) {
        TsField field = fields[i];
        TsValue key = field.computed
            ? coerce(p, field.key.line, TS_TYPE_STRING, retain_value(p, global_value(p, field.computed-1)))
            : ascii_literal(p, field.key.text);
        TsValue value;
        if (field.initializer) {
            uint32_t fn = field.initializer - 1;
            begin_throwing_call(p);
            value = emit_call(p, OP_CORE_CALL, fn, call_signature(OP_CORE_CALL, fn), &instance);
            end_throwing_call(p);
        } else value = literal_value(p, field.initial);
        set_property(p, instance, key, value, field.key.line);
        release_value(p, key);
    }
}

/* Parameter properties are assignments at constructor entry, after field
 * initialization and (for derived classes) after the base constructor. */
static void initialize_parameter_properties(TsParser *p) {
    uint16_t mask = functions[p->core - g_cf.cores].parameter_properties;
    if (!mask) return;
    int line = p->lex.token.line;
    TsValue instance = local_value(p, (TsToken){CF_STR_LIT("this"), TS_THIS, line});
    for (unsigned i = 1; mask; i++, mask >>= 1) {
        if (!(mask & 1)) continue;
        TsToken name = {p->locals[i].name, TS_NAME, line};
        TsValue key = ascii_literal(p, name.text);
        set_property(p, instance, key, local_value(p, name), line);
        release_value(p, key);
    }
    release_value(p, instance);
}

static void init_builtin_base(TsParser *p, TsValue instance, uint32_t id, TsValue values) {
    int kind = collection_kind(classes[id].name);
    TsValue args[] = {instance, kind < 0 ? ascii_literal(p, classes[id].name)
                                        : ts_value(TY_I64, constant(p, FLAG_NONNEG, kind)), values};
    CfStr helper = kind < 0 ? CF_STR_LIT("__cf_ts_error_init") : CF_STR_LIT("__cf_ts_collection_init");
    begin_throwing_call(p);
    runtime_call(p, helper, TY_VOID, args, 3);
    release_value(p, args[2]);
    release_value(p, args[1]);
    end_throwing_call(p);
}

/* A default derived constructor forwards all arguments to the nearest
 * explicit constructor. Its own fields are initialized on the way back. */
static void invoke_constructor(TsParser *p, TsToken name, TsValue instance, uint32_t id) {
    if (classes[id].builtin_base) {
        init_builtin_base(p, instance, id, argument_array(p));
        return;
    }
    if (id == dirent_class) {
        TsValue args[] = {instance, argument_array(p)};
        runtime_call(p, CF_STR_LIT("__cf_ts_dirent_init"), TY_VOID, args, 2);
        release_value(p, args[1]);
        return;
    }
    if (id == emitter_class) {
        expect(p, ')', "')' after EventEmitter constructor");
        runtime_call(p, CF_STR_LIT("__cf_ts_events_init"), TY_VOID, &instance, 1);
        return;
    }
    int ctor = own_member(id, CF_STR_LIT("constructor"), TS_METHOD);
    uint32_t parent = classes[id].base;
    if (!parent) initialize_fields(p, instance, id);
    if (ctor >= 0) {
        call_arguments(p, name, OP_CORE_CALL, ctor, &instance);
    } else if (parent) {
        enter(p);
        invoke_constructor(p, name, instance, parent);
        p->depth--;
        initialize_fields(p, instance, id);
    } else expect(p, ')', "')' for default constructor");
}

static const TsBinding *constructor_binding(TsParser *p, TsToken name) {
    const TsBinding *binding = find_binding(p->file, name.text);
    while (binding && binding->kind == TS_NAMESPACE && take(p, '.')) {
        name = name_token(p);
        binding = find_export(binding->id, name.text);
    }
    if (binding && binding->kind == TS_CLASS_DECL && binding->id == emitter_class && take(p, '.'))
        expect_word(p, "EventEmitter");
    return binding;
}

#include "scalar_objects.inc"

static TsValue construct_instance(TsParser *p, TsToken local, uint8_t expected) {
    TsToken name = p->lex.token;
    if (!take(p, TS_THIS)) name = name_token(p);
    const TsBinding *binding = find_local(p, name.text) ? NULL : constructor_binding(p, name);
    if (binding && binding->kind == TS_CLASS_DECL) erased_type_arguments(p);
    if (!binding && cf_str_eq(name.text, CF_STR_LIT("Promise"))) {
        if (take(p, '<')) {
            parse_type(p, true, false, false);
            expect(p, '>', "'>' after Promise type");
        }
        expect(p, '(', "'(' before Promise executor");
        TsValue executor = coerce(p, name.line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after Promise executor");
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_promise_new"), TS_TYPE_ANY, &executor, 1);
    }
    if (binding && binding->kind == TS_BUILTIN && binding->lower == parse_stream_call)
        return binding->lower(p, binding->id, name.line);
    if (!binding && !find_local(p, name.text) && intrinsic_name(name.text)) {
        TsValue ctor = intrinsic_value(p, name.text);
        expect(p, '(', "'(' before constructor arguments");
        TsValue args[] = {ctor, empty_value(p, false), argument_array(p)};
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_invoke"), TS_TYPE_ANY, args, 3);
    }
    if (!binding && cf_str_eq(name.text, CF_STR_LIT("RegExp"))) return regexp_new(p);
    if (!binding && error_name(name.text)) return error_value(p, name);
    int kind = collection_kind(name.text);
    if (!binding && kind >= 0) return collection_constructor(p, name, kind);
    bool unbound = !binding && !find_local(p, name.text) &&
                   js_class_file(files[p->file].path) && !known_global(name.text);
    if (unbound || (binding && (binding->kind == TS_FUNC || global_binding(binding))) || find_local(p, name.text)) {
        TsValue fn = unbound ? unbound_name(p, name) : local_value(p, name);
        while (take(p, '.')) {
            TsToken field = name_token(p);
            TsValue object = coerce(p, name.line, TS_TYPE_ANY, fn);
            fn = get_property(p, object, ascii_literal(p, field.text), field.line);
            release_value(p, object);
        }
        expect(p, '(', "'(' before constructor arguments");
        TsValue args[] = {coerce(p, name.line, TS_TYPE_ANY, fn), argument_array(p)};
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_construct"), TS_TYPE_ANY, args, 2);
    }
    if (!binding || binding->kind != TS_CLASS_DECL)
        ts_die(name.line, "unknown class '%.*s'", CF_STR_FMT(name.text));
    expect(p, '(', "'(' after class name");
    TsValue instance;
    if (numeric_instance(p, binding->id, name, local, expected, &instance)) return instance;
    instance = object_with_prototype(p, binding->id);
    instance.class_id = binding->id;
    invoke_constructor(p, name, instance, binding->id);
    return instance;
}

static TsValue super_call(TsParser *p, TsToken token, bool statement) {
    uint32_t base = classes[p->method_class].base;
    if (!base) ts_die(token.line, "super requires a derived class");
    if (take(p, '(')) {
        if (!statement || !p->needs_super || p->callback)
            ts_die(token.line, "super() must initialize a derived constructor exactly once");
        TsValue instance = {.type = TS_TYPE_ANY, .wire = read_slot(p, TS_TYPE_ANY, p->locals[0].slot),
                            .class_id = p->locals[0].class_id};
        invoke_constructor(p, token, instance, base);
        p->needs_super = false;
        initialize_fields(p, instance, p->method_class);
        initialize_parameter_properties(p);
        return ts_value(TY_VOID, WIRE_NONE);
    }
    if (p->needs_super) ts_die(token.line, "expected super() before a superclass method");
    expect(p, '.', "'.' before superclass method");
    TsToken method = member_token(p);
    int id = class_method(base, method.text);
    expect(p, '(', "'(' after superclass method");
    TsToken self = {CF_STR_LIT("this"), TS_THIS, token.line};
    TsValue instance = local_value(p, self);
    TsValue result;
    if (id < 0 && is_collection_class(base) && collection_method(p, instance, method, &result, true))
        return result;
    if (id < 0 || cf_str_eq(method.text, CF_STR_LIT("constructor")))
        ts_die(method.line, "unknown superclass method '%.*s'", CF_STR_FMT(method.text));
    return call_arguments(p, method, OP_CORE_CALL, id, &instance);
}
