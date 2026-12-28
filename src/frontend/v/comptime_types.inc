typedef struct {
    CfStr name;
    VLexer parameters;
    VTypeParams type_params;
    uint16_t file, module;
    bool public, returns_type;
} VComptimeFunction;

typedef struct {
    const char *request;
    uint16_t bindings;
    VType type;
} VComputedType;

typedef struct {
    CfStr name;
    VStaticValue value;
    VType builder;
    bool mutable;
} VComptimeLocal;

typedef struct {
    unsigned steps_left;
    uint16_t module;
} VComptimeEvaluation;

struct VComptimeFrame {
    VComptimeLocal locals[MAX_CALL_ARGS];
    unsigned count;
    VComptimeEvaluation *evaluation;
    VStaticValue *result;
};

static CF_VEC(VComptimeFunction) comptime_functions;

typedef struct {
    VLexer start;
    uint16_t file;
} VComptimeStatement;

static CF_VEC(VComptimeStatement) comptime_statements;
static CF_VEC(VComputedType) computed_types;

static VComptimeLocal *find_comptime_local(VComptimeFrame *frame, CfStr name) {
    for (unsigned i = frame->count; i > 0; i--) {
        VComptimeLocal *local = &frame->locals[i - 1];
        if (cf_str_eq(local->name, name)) return local;
    }
    return NULL;
}

static VStaticValue comptime_local_value(const VParser *p, CfStr name) {
    const VComptimeLocal *local = find_comptime_local(p->comptime_frame, name);
    return local ? local->value : (VStaticValue){0};
}

static VComptimeLocal *add_comptime_local(VComptimeFrame *frame, VToken name, VStaticValue value) {
    if (frame->count == MAX_CALL_ARGS) cf_die(name.line, "V: too many compile-time locals");
    VComptimeLocal *local = &frame->locals[frame->count++];
    *local = (VComptimeLocal){.name = name.text, .value = value};
    return local;
}

static VStaticValue comptime_string_value(VStaticValue value, int at) {
    if (value.type == VT_BOOL) {
        CfStr boolean = value.value.integer ? CF_STR_LIT("true") : CF_STR_LIT("false");
        value.value.string = v_store_string_text(boolean, at);
    } else if (integer_width(value.type)) {
        char number[32];
        if (unsigned_integer(value.type)) snprintf(number, sizeof(number), "%" PRIu64, (uint64_t)value.value.integer);
        else snprintf(number, sizeof(number), "%" PRId64, value.value.integer);
        value.value.string = v_store_string_text(cf_str_cstr(number), at);
    } else if (value.type != VT_STRING) {
        cf_die(at, "V: unsupported compile-time interpolation type '%s'", type_name(value.type));
    }
    value.type = VT_STRING;
    return value;
}

static VStaticValue comptime_interpolated_string(VParser *p, VToken text) {
    VLexer after = p->lex;
    const char *part = text.text.ptr + 1, *end = text.text.ptr + text.text.len - 1;
    VStaticValue result = {.type = VT_STRING, .value.string = v_store_string_text(CF_STR_LIT(""), text.line)};
    for (const char *s = part; s < end;) {
        if (*s != '$' || s[1] != '{') {
            if (*s == '\\' && s + 1 < end) s++;
            s++;
            continue;
        }
        VStaticValue prefix = {.type = VT_STRING,
            .value.string = v_store_string_text(cf_str_between(part, s), text.line)};
        result = concat_static_strings(p, result, prefix);
        p->lex = (VLexer){.next = s + 2, .token.line = text.line};
        v_advance(&p->lex);
        enter(p);
        VStaticValue value = parse_static_value(p, CF_STR_LIT("compile-time string interpolation"));
        p->depth--;
        if (kind(p) != '}') cf_die(line(p), "V: expected '}' in compile-time interpolation");
        s = part = p->lex.next;
        p->lex = after;
        value = comptime_string_value(value, text.line);
        result = concat_static_strings(p, result, value);
    }
    VStaticValue suffix = {.type = VT_STRING,
        .value.string = v_store_string_text(cf_str_between(part, end), text.line)};
    return concat_static_strings(p, result, suffix);
}

static const VComptimeFunction *find_comptime_function(uint16_t module, CfStr name) {
    for (size_t i = 0; i < comptime_functions.count; i++) {
        const VComptimeFunction *function = &comptime_functions.data[i];
        if (function->module == module && cf_str_eq(function->name, name)) return function;
    }
    return NULL;
}

/* Register signatures early for alias, field and enum initializers. Scalar
 * functions also follow normal registration for calls with runtime inputs. */
static bool register_comptime_function(VParser *p, bool public, bool attributed, bool inactive) {
    VLexer after = p->lex;
    v_advance(&after);
    VToken name = after.token;
    if (name.kind != V_NAME) return false;
    v_advance(&after);
    VLexer signature = after;
    if (after.token.kind == '[' && !v_skip_group(&after, '[')) return false;
    if (!v_skip_group(&after, '(')) return false;
    bool returns_type = cf_str_eq(after.token.text, CF_STR_LIT("type"));
    if (!returns_type && (!attributed || !p->declaring_records)) return false;
    if (!attributed) cf_die(name.line, "V: a function returning type requires comptime fn");
    if (returns_type) {
        v_advance(&after);
        if (after.token.kind != '{') cf_die(after.token.line, "V: expected a compile-time function body");
        skip_block(&after);
    }
    VLexer start = p->lex;
    if (p->declaring_records && !inactive) {
        VComptimeFunction function = {.name = name.text, .file = p->file,
                                          .module = current_module(p), .public = public, .returns_type = returns_type};
        p->lex = signature;
        if (take(p, '[')) function.type_params = type_parameter_names(p);
        function.parameters = p->lex;
        if (find_comptime_function(function.module, function.name))
            cf_die(name.line, "V: duplicate compile-time function '%.*s'", CF_STR_FMT(name.text));
        VComptimeFunction *data = V_RESERVE(comptime_functions, comptime_functions.count + 1,
                                         name.line, "V: cannot collect compile-time functions");
        data[comptime_functions.count++] = function;
    }
    p->lex = returns_type ? after : start;
    return returns_type;
}

static VType comptime_type_expression(VParser *p);
static VType comptime_function_block(VParser *p);

static VRecord *comptime_record(VParser *p, uint16_t module, int at) {
    VRecord *record = add_record(at);
    snprintf(record->name, sizeof(record->name), ".comptime_struct_%u", record->type);
    record->module = module;
    record->file = p->file;
    record->bindings = p->bindings;
    record->alignment = 1;
    record->public = true;
    record->laying_out = true;
    return record;
}

static bool same_anonymous_layout(const VRecord *left, const VRecord *right) {
    if (left->anonymous_source != right->anonymous_source || left->field_count != right->field_count)
        return false;
    if (left->bindings != right->bindings) {
        if (!left->bindings || !right->bindings) return false;
        const VTypeBindings *a = &type_bindings.data[left->bindings - 1];
        const VTypeBindings *b = &type_bindings.data[right->bindings - 1];
        if (a->params.count != b->params.count || memcmp(a->types, b->types, a->params.count * sizeof(VType)))
            return false;
    }
    for (uint32_t i = 0; i < left->field_count; i++) {
        const VField *a = &left->fields[i], *b = &right->fields[i];
        if (a->type != b->type || a->has_default != b->has_default) return false;
        if (!a->has_default) continue;
        if (underlying(a->type) == VT_STRING) {
            if (strcmp(g_cf.str_pool + a->initial.string, g_cf.str_pool + b->initial.string)) return false;
        } else if (memcmp(&a->initial, &b->initial, sizeof(a->initial))) {
            return false;
        }
    }
    return true;
}

static VType comptime_anonymous_struct(VParser *p, int at) {
    VToken start = token(p);
    if (!take(p, V_UNION)) expect(p, V_STRUCT, "an anonymous struct type");
    VRecord layout = {.name = "anonymous struct", .anonymous_source = start.text.ptr, .public = true,
                      .module = current_module(p), .file = p->file, .bindings = p->bindings, .alignment = 1};
    enter(p);
    layout.is_union = start.kind == V_UNION;
    layout_fields(p, &layout);
    p->depth--;
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        if (!same_anonymous_layout(record_of(type), &layout)) continue;
        free(layout.fields);
        return type;
    }
    finish_record_layout(&layout);
    VRecord *record = add_record(at);
    layout.type = record->type;
    *record = layout;
    snprintf(record->name, sizeof(record->name), ".comptime_struct_%u", record->type);
    return record->type;
}

static void add_comptime_field(VParser *p, VToken receiver) {
    const VComptimeLocal *local = find_comptime_local(p->comptime_frame, receiver.text);
    if (!local || !local->builder) cf_die(receiver.line, "V: expected a compile-time struct builder");
    VRecord *record = record_of(local->builder);
    VToken method = expect(p, V_NAME, "add_field on a compile-time struct builder");
    if (!cf_str_eq(method.text, CF_STR_LIT("add_field")))
        cf_die(method.line, "V: expected add_field on a compile-time struct builder");
    if (record->laid_out) cf_die(receiver.line, "V: cannot add a field to a completed compile-time struct");
    expect(p, '(', "'(' after add_field");
    VStaticValue value = parse_static_value(p, CF_STR_LIT("compile-time field name"));
    if (value.type != VT_STRING) cf_die(method.line, "V: compile-time field name must be a string");
    expect(p, ',', "',' before the generated field type");
    VType type = comptime_type_expression(p);
    if (!type) cf_die(method.line, "V: add_field requires a compile-time type");
    if (type == record->type) cf_die(method.line, "V: a compile-time struct cannot contain itself");
    expect(p, ')', "')' after add_field arguments");
    const char *name = g_cf.str_pool + value.value.string;
    VLexer lex = {.next = name};
    v_advance(&lex);
    VToken field = lex.token;
    if (field.kind != V_NAME || field.text.ptr != name || *lex.next || cf_str_eq(field.text, CF_STR_LIT("_")))
        cf_die(method.line, "V: invalid compile-time field name '%s'", name);
    char *copy = strdup(name);
    if (!copy) cf_die(method.line, "V: cannot save generated field name");
    char **names = V_RESERVE(generated_field_names, generated_field_names.count + 1,
                            method.line, "V: cannot collect generated field names");
    names[generated_field_names.count++] = copy;
    field.text.ptr = copy;
    field.line = method.line;
    layout_struct_field(p, record, field, (VField){.type = type});
}

static void comptime_step(VParser *p) {
    unsigned *remaining = &p->comptime_frame->evaluation->steps_left;
    if (!*remaining) cf_die(line(p), "V: compile-time evaluation exceeded its step limit");
    --*remaining;
}

static bool comptime_type_condition_value(VParser *p, bool conditional) {
    if (conditional) return comptime_condition(p, 1);
    int at = line(p);
    VStaticValue value = parse_static_value(p, CF_STR_LIT("compile-time condition"));
    if (value.type != VT_BOOL) cf_die(at, "V: compile-time condition requires bool");
    return value.value.integer != 0;
}

static void skip_comptime_condition(VParser *p) {
    while (kind(p) != '{' && kind(p) != '}' && kind(p)) {
        if (kind(p) == '(' || kind(p) == '[') {
            if (!v_skip_group(&p->lex, kind(p))) cf_die(line(p), "V: unterminated compile-time condition");
        } else {
            v_advance(&p->lex);
        }
    }
}

static VType comptime_type_branch(VParser *p, bool conditional, bool expression) {
    VType result = VT_VOID;
    bool chosen = false, otherwise = false;
    int if_token = conditional ? V_CT_IF : V_IF;
    int else_token = conditional ? V_CT_ELSE : V_ELSE;
    enter(p);
    do {
        bool enabled = otherwise;
        if (!otherwise) {
            if (chosen) skip_comptime_condition(p);
            else enabled = comptime_type_condition_value(p, conditional);
        }
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time branch");
        if (enabled && !chosen) {
            chosen = true;
            if (expression) {
                v_advance(&p->lex);
                result = comptime_type_expression(p);
                expect(p, '}', "'}' after compile-time type expression");
            } else {
                result = comptime_function_block(p);
            }
        } else {
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, else_token)) break;
        otherwise = !take(p, if_token);
    } while (true);
    p->depth--;
    if (expression && !otherwise) cf_die(line(p), "V: a type-valued if expression requires else");
    return result;
}

static VType comptime_function_loop(VParser *p) {
    if (kind(p) != V_NAME || (peek(p) != V_IN && peek(p) != ',')) {
        VLexer condition = p->lex;
        for (;;) {
            comptime_step(p);
            if (!comptime_type_condition_value(p, false)) {
                if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time loop body");
                skip_block(&p->lex);
                return VT_VOID;
            }
            VType result = comptime_function_block(p);
            if (result) return result;
            p->lex = condition;
        }
    }
    VToken item = expect(p, V_NAME, "a compile-time iteration variable"), index = {0};
    if (take(p, ',')) {
        index = item;
        item = expect(p, V_NAME, "a compile-time iteration value");
    }
    expect(p, V_IN, "'in' in compile-time loop");
    VStaticValue source = parse_static_value(p, CF_STR_LIT("compile-time loop source"));
    VStaticValue limit = {0};
    bool range = take(p, V_RANGE);
    if (range) {
        if (index.kind) cf_die(index.line, "V: range loop cannot declare an index variable");
        limit = parse_static_value(p, CF_STR_LIT("compile-time loop bound"));
        if (!integer_width(source.type) || !integer_width(limit.type))
            cf_die(item.line, "V: compile-time range requires integer bounds");
    } else if (!array_type(source.type)) {
        cf_die(item.line, "V: compile-time loop requires an array or range");
    }
    VLexer body = p->lex, end = body;
    if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time loop body");
    skip_block(&end);
    VComptimeFrame *frame = p->comptime_frame;
    unsigned locals = frame->count;
    VType result = VT_VOID;
    VToken less = {.kind = '<', .line = item.line};
    enter(p);
    for (uint32_t i = 0; !result && (range ? compare_static_values(source, limit, less).value.integer
                                         : i < source.count); i++) {
        comptime_step(p);
        VStaticValue value = source;
        if (!range) {
            value = array_constants.data[source.first + (source.repeated ? 0 : i)];
            if (!value.type) {
                value.type = array_of(source.type).element;
                if (underlying(value.type) == VT_STRING)
                    value.value.string = v_store_string_text(CF_STR_LIT(""), item.line);
            }
        }
        if (index.kind) add_comptime_local(frame, index, (VStaticValue){.type = VT_INT, .value.integer = i});
        add_comptime_local(frame, item, value);
        p->lex = body;
        result = comptime_function_block(p);
        frame->count = locals;
        if (range) source = integer_bits(source.type, (uint64_t)source.value.integer + 1);
    }
    p->depth--;
    p->lex = end;
    return result;
}

static VType comptime_function_block(VParser *p) {
    VLexer end = p->lex;
    if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time block");
    skip_block(&end);
    v_advance(&p->lex);
    unsigned local_count = p->comptime_frame->count;
    VType result = VT_VOID;
    while (!result && kind(p) != '}') {
        comptime_step(p);
        if (take(p, V_RETURN)) {
            if (p->comptime_frame->result) {
                *p->comptime_frame->result = parse_static_value(p, CF_STR_LIT("compile-time return"));
                result = p->comptime_frame->result->type;
            } else {
                result = comptime_type_expression(p);
                if (precedence(kind(p))) cf_die(line(p), "V: expected a type after return");
            }
        } else if (kind(p) == V_ASSERT) {
            int at = line(p);
            v_advance(&p->lex);
            if (!comptime_type_condition_value(p, false))
                cf_die(at, "V: compile-time assertion failed");
        } else if (kind(p) == V_IF || kind(p) == V_CT_IF) {
            bool conditional = take(p, V_CT_IF);
            if (!conditional) v_advance(&p->lex);
            result = comptime_type_branch(p, conditional, false);
        } else if (take(p, V_FOR)) {
            result = comptime_function_loop(p);
        } else {
            bool mutable = take(p, V_MUT);
            VToken name = expect(p, V_NAME, "a local declaration or return in a compile-time function");
            if (!mutable && take(p, '.')) {
                add_comptime_field(p, name);
            } else if (!mutable && (kind(p) == '=' || (kind(p) >= V_ADD_ASSIGN && kind(p) <= V_XOR_ASSIGN))) {
                VToken op = token(p);
                v_advance(&p->lex);
                VComptimeLocal *local = find_comptime_local(p->comptime_frame, name.text);
                if (!local || !local->mutable) cf_die(name.line, "V: expected a mutable compile-time local");
                VStaticValue value = parse_static_value(p, name.text);
                if (op.kind != '=') {
                    op.kind = op.text.ptr[0];
                    VStaticValue left = local->value;
                    if (left.type == VT_STRING && value.type == VT_STRING && op.kind == '+')
                        value = concat_static_strings(p, left, value);
                    else if (floating(left.type) || floating(value.type)) value = fold_float(left, value, op);
                    else value = fold_integer(left, value, op);
                }
                local->value = coerce_static_element(value, local->value.type, name.line);
            } else {
                expect(p, V_DECLARE, "':=' in compile-time local declaration");
                if (take(p, V_CT_STRUCT)) {
                    if (!mutable) cf_die(name.line, "V: a compile-time struct builder must be mutable");
                    expect(p, '(', "'(' after $struct");
                    expect(p, ')', "')' after $struct");
                    VComptimeFrame *frame = p->comptime_frame;
                    VRecord *record = comptime_record(p, frame->evaluation->module, name.line);
                    add_comptime_local(frame, name, (VStaticValue){0})->builder = record->type;
                } else {
                    VStaticValue value = parse_static_value(p, name.text);
                    add_comptime_local(p->comptime_frame, name, value)->mutable = mutable;
                }
            }
        }
        take(p, ';');
    }
    p->comptime_frame->count = local_count;
    p->lex = end;
    return result;
}

static VStaticValue comptime_argument(VStaticValue value, VType type, int at) {
    if (value.type == type) return value;
    VType expected = underlying(type);
    if (integer_width(expected) && underlying(value.type) == expected &&
        !enum_type(type) && !enum_type(value.type)) {
        value.type = type;
        return value;
    }
    if (array_type(expected) && array_type(value.type)) {
        VArrayType source = array_of(value.type), target = array_of(expected);
        if (source.element == target.element && source.length == target.length) {
            value.type = type;
            return value;
        }
    }
    if (value.untyped_integer && value.type == VT_I64 && expected == VT_U32 &&
        (uint64_t)value.value.integer <= UINT32_MAX) return integer_bits(expected, value.value.integer);
    if (value.untyped_integer || value.untyped_float) return coerce_static_element(value, type, at);
    cf_die(at, "V: compile-time argument expects %s, got %s", type_name(type), type_name(value.type));
}

static VType evaluate_comptime_function(VParser *p, const VComptimeFunction *function, VToken name,
                                        VStaticValue *output) {
    VTypeBindings bindings = {.params = function->type_params};
    enter(p);
    bool explicit_types = kind(p) == '[';
    if (explicit_types) parse_type_arguments(p, &bindings, 0);
    VStaticValue arguments[MAX_CALL_ARGS];
    unsigned count = 0;
    expect(p, '(', "'(' after compile-time function name");
    VLexer argument_source = p->lex;
    if (!take(p, ')')) {
        do {
            if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many compile-time arguments");
            arguments[count++] = parse_static_value(p, name.text);
        } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after compile-time arguments");
    }
    if (!explicit_types && bindings.params.count) {
        VGenericFunction signature = {.type_params = function->type_params, .parameters = function->parameters,
                                      .module = function->module};
        if (!infer_call_bindings(p, &signature, argument_source, &bindings, VT_VOID, 0, arguments, count))
            cf_die(name.line, "V: compile-time function '%.*s' requires type arguments", CF_STR_FMT(name.text));
    }
    VLexer after = p->lex;
    uint16_t file = p->file, saved_bindings = p->bindings;
    VComptimeFrame *caller = p->comptime_frame, frame = {.evaluation = caller->evaluation, .result = output};
    const char *path = g_cf.diagnostic_file;
    p->lex = function->parameters;
    p->file = function->file;
    p->bindings = bindings.params.count ? save_type_bindings(&bindings, name.line) : 0;
    p->comptime_frame = &frame;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (p->bindings) check_type_constraints(p, &bindings, p->file, p->bindings, name.line);
    expect(p, '(', "'(' in compile-time function signature");
    if (!take(p, ')')) {
        do {
            VToken names[MAX_CALL_ARGS];
            unsigned end = 0;
            do {
                if (frame.count + end == count) cf_die(line(p), "V: missing compile-time argument");
                names[end++] = expect(p, V_NAME, "a compile-time parameter name");
            } while (take(p, ','));
            VType type = parse_type(p);
            for (unsigned i = 0; i < end; i++) {
                VStaticValue value = comptime_argument(arguments[frame.count], type, names[i].line);
                /* A parameter has its declared width even when the caller
                 * supplied a literal. This matters for logical shifts. */
                value.integer_literal = false;
                value.untyped_integer = value.untyped_float = false;
                add_comptime_local(&frame, names[i], value);
            }
        } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after compile-time parameters");
    }
    if (frame.count != count) cf_die(line(p), "V: too many compile-time arguments");
    VType expected = VT_VOID;
    bool procedure = output && kind(p) == '{';
    if (!output) v_advance(&p->lex); /* type */
    else if (!procedure) expected = parse_type(p);
    VType result = comptime_function_block(p);
    if (!result && !procedure) cf_die(line(p), "V: compile-time function did not return %s", output ? "a value" : "a type");
    if (procedure && result) cf_die(name.line, "V: void compile-time function returned a value");
    if (output && !procedure) {
        if (integer_width(expected) && integer_width(result))
            *output = integer_bits(expected, (uint64_t)output->value.integer);
        else *output = comptime_argument(*output, expected, name.line);
    }
    p->lex = after;
    p->file = file;
    p->bindings = saved_bindings;
    p->comptime_frame = caller;
    g_cf.diagnostic_file = path;
    p->depth--;
    return result;
}

static VType comptime_type_expression(VParser *p) {
    if (take(p, V_IF)) return comptime_type_branch(p, false, true);
    if (take(p, V_CT_IF)) return comptime_type_branch(p, true, true);
    if (kind(p) == V_STRUCT) return comptime_anonymous_struct(p, line(p));
    VLexer call = p->lex;
    if (call.token.kind == V_NAME) {
        VToken name = call.token;
        const VFile *scope = &p->program->files[p->file];
        int module = current_module(p);
        v_advance(&call);
        if (call.token.kind == '(' && cf_str_eq(name.text, CF_STR_LIT("typeof"))) {
            p->lex = call;
            v_advance(&p->lex);
            VType type = VT_VOID;
            if (kind(p) == V_STRUCT) {
                type = comptime_anonymous_struct(p, name.line);
                expect(p, '{', "'{' in anonymous struct literal");
                expect(p, '}', "'}' after anonymous struct literal");
            } else {
                VLexer operand_end = p->lex;
                VType inferred = inference_expression(p, &operand_end, 1, 0).type;
                if (inferred && operand_end.token.kind == ')') {
                    type = inferred;
                    p->lex = operand_end;
                } else {
                    type = parse_type(p);
                }
            }
            expect(p, ')', "')' after typeof operand");
            return type;
        }
        if (call.token.kind == '.') {
            module = v_find_import(scope, name.text, false);
            v_advance(&call);
            name = call.token;
            v_advance(&call);
        } else {
            const VComptimeLocal *local = find_comptime_local(p->comptime_frame, name.text);
            if (local && local->builder && call.token.kind != '(' && call.token.kind != '[') {
                VRecord *record = record_of(local->builder);
                if (!record->laid_out) finish_record_layout(record);
                record->laying_out = false;
                p->lex = call;
                return record->type;
            }
            if (!find_comptime_function((uint16_t)module, name.text))
                module = v_find_import(scope, name.text, true);
        }
        if (call.token.kind == '(' || type_application_followed_by(call, '(')) {
            const VComptimeFunction *function = module < 0 ? NULL :
                find_comptime_function((uint16_t)module, name.text);
            if (!function || !function->returns_type) cf_die(name.line, "V: expected a compile-time function returning type");
            if ((uint16_t)module != current_module(p) && !function->public)
                cf_die(name.line, "V: compile-time function '%.*s' is private", CF_STR_FMT(name.text));
            p->lex = call;
            return evaluate_comptime_function(p, function, name, NULL);
        }
    }
    return parse_type(p);
}

static const VComptimeFunction *comptime_callee(VParser *p, VLexer *call, VComptimeFunction *source) {
    const VFile *scope = &p->program->files[p->file];
    VToken name = call->token;
    v_advance(call);
    int module = current_module(p);
    if (call->token.kind == '.') {
        module = v_find_import(scope, name.text, false);
        if (module < 0) return NULL;
        v_advance(call);
        name = call->token;
        if (name.kind != V_NAME) return NULL;
        v_advance(call);
    } else if (!find_comptime_function(module, name.text)) {
        int imported = v_find_import(scope, name.text, true);
        if (imported >= 0) module = imported;
    }
    const VComptimeFunction *fn = find_comptime_function(module, name.text);
    if (!fn && p->comptime_frame && call->token.kind == '(') {
        int index = find_generic_function(module, name.text, VT_VOID, (CfStr){0});
        if (index >= 0) {
            const VGenericFunction *generic = &generic_functions.data[index];
            *source = (VComptimeFunction){.name = name.text, .file = generic->file,
                .module = module, .public = generic->public, .parameters = generic->parameters,
                .type_params = generic->type_params};
            fn = source;
        }
    }
    if (fn && module != current_module(p) && !fn->public)
        cf_die(name.line, "V: compile-time function '%.*s' is private", CF_STR_FMT(name.text));
    return fn;
}

static bool comptime_value_function(VParser *p, VLexer call) {
    VToken name = call.token;
    VLexer next = call;
    v_advance(&next);
    if (next.token.kind != '(' && next.token.kind != '.') return false;
    VComptimeFunction source;
    const VComptimeFunction *fn = comptime_callee(p, &call, &source);
    if (fn) return !fn->returns_type && call.token.kind == '(';
    return next.token.kind == '(' && p->comptime_frame && find_function(p, current_module(p), name.text, VT_VOID) >= 0;
}

static VStaticValue comptime_local_path(VParser *p, VStaticValue value) {
    while (kind(p) == '[' || kind(p) == '.') {
        int at = line(p);
        if (take(p, '[')) {
            enter(p);
            VStaticValue index = parse_static_value(p, CF_STR_LIT("compile-time index"));
            p->depth--;
            expect(p, ']', "']' after compile-time index");
            if (!array_type(value.type) || !integer_width(index.type) || (uint64_t)index.value.integer >= value.count)
                cf_die(at, "V: invalid compile-time array index");
            value = array_constants.data[value.first + (value.repeated ? 0 : (uint32_t)index.value.integer)];
            continue;
        }
        v_advance(&p->lex);
        VToken member = expect(p, V_NAME, "a compile-time member");
        if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
            value = (VStaticValue){.type = VT_INT, .value.integer = value.count};
        } else if (cf_str_eq(member.text, CF_STR_LIT("str")) && take(p, '(')) {
            expect(p, ')', "')' after str");
            value = comptime_string_value(value, at);
        } else cf_die(at, "V: unsupported compile-time member '%.*s'", CF_STR_FMT(member.text));
    }
    return value;
}

/* Reuse the ordinary signature parser for the short $function(args) form. */
static void expand_comptime_call(VParser *p, VToken request) {
    request.kind = V_NAME;
    request.text.ptr++;
    request.text.len--;
    p->lex = (VLexer){.token = request, .next = request.text.ptr + request.text.len};
}

static VStaticValue comptime_value_block(VParser *p) {
    VComptimeFrame *frame = p->comptime_frame;
    unsigned base = frame->count;
    expect(p, '{', "'{' before compile-time expression");
    while (kind(p) == V_NAME && peek(p) == V_DECLARE) {
        comptime_step(p);
        VToken name = token(p);
        v_advance(&p->lex);
        v_advance(&p->lex);
        VStaticValue local = parse_static_value(p, name.text);
        add_comptime_local(frame, name, local);
        take(p, ';');
    }
    VStaticValue result = parse_static_value(p, CF_STR_LIT("compile-time block"));
    take(p, ';');
    expect(p, '}', "'}' after compile-time expression");
    frame->count = base;
    return result;
}

static VStaticValue parse_comptime_value(VParser *p) {
    VToken request = token(p);
    bool wrapped = take(p, V_CT_EVAL);
    if (p->scanning_static) {
        if (!wrapped) {
            v_advance(&p->lex);
            if (take(p, '.')) expect(p, V_NAME, "a compile-time function");
        }
        if (wrapped && kind(p) == '{') skip_block(&p->lex);
        else {
            if (kind(p) == '[' && !v_skip_group(&p->lex, '[')) cf_die(request.line, "V: invalid type arguments");
            expect(p, '(', "'(' before compile-time arguments");
            skip_constant_args(p);
        }
        return (VStaticValue){0};
    }
    VComptimeEvaluation evaluation = {.steps_left = 65536, .module = current_module(p)};
    VComptimeFrame *caller = p->comptime_frame;
    VComptimeFrame frame = {.evaluation = &evaluation};
    VType expected = p->expected_integer;
    bool saving = p->saving_static;
    int local = p->local;
    p->local = -1;
    p->expected_integer = VT_VOID;
    p->saving_static = true;
    if (!caller) p->comptime_frame = &frame;
    enter(p);
    comptime_step(p);
    VStaticValue result = {0};
    if (wrapped && kind(p) == '{') result = comptime_value_block(p);
    else if (wrapped) {
        expect(p, '(', "'(' after $comptime");
        result = parse_static_value(p, CF_STR_LIT("compile-time expression"));
        expect(p, ')', "')' after compile-time expression");
    } else {
        if (request.kind == '$') expand_comptime_call(p, request);
        VToken name = token(p);
        if (name.kind != V_NAME) cf_die(name.line, "V: expected a compile-time function");
        VComptimeFunction source = {0};
        const VComptimeFunction *fn = comptime_callee(p, &p->lex, &source);
        if (fn) name.text = fn->name;
        if (!fn) {
            int id = find_function(p, current_module(p), name.text, VT_VOID);
            if (id < 0 || !functions[id].body.token.kind)
                cf_die(name.line, "V: unknown compile-time function '%.*s'", CF_STR_FMT(name.text));
            const VFunction *function = &functions[id];
            source.file = function->file;
            source.parameters.next = function->name.ptr + function->name.len;
            source.parameters.token.line = (int)function->name_line;
            v_advance(&source.parameters);
            fn = &source;
        }
        if (fn->returns_type) cf_die(name.line, "V: expected a value-returning function");
        evaluate_comptime_function(p, fn, name, &result);
    }
    p->depth--;
    p->local = local;
    p->saving_static = saving;
    p->expected_integer = expected;
    p->comptime_frame = caller;
    return result;
}

static VType parse_computed_type(VParser *p, VToken request) {
    bool shorthand = request.kind == '$';
    if (!shorthand) expect(p, '(', "'(' after $comptime");
    VComptimeFrame *caller = p->comptime_frame;
    if (!caller) {
        for (size_t i = 0; i < computed_types.count; i++) {
            VComputedType resolved = computed_types.data[i];
            if (resolved.request == request.text.ptr && resolved.bindings == p->bindings) {
                if (shorthand) {
                    if (kind(p) == '[' && !v_skip_group(&p->lex, '[')) cf_die(request.line, "V: invalid type arguments");
                    expect(p, '(', "'(' in computed type");
                }
                skip_constant_args(p);
                return resolved.type;
            }
        }
    }
    VComptimeEvaluation evaluation = {.steps_left = 65536, .module = current_module(p)};
    VComptimeFrame frame = {.evaluation = &evaluation};
    int local = p->local;
    VType expected = p->expected_integer;
    bool saving = p->saving_static;
    p->comptime_frame = caller ? caller : &frame;
    p->local = -1;
    p->expected_integer = VT_VOID;
    p->saving_static = true;
    enter(p);
    if (shorthand) expand_comptime_call(p, request);
    VType type = comptime_type_expression(p);
    if (!type) cf_die(request.line, "V: $comptime must produce a type in this declaration");
    if (!shorthand) expect(p, ')', "')' after computed type");
    p->depth--;
    p->comptime_frame = caller;
    p->local = local;
    p->expected_integer = expected;
    p->saving_static = saving;
    if (!caller) {
        VComputedType *data = V_RESERVE(computed_types, computed_types.count + 1, request.line,
                                       "V: cannot cache computed types");
        data[computed_types.count++] = (VComputedType){request.text.ptr, p->bindings, type};
    }
    return type;
}
