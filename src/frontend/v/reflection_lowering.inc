/* v.reflection consumes the same type identities and attributes as $for
 * and typeof. Build its public records only when the module is imported. */
typedef struct {
    VParser *p;
    uint16_t module;
    uint32_t functions;
} VReflection;

static VValue reflection_record(VReflection r, const char *name) {
    VRecord *record = find_record(r.module, cf_str_cstr(name));
    if (!record) cf_die(0, "V: missing reflection.%s", name);
    layout_record(r.p, record);
    return default_value(r.p, record_tag(record));
}

static const VField *reflection_field(VValue object, const char *name) {
    const VRecord *record = record_of(object.type);
    int index = field_index(record, cf_str_cstr(name));
    if (index < 0) cf_die(0, "V: missing reflection field %s.%s", record->name, name);
    return &record->fields[index];
}

static void reflection_set(VReflection r, VValue obj, const char *name, VValue value) {
    const VField *field = reflection_field(obj, name);
    store_field(r.p, obj, field, coerce(r.p, field->type, value, 1, false));
}

static void reflection_number(VReflection r, VValue obj, const char *name, int64_t number) {
    const VField *field = reflection_field(obj, name);
    store_field(r.p, obj, field, constant(r.p, field->type, number));
}

static void reflection_text(VReflection r, VValue obj, const char *name, CfStr text) {
    reflection_set(r, obj, name, literal(r.p, v_store_string_text(text, 1)));
}

static void reflection_add(VReflection r, const char *name, VValue value) {
    int id = find_function(r.p, r.module, cf_str_cstr(name), VT_VOID);
    if (id < 0) cf_die(0, "V: missing reflection.%s", name);
    invoke(r.p, OP_CORE_CALL, id, VT_VOID, &value, 1);
}

static uint64_t reflection_flags(VType type) {
    uint64_t flags = 0;
    if (result_type(type)) {
        flags |= UINT64_C(2) << 32;
        type = result_payload_type(type);
    }
    if (option_type(type)) {
        flags |= UINT64_C(1) << 32;
        type = record_of(type)->fields[0].type;
    }
    while (single_pointer_target(type)) {
        flags += 1 << 16;
        type = single_pointer_target(type);
    }
    return flags | (uint32_t)reflected_index(type);
}

static VValue reflection_function(VReflection r, const VFunction *fn) {
    VParser *p = r.p;
    VValue item = reflection_record(r, "Function");
    reflection_text(r, item, "name", fn->name);
    uint16_t module = p->program->files[fn->file].module;
    reflection_text(r, item, "mod_name", module == V_BUILTIN_NAMESPACE ?
                    CF_STR_LIT("builtin") : p->program->modules[module].name);
    reflection_number(r, item, "file_idx", fn->file);
    reflection_number(r, item, "line_start", fn->name_line);
    reflection_number(r, item, "is_pub", fn->public);
    reflection_number(r, item, "is_variadic", fn->variadic);
    reflection_number(r, item, "return_typ", reflection_flags(fn->result));
    if (fn->receiver) reflection_number(r, item, "receiver_typ", reflection_flags(fn->receiver));
    if (fn->attributes.count) reflection_set(r, item, "attrs", typed_attributes(p, fn->attributes, 1, true));
    unsigned start = fn->receiver != 0;
    if (fn->param_count > start) {
        VValue args = reserve_array_literal(p, reflection_field(item, "args")->type, fn->param_count - start);
        for (unsigned i = start; i < fn->param_count; i++) {
            VValue arg = reflection_record(r, "FunctionArg");
            reflection_text(r, arg, "name", function_parameter_name(fn, i));
            reflection_number(r, arg, "typ", reflection_flags(fn->params[i]));
            reflection_number(r, arg, "is_mut", parameter_bit(fn->mutable_params, i));
            store_array_literal_element(p, args, i - start, arg);
        }
        reflection_set(r, item, "args", args);
    }
    return item;
}

static void reflection_methods(VReflection r, VValue symbol, VType receiver) {
    unsigned n = 0;
    for (unsigned i = 0; i < r.functions; i++) {
        const VFunction *fn = &functions[i];
        if (fn->name.len && fn->receiver == receiver && !fn->inactive) n++;
    }
    if (!n) return;
    VValue list = reserve_array_literal(r.p, reflection_field(symbol, "methods")->type, n);
    n = 0;
    for (unsigned i = 0; i < r.functions; i++) {
        const VFunction *fn = &functions[i];
        if (fn->name.len && fn->receiver == receiver && !fn->inactive)
            store_array_literal_element(r.p, list, n++, reflection_function(r, fn));
    }
    reflection_set(r, symbol, "methods", list);
}

static void reflection_type(VReflection r, VType type) {
    VParser *p = r.p;
    VValue symbol = reflection_record(r, "TypeSymbol");
    VValue item = reflection_record(r, "Type");
    CfStr name = cf_str_cstr(type_name(type));
    const char *kind = type == VT_USIZE ? "uint" : type_name(type);
    int module = -1;
    VValue info = {0};
    if (type == VT_ERROR) {
        kind = "interface";
        info = reflection_record(r, "Interface");
        reflection_text(r, info, "name", name);
        VValue methods = reserve_array_literal(r.p, reflection_field(info, "methods")->type, 2);
        for (unsigned i = 0; i < 2; i++) {
            VValue method = reflection_record(r, "Function");
            reflection_text(r, method, "name", i ? CF_STR_LIT("code") : CF_STR_LIT("msg"));
            reflection_text(r, method, "mod_name", CF_STR_LIT("builtin"));
            reflection_number(r, method, "receiver_typ", reflection_flags(type));
            reflection_number(r, method, "return_typ", reflection_flags(i ? VT_INT : VT_STRING));
            reflection_number(r, method, "is_pub", 1);
            store_array_literal_element(r.p, methods, i, method);
        }
        reflection_set(r, info, "methods", methods);
        reflection_set(r, symbol, "methods", methods);
    } else if (type == isize_type) kind = "isize";
    else if (alias_type(type)) {
        const VNamedType *alias = alias_of(type);
        module = alias->module;
        if (enum_type(type)) {
            kind = "enum";
            info = reflection_record(r, "Enum");
            reflection_number(r, info, "is_flag", alias->flag_enum);
            VValue vals = reserve_array_literal(p, reflection_field(info, "vals")->type, alias->enum_count);
            for (size_t i = 0; i < alias->enum_count; i++) {
                CfStr member = enum_members.data[alias->enum_first + i].name;
                store_array_literal_element(p, vals, i, literal(p, v_store_string_text(member, 1)));
            }
            reflection_set(r, info, "vals", vals);
        } else {
            kind = "alias";
            info = reflection_record(r, "Alias");
            reflection_number(r, info, "parent_idx", reflected_index(alias->aliased));
        }
    } else if (array_type(type)) {
        VArrayType shape = array_of(type);
        kind = shape.length ? "array_fixed" : "array";
        info = reflection_record(r, shape.length ? "ArrayFixed" : "Array");
        reflection_number(r, info, "elem_type", reflected_index(shape.element));
        reflection_number(r, info, shape.length ? "size" : "nr_dims", shape.length ? shape.length : 1);
    } else if (record_type(type)) {
        VRecord *record = record_of(type);
        if (map_type(type)) {
            kind = "map";
            info = reflection_record(r, "Map");
            reflection_number(r, info, "key_type", reflection_flags(array_of(record->fields[0].type).element));
            reflection_number(r, info, "value_type", reflection_flags(array_of(record->fields[1].type).element));
        } else if (tuple_type(type) || sum_type(type)) {
            bool sum = sum_type(type);
            kind = sum ? "sum_type" : "multi_return";
            if (sum) module = record->module;
            info = reflection_record(r, sum ? "SumType" : "MultiReturn");
            const char *field = sum ? "variants" : "types";
            VValue list = reserve_array_literal(p, reflection_field(info, field)->type, record->field_count);
            VType element = array_of(list.type).element;
            for (unsigned i = 0; i < record->field_count; i++)
                store_array_literal_element(p, list, i, constant(p, element, reflection_flags(record->fields[i].type)));
            reflection_set(r, info, field, list);
        } else {
            module = record->module;
            kind = record->is_interface ? "interface" : "struct";
            info = reflection_record(r, record->is_interface ? "Interface" : "Struct");
            if (record->is_interface) reflection_text(r, info, "name", name);
            else if (record->attributes.count) reflection_set(r, info, "attrs", typed_attributes(p, record->attributes, 1, true));
            if (record->field_count && !record->is_interface) {
                VValue list = reserve_array_literal(p, reflection_field(info, "fields")->type, record->field_count);
                for (unsigned i = 0; i < record->field_count; i++) {
                    const VField *field = &record->fields[i];
                    VValue entry = reflection_record(r, "StructField");
                    reflection_text(r, entry, "name", field->name);
                    reflection_number(r, entry, "typ", reflection_flags(field->type));
                    reflection_number(r, entry, "is_pub", field->public);
                    reflection_number(r, entry, "is_mut", field->mutable);
                    if (field->attributes.count) reflection_set(r, entry, "attrs", typed_attributes(p, field->attributes, 1, true));
                    store_array_literal_element(p, list, i, entry);
                }
                reflection_set(r, info, "fields", list);
            }
        }
    }
    if (module >= 0 && module < p->program->module_count)
        reflection_text(r, symbol, "mod", p->program->modules[module].name);
    VType enumeration = reflection_field(symbol, "kind")->type;
    reflection_number(r, symbol, "kind", find_enum_member(enumeration, (VToken){cf_str_cstr(kind), V_NAME, 1}));
    reflection_text(r, symbol, "name", name);
    reflection_text(r, item, "name", name);
    reflection_number(r, symbol, "idx", reflected_index(type));
    reflection_number(r, item, "idx", reflected_index(type));
    if (info.type) reflection_set(r, symbol, "info", info);
    reflection_methods(r, symbol, type);
    reflection_add(r, "add_type_symbol", symbol);
    reflection_add(r, "add_type", item);
}

static void lower_reflection(VParser *p, uint16_t module) {
    if (!cf_str_eq(p->program->modules[module].name, CF_STR_LIT("reflection")) ||
        !find_global(module, CF_STR_LIT("g_reflection"))) return;
    /* Intrinsic calls bypass ordinary method registration. Read signatures
     * from the active vlib so reflection sees their parameters and files. */
    static const char *const text_methods[] = {
        "all_before", "all_before_last", "all_after", "all_after_first", "all_after_last",
        "contains", "starts_with", "ends_with", "count", "trim", "trim_left", "trim_right",
        "trim_space", "to_upper", "to_lower"
    };
    for (unsigned i = 0; i < sizeof(text_methods) / sizeof(*text_methods); i++)
        register_vlib_function(p, VT_STRING, (VToken){cf_str_cstr(text_methods[i]), V_NAME, 1});
    VType strings = array_tag(VT_STRING, 0, 1);
    register_vlib_function(p, strings, (VToken){CF_STR_LIT("join"), V_NAME, 1});
    register_vlib_function(p, strings, (VToken){CF_STR_LIT("join_lines"), V_NAME, 1});
    VReflection r = {p, module, g_cf.core_count};
    int add_string = find_function(p, module, CF_STR_LIT("add_string"), VT_VOID);
    if (add_string < 0) cf_die(0, "V: missing reflection.add_string");
    for (unsigned i = 0; i < p->program->file_count; i++) {
        const char *path = p->program->files[i].path;
        if (!path) continue;
        VValue args[] = {string_constant(p, path), constant(p, VT_INT, i)};
        invoke(p, OP_CORE_CALL, add_string, VT_VOID, args, 2);
    }
    unsigned records = record_count, aliases = named_types.count, collections = arrays.count;
    for (unsigned i = 0; i < p->program->module_count; i++) {
        CfStr name = i == module ? CF_STR_LIT("v.reflection") : p->program->modules[i].name;
        reflection_add(r, "add_module", literal(p, v_store_string_text(name, 1)));
    }
    for (unsigned i = 0; i < r.functions; i++) {
        const VFunction *fn = &functions[i];
        if (!fn->name.len || fn->receiver || fn->inactive || p->program->files[fn->file].module) continue;
        reflection_add(r, "add_func", reflection_function(r, fn));
    }
    VType scalars[] = {VT_VOID, VT_INT, VT_I64, isize_type, VT_BYTE, VT_USIZE, VT_STRING, VT_F64, VT_BOOL, VT_ERROR};
    for (unsigned i = 0; i < sizeof(scalars) / sizeof(*scalars); i++) reflection_type(r, scalars[i]);
    for (unsigned i = 0; i < aliases; i++)
        if (!named_types.data[i].module) reflection_type(r, VT_ALIAS_BASE + i);
    for (unsigned i = 0; i < records; i++) {
        VRecord *record = record_of(VT_RECORD_BASE + i);
        if (!record->laid_out || record->is_option || record->local) continue;
        if (!record->module || record->is_tuple || record->is_map ||
            (record->module == module && !strcmp(record->name, "Function")))
            reflection_type(r, record->type);
    }
    for (unsigned i = 0; i < collections; i++) {
        VType element = arrays.data[i].element;
        if (single_pointer_target(element)) element = single_pointer_target(element);
        if (element == VT_STRING || (record_type(element) && !record_of(element)->module))
            reflection_type(r, VT_ARRAY_BASE + i);
    }
}
