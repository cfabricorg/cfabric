struct VComptimeField {
    const VComptimeField *outer;
    CfStr name;
    const VField *field;
    const VFunction *method;
    bool variant, parameter;
    const VRecord *variant_owner;
    VType enum_type;
    VEnumMember enum_member;
    VFieldAttribute attribute;
    const VRecord *schema;
};

typedef struct {
    const VComptimeField *binding;
    const VRecord *schema;
    uint16_t types;
} VSchemaGuard;

static const VComptimeField *find_comptime_binding(const VParser *p, CfStr name) {
    for (const VComptimeField *binding = p->comptime_field; binding; binding = binding->outer)
        if (cf_str_eq(name, binding->name)) return binding;
    return NULL;
}

/* Closure bodies are lowered after the loop has finished. Copy each
 * captured binding, including the temporary field used for parameters.
 * The closure needs no runtime storage for this metadata. */
typedef struct VComptimeCapture {
    VComptimeField binding;
    VField parameter;
    struct VComptimeCapture *next;
} VComptimeCapture;

static VComptimeCapture *comptime_captures;

static bool capture_comptime_binding(VParser *p, VToken name, bool mutable, const VComptimeField **captures) {
    const VComptimeField *binding = find_comptime_binding(p, name.text);
    if (!binding) return false;
    if (mutable) cf_die(name.line, "V: cannot capture immutable '%.*s' as mutable", CF_STR_FMT(name.text));
    for (const VComptimeField *it = *captures; it; it = it->outer)
        if (cf_str_eq(it->name, name.text))
            cf_die(name.line, "V: duplicate closure capture '%.*s'", CF_STR_FMT(name.text));
    VComptimeCapture *copy = malloc(sizeof(*copy));
    if (!copy) cf_die(name.line, "V: cannot capture compile-time binding");
    copy->next = comptime_captures;
    comptime_captures = copy;
    copy->binding = *binding;
    if (binding->parameter) {
        copy->parameter = *binding->field;
        copy->binding.field = &copy->parameter;
    }
    copy->binding.outer = *captures;
    *captures = &copy->binding;
    return true;
}

static CfStr variant_spelling(const VParser *p, VToken name) {
    const VComptimeField *binding = find_comptime_binding(p, name.text);
    return binding && binding->variant ? binding->field->name : name.text;
}

static const VField *find_comptime_field(const VParser *p, CfStr name) {
    const VComptimeField *binding = find_comptime_binding(p, name);
    return binding ? binding->field : NULL;
}

static uint32_t field_attribute_literal(VFieldAttribute *attribute, int at) {
    if (attribute->literal_plus_one) return attribute->literal_plus_one - 1;
    CfStr name = attribute->name;
    VToken argument = attribute->argument;
    uint32_t offset;
    if (attribute->quoted.kind) {
        offset = v_store_string(attribute->quoted);
    } else if (!argument.kind) {
        offset = v_store_string_text(name, at);
    } else {
        bool quoted = argument.kind == V_STRING || argument.kind == V_RAWSTRING;
        uint32_t argument_offset = quoted ? v_store_string(argument) : 0;
        size_t length = quoted ? g_cf.str_used - argument_offset - 1 : argument.text.len;
        offset = cf_reserve_literal(name.len + 2 + length + 2 * quoted + 1);
        char *destination = g_cf.str_pool + offset;
        memcpy(destination, name.ptr, name.len);
        destination += name.len;
        memcpy(destination, ": ", 2);
        destination += 2;
        if (quoted) *destination++ = argument.text.ptr[0];
        memcpy(destination, quoted ? g_cf.str_pool + argument_offset : argument.text.ptr, length);
        destination += length;
        if (quoted) *destination++ = argument.text.ptr[0];
        *destination = '\0';
    }
    attribute->literal_plus_one = offset + 1;
    return offset;
}

static uint32_t raw_attribute_spelling(CfStr text) {
    uint32_t offset = cf_reserve_literal(text.len + 1);
    cf_str_terminate(g_cf.str_pool + offset, text);
    return offset;
}

static VValue comptime_member_attributes(VParser *p, VMemberAttributes attributes, int at) {
    VType type = array_tag(VT_STRING, 0, at);
    if (!attributes.count) return empty_array(p, type);
    VValue value = reserve_array_literal(p, type, attributes.count);
    for (uint32_t i = 0; i < attributes.count; i++) {
        VFieldAttribute *attribute = &field_attributes.data[attributes.start + i];
        /* Legacy .attrs retains the raw prefix and delimiters. */
        VValue item = literal(p, attribute->quoted.kind == V_RAWSTRING ?
            raw_attribute_spelling(attribute->quoted.text) :
            field_attribute_literal(attribute, at));
        store_array_literal_element(p, value, i, item);
    }
    return value;
}

static VValue attribute_record(VParser *p, VRecord *record, VFieldAttribute attr, int at, bool runtime) {
    VToken arg = attr.argument;
    bool string = arg.kind == V_STRING || arg.kind == V_RAWSTRING;
    CfStr kind = (string || (!runtime && attr.quoted.kind)) ? CF_STR_LIT("string") :
                 (arg.kind == V_INTEGER || arg.kind == V_FLOAT) ? CF_STR_LIT("number") :
                 (arg.kind == V_TRUE || arg.kind == V_FALSE) ? CF_STR_LIT("bool") : CF_STR_LIT("plain");
    uint32_t name = attr.quoted.kind ? field_attribute_literal(&attr, at) : v_store_string_text(attr.name, at);
    /* v.reflection interprets quoted legacy attributes after decoding,
     * while compile-time .attributes preserves the original string kind. */
    uint32_t legacy = 0;
    if (runtime && attr.quoted.kind) {
        const char *text = g_cf.str_pool + name, *colon = strchr(text, ':');
        if (colon) {
            size_t end = colon - text, begin = end + 1;
            while (end && isspace((unsigned char)text[end - 1])) end--;
            while (isspace((unsigned char)text[begin])) begin++;
            legacy = name + begin;
            uint32_t key = cf_reserve_literal(end + 1);
            memcpy(g_cf.str_pool + key, g_cf.str_pool + name, end);
            g_cf.str_pool[key + end] = 0;
            name = key;
        }
    }
    VValue value = new_record(p, record_tag(record));
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        VValue item;
        if (cf_str_eq(field->name, CF_STR_LIT("name")))
            item = literal(p, name);
        else if (cf_str_eq(field->name, CF_STR_LIT("has_arg")))
            item = constant(p, VT_BOOL, legacy || arg.kind != 0);
        else if (cf_str_eq(field->name, CF_STR_LIT("arg")))
            item = legacy ? literal(p, legacy) : !arg.kind ? string_constant(p, "") :
                   literal(p, string ? v_store_string(arg) : v_store_string_text(arg.text, at));
        else if (cf_str_eq(field->name, CF_STR_LIT("kind")))
            item = constant(p, field->type, find_enum_member(field->type, (VToken){kind, V_NAME, at}));
        else cf_die(at, "V: unknown VAttribute member");
        store_field(p, value, field, item);
    }
    return value;
}

static VRecord *metadata_type(VParser *p, CfStr spelling, int at) {
    VToken name = {spelling, V_NAME, at};
    VRecord *record = find_record(V_BUILTIN_NAMESPACE, name.text);
    if (!record) record = register_vlib_record(p, name);
    if (!record) cf_die(at, "V: missing builtin %.*s", CF_STR_FMT(spelling));
    layout_record(p, record);
    return record;
}

static VValue typed_attributes(VParser *p, VMemberAttributes attrs, int at, bool runtime) {
    VRecord *record = metadata_type(p, CF_STR_LIT("VAttribute"), at);
    VType type = array_tag(record_tag(record), 0, at);
    if (!attrs.count) return empty_array(p, type);
    VValue array = reserve_array_literal(p, type, attrs.count);
    for (uint32_t i = 0; i < attrs.count; i++) {
        VValue item = attribute_record(p, record, field_attributes.data[attrs.start + i], at, runtime);
        store_array_literal_element(p, array, i, item);
    }
    return array;
}

static bool comptime_struct_type(VType type);

static int comptime_field_flag(const VField *field, CfStr name) {
    if (cf_str_eq(name, CF_STR_LIT("is_embed"))) return field->embedded;
    if (cf_str_eq(name, CF_STR_LIT("is_pub"))) return field->public;
    if (cf_str_eq(name, CF_STR_LIT("is_mut"))) return field->mutable;
    VType type = option_type(field->type) ? record_of(field->type)->fields[0].type : field->type;
    if (cf_str_eq(name, CF_STR_LIT("is_array"))) return array_type(type);
    if (cf_str_eq(name, CF_STR_LIT("is_map"))) return map_type(type);
    if (cf_str_eq(name, CF_STR_LIT("is_chan"))) return channel_type(type);
    if (cf_str_eq(name, CF_STR_LIT("is_enum"))) return enum_type(type);
    if (cf_str_eq(name, CF_STR_LIT("is_struct")))
        return comptime_struct_type(pointer_type(type) ? single_pointer_target(type) : type);
    if (cf_str_eq(name, CF_STR_LIT("is_alias"))) return alias_type(type) && enum_identity(type) != type;
    if (cf_str_eq(name, CF_STR_LIT("is_option"))) return option_type(field->type);
    if (cf_str_eq(name, CF_STR_LIT("is_shared"))) return field->shared || shared_pointer(type);
    if (cf_str_eq(name, CF_STR_LIT("is_atomic"))) return field->atomic_cell;
    return -1;
}

static VValue comptime_variant_value(VParser *p, VToken name) {
    const VComptimeField *binding = find_comptime_binding(p, name.text);
    if (!binding || !binding->variant) return (VValue){0};
    VValue value = default_value(p, binding->field->type);
    if (integer_width(value.type)) value.numeric_spelling = binding->field->name;
    return value;
}

static VMemberAttributes binding_attributes(const VComptimeField *binding) {
    if (binding->method) return binding->method->attributes;
    if (binding->enum_type) return binding->enum_member.attributes;
    return binding->field->attributes;
}

static VRecord *binding_record_type(VParser *p, const VComptimeField *binding, int at) {
    CfStr name = binding->enum_type ? CF_STR_LIT("EnumData") :
                 binding->method ? CF_STR_LIT("FunctionData") :
                 binding->parameter ? CF_STR_LIT("FunctionParam") :
                 binding->attribute.name.len ? CF_STR_LIT("VAttribute") : CF_STR_LIT("FieldData");
    return metadata_type(p, name, at);
}

static VValue binding_record(VParser *p, const VComptimeField *binding, int at);

static VField reflected_parameter(const VFunction *fn, unsigned index) {
    return (VField){.name = function_parameter_name(fn, index), .type = fn->params[index],
                    .mutable = parameter_bit(fn->mutable_params, index)};
}

static VValue method_parameters(VParser *p, const VFunction *method, int at) {
    VRecord *record = metadata_type(p, CF_STR_LIT("FunctionParam"), at);
    VType type = array_tag(record_tag(record), 0, at);
    unsigned count = method->param_count - 1;
    if (!count) return empty_array(p, type);
    VValue value = reserve_array_literal(p, type, count);
    for (unsigned i = 0; i < count; i++) {
        VField parameter = reflected_parameter(method, i + 1);
        VComptimeField binding = {.field = &parameter, .parameter = true};
        store_array_literal_element(p, value, i, binding_record(p, &binding, at));
    }
    return value;
}

static bool parameter_collection(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("args")) || cf_str_eq(name, CF_STR_LIT("params"));
}

static VType comptime_base_type(VType type);

static VValue binding_property(VParser *p, const VComptimeField *binding, VToken member) {
    if (cf_str_eq(member.text, CF_STR_LIT("attributes")))
        return typed_attributes(p, binding_attributes(binding), member.line, false);
    if (cf_str_eq(member.text, CF_STR_LIT("attrs")))
        return comptime_member_attributes(p, binding_attributes(binding), member.line);
    if (binding->method) {
        if (cf_str_eq(member.text, CF_STR_LIT("name")))
            return literal(p, v_store_string_text(binding->method->name, member.line));
        const VFunction *method = binding->method;
        if (cf_str_eq(member.text, CF_STR_LIT("return_type")))
            return constant(p, VT_INT, reflected_index(method->result));
        if (cf_str_eq(member.text, CF_STR_LIT("is_pub"))) return constant(p, VT_BOOL, method->public);
        if (parameter_collection(member.text)) return method_parameters(p, method, member.line);
        if (cf_str_eq(member.text, CF_STR_LIT("typ"))) {
            VType signature = callback_tag(method->result, method->params, method->param_count,
                                           method->mutable_params, method->variadic, member.line);
            return constant(p, VT_INT, reflected_index(signature));
        }
        if (cf_str_eq(member.text, CF_STR_LIT("location"))) {
            const VFile *file = &p->program->files[method->file];
            char location[PATH_MAX + 32];
            CfStr path = method->body.logical_file;
            if (!path.ptr) path = cf_str_cstr(file->path ? file->path : "");
            snprintf(location, sizeof(location), "%.*s:%u:%u", CF_STR_FMT(path),
                     method->name_line, method->name_column);
            return string_constant(p, location);
        }
        cf_die(member.line, "V: unsupported compile-time method property '%.*s'", CF_STR_FMT(member.text));
    }
    if (binding->enum_type) {
        if (cf_str_eq(member.text, CF_STR_LIT("value"))) {
            VValue value = constant(p, binding->enum_type, binding->enum_member.value);
            value.reflected_enum = true;
            return value;
        }
        if (cf_str_eq(member.text, CF_STR_LIT("name")))
            return literal(p, v_store_string_text(binding->enum_member.name, member.line));
        cf_die(member.line, "V: unsupported compile-time enum property '%.*s'", CF_STR_FMT(member.text));
    }
    const VField *field = binding->field;
    if (cf_str_eq(member.text, CF_STR_LIT("typ")))
        return constant(p, VT_INT, reflected_type_id(field));
    if (cf_str_eq(member.text, CF_STR_LIT("unaliased_typ")))
        return constant(p, VT_INT, reflected_index(comptime_base_type(field->type)));
    if (binding->variant && cf_str_eq(member.text, CF_STR_LIT("name")) && integer_width(field->type))
        return literal(p, v_store_string_text(field->name, member.line));
    if (binding->variant && cf_str_eq(member.text, CF_STR_LIT("name")))
        return type_name_value(p, field->type, member.line);
    if (cf_str_eq(member.text, CF_STR_LIT("name")))
        return literal(p, v_store_string_text(field->name, member.line));
    if (cf_str_eq(member.text, CF_STR_LIT("indirections")))
        return constant(p, VT_BYTE, pointer_depth(field->type) + field->shared);
    int flag = comptime_field_flag(field, member.text);
    if (flag >= 0) return constant(p, VT_BOOL, flag);
    cf_die(member.line, "V: unsupported compile-time field property '%.*s'", CF_STR_FMT(member.text));
}

static VValue binding_record(VParser *p, const VComptimeField *binding, int at) {
    VRecord *record = binding_record_type(p, binding, at);
    if (binding->attribute.name.len) return attribute_record(p, record, binding->attribute, at, false);
    VValue value = new_record(p, record_tag(record));
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        VValue item = binding->enum_type && cf_str_eq(field->name, CF_STR_LIT("value"))
            ? constant(p, field->type, binding->enum_member.value)
            : binding_property(p, binding, (VToken){field->name, V_NAME, at});
        store_field(p, value, field, item);
    }
    return value;
}

/* Reflection keeps the full spelling of .member in one entry. Replay
 * its two tokens when checking the argument against the schema type. */
static VLexer schema_argument(VToken arg) {
    if (arg.kind == '.') arg.text.len = 1;
    return (VLexer){.token = arg, .next = arg.text.ptr + arg.text.len};
}

/* A narrowed selector reads the schema. Passing the attribute itself
 * still produces the original VAttribute metadata. */
static VValue schema_value(VParser *p, const VComptimeField *binding) {
    const VRecord *schema = binding->schema;
    VValue value = default_value(p, schema->type);
    VFieldAttribute attr = binding->attribute;
    for (uint32_t i = 0; i < (attr.group_count ? attr.group_count : 1); i++) {
        VFieldAttribute part = i ? field_attributes.data[attr.group_start + i] : attr;
        VToken argument = part.argument;
        if (!argument.kind) continue;
        int index = part.key.len ? field_index(schema, part.key) : (int)i;
        if (index < 0 || (uint32_t)index >= schema->field_count)
            cf_die(argument.line, "V: invalid argument for attribute '%s'", schema->name);
        const VField *field = &schema->fields[index];
        VLexer resume = p->lex;
        p->lex = schema_argument(argument);
        VValue item = typed_expression(p, 1, field->type);
        p->lex = resume;
        store_field(p, value, field, coerce(p, field->type, item, argument.line, false));
    }
    return value;
}

static VValue comptime_field_value(VParser *p, VToken name) {
    const VComptimeField *binding = find_comptime_binding(p, name.text);
    if (!binding) return (VValue){0};
    if (binding->schema && kind(p) == '.') {
        VValue value = schema_value(p, binding);
        VLexer selector = p->lex;
        v_advance(&selector);
        int index = field_index(binding->schema, selector.token.text);
        if (index < 0) return value;
        v_advance(&selector);
        if (selector.token.kind == '(') return binding_record(p, binding, name.line);
        /* Schema metadata is visible across modules, including fields
         * which are private when accessed on an ordinary instance. */
        p->lex = selector;
        return load_field(p, value, &binding->schema->fields[index]);
    }
    if (kind(p) != '.') return binding_record(p, binding, name.line);
    VLexer member = p->lex;
    v_advance(&member);
    if (binding->attribute.name.len) {
        if (!cf_str_eq(member.token.text, CF_STR_LIT("name"))) return binding_record(p, binding, name.line);
        p->lex = member;
        v_advance(&p->lex);
        VFieldAttribute attr = binding->attribute;
        return literal(p, attr.quoted.kind ? field_attribute_literal(&attr, name.line) :
                          v_store_string_text(attr.name, name.line));
    }
    if (cf_str_eq(member.token.text, CF_STR_LIT("str"))) return binding_record(p, binding, name.line);
    p->lex = member;
    return binding_property(p, binding, expect(p, V_NAME, "a compile-time field property"));
}

static const VFunction *active_comptime_method(const VParser *p) {
    for (const VComptimeField *binding = p->comptime_field; binding; binding = binding->outer)
        if (binding->method) return binding->method;
    return NULL;
}

/* Only a complete comparison has a known result. In particular a
 * following && or || can still depend on runtime values. */
static int reflected_name_guard(const VParser *p) {
    VLexer scan = p->lex;
    if (scan.token.kind != V_NAME || find_local(p, scan.token.text) >= 0) return -1;
    const VComptimeField *binding = find_comptime_binding(p, scan.token.text);
    if (!binding || !binding->method) return -1;
    v_advance(&scan);
    if (scan.token.kind != '.') return -1;
    v_advance(&scan);
    if (!cf_str_eq(scan.token.text, CF_STR_LIT("name"))) return -1;
    v_advance(&scan);
    int op = scan.token.kind;
    if (op != V_EQ && op != V_NE) return -1;
    v_advance(&scan);
    VToken text = scan.token;
    if (text.kind != V_STRING && text.kind != V_RAWSTRING) return -1;
    v_advance(&scan);
    if (scan.token.kind != '{') return -1;
    uint32_t offset = store_v_literal(text);
    bool same = !binary_literal_size(offset) && cf_str_eq(binding->method->name, cf_str_cstr(g_cf.str_pool + offset));
    return same == (op == V_EQ);
}

/* A runtime guard can choose between calls of different arities. When the
 * sole statement in an arm ends in an incompatible call, omit the entire
 * statement (including an append or assignment using the return value).
 * Leave nested blocks and other statements to their own lowering. */
static bool incompatible_method_arm(const VParser *p) {
    const VFunction *method = active_comptime_method(p);
    if (!method || kind(p) != '{') return false;
    VLexer scan = p->lex;
    v_advance(&scan);
    if (scan.token.kind != V_NAME && scan.token.kind != V_RETURN) return false;
    while (scan.token.kind && scan.token.kind != '}') {
        int k = scan.token.kind;
        if (k == ';' || k == '{') return false;
        if (k == '(' || k == '[') {
            if (!v_skip_group(&scan, k)) return false;
        } else {
            v_advance(&scan);
            if (k == '.' && cf_str_eq(scan.token.text, CF_STR_LIT("$method"))) break;
        }
        if (scan.newline_before) return false;
    }
    if (scan.token.kind != '$') return false;
    v_advance(&scan);
    if (scan.token.kind != '(') return false;
    v_advance(&scan);
    unsigned supplied = 0;
    while (scan.token.kind && scan.token.kind != ')') {
        if (scan.token.kind == V_INCLUSIVE || scan.token.kind == ',') return false;
        supplied++;
        while (scan.token.kind && scan.token.kind != ',' && scan.token.kind != ')') {
            int k = scan.token.kind;
            if (k == '(' || k == '[' || k == '{') {
                if (!v_skip_group(&scan, k)) return false;
            } else if (k == '}' || k == ':' || k == ';') return false;
            else v_advance(&scan);
        }
        if (scan.token.kind == ',') v_advance(&scan);
    }
    if (scan.token.kind != ')') return false;
    v_advance(&scan);
    if (scan.token.kind == ';') v_advance(&scan);
    if (scan.token.kind != '}') return false;
    unsigned fixed = method->param_count - 1 - method->variadic;
    if (supplied > fixed) return !method->variadic;
    for (unsigned i = supplied + 1; i <= fixed; i++) {
        VRecord *record = argument_record(method->params[i]);
        if (!option_type(method->params[i]) && !(record && record->params)) return true;
    }
    return false;
}

static VToken reflected_method_selector(const VParser *p, VToken token) {
    if (token.kind != '$' || token.text.len <= 1) return (VToken){0};
    if (!cf_str_eq(token.text, CF_STR_LIT("$method"))) {
        CfStr name = cf_str_between(token.text.ptr + 1, token.text.ptr + token.text.len);
        int id = find_local(p, name);
        if (id < 0 || !p->locals[id].literal_path) return (VToken){0};
        uint32_t offset = p->locals[id].literal_path - 1;
        if (binary_literal_size(offset)) cf_die(token.line, "V: invalid compile-time method name");
        return (VToken){cf_str_cstr(g_cf.str_pool + offset), V_NAME, token.line};
    }
    const VFunction *method = active_comptime_method(p);
    if (method) return (VToken){method->name, V_NAME, token.line};
    cf_die(token.line, "V: $method requires a compile-time method loop");
}

static VToken reflected_selector(const VParser *p, VLexer *lex, const VField **declared) {
    VLexer after = *lex;
    if (after.token.kind != '$') return (VToken){0};
    int at = after.token.line;
    v_advance(&after);
    if (after.token.kind != '(') return (VToken){0};
    v_advance(&after);
    if (after.token.kind != V_NAME) return (VToken){0};
    const VComptimeField *binding = find_comptime_binding(p, after.token.text);
    if (!binding || (!binding->field && !binding->method)) return (VToken){0};
    v_advance(&after);
    if (after.token.kind == '.') {
        v_advance(&after);
        if (!cf_str_eq(after.token.text, CF_STR_LIT("name"))) return (VToken){0};
        v_advance(&after);
    } else if (!binding->method) return (VToken){0};
    if (after.token.kind != ')') return (VToken){0};
    v_advance(&after);
    *lex = after;
    if (declared) *declared = binding->field;
    return (VToken){binding->method ? binding->method->name : binding->field->name, V_NAME, at};
}

static VToken field_selector(VParser *p, const char *what, const VField **declared) {
    if (kind(p) != '$') return expect_member_name(p, what);
    VToken member = reflected_selector(p, &p->lex, declared);
    if (!member.kind) cf_die(line(p), "V: expected a compile-time field name in member selector");
    return member;
}

static VType comptime_base_type(VType type) {
    while (alias_type(type) && enum_identity(type) != type)
        type = alias_of(type)->aliased;
    return type;
}

static bool comptime_struct_type(VType type) {
    return type != VT_ARRAY_VIEW && record_type(type) && !record_of(type)->is_union &&
           !sum_type(type) && !option_type(type) && !interface_type(type) && !map_type(type) && !tuple_type(type);
}

static bool comptime_type_group(VType type, VToken group) {
    VType base = comptime_base_type(type);
    CfStr name = group.text;
    if (cf_str_eq(name, CF_STR_LIT("$shared"))) return false;
    if (cf_str_eq(name, CF_STR_LIT("$alias"))) return alias_type(type) && enum_identity(type) != type;
    if (cf_str_eq(name, CF_STR_LIT("$enum"))) return enum_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$int"))) return integer_width(base) != 0;
    if (cf_str_eq(name, CF_STR_LIT("$float"))) return floating(base);
    if (cf_str_eq(name, CF_STR_LIT("$string"))) return base == VT_STRING;
    if (cf_str_eq(name, CF_STR_LIT("$option"))) return option_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$sumtype"))) return sum_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$map"))) return map_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$function"))) return callback_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$voidptr"))) return base == VT_POINTER;
    if (cf_str_eq(name, CF_STR_LIT("$pointer"))) return base != VT_NIL && c_pointer(base);
    if (cf_str_eq(name, CF_STR_LIT("$interface"))) return base == VT_ERROR || interface_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$array"))) return base == VT_ARRAY_VIEW || array_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$array_fixed"))) return array_type(base) && array_of(base).length;
    if (cf_str_eq(name, CF_STR_LIT("$array_dynamic")))
        return base == VT_ARRAY_VIEW || (array_type(base) && !array_of(base).length);
    if (cf_str_eq(name, CF_STR_LIT("$struct"))) return comptime_struct_type(base);
    cf_die(group.line, "V: unsupported compile-time type group '%.*s'", CF_STR_FMT(name));
}

static bool comptime_implements(VParser *p, VType type, VType interface) {
    const VRecord *required = record_of(interface);
    VType receiver = interface_tag(type);
    VType base = comptime_base_type(receiver);
    if (base == VT_VOID || option_type(base)) return false;
    for (uint32_t i = 0; i < required->field_count; i++) {
        const VField *method = &required->fields[i];
        if (interface_type(base)) {
            if (!interface_member_match(record_of(base), method)) return false;
            continue;
        }
        if (method->interface_field) {
            VField actual;
            if (!implementation_field(base, method, &actual, line(p))) return false;
            continue;
        }
        int module = method_module(receiver);
        if (module >= 0 && implementation_method(p, receiver, (uint16_t)module, method, NULL, false) >= 0)
            continue;
        module = method_module(base);
        if (base == receiver || module < 0 || implementation_method(p, base, (uint16_t)module, method, NULL, false) < 0)
            return false;
    }
    return true;
}

static unsigned pointer_depth(VType type) {
    if (option_type(type)) type = record_of(type)->fields[0].type;
    if (result_type(type)) type = result_payload_type(type);
    unsigned depth = 0;
    while (pointer_type(type)) {
        const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        depth += pointer->depth;
        type = pointer->target;
    }
    return depth + (underlying(type) == VT_C_STRING);
}

static bool static_comparison(int kind);
static VStaticValue compare_static_values(VStaticValue left, VStaticValue right, VToken op);

static VStaticValue comptime_text(CfStr text, int at) {
    return (VStaticValue){.type = VT_STRING, .value.string = v_store_string_text(text, at)};
}

static VStaticValue comptime_binding_name(const VComptimeField *binding, int at) {
    if (binding->attribute.quoted.kind)
        return (VStaticValue){.type = VT_STRING, .value.string = store_v_literal(binding->attribute.quoted)};
    CfStr name = binding->method ? binding->method->name :
                 binding->field ? binding->field->name :
                 binding->enum_type ? binding->enum_member.name : binding->attribute.name;
    return comptime_text(name, at);
}

static VStaticValue comptime_scalar(VParser *p) {
    VToken start = token(p);
    if (start.kind == V_NAME) {
        int id = p->core ? find_local(p, start.text) : -1;
        if (id >= 0) {
            const VLocal *local = &p->locals[id];
            v_advance(&p->lex);
            if (local->literal_path)
                return (VStaticValue){.type = VT_STRING, .value.string = local->literal_path - 1};
            if (local->constant_index)
                return (VStaticValue){.type = local->type, .value.integer = g_cf.consts[local->constant_index - 1]};
            cf_die(start.line, "V: '%.*s' is not a compile-time value", CF_STR_FMT(start.text));
        }
        if (cf_str_eq(start.text, CF_STR_LIT("c_std"))) {
            v_advance(&p->lex);
            return comptime_text(CF_STR_LIT("gnu11"), start.line);
        }
        const VComptimeField *binding = find_comptime_binding(p, start.text);
        if (binding) {
            v_advance(&p->lex);
            expect(p, '.', "'.' before compile-time member");
            VToken member = expect(p, V_NAME, "a compile-time member");
            if (cf_str_eq(member.text, CF_STR_LIT("name")))
                return comptime_binding_name(binding, member.line);
            if (binding->enum_type && cf_str_eq(member.text, CF_STR_LIT("value")))
                return (VStaticValue){.type = underlying(binding->enum_type), .value.integer = binding->enum_member.value};
            if (binding->method && cf_str_eq(member.text, CF_STR_LIT("return_type")))
                return (VStaticValue){.type = VT_INT, .value.integer = reflected_index(binding->method->result)};
            if (binding->field && cf_str_eq(member.text, CF_STR_LIT("typ")))
                return (VStaticValue){.type = VT_INT, .value.integer = reflected_type_id(binding->field)};
            cf_die(member.line, "V: unsupported compile-time member '%.*s'", CF_STR_FMT(member.text));
        }
    }
    bool saving = p->saving_static, scanning = p->scanning_static;
    p->saving_static = true;
    p->scanning_static = false;
    VStaticValue value = parse_static_expression(p, CF_STR_LIT("compile-time operand"), precedence(V_EQ) + 1);
    p->scanning_static = scanning;
    p->saving_static = saving;
    return value;
}

/* Fold literal string chains without routing them through a runtime getter.
 * Do not retain pointers into the literal pool across allocations. */
static bool fold_string_chain(VParser *p, VStaticValue *value) {
    VLexer cursor = p->lex;
    VStaticValue result = *value;
    while ((cursor.token.kind == '.' || cursor.token.kind == '[') && result.type == VT_STRING) {
        if (cursor.token.kind == '[') {
            if (binary_literal_size(result.value.string)) return false;
            size_t n = strlen(g_cf.str_pool + result.value.string), lo = 0, hi = n;
            v_advance(&cursor);
            if (cursor.token.kind == V_INTEGER) {
                lo = signed_integer_literal(cursor.token, false, VT_INT);
                v_advance(&cursor);
            }
            if (cursor.token.kind != V_RANGE) return false;
            v_advance(&cursor);
            if (cursor.token.kind == V_INTEGER) {
                hi = signed_integer_literal(cursor.token, false, VT_INT);
                v_advance(&cursor);
            }
            if (cursor.token.kind != ']' || lo > hi || hi > n) return false;
            v_advance(&cursor);
            uint32_t out = cf_reserve_literal(hi - lo + 1);
            memcpy(g_cf.str_pool + out, g_cf.str_pool + result.value.string + lo, hi - lo);
            g_cf.str_pool[out + hi - lo] = 0;
            result.value.string = out;
            continue;
        }
        v_advance(&cursor);
        VToken method = cursor.token;
        CfStr name = method.text;
        v_advance(&cursor);
        if (cf_str_eq(name, CF_STR_LIT("len"))) {
            uint32_t length = binary_literal_size(result.value.string);
            result = (VStaticValue){.type = VT_INT, .value.integer =
                length ? length : strlen(g_cf.str_pool + result.value.string)};
            break;
        }
        if (cursor.token.kind != '(' || binary_literal_size(result.value.string)) return false;
        v_advance(&cursor);
        uint32_t argument = 0;
        bool has_arg = cursor.token.kind != ')';
        if (has_arg) {
            if (cursor.token.kind == V_NAME && p->core) {
                int id = find_local(p, cursor.token.text);
                if (id < 0 || !p->locals[id].literal_path) return false;
                argument = p->locals[id].literal_path - 1;
            } else {
                if (cursor.token.kind != V_STRING && cursor.token.kind != V_RAWSTRING) return false;
                argument = store_v_literal(cursor.token);
            }
            if (binary_literal_size(argument)) return false;
            v_advance(&cursor);
        }
        if (cursor.token.kind != ')') return false;
        v_advance(&cursor);
        const char *s = g_cf.str_pool + result.value.string;
        const char *arg = has_arg ? g_cf.str_pool + argument : "";
        size_t n = strlen(s), m = strlen(arg), begin = 0, end = n;
        bool upper = cf_str_eq(name, CF_STR_LIT("to_upper"));
        bool lower = cf_str_eq(name, CF_STR_LIT("to_lower"));
        VStringTrim trim = string_trim_method(name);
        if (upper || lower) {
            if (has_arg) return false;
            /* Runtime case conversion handles Unicode mappings. */
            for (size_t i = 0; i < n; i++)
                if ((unsigned char)s[i] >= 0x80) return false;
            uint32_t out = cf_reserve_literal(n + 1);
            for (size_t i = 0; i < n; i++) {
                unsigned char c = g_cf.str_pool[result.value.string + i];
                g_cf.str_pool[out + i] = upper ? toupper(c) : tolower(c);
            }
            g_cf.str_pool[out + n] = 0;
            result.value.string = out;
            continue;
        }
        if (has_arg && cf_str_eq(name, CF_STR_LIT("trim_string_left"))) {
            if (m <= n && !memcmp(s, arg, m)) begin = m;
        } else if (trim) {
            if (has_arg == !!(trim & V_TRIM_SPACE)) return false;
            const char *set = has_arg ? arg : " \t\n\v\f\r";
            /* Multibyte cutsets require the runtime's rune decoding,
             * including its handling of malformed UTF-8 in the input. */
            for (const unsigned char *c = (const unsigned char *)set; *c; c++)
                if (*c >= 0x80) return false;
            if (trim & V_TRIM_LEFT) while (begin < end && strchr(set, s[begin])) begin++;
            if (trim & V_TRIM_RIGHT) while (end > begin && strchr(set, s[end - 1])) end--;
        } else if (!has_arg) return false;
        else if (cf_str_eq(name, CF_STR_LIT("count"))) {
            int64_t count = 0;
            if (m) for (const char *q = s; (q = strstr(q, arg)); q += m) count++;
            result = (VStaticValue){.type = VT_INT, .value.integer = count};
            break;
        } else if (cf_str_eq(name, CF_STR_LIT("starts_with")) || cf_str_eq(name, CF_STR_LIT("ends_with")) ||
                   cf_str_eq(name, CF_STR_LIT("contains"))) {
            bool yes = cf_str_eq(name, CF_STR_LIT("contains")) ? strstr(s, arg) != NULL :
                m <= n && !memcmp(s + (cf_str_eq(name, CF_STR_LIT("ends_with")) ? n - m : 0), arg, m);
            result = (VStaticValue){.type = VT_BOOL, .value.integer = yes};
            break;
        } else {
            bool after = cf_str_eq(name, CF_STR_LIT("all_after")) || cf_str_eq(name, CF_STR_LIT("all_after_first")) ||
                         cf_str_eq(name, CF_STR_LIT("all_after_last"));
            bool last = cf_str_eq(name, CF_STR_LIT("all_before_last")) || cf_str_eq(name, CF_STR_LIT("all_after_last"));
            if (!after && !last && !cf_str_eq(name, CF_STR_LIT("all_before"))) return false;
            const char *hit = m ? strstr(s, arg) : NULL;
            if (last && hit) {
                const char *next;
                while ((next = strstr(hit + 1, arg))) hit = next;
            }
            if (hit && after) begin = (size_t)(hit - s) + m;
            else if (hit) end = (size_t)(hit - s);
        }
        uint32_t out = cf_reserve_literal(end - begin + 1);
        memcpy(g_cf.str_pool + out, g_cf.str_pool + result.value.string + begin, end - begin);
        g_cf.str_pool[out + end - begin] = 0;
        result.value.string = out;
    }
    *value = result;
    p->lex = cursor;
    return true;
}

static bool attribute_contains(VMemberAttributes attrs, uint32_t text, int at) {
    for (uint32_t i = 0; i < attrs.count; i++) {
        uint32_t item = field_attribute_literal(&field_attributes.data[attrs.start + i], at);
        if (!strcmp(g_cf.str_pool + item, g_cf.str_pool + text)) return true;
    }
    return false;
}

static bool comptime_scalar_condition(VParser *p, VStaticValue lhs) {
    if (lhs.type == VT_STRING && (kind(p) == V_IN || kind(p) == V_NOT_IN)) {
        bool negate = kind(p) == V_NOT_IN;
        v_advance(&p->lex);
        if (take(p, '[')) {
            bool found = false;
            while (!take(p, ']')) {
                VStaticValue item = comptime_scalar(p);
                if (item.type != VT_STRING) cf_die(line(p), "V: expected a string in membership list");
                found |= !literal_order(lhs.value.string, item.value.string);
                if (!take(p, ',') && kind(p) != ']') cf_die(line(p), "V: expected ',' or ']'");
            }
            return found != negate;
        }
        if (kind(p) == V_NAME && p->core && find_local(p, token(p).text) >= 0 && peek(p) != '.') {
            VStaticValue haystack = comptime_scalar(p);
            if (haystack.type != VT_STRING || binary_literal_size(haystack.value.string) ||
                binary_literal_size(lhs.value.string)) cf_die(line(p), "V: expected compile-time text");
            return (strstr(g_cf.str_pool + haystack.value.string, g_cf.str_pool + lhs.value.string) != NULL) != negate;
        }
        VToken name = expect(p, V_NAME, "a compile-time member");
        const VComptimeField *binding = find_comptime_binding(p, name.text);
        expect(p, '.', "'.' before attrs");
        VToken member = expect(p, V_NAME, "attrs");
        if (!binding || !(binding->method || binding->field || binding->enum_type) ||
            !cf_str_eq(member.text, CF_STR_LIT("attrs")))
            cf_die(member.line, "V: expected member attributes");
        return attribute_contains(binding_attributes(binding), lhs.value.string, name.line) != negate;
    }
    if (lhs.type == VT_STRING && (kind(p) == '.' || kind(p) == '[')) fold_string_chain(p, &lhs);
    VToken op = token(p);
    if (!static_comparison(op.kind)) {
        if (lhs.type != VT_BOOL) cf_die(op.line, "V: expected a compile-time comparison");
        return lhs.value.integer != 0;
    }
    v_advance(&p->lex);
    VStaticValue rhs = comptime_scalar(p);
    return compare_static_values(lhs, rhs, op).value.integer != 0;
}

static bool comptime_integer_comparison(VParser *p, VStaticValue lhs) {
    VToken relation = token(p);
    if (relation.kind != V_EQ && relation.kind != V_NE && relation.kind != '<' && relation.kind != '>' &&
        relation.kind != V_LE && relation.kind != V_GE)
        cf_die(relation.line, "V: expected a compile-time comparison");
    v_advance(&p->lex);
    VStaticValue rhs = parse_static_expression(p, CF_STR_LIT("compile-time comparison"), precedence(V_EQ) + 1);
    if (!integer_width(underlying(lhs.type)) || !integer_width(underlying(rhs.type)))
        cf_die(relation.line, "V: expected integer comparison operands");
    bool lhs_negative = !unsigned_integer(underlying(lhs.type)) && lhs.value.integer < 0;
    bool rhs_negative = !unsigned_integer(underlying(rhs.type)) && rhs.value.integer < 0;
    uint64_t a = (uint64_t)lhs.value.integer, b = (uint64_t)rhs.value.integer;
    int order = (a > b) - (a < b);
    if (lhs_negative != rhs_negative) order = lhs_negative ? -1 : 1;
    switch (relation.kind) {
    case V_EQ: return order == 0;
    case V_NE: return order != 0;
    case '<': return order < 0;
    case '>': return order > 0;
    case V_LE: return order <= 0;
    default: return order >= 0;
    }
}

static VType comptime_subject_type(VParser *p, VToken subject) {
    int local = find_local(p, subject.text);
    VType type = p->comptime_frame ? comptime_local_value(p, subject.text).type : VT_VOID;
    if (!type && local >= 0 && p->narrowing && sum_type(p->locals[local].type))
        type = narrowed_local_type(p->narrowing, local);
    if (!type) type = local >= 0 ? p->locals[local].type : bound_type(p, subject.text);
    if (!type) type = builtin_type(subject);
    if (!type)
        cf_die(subject.line, "V: unknown compile-time type or variable '%.*s'", CF_STR_FMT(subject.text));
    return type;
}

static VType comptime_type_property(VType type, VToken member) {
    if (cf_str_eq(member.text, CF_STR_LIT("unaliased_typ"))) return comptime_base_type(type);
    if (cf_str_eq(member.text, CF_STR_LIT("typ")) || cf_str_eq(member.text, CF_STR_LIT("idx"))) return type;
    if (cf_str_eq(member.text, CF_STR_LIT("payload_type"))) {
        if (option_type(type)) return record_of(type)->fields[0].type;
        return result_type(type) ? result_payload_type(type) : VT_VOID;
    }
    if (cf_str_eq(member.text, CF_STR_LIT("element_type")))
        return array_type(type) ? array_of(type).element : VT_VOID;
    if (cf_str_eq(member.text, CF_STR_LIT("key_type")) || cf_str_eq(member.text, CF_STR_LIT("value_type")))
        return map_type(type) ? array_of(record_of(type)->fields[member.text.ptr[0] == 'v'].type).element : VT_VOID;
    if (!cf_str_eq(member.text, CF_STR_LIT("pointee_type")))
        cf_die(member.line, "V: unsupported compile-time type property '%.*s'", CF_STR_FMT(member.text));
    if (option_type(type)) type = record_of(type)->fields[0].type;
    if (result_type(type)) type = result_payload_type(type);
    if (underlying(type) == VT_C_STRING)
        return builtin_type((VToken){.text = CF_STR_LIT("char")});
    if (!pointer_type(type)) return VT_VOID;
    VPointerType pointer = pointer_types.data[underlying(type) - VT_POINTER_BASE];
    if (pointer.depth == 1) return pointer.target;
    if (pointer.target) return typed_pointer_tag(pointer.target, pointer.depth - 1, member.line);
    bool foreign = !strncmp(pointer.name + pointer.depth, "C.", 2);
    VToken name = {.text = cf_str_cstr(pointer.name + pointer.depth + (foreign ? 2 : 0)), .line = member.line};
    return pointer_tag(name, pointer.depth - 1, foreign, VT_VOID);
}

static bool attribute_matches(VFieldAttribute attribute, VType expected) {
    if (attribute.quoted.kind || !record_type(expected)) return false;
    const VRecord *schema = record_of(expected);
    if (schema->module != attribute.module || !cf_str_eq(attribute.name, cf_str_cstr(schema->name))) return false;
    for (uint32_t i = 0; i < schema->attributes.count; i++) {
        const VFieldAttribute *marker = &field_attributes.data[schema->attributes.start + i];
        if (cf_str_eq(marker->name, CF_STR_LIT("attribute"))) return true;
    }
    return false;
}

/* A method type test compares the bound signature, without the receiver. */
static bool comptime_method_matches(VParser *p, const VFunction *method, int at) {
    bool negate = kind(p) == V_NOT_IS;
    v_advance(&p->lex);
    VType expected = parse_type(p);
    VType full = callback_tag(method->result, method->params, method->param_count,
                              method->mutable_params, method->variadic, at);
    VType bound = bound_callback_type(*callback_of(full), at);
    return compatible_callback(bound, expected, 0) != negate;
}

static bool comptime_type_condition(VParser *p, VToken subject, VSchemaGuard *guard) {
    const VComptimeField *binding = find_comptime_binding(p, subject.text);
    if (binding && binding->method && (kind(p) == V_IS || kind(p) == V_NOT_IS))
        return comptime_method_matches(p, binding->method, subject.line);
    if (binding && binding->attribute.name.len && (kind(p) == V_IS || kind(p) == V_NOT_IS)) {
        bool negate = kind(p) == V_NOT_IS;
        v_advance(&p->lex);
        VType expected = parse_type(p);
        bool matches = attribute_matches(binding->attribute, expected);
        if (matches) *guard = (VSchemaGuard){.binding = binding, .schema = record_of(expected)};
        return matches != negate;
    }
    const VField *field = binding ? binding->field : NULL;
    if (binding && kind(p) == '.') {
        VLexer member = p->lex;
        v_advance(&member);
        if (binding->schema && field_index(binding->schema, member.token.text) >= 0) {
            int index = field_index(binding->schema, member.token.text);
            VFieldAttribute attr = binding->attribute;
            for (uint32_t i = 0; i < (attr.group_count ? attr.group_count : 1); i++) {
                VFieldAttribute part = i ? field_attributes.data[attr.group_start + i] : attr;
                if (!part.argument.kind || (part.key.len ? !cf_str_eq(part.key, member.token.text) : i != (uint32_t)index))
                    continue;
                VToken arg = part.argument;
                p->lex = schema_argument(arg);
                VStaticValue value = comptime_scalar(p);
                p->lex = member;
                v_advance(&p->lex);
                return comptime_scalar_condition(p, value);
            }
        }
        if (binding->attribute.name.len && cf_str_eq(member.token.text, CF_STR_LIT("has_arg"))) {
            p->lex = member;
            v_advance(&p->lex);
            return comptime_scalar_condition(p, (VStaticValue){.type = VT_BOOL,
                .value.integer = binding->attribute.argument.kind != 0});
        }
        if (binding->enum_type && cf_str_eq(member.token.text, CF_STR_LIT("value"))) {
            p->lex = member;
            v_advance(&p->lex);
            VStaticValue value = {.type = underlying(binding->enum_type), .value.integer = binding->enum_member.value};
            return comptime_scalar_condition(p, value);
        }
        if ((field || binding->method || binding->enum_type) && cf_str_eq(member.token.text, CF_STR_LIT("attrs"))) {
            VMemberAttributes attrs = binding_attributes(binding);
            p->lex = member;
            v_advance(&p->lex);
            if (take(p, '[')) {
                VStaticValue index = comptime_scalar(p);
                expect(p, ']', "']' after attribute index");
                if (!integer_width(underlying(index.type))) cf_die(subject.line, "V: expected integer attribute index");
                uint32_t text = (uint64_t)index.value.integer < attrs.count
                    ? field_attribute_literal(&field_attributes.data[attrs.start + index.value.integer], subject.line)
                    : v_store_string_text(CF_STR_LIT(""), subject.line);
                return comptime_scalar_condition(p, (VStaticValue){.type = VT_STRING, .value.string = text});
            }
            expect(p, '.', "'.' after attrs");
            VToken op = expect(p, V_NAME, "an attribute operation");
            if (cf_str_eq(op.text, CF_STR_LIT("len")))
                return comptime_scalar_condition(p, (VStaticValue){.type = VT_INT, .value.integer = attrs.count});
            if (!cf_str_eq(op.text, CF_STR_LIT("contains"))) cf_die(op.line, "V: unknown attribute operation");
            expect(p, '(', "'(' after contains");
            VStaticValue text = comptime_scalar(p);
            expect(p, ')', "')' after contains argument");
            if (text.type != VT_STRING) cf_die(op.line, "V: expected string attribute");
            bool found = attribute_contains(attrs, text.value.string, op.line);
            return comptime_scalar_condition(p, (VStaticValue){.type = VT_BOOL, .value.integer = found});
        }
        if (cf_str_eq(member.token.text, CF_STR_LIT("name"))) {
            p->lex = member;
            v_advance(&p->lex);
            return comptime_scalar_condition(p, comptime_binding_name(binding, subject.line));
        }
    }
    if (!binding && kind(p) == '.' && p->core) {
        int id = find_local(p, subject.text);
        if (id >= 0 && p->locals[id].literal_path) {
            VStaticValue text = {.type = VT_STRING, .value.string = p->locals[id].literal_path - 1};
            if (fold_string_chain(p, &text)) return comptime_scalar_condition(p, text);
        }
    }
    if (!binding && kind(p) == '.' && (!p->core || find_local(p, subject.text) < 0)) {
        const VConstant *constant = find_constant(current_module(p), subject.text);
        if (constant && constant->type == VT_STRING && !runtime_constant(constant))
            return comptime_scalar_condition(p, (VStaticValue){.type = VT_STRING, .value = constant->value});
    }
    VType type;
    if (cf_str_eq(subject.text, CF_STR_LIT("typeof")) && take(p, '[')) {
        type = parse_type(p);
        expect(p, ']', "']' after typeof type");
        expect(p, '(', "'(' after typeof type");
        expect(p, ')', "')' after typeof type");
    } else if (binding && binding->method) {
        expect(p, '.', "'.' before compile-time method property");
        VToken member = expect(p, V_NAME, "a compile-time method property");
        if (cf_str_eq(member.text, CF_STR_LIT("is_pub")))
            return comptime_scalar_condition(p, (VStaticValue){.type = VT_BOOL, .value.integer = binding->method->public});
        if (cf_str_eq(member.text, CF_STR_LIT("typ")) && (kind(p) == V_IS || kind(p) == V_NOT_IS))
            return comptime_method_matches(p, binding->method, member.line);
        if (parameter_collection(member.text) && take(p, '[')) {
            VStaticValue index = parse_static_value(p, member.text);
            expect(p, ']', "']' after method parameter index");
            expect(p, '.', "'.' after method parameter");
            VToken prop = expect(p, V_NAME, "a method parameter property");
            if (!cf_str_eq(prop.text, CF_STR_LIT("typ")) || !integer_width(index.type))
                cf_die(prop.line, "V: expected method parameter type");
            uint64_t n = index.value.integer;
            type = n < binding->method->param_count - 1u ? binding->method->params[n + 1] : VT_VOID;
        } else {
            if (!cf_str_eq(member.text, CF_STR_LIT("return_type")))
                cf_die(member.line, "V: unsupported compile-time method property '%.*s'", CF_STR_FMT(member.text));
            type = binding->method->result;
        }
    } else if (field && take(p, '.')) {
        VToken member = expect(p, V_NAME, "a compile-time field property");
        int flag = comptime_field_flag(field, member.text);
        if (flag >= 0)
            return comptime_scalar_condition(p, (VStaticValue){.type = VT_BOOL, .value.integer = flag});
        if (cf_str_eq(member.text, CF_STR_LIT("indirections")))
            return comptime_integer_comparison(p, (VStaticValue){.type = VT_INT, .value.integer = pointer_depth(field->type)});
        type = comptime_type_property(field->type, member);
    } else {
        type = field ? field->type : comptime_subject_type(p, subject);
    }
    bool instance = !binding && p->core && find_local(p, subject.text) >= 0;
    while (take(p, '.')) {
        VToken member = expect(p, V_NAME, "a compile-time type property");
        VType receiver = method_receiver_type(type);
        VField selected;
        const VRecord *owner = instance && record_type(receiver)
            ? select_field(record_of(receiver), member, &selected) : NULL;
        if (owner) {
            check_field_access(p, owner, &selected, member.line);
            type = selected.type;
            continue;
        }
        instance = false;
        if (cf_str_eq(member.text, CF_STR_LIT("indirections")))
            return comptime_integer_comparison(p, (VStaticValue){.type = VT_INT, .value.integer = pointer_depth(type)});
        type = comptime_type_property(type, member);
    }
    if (static_comparison(kind(p)))
        return comptime_scalar_condition(p, (VStaticValue){.type = VT_INT, .value.integer = reflected_index(type)});
    if (kind(p) == V_IN || kind(p) == V_NOT_IN) {
        bool negate = kind(p) == V_NOT_IN, match = false;
        v_advance(&p->lex);
        expect(p, '[', "'[' before compile-time type list");
        do {
            VToken item = token(p);
            if (item.kind == '$' || item.kind == V_CT_STRUCT) {
                v_advance(&p->lex);
                match |= comptime_type_group(type, item);
            } else if (cf_str_eq(item.text, CF_STR_LIT("map")) && peek(p) != '[') {
                v_advance(&p->lex);
                match |= map_type(type);
            } else {
                VType expected = parse_type(p);
                match |= comptime_base_type(type) == comptime_base_type(expected);
            }
        } while (take(p, ',') && kind(p) != ']');
        expect(p, ']', "']' after compile-time type list");
        return match != negate;
    }
    bool negate = take(p, V_NOT_IS);
    if (!negate) expect(p, V_IS, "'is' or '!is' in compile-time type check");
    bool matches;
    VToken target = token(p);
    if (!negate && target.kind == '&' && peek(p) == V_NAME && p->bindings) {
        VLexer name = p->lex;
        v_advance(&name);
        CfStr key = name.token.text;
        if (key.len == 1 && key.ptr[0] >= 'A' && key.ptr[0] <= 'Z' &&
            !bound_type(p, key) && !find_record(current_module(p), key)) {
            p->lex = name;
            v_advance(&p->lex);
            if (!pointer_type(type)) return false;
            VType inner = pointer_types.data[underlying(type) - VT_POINTER_BASE].pointee;
            if (!inner) return false;
            VTypeBindings bindings = type_bindings.data[p->bindings - 1];
            unsigned i = bindings.params.count;
            if (i >= sizeof(bindings.types) / sizeof(bindings.types[0]))
                cf_die(target.line, "V: too many generic type bindings");
            bindings.params.names[i] = key;
            bindings.types[i] = inner;
            bindings.params.count++;
            guard->types = save_type_bindings(&bindings, target.line);
            return true;
        }
    }
    if (target.kind == V_NAME && cf_str_eq(target.text, CF_STR_LIT("void"))) {
        v_advance(&p->lex);
        matches = type == VT_BOUND_VOID;
    } else if (target.kind == '$' || target.kind == V_CT_STRUCT) {
        v_advance(&p->lex);
        matches = cf_str_eq(target.text, CF_STR_LIT("$shared")) && field
            ? comptime_field_flag(field, CF_STR_LIT("is_shared")) : comptime_type_group(type, target);
    } else {
        VType expected = parse_type(p);
        while (take(p, '.'))
            expected = comptime_type_property(expected, expect(p, V_NAME, "a compile-time type property"));
        expected = comptime_base_type(expected);
        matches = expected && (comptime_base_type(type) == expected ||
                  (interface_type(expected) && comptime_implements(p, type, expected)));
    }
    return matches != negate;
}

static VType comptime_match_subject(VParser *p) {
    VToken name = expect(p, V_NAME, "a compile-time match subject");
    const VField *field = find_comptime_field(p, name.text);
    VType type = field ? field->type : comptime_subject_type(p, name);
    while (take(p, '.')) {
        if (field && kind(p) == '$') {
            const VField *selected = NULL;
            field_selector(p, "a reflected field", &selected);
            if (selected != field) cf_die(name.line, "V: mismatched reflected field selector");
        } else type = comptime_type_property(type, expect(p, V_NAME, "a compile-time type property"));
    }
    return type;
}

static VType comptime_default_type(VParser *p, int at) {
    expect(p, '(', "'(' before a compile-time type");
    VType type;
    if (kind(p) == V_NAME && peek(p) == '.' &&
        (bound_type(p, token(p).text) || find_comptime_field(p, token(p).text)))
        type = comptime_match_subject(p);
    else type = parse_type(p);
    if (array_type(type) && take(p, '{')) expect(p, '}', "'}' after empty array constructor");
    expect(p, ')', "')' after compile-time type");
    if (!type || result_type(type)) cf_die(at, "V: expected a concrete value type");
    return type;
}

static VValue comptime_default(VParser *p, bool allocate, int at) {
    VType type = comptime_default_type(p, at);
    VValue value = default_value(p, type);
    if (!allocate) return value;
    VType pointer = typed_pointer_tag(type, 1, at);
    VValue storage;
    if (record_type(type)) storage = retain_record_storage(p, value, at);
    else if (array_type(type)) storage = transfer_array(p, value, application_allocations(p, at), V_RECORD_CLONE, true);
    else if (underlying(type) == VT_STRING) return allocate_string_reference(p, value, pointer, at);
    else {
        storage = allocate_application(p, constant(p, VT_USIZE, cf_type_size(abi_type(type))),
                                       storage_alignment(type), "$new", at);
        store_field(p, storage, &(VField){.type = type}, value);
    }
    storage.type = pointer;
    return storage;
}

static bool comptime_branch(VParser *p, VJoin *join, bool file_scope) {
    if (!file_scope) return block(p, join);
    expect(p, '{', "'{' before declarations");
    register_declarations(p, false);
    expect(p, '}', "'}' after declarations");
    return false;
}

static bool comptime_scalar_start(VParser *p) {
    if (kind(p) != V_NAME)
        return comptime_string_token(kind(p)) || kind(p) == V_CT_DEFINE ||
               kind(p) == V_STRING || kind(p) == V_RAWSTRING || kind(p) == V_INTEGER ||
               kind(p) == V_FLOAT || kind(p) == V_TRUE || kind(p) == V_FALSE || kind(p) == '-';
    if (find_comptime_binding(p, token(p).text)) {
        VLexer member = p->lex;
        v_advance(&member);
        if (member.token.kind != '.') return false;
        v_advance(&member);
        return cf_str_eq(member.token.text, CF_STR_LIT("name"));
    }
    if (peek(p) == '.') return false;
    return (p->core && find_local(p, token(p).text) >= 0) || find_constant(current_module(p), token(p).text);
}

static bool comptime_match(VParser *p, VJoin *join, bool file_scope) {
    enter(p);
    VToken start = token(p);
    VType subject = VT_VOID;
    VStaticValue scalar = {0};
    bool group_subject = start.kind == '$' || start.kind == V_CT_STRUCT;
    if (group_subject) v_advance(&p->lex);
    else if (comptime_scalar_start(p)) {
        int local = start.kind == V_NAME && p->core ? find_local(p, start.text) : -1;
        if (local >= 0) {
            subject = p->locals[local].type;
            if (p->locals[local].literal_path || p->locals[local].constant_index) scalar = comptime_scalar(p);
            else v_advance(&p->lex);
        } else scalar = comptime_scalar(p);
    } else subject = comptime_match_subject(p);
    expect(p, '{', "'{' before compile-time match arms");
    bool chosen = false, terminates = false;
    while (kind(p) && kind(p) != '}') {
        bool otherwise = take(p, V_CT_ELSE);
        bool matches = otherwise;
        if (!otherwise) {
            do {
                if (group_subject) {
                    matches |= comptime_type_group(comptime_match_subject(p), start);
                } else if (scalar.type && comptime_scalar_start(p)) {
                    VStaticValue pattern = comptime_scalar(p);
                    VToken eq = {.kind = V_EQ, .line = start.line};
                    matches |= compare_static_values(scalar, pattern, eq).value.integer != 0;
                } else if (kind(p) == '$' || kind(p) == V_CT_STRUCT) {
                    VToken group = token(p);
                    v_advance(&p->lex);
                    matches |= comptime_type_group(subject, group);
                } else {
                    VType pattern = parse_type(p);
                    matches |= subject == pattern || subject == comptime_base_type(pattern);
                }
            } while (take(p, ',') && kind(p) != '{');
        }
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time match arm body");
        if (matches && !chosen) {
            chosen = true;
            terminates = comptime_branch(p, join, file_scope);
        } else {
            skip_block(&p->lex);
        }
        if (otherwise) break;
    }
    expect(p, '}', "'}' after compile-time match arms");
    if (join && !chosen) cf_die(line(p), "V: no selected arm in compile-time match expression");
    p->depth--;
    return terminates;
}

/* Re-read pool offsets after lowering each iteration: both the literal
 * store and the body may move the pool. */
static bool comptime_string_loop(VParser *p, VToken name, uint32_t source) {
    v_advance(&p->lex);
    expect(p, '.', "'.' before string collection");
    VToken method = expect(p, V_NAME, "a string collection");
    bool words = cf_str_eq(method.text, CF_STR_LIT("fields"));
    bool any = cf_str_eq(method.text, CF_STR_LIT("split_any"));
    if (!words && !any && !cf_str_eq(method.text, CF_STR_LIT("split")))
        cf_die(method.line, "V: expected fields, split or split_any");
    expect(p, '(', "'(' after string collection");
    VStaticValue sep = words ? comptime_text(CF_STR_LIT(" \t\n\v\f\r"), method.line) : comptime_scalar(p);
    expect(p, ')', "')' after separator");
    if (sep.type != VT_STRING || binary_literal_size(source) || binary_literal_size(sep.value.string))
        cf_die(method.line, "V: expected compile-time text for splitting");
    VLexer body = p->lex, after = body;
    skip_block(&after);
    size_t n = strlen(g_cf.str_pool + source), step = strlen(g_cf.str_pool + sep.value.string);
    if (!step) cf_die(method.line, "V: empty compile-time separator");
    bool terminated = false;
    for (size_t pos = 0; pos <= n && !terminated;) {
        const char *s = g_cf.str_pool + source, *set = g_cf.str_pool + sep.value.string;
        if (words) {
            pos += strspn(s + pos, set);
            if (pos == n) break;
        }
        const char *end = words || any ? strpbrk(s + pos, set) : strstr(s + pos, set);
        size_t stop = end ? (size_t)(end - s) : n;
        uint32_t part = cf_reserve_literal(stop - pos + 1);
        memcpy(g_cf.str_pool + part, g_cf.str_pool + source + pos, stop - pos);
        g_cf.str_pool[part + stop - pos] = 0;
        int outer = p->local;
        p->block_depth++;
        store_local(p, name, false, literal(p, part));
        p->block_depth--;
        p->lex = body;
        terminated = block(p, NULL);
        p->local = outer;
        pos = stop + (words || any ? 1 : step);
    }
    p->lex = after;
    return terminated;
}

static bool comptime_field_loop(VParser *p) {
    VToken name = expect(p, V_NAME, "a compile-time loop variable");
    expect(p, V_IN, "'in' after compile-time loop variable");
    const VComptimeField *parent = kind(p) == V_NAME ? find_comptime_binding(p, token(p).text) : NULL;
    VType type = VT_VOID;
    int local = kind(p) == V_NAME && peek(p) == '.' ? find_local(p, token(p).text) : -1;
    if (kind(p) == V_STRING || kind(p) == V_RAWSTRING)
        return comptime_string_loop(p, name, store_v_literal(token(p)));
    if (local >= 0 && p->locals[local].literal_path && peek(p) == '.') {
        VLexer method = p->lex;
        v_advance(&method);
        v_advance(&method);
        v_advance(&method);
        if (method.token.kind == '(')
            return comptime_string_loop(p, name, p->locals[local].literal_path - 1);
    }
    if (!parent && local < 0 && kind(p) == V_NAME && peek(p) == '.') {
        const VConstant *source = find_constant(current_module(p), token(p).text);
        if (source && source->type == VT_STRING && !runtime_constant(source))
            return comptime_string_loop(p, name, source->value.string);
    }
    const VFunction *function = NULL;
    if (!parent && local < 0 && kind(p) == V_NAME && peek(p) == '.') {
        CfStr subject = token(p).text;
        int id = -1;
        if (p->bindings && callback_type(bound_type(p, subject))) {
            const VTypeBindings *bindings = &type_bindings.data[p->bindings - 1];
            for (unsigned i = 0; i < bindings->params.count; i++)
                if (cf_str_eq(subject, bindings->params.names[i])) id = (int)bindings->callback_sources[i] - 1;
        } else if (!bound_type(p, subject)) {
            id = find_function(p, current_module(p), subject, VT_VOID);
            if (id < 0) {
                int module = v_find_import(&p->program->files[p->file], subject, false);
                if (module >= 0) {
                    VLexer member = p->lex;
                    v_advance(&member);
                    v_advance(&member);
                    id = find_function(p, module, member.token.text, VT_VOID);
                    if (id >= 0) {
                        if (!functions[id].public) cf_die(member.token.line, "V: function is private");
                        p->lex = member;
                    }
                }
            }
        }
        if (id >= 0) function = &functions[id];
    }
    if (!parent && local >= 0 && p->locals[local].callback_source)
        function = &functions[p->locals[local].callback_source - 1];
    if (parent || function) v_advance(&p->lex);
    else if (local >= 0) {
        type = method_receiver_type(p->locals[local].type);
        v_advance(&p->lex);
    } else type = parse_type(p);
    expect(p, '.', "'.' before compile-time collection");
    VToken member = expect(p, V_NAME, "a compile-time collection");
    if (parent && parent->field && (cf_str_eq(member.text, CF_STR_LIT("typ")) ||
                                   cf_str_eq(member.text, CF_STR_LIT("methods")))) {
        type = parent->field->type;
        parent = NULL;
        if (cf_str_eq(member.text, CF_STR_LIT("typ"))) {
            expect(p, '.', "'.' before reflected type collection");
            member = expect(p, V_NAME, "a compile-time collection");
        }
    }
    const VFunction *signature = parent ? parent->method : function;
    bool parameters = signature && parameter_collection(member.text);
    bool methods = cf_str_eq(member.text, CF_STR_LIT("methods"));
    if (!methods) type = comptime_base_type(type);
    bool values = cf_str_eq(member.text, CF_STR_LIT("values"));
    bool attributes = cf_str_eq(member.text, CF_STR_LIT("attributes"));
    bool variants = cf_str_eq(member.text, CF_STR_LIT("variants"));
    if (!parameters && !methods && !values && !attributes && !variants && !cf_str_eq(member.text, CF_STR_LIT("fields")))
        cf_die(member.line, "V: unsupported compile-time collection '%.*s'", CF_STR_FMT(member.text));
    if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time loop body");
    VLexer body = p->lex, after = body;
    skip_block(&after);
    if (!parameters && !methods && !values && !attributes && !variants && pointer_type(type))
        type = method_receiver_type(type);
    const VRecord *record = !methods && !values && !attributes && comptime_struct_type(type) ? record_of(type) : NULL;
    if (variants) record = sum_type(type) ? record_of(type) : NULL;
    const VNamedType *enumeration = values || attributes ? enum_definition(type) : NULL;
    size_t first = 0, count = record ? record->field_count : 0;
    if (parameters) {
        first = signature->receiver != VT_VOID;
        count = signature->param_count - first;
    } else if (function && attributes) {
        first = function->attributes.start;
        count = function->attributes.count;
    } else if (parent) {
        if (!attributes || (!parent->field && !parent->enum_type && !parent->method))
            cf_die(member.line, "V: expected field, method or enum value attributes");
        VMemberAttributes metadata = binding_attributes(parent);
        first = metadata.start;
        count = metadata.count;
    } else if (methods) {
        type = method_receiver_type(type);
        specialize_reflected_methods(p, type);
        count = g_cf.core_count;
    } else if (attributes && record_type(type)) {
        VMemberAttributes metadata = record_of(type)->attributes;
        first = metadata.start;
        count = metadata.count;
    } else if (enumeration) {
        first = attributes ? enumeration->attributes.start : enumeration->enum_first;
        count = attributes ? enumeration->attributes.count : enumeration->enum_count;
    }
    VComptimeField binding = {.outer = p->comptime_field, .name = name.text, .variant = variants,
                              .variant_owner = variants && record && record->named_sum ? record : NULL};
    if (values && enumeration) binding.enum_type = type;
    p->comptime_field = &binding;
    /* Each expansion is a separate lexical block. Once its defers have
     * run, the next iteration can reuse its temporary slots. Keep memory
     * for addressable values distinct, since a reference can escape. */
    uint16_t first_slot = p->core->num_locals;
    bool terminates = false;
    for (size_t i = 0; i < count && !terminates; i++) {
        VField parameter;
        if (parameters) {
            parameter = reflected_parameter(signature, (unsigned)(first + i));
            binding.parameter = true;
            binding.field = &parameter;
        } else if (methods) {
            const VFunction *method = &functions[i];
            if (!method->receiver || method->inactive || method->sized_params ||
                (method->receiver != type && method->receiver != underlying(type))) continue;
            binding.method = method;
        } else if (record) binding.field = &record->fields[i];
        else if (attributes) {
            binding.attribute = field_attributes.data[first + i];
            if (binding.attribute.group_count > 1) {
                VRecord *schema = find_record(binding.attribute.module, binding.attribute.name);
                if (schema && attribute_matches(binding.attribute, schema->type))
                    i += binding.attribute.group_count - 1;
            }
        }
        else binding.enum_member = enum_members.data[first + i];
        p->lex = body;
        if (!binding.outer) {
            p->reuse_slot = first_slot;
            p->reuse_end = p->core->num_locals;
        }
        terminates = block(p, NULL);
    }
    if (!binding.outer) p->reuse_slot = p->reuse_end = 0;
    p->comptime_field = binding.outer;
    p->lex = after;
    return terminates;
}
