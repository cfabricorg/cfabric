typedef struct {
    CfStr name;
    VLexer parameters;
    VTypeParams type_params;
    uint16_t file, module;
    bool public;
} VComptimeTypeFunction;

typedef struct {
    const char *request;
    uint16_t bindings;
    VType type;
} VComputedType;

typedef struct {
    CfStr name;
    VStaticValue value;
} VComptimeLocal;

struct VComptimeFrame {
    VComptimeLocal locals[MAX_CALL_ARGS];
    unsigned count;
};

static CF_VEC(VComptimeTypeFunction) comptime_type_functions;
static CF_VEC(VComputedType) computed_types;

static VStaticValue comptime_local_value(const VParser *p, CfStr name) {
    const VComptimeFrame *frame = p->comptime_frame;
    for (unsigned i = frame->count; i > 0; i--) {
        const VComptimeLocal *local = &frame->locals[i - 1];
        if (cf_str_eq(local->name, name)) return local->value;
    }
    return (VStaticValue){0};
}

static void add_comptime_local(VComptimeFrame *frame, VToken name, VStaticValue value) {
    if (frame->count == MAX_CALL_ARGS) cf_die(name.line, "V: too many compile-time locals");
    frame->locals[frame->count++] = (VComptimeLocal){.name = name.text, .value = value};
}

static const VComptimeTypeFunction *find_comptime_type_function(uint16_t module, CfStr name) {
    for (size_t i = 0; i < comptime_type_functions.count; i++) {
        const VComptimeTypeFunction *function = &comptime_type_functions.data[i];
        if (function->module == module && cf_str_eq(function->name, name)) return function;
    }
    return NULL;
}

/* Type functions must be visible while aliases and record layouts are being resolved. */
static bool register_comptime_type_function(VParser *p, bool public, bool attributed, bool inactive) {
    VLexer after = p->lex;
    v_advance(&after);
    VToken name = after.token;
    if (name.kind != V_NAME) return false;
    v_advance(&after);
    VLexer signature = after;
    if (after.token.kind == '[' && !v_skip_group(&after, '[')) return false;
    if (!v_skip_group(&after, '(') || after.token.kind != V_TYPE) return false;
    if (!attributed) cf_die(name.line, "V: a function returning type requires @[comptime]");
    v_advance(&after);
    if (after.token.kind != '{') cf_die(after.token.line, "V: expected a compile-time function body");
    skip_block(&after);
    if (p->declaring_records && !inactive) {
        VComptimeTypeFunction function = {.name = name.text, .file = p->file,
                                          .module = current_module(p), .public = public};
        p->lex = signature;
        if (take(p, '[')) function.type_params = type_parameter_names(p);
        expect(p, '(', "'(' in compile-time function signature");
        function.parameters = p->lex;
        if (find_comptime_type_function(function.module, function.name))
            cf_die(name.line, "V: duplicate compile-time function '%.*s'", CF_STR_FMT(name.text));
        VComptimeTypeFunction *data = V_RESERVE(comptime_type_functions, comptime_type_functions.count + 1,
                                               name.line, "V: cannot collect compile-time functions");
        data[comptime_type_functions.count++] = function;
    }
    p->lex = after;
    return true;
}

static VType comptime_type_expression(VParser *p);
static VType comptime_type_block(VParser *p);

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
                result = comptime_type_block(p);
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

static VType comptime_type_block(VParser *p) {
    VLexer end = p->lex;
    if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time block");
    skip_block(&end);
    v_advance(&p->lex);
    unsigned local_count = p->comptime_frame->count;
    VType result = VT_VOID;
    while (!result && kind(p) != '}') {
        if (take(p, V_RETURN)) {
            result = comptime_type_expression(p);
            if (precedence(kind(p))) cf_die(line(p), "V: expected a type after return");
        } else if (kind(p) == V_IF || kind(p) == V_CT_IF) {
            bool conditional = take(p, V_CT_IF);
            if (!conditional) v_advance(&p->lex);
            result = comptime_type_branch(p, conditional, false);
        } else {
            VToken name = expect(p, V_NAME, "a local declaration or return in a compile-time type function");
            expect(p, V_DECLARE, "':=' in compile-time local declaration");
            VStaticValue value = parse_static_value(p, name.text);
            add_comptime_local(p->comptime_frame, name, value);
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
    if (array_type(expected) && array_type(value.type)) {
        VArrayType source = array_of(value.type), target = array_of(expected);
        if (source.element == target.element && source.length == target.length) {
            value.type = type;
            return value;
        }
    }
    if (value.untyped_integer || value.untyped_float) return coerce_static_element(value, type, at);
    cf_die(at, "V: compile-time argument expects %s, got %s", type_name(type), type_name(value.type));
}

static VType evaluate_type_function(VParser *p, const VComptimeTypeFunction *function, VToken name) {
    VTypeBindings bindings = {.params = function->type_params};
    enter(p);
    if (take(p, '[')) {
        unsigned count = 0;
        do {
            if (count == bindings.params.count) cf_die(line(p), "V: too many compile-time type arguments");
            bindings.types[count++] = parse_type(p);
        } while (take(p, ',') && kind(p) != ']');
        expect(p, ']', "']' after compile-time type arguments");
        if (count != bindings.params.count) cf_die(name.line, "V: missing compile-time type arguments");
    } else if (bindings.params.count) {
        cf_die(name.line, "V: compile-time function requires explicit type arguments");
    }
    VStaticValue arguments[MAX_CALL_ARGS];
    unsigned count = 0;
    expect(p, '(', "'(' after compile-time function name");
    if (!take(p, ')')) {
        do {
            if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many compile-time arguments");
            arguments[count++] = parse_static_value(p, name.text);
        } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after compile-time arguments");
    }
    VLexer after = p->lex;
    uint16_t file = p->file, saved_bindings = p->bindings;
    VComptimeFrame *caller = p->comptime_frame, frame = {0};
    const char *path = g_cf.diagnostic_file;
    p->lex = function->parameters;
    p->file = function->file;
    p->bindings = bindings.params.count ? save_type_bindings(&bindings, name.line) : 0;
    p->comptime_frame = &frame;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (p->bindings) check_type_constraints(p, &bindings, p->file, p->bindings, name.line);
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
                add_comptime_local(&frame, names[i], value);
            }
        } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after compile-time parameters");
    }
    if (frame.count != count) cf_die(line(p), "V: too many compile-time arguments");
    expect(p, V_TYPE, "type as the compile-time result");
    VType result = comptime_type_block(p);
    if (!result) cf_die(line(p), "V: compile-time function did not return a type");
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
    VLexer call = p->lex;
    if (call.token.kind == V_NAME) {
        VToken name = call.token;
        const VFile *scope = &p->program->files[p->file];
        int module = current_module(p);
        v_advance(&call);
        if (call.token.kind == '.') {
            module = v_find_import(scope, name.text, false);
            v_advance(&call);
            name = call.token;
            v_advance(&call);
        } else if (!find_comptime_type_function((uint16_t)module, name.text)) {
            module = v_find_import(scope, name.text, true);
        }
        if (call.token.kind == '(' || type_application_followed_by(call, '(')) {
            const VComptimeTypeFunction *function = module < 0 ? NULL :
                find_comptime_type_function((uint16_t)module, name.text);
            if (!function) cf_die(name.line, "V: expected a compile-time function returning type");
            if ((uint16_t)module != current_module(p) && !function->public)
                cf_die(name.line, "V: compile-time function '%.*s' is private", CF_STR_FMT(name.text));
            p->lex = call;
            return evaluate_type_function(p, function, name);
        }
    }
    return parse_type(p);
}

static VType parse_computed_type(VParser *p, VToken request) {
    expect(p, '(', "'(' after $comptime");
    VComptimeFrame *caller = p->comptime_frame;
    if (!caller) {
        for (size_t i = 0; i < computed_types.count; i++) {
            VComputedType resolved = computed_types.data[i];
            if (resolved.request == request.text.ptr && resolved.bindings == p->bindings) {
                skip_constant_args(p);
                return resolved.type;
            }
        }
    }
    VComptimeFrame frame = {0};
    int local = p->local;
    VType expected = p->expected_integer;
    bool saving = p->saving_static;
    p->comptime_frame = caller ? caller : &frame;
    p->local = -1;
    p->expected_integer = VT_VOID;
    p->saving_static = true;
    enter(p);
    VType type = comptime_type_expression(p);
    expect(p, ')', "')' after computed type");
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
