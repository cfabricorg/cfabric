/* File registration, function bodies, module initializers and native entry point. */
static CfStr class_name(uint32_t id);

/* Generated module initializers can stay unboxed unless their own source
 * range contains a closure that may capture a mutable local. */
static bool initializer_range_closures(const char *from, const char *to) {
    if (!from || !to || to <= from) return false;
    for (const char *s = from; s + 1 < to; s++) {
        if (s[0] == '=' && s[1] == '>') return true;
        if (s + 8 <= to && !memcmp(s, "function", 8) &&
            (s == from || !name_start(s[-1])) && !name_start(s[8]))
            return true;
    }
    return false;
}

/* Whether a function only compares its strings, numbers and booleans. It runs
 * no other code then, so its caller need not keep the arguments alive. */
static bool quiet_body(TsLexer lex, const CfStr *names, const CType *params, uint8_t count) {
    for (uint8_t i = 0; i < count; i++)
        if (params[i].base != TS_TYPE_STRING && params[i].base != TY_F64 && params[i].base != TY_BOOL) return false;
    unsigned depth = 0;
    int prev = 0;
    do {
        int kind = lex.token.kind;
        switch (kind) {
        case '{': depth++; break;
        case '}': depth--; break;
        case '(': if (prev == TS_NAME || prev == ')') return false; break;
        case TS_STRING: if (lex.token.text.ptr[0] == '`') return false; break;
        case TS_NAME: {
            bool known = false;
            for (uint8_t i = 0; i < count; i++) known |= cf_str_eq(names[i], lex.token.text);
            if (!known) return false;
            break;
        }
        case ')': case ';': case ':': case '?': case '!': case '<': case '>': case '-':
        case TS_RETURN: case TS_IF: case TS_ELSE: case TS_SWITCH: case TS_CASE: case TS_DEFAULT: case TS_BREAK:
        case TS_NUM: case TS_TRUE: case TS_FALSE: case TS_EQ: case TS_NE: case TS_LE: case TS_GE:
        case TS_AND: case TS_OR: break;
        default: return false;
        }
        prev = kind;
        advance(&lex);
    } while (depth);
    return true;
}

static uint32_t register_callable(TsParser *p, TsToken name, uint32_t class_id, bool internal, int replace) {
    if (!internal && find_extern(name.text) >= 0)
        ts_die(name.line, "function '%.*s' conflicts with a native symbol", CF_STR_FMT(name.text));

    CfStr names[TS_MAX_PARAMS];
    CType params[TS_MAX_PARAMS];
    uint8_t elems[TS_MAX_PARAMS] = {0};
    uint8_t count;
    uint32_t first_default = default_count;
    bool rest = false;
    bool constructor = class_id && cf_str_eq(name.text, CF_STR_LIT("constructor"));
    uint32_t outer = p->type_params;
    if (!constructor) type_parameters(p, true);
    uint16_t properties = 0;
    uint8_t result = parse_signature(p, name, names, params, &count, false, false, &rest,
                                     constructor ? &properties : NULL, elems);
    if (replace < 0 && g_cf.core_count >= MAX_CORES)
        ts_die(name.line, "too many functions");
    if (class_id) {
        if (count == TS_MAX_PARAMS) ts_die(name.line, "too many method parameters");
        memmove(names + 1, names, count * sizeof(*names));
        memmove(params + 1, params, count * sizeof(*params));
        memmove(elems + 1, elems, count * sizeof(*elems));
        names[0] = CF_STR_LIT("this");
        params[0] = abi_type(TS_TYPE_ANY);
        elems[0] = TY_VOID;
        count++;
        if (constructor) result = TY_VOID;
    }
    bool is_main = !internal && cf_str_eq(name.text, CF_STR_LIT("main"));
    if (is_main && (count || (result != TY_F64 && result != TY_VOID)))
        ts_die(name.line, "main must have no parameters and return number or void");

    /* JS permits a later method to replace an earlier definition. No body
     * has been lowered yet, so reuse its slot and discard the old signature. */
    uint32_t id = replace < 0 ? g_cf.core_count++ : (uint32_t)replace;
    if (class_id && internal)
        for (unsigned i = 1; i < count; i++)
            if (params[i].base == TS_TYPE_STRING && (boxed_string_params[id] & (1u << i)))
                params[i] = abi_type(TS_TYPE_ANY);
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    if (internal) snprintf(core->name, sizeof(core->name), ".Lcf_ts_fn_%u", id);
    else cf_str_terminate(core->name, is_main ? CF_STR_LIT(".Lcf_ts_main") : name.text);
    if (class_id)
        cf_core_origin(core, files[p->file].path, name.line, "%.*s.%.*s",
                       CF_STR_FMT(class_name(class_id)), CF_STR_FMT(name.text));
    else
        cf_core_origin(core, files[p->file].path, name.line, "%.*s", CF_STR_FMT(name.text));
    core->is_static = is_main || internal;
    core->no_fp_contract = true;
    core->ret_type = abi_type(result);
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    if (count) memcpy(g_cf.param_types + core->param_offset, params, count * sizeof(*params));
    core->body_param_offset = cf_save_body_params(names, count);
    functions[id] = (TsFunction){.name = name.text, .body = p->lex, .file = p->file, .type_params = p->type_params,
                                 .first_default = first_default, .class_id = class_id,
                                 .receiver_class = class_id,
                                 .rest = rest, .parameter_properties = properties,
                                 .required = (uint8_t)(count - rest - (default_count - first_default))};
    if (count) memcpy(functions[id].param_elems, elems, count);
    p->saw_arguments = p->saw_receiver = p->saw_await = p->saw_closure = false;
    p->capture_names = 0;
    p->write_names = 0;
    p->saw_write = p->saw_var = false;
    skip_body(p);
    functions[id].has_var = p->saw_var;
    functions[id].capture_names = p->capture_names;
    functions[id].write_names = p->write_names;
    functions[id].borrow_params = !p->saw_write && !p->saw_closure && !js_class_file(files[p->file].path);
    functions[id].quiet = !class_id && !rest && default_count == first_default && quiet_body(functions[id].body, names, params, count);
    functions[id].arguments = class_id && p->saw_arguments && js_class_file(files[p->file].path);
    functions[id].dynamic = !class_id && p->saw_receiver && result == TS_TYPE_ANY &&
                            js_class_file(files[p->file].path);
    functions[id].has_closures = p->saw_closure;
    functions[id].contains_await = p->saw_await;
    p->type_params = outer;
    return id;
}

static void mark_async(TsParser *p, uint32_t id, int line) {
    if (g_cf.cores[id].ret_type.base != TS_TYPE_ANY)
        ts_die(line, "an async function requires a Promise return type");
    functions[id].async = true;
    p->has_handlers = true;
}

static void mark_generator(uint32_t id, int line) {
    if (g_cf.cores[id].ret_type.base != TS_TYPE_ANY)
        ts_die(line, "a generator requires an iterator return type");
    functions[id].generator = true;
}

static void register_function(TsParser *p, bool exported, bool is_default, bool async) {
    expect(p, TS_FUNCTION, "a top-level function declaration");
    bool generator = take(p, '*');
    if (async && generator) ts_die(p->lex.token.line, "native async generators are unsupported");
    TsToken fallback = {CF_STR_LIT("default"), TS_DEFAULT, p->lex.token.line};
    bool anonymous = is_default && (p->lex.token.kind == '(' || p->lex.token.kind == '<');
    TsToken name = anonymous ? fallback : name_token(p);
    if (!anonymous && !generator && !js_class_file(files[p->file].path) && take_overload(p, name)) return;
    uint32_t id = register_callable(p, name, 0, async || generator || p->file || files[p->file].wrapped, -1);
    g_cf.cores[id].py_export = exported;
    /* Private helpers in imported modules have no external ABI. Keep a
     * string result boxed when a structural input can yield undefined
     * (e.g. a missing dictionary key with strictNullChecks disabled). */
    IPCore *core = &g_cf.cores[id];
    if (!exported && p->file && core->ret_type.base == TS_TYPE_STRING) {
        for (unsigned i = 0; i < core->num_params; i++)
            if (g_cf.param_types[core->param_offset+i].base == TS_TYPE_ANY) {
                core->ret_type = abi_type(TS_TYPE_ANY);
                break;
            }
    }
    if (generator) mark_generator(id, name.line);
    if (async) mark_async(p, id, name.line);
    if (!anonymous) bind_name(p, name, TS_FUNC, id, exported && !is_default);
    if (is_default) bind_name(p, fallback, TS_FUNC, id, exported);
}

/* A namespace made entirely of function declarations is side-effect free.
 * Check its shape during registration and defer native cores until a
 * qualified reference actually uses it. Never skip executable statements. */
static void register_namespace(TsParser *p, bool exported) {
    TsToken name = name_token(p);
    expect(p, '{', "'{' before namespace members");
    if (!p->syntax_only) {
        if (file_count == TS_MAX_FILES) ts_die(name.line, "too many namespaces");
        uint32_t file = file_count++;
        files[file] = (TsFile){.path = files[p->file].path};
        namespace_parent[file] = p->file + 1;
        namespace_body[file] = p->lex;
        bind_name(p, name, TS_NAMESPACE, file, exported);
    }
    bool syntax = p->syntax_only;
    p->syntax_only = true;
    while (!take(p, '}')) {
        if (take(p, ';')) continue;
        take(p, TS_EXPORT);
        expect(p, TS_FUNCTION, "a function declaration in namespace");
        if (syntax) syntax_function(p, false);
        else {
            take(p, '*');
            name_token(p);
            syntax_parameters(p);
            skip_body(p);
        }
    }
    p->syntax_only = syntax;
}

static void activate_namespace(uint32_t file) {
    if (!namespace_parent[file] || !namespace_body[file].token.kind) return;
    TsParser nested = {.file = file, .lex = namespace_body[file]};
    namespace_body[file].token.kind = 0;
    const char *path = g_cf.diagnostic_file;
    g_cf.diagnostic_file = files[file].path;
    while (!take(&nested, '}')) {
        if (take(&nested, ';')) continue;
        register_function(&nested, take(&nested, TS_EXPORT), false, false);
    }
    g_cf.diagnostic_file = path;
}

/* Module memory: a variable, or with type void data that needs no release. */
static uint32_t allocate_data(int line, uint8_t type, uint32_t size) {
    if (g_cf.global_count >= MAX_GLOBALS || g_cf.data_used > DATA_ARENA_SIZE - size)
        ts_die(line, "too many module constants");
    uint32_t id = g_cf.global_count++;
    global_classes[id] = 0;
    global_types[id] = type;
    global_shared[id] = global_ready[id] = global_promoted[id] = false;
    global_const_str[id] = (TsToken){0};
    GlobalVar *global = &g_cf.globals[id];
    *global = (GlobalVar){.type = abi_type(TS_TYPE_ANY), .data_off = g_cf.data_used,
                          .byte_size = size, .alignment = 8, .is_static = true};
    snprintf(global->name, sizeof(global->name), ".Lcf_ts_const_%u", id);
    memset(g_cf.data_arena + g_cf.data_used, 0, size);
    g_cf.data_used += size;
    return id;
}

/* Give a word of a global a value from the start: in memory for code run
 * here, and on record for the writers of object files. */
static void initial_word(uint32_t id, uint32_t offset, int64_t value) {
    uint32_t at = g_cf.globals[id].data_off + offset;
    memcpy(g_cf.data_arena + at, &value, sizeof(value));
    if (ts_data_end < at + sizeof(value)) ts_data_end = at + sizeof(value);
    cf_record_global_initializer((GlobalInit){.data_off = at, .mem_kind = MEM_I64, .sym_kind = INIT_VALUE, .val = value});
}

static uint32_t allocate_global(int line) {
    return allocate_data(line, TS_TYPE_ANY, 8);
}

#include "classes.inc"

/* Calls to JS functions that inspect this or arguments keep the complete
 * argument list. Decide after registration, once static constructors have
 * been assigned a class and their own receiver convention. */
static void prepare_js_functions(void) {
    for (uint32_t id = 0; id < g_cf.core_count; id++) {
        TsFunction *fn = &functions[id];
        if (!fn->dynamic) continue;
        if (fn->class_id || fn->async) {
            fn->dynamic = false;
            continue;
        }
        IPCore *core = &g_cf.cores[id];
        fn->original_params = core->param_offset;
        fn->original_names = core->body_param_offset;
        fn->original_count = core->num_params;
        core->num_params = 3;
        core->param_offset = cf_reserve_param_types(3);
        for (unsigned i = 0; i < 3; i++)
            g_cf.param_types[core->param_offset+i] = abi_type(TS_TYPE_ANY);
    }
}

static void bind_js_arguments(TsParser *p, const TsFunction *fn) {
    for (unsigned i = 0; i < 3; i++) slot(p, TS_TYPE_ANY);
    bind_receiver(p, true);
    TsValue args[TS_MAX_PARAMS];
    for (unsigned i = 0; i < fn->original_count; i++) {
        CfStr name = g_cf.body_params[fn->original_names+i].name;
        uint8_t type = g_cf.param_types[fn->original_params+i].base;
        bool rest = fn->rest && i+1 == fn->original_count;
        TsValue arg = callback_argument(p, i, rest);
        if (!rest && i >= fn->required)
            arg = apply_default(p, arg, defaults[fn->first_default+i-fn->required], args);
        args[i] = coerce(p, p->lex.token.line, type, arg);
        add_local(p, (TsToken){name, TS_NAME, p->lex.token.line}, type, false);
        p->locals[p->local_count - 1].elem_type = fn->param_elems[i];
        write_slot(p, args[i], p->locals[p->local_count-1].slot);
    }
}

static void lower_function(TsParser *p, uint32_t id) {
    if (lower_ts_par_task(p, id)) return;
    if (try_emit_ts_parallel_binrec(p, id)) return;
    p->concat_count = 0;
    p->type_params = functions[id].type_params;
    p->lex = functions[id].body;
    p->file = functions[id].file;
    if (CF_DEBUG) cf_debug_location(files[p->file].path, p->lex.token.line);
    p->method_class = functions[id].class_id;
    p->result_class = UINT32_MAX;
    p->async_body = functions[id].async;
    p->needs_super = classes[p->method_class].base && !classes[p->method_class].function_constructor &&
                     cf_str_eq(functions[id].name, CF_STR_LIT("constructor"));
    g_cf.diagnostic_file = files[p->file].path;
    IPCore *core = p->core = &g_cf.cores[id];
    core->start_node = g_cf.node_count;
    p->has_closures = functions[id].has_closures;
    /* The caller owns the arguments throughout the call. In a body
     * without writes or captures only reads need their own reference. */
    p->borrowed_params = functions[id].borrow_params && !functions[id].generator ? core->num_params : 0;
    /* Only ordinary TS bodies have a registration scan and lexical locals.
     * Keep the existing sharing rules for hoisted JS and resumable frames. */
    p->capture_names = closures[id].active || functions[id].generator || js_class_file(files[p->file].path)
        ? UINT64_MAX : functions[id].capture_names;
    if (closures[id].active) {
        p->in_closure = true;
        lower_closure(p, id);
        p->in_closure = false;
        p->async_body = false;
        return;
    }
    if (functions[id].dynamic) bind_js_arguments(p, &functions[id]);
    else for (uint8_t i = 0; i < core->num_params; i++) {
        CfStr name = g_cf.body_params[core->body_param_offset + i].name;
        uint8_t type = g_cf.param_types[core->param_offset + i].base;
        add_local(p, (TsToken){name, TS_NAME, p->lex.token.line}, type, false);
        p->locals[p->local_count - 1].elem_type = functions[id].param_elems[i];
        if (i == 0 && functions[id].class_id) {
            p->locals[0].class_id = functions[id].receiver_class;
            p->locals[0].read_only = true;
        }
        if (type == TY_BOOL) {
            /* The native ABI may leave the high bits of a bool argument unspecified. */
            uint16_t incoming = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, i);
            write_slot(p, ts_value(TY_BOOL, boolean_bit(p, incoming)), i);
        } else if (managed_type(type)) {
            bool can_borrow = !functions[id].has_closures && !functions[id].generator &&
                              !functions[id].dynamic && !js_class_file(files[p->file].path) &&
                              i < functions[id].required &&
                              !(functions[id].write_names & capture_bit(name));
            if (can_borrow) {
                p->locals[p->local_count - 1].borrowed = true;
            } else {
                TsValue incoming = ts_value(type, read_slot(p, type, i));
                write_slot(p, retain_value(p, incoming), i);
            }
        }
    }
    if (functions[id].expression_name && !functions[id].class_id && !find_local(p, functions[id].name)) {
        TsToken name = {functions[id].name, TS_NAME, p->lex.token.line};
        add_local(p, name, TS_TYPE_ANY, true);
        write_slot(p, function_value(p, id), p->locals[p->local_count-1].slot);
    }
    if (functions[id].arguments) {
        TsToken name = {CF_STR_LIT("arguments"), TS_NAME, p->lex.token.line};
        TsValue args = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
        for (unsigned i = 1; i < core->num_params; i++) {
            TsLocal local = p->locals[i];
            TsValue arg = ts_value(local.type, read_slot(p, local.type, local.slot));
            append_array_item(p, args, retain_value(p, arg), name.line);
        }
        add_local(p, name, TS_TYPE_ANY, true);
        write_slot(p, args, p->locals[p->local_count-1].slot);
    }
    for (unsigned i = 0; i < p->local_count; i++) share_local(p, &p->locals[i]);
    if (!p->needs_super) initialize_parameter_properties(p);
    if (!functions[id].generator && functions[id].member_kind != TS_EXPR_INIT) hoist_js_locals(p);
    if (functions[id].generator) {
        TsValue iterator = generator_factory(p);
        release_locals(p, 0);
        emit(p, OP_RET, 0, 0, iterator.wire, WIRE_NONE, 0);
    } else if (functions[id].member_kind == TS_EXPR_INIT) {
        uint8_t result = core->ret_type.base;
        TsValue value = coerce(p, p->lex.token.line, result, expression(p, 1));
        release_locals(p, 0);
        emit(p, OP_RET, value_flags(result), 0, value.wire, WIRE_NONE, 0);
    } else if (!statement(p)) {
        if (core->ret_type.base != TY_VOID && core->ret_type.base != TS_TYPE_ANY)
            ts_die(functions[id].body.token.line, "'%.*s' can reach the end without returning a value",
                   CF_STR_FMT(functions[id].name));
        release_locals(p, 0);
        uint16_t result = core->ret_type.base == TS_TYPE_ANY ? empty_value(p, false).wire : WIRE_NONE;
        emit(p, OP_RET, value_flags(core->ret_type.base), 0, result, WIRE_NONE, 0);
    } else if (p->result_class != UINT32_MAX && !functions[id].async) {
        functions[id].result_class = p->result_class;
    }
    if (p->needs_super) ts_die(p->lex.token.line, "derived constructor must call super()");
    p->method_class = 0;
    p->async_body = false;
    core->end_node = g_cf.node_count;
    p->local_count = 0;
}

static bool register_static_value(TsParser *p, TsToken name, bool exported, TsBinding *target);

/* Expression parsers stop at a separator. The enclosing declaration owns
 * the comma or semicolon, whether a binding is static or initialized by IR. */
static bool end_declarator(TsParser *p, TsToken name) {
    if (name.kind != TS_DEFAULT && take(p, ',')) return true;
    syntax_end(p);
    return false;
}

/* The type of a module variable that starts as a number or a boolean. The
 * initializer is checked again when it is lowered. */
static uint8_t initial_type(TsLexer lex) {
    if (lex.token.kind == '-') {
        advance(&lex);
        if (lex.token.kind != TS_NUM) return TS_TYPE_ANY;
    }
    uint8_t type = lex.token.kind == TS_NUM ? TY_F64 :
                   lex.token.kind == TS_TRUE || lex.token.kind == TS_FALSE ? TY_BOOL : TS_TYPE_ANY;
    advance(&lex);
    return !lex.token.kind || lex.token.kind == ';' || lex.token.kind == ',' ||
           lex.previous_line != lex.token.line ? type : TS_TYPE_ANY;
}

static bool register_global(TsParser *p, TsToken name, bool exported, bool is_enum, bool writable) {
    if (initializer_count == MAX_CORES)
        ts_die(name.line, "too many module initializers");
    uint8_t type = TY_VOID;
    bool empty = false;
    if (!is_enum && name.kind != TS_DEFAULT) {
        if (writable) definite_assignment(p);
        if (take(p, ':')) type = parse_type(p, false, false, false);
        empty = writable && p->lex.token.kind != '=';
        if (!empty) {
            expect(p, '=', "'=' in constant declaration");
            if (type == TY_VOID && register_static_value(p, name, exported, NULL))
                return end_declarator(p, name);
        }
    }
    uint32_t id = allocate_global(name.line);
    /* Function bodies are lowered before module initializers. Remember the
     * type only for a complete new expression, never for a chained call. */
    if (p->lex.token.kind == TS_NEW) {
        TsLexer saved = p->lex;
        advance(&p->lex);
        TsToken ctor = name_token(p);
        const TsBinding *item = constructor_binding(p, ctor);
        if (item && item->kind == TS_CLASS_DECL && take(p, '(')) {
            skip_to_closing(p, '(', ')');
            if (take(p, ')') && (!p->lex.token.kind || p->lex.token.kind == ';' || p->lex.token.kind == ',' ||
                                 p->lex.previous_line != p->lex.token.line))
                global_classes[id] = item->id;
        }
        p->lex = saved;
    }
    if (!writable && !is_enum && !empty && (type == TY_VOID || type == TS_TYPE_STRING) &&
        p->lex.token.kind == TS_STRING) {
        TsLexer saved = p->lex;
        TsToken lit = p->lex.token;
        advance(&p->lex);
        if (!p->lex.token.kind || p->lex.token.kind == ';' || p->lex.token.kind == ',' ||
            p->lex.previous_line != p->lex.token.line)
            global_const_str[id] = lit;
        p->lex = saved;
    }
    if (ts_inferring && !global_dynamic[id] && !is_enum && !empty) {
        uint8_t known = type == TY_VOID ? initial_type(p->lex) : type;
        if (known == TY_F64 || known == TY_BOOL) {
            int64_t unset = known == TY_F64 ? TS_UNSET_NUMBER : TS_UNSET_BOOLEAN;
            global_types[id] = known;
            initial_word(id, 0, unset);
        }
    }
    enum TsBindingKind kind = is_enum ? TS_ENUM_OBJECT : writable ? TS_MUTABLE : TS_GLOBAL;
    TsBinding *binding = bind_name(p, name, kind, id, exported);
    binding->deferred = empty && type == TY_VOID;
    uint32_t init_index = initializer_count++;
    initializers[init_index] = (TsInitializer){
        .lex = p->lex, .file = p->file, .global = (int)id, .type = type, .is_enum = is_enum, .empty = empty,
    };
    if (empty) return end_declarator(p, name);
    if (is_enum) {
        skip_body(p);
        return false;
    }
    /* Use the shared expression parser to locate the initializer boundary,
     * including semicolon-free JavaScript. Lower it after name resolution. */
    p->syntax_only = true;
    syntax_expr(p, 1);
    p->syntax_only = false;
    initializers[init_index].end = p->lex.token.text.ptr;
    initializers[init_index].closures = initializer_range_closures(
        initializers[init_index].lex.token.text.ptr, p->lex.token.text.ptr);
    return end_declarator(p, name);
}

#include "commonjs.inc"
#include "prototype_methods.inc"
#include "nested_modules.inc"

static void register_ambient(TsParser *p, bool exported) {
    if (!exported && take_word(p, CF_STR_LIT("module"))) {
        string_text(p, "an ambient module name");
        expect(p, ';', "';' after ambient module declaration");
        return;
    }
    if (!exported && take_word(p, CF_STR_LIT("global"))) {
        skip_type_group(p, '{', '}');
        return;
    }
    bool function = take(p, TS_FUNCTION);
    if (!function && !take(p, TS_VAR) && !take(p, TS_LET) && !take(p, TS_CONST))
        ts_die(p->lex.token.line, "unsupported ambient declaration");
    TsToken name = name_token(p);
    if (function) {
        skip_type_group(p, '(', ')');
    }
    expect(p, ':', "':' before ambient type");
    parse_type(p, function, false, false);
    expect(p, ';', "';' after ambient declaration");
    bind_name(p, name, TS_AMBIENT, 0, exported);
}

static void register_file(TsParser *p, const char *source, uint32_t file) {
    TsLexer saved = p->lex;
    uint32_t first_forward = p->forward_count;
    uint32_t first_star = star_count;
    uint32_t importer = p->file;
    files[file].loading = true;
    /* A descriptor installed anywhere can intercept constructor writes on a
     * shared prototype, including through an alias of Object.defineProperty. */
    if (strstr(source, "defineProperty") || strstr(source, "defineProperties"))
        p->defines_properties = true;
    files[file].namespace_object = false;
    files[file].exports_slot = js_class_file(files[file].path) ? allocate_global(1) + 1 : 0;
    files[file].declaration = files[file].commonjs = false;
    g_cf.diagnostic_file = files[file].path;
    p->file = file;
    p->lex = (TsLexer){.token.line = 1, .next = source};
    advance(&p->lex);
    if (p->lex.token.kind == TS_STRING &&
        (cf_str_eq(p->lex.token.text, CF_STR_LIT("\"use strict\"")) ||
         cf_str_eq(p->lex.token.text, CF_STR_LIT("'use strict'")))) {
        advance(&p->lex);
        if (p->lex.token.line == p->lex.previous_line && p->lex.token.kind)
            expect(p, ';', "';' after directive");
        else take(p, ';');
        files[file].declaration = true;
    }
    files[file].wrapped = begin_module_wrapper(p);
    if (files[file].wrapped) files[file].declaration = true;
    if (file && native_spec_imports(p)) register_native_spec(p);
    while (p->lex.token.kind && !(files[file].wrapped && p->lex.token.kind == '}')) {
        if (take(p, ';')) continue;
        if (p->lex.token.kind == TS_IMPORT && peek_kind(p) != '(') {
            advance(&p->lex);
            register_import(p);
            continue;
        }
        bool exported = take(p, TS_EXPORT);
        if (exported && export_clause(p)) {
            files[file].declaration = true;
            continue;
        }
        TsToken start = p->lex.token;
        bool is_default = exported && take(p, TS_DEFAULT);
        TsLexer saved_name = p->lex;
        bool async = take_word(p, CF_STR_LIT("async")) && p->lex.token.kind == TS_FUNCTION &&
                     p->lex.token.line == saved_name.token.line;
        if (!async) p->lex = saved_name;
        if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_CLASS)
            take_word(p, CF_STR_LIT("abstract"));
        if (p->lex.token.kind == TS_FUNCTION) {
            register_function(p, exported, is_default, async);
        } else if (take(p, TS_CLASS)) {
            register_class(p, exported, is_default);
        } else if (!is_default && p->lex.token.kind == TS_NAME && peek_kind(p) == TS_NAME &&
                   take_word(p, CF_STR_LIT("namespace"))) {
            register_namespace(p, exported);
        } else if (is_default) {
            register_global(p, start, true, false, false);
        } else if (take_word(p, CF_STR_LIT("declare"))) {
            register_ambient(p, exported);
            files[file].declaration = true;
        } else if (take(p, TS_INTERFACE)) {
            bind_name(p, name_token(p), TS_TYPE, 0, exported);
            p->syntax_only = true;
            syntax_type_parameters(p);
            if (take(p, TS_EXTENDS)) {
                do { parse_type(p, false, false, false); } while (take(p, ','));
            }
            p->syntax_only = false;
            skip_type_group(p, '{', '}');
        } else if (p->lex.token.kind == TS_NAME && peek_kind(p) == TS_NAME &&
                   take_word(p, CF_STR_LIT("type"))) {
            TsBinding *alias = bind_name(p, name_token(p), TS_TYPE, 0, exported);
            uint32_t outer = p->type_params;
            bool generic = p->lex.token.kind == '<';
            type_parameters(p, true);
            expect(p, '=', "'=' in type alias");
            uint8_t type = parse_type(p, false, false, false);
            p->type_params = outer;
            /* Keep structural and recursive aliases erased. NativeHandle
             * is reserved for an explicit import from cfabric:native. */
            if (!generic && type != TS_TYPE_ANY && type != TS_TYPE_HANDLE) alias->id = type;
            expect(p, ';', "';' after type alias");
        } else {
            if (initializer_count == MAX_CORES)
                ts_die(p->lex.token.line, "too many module initializers");
            if (!exported && (register_export_star(p) || register_prototype_method(p) || register_inherits(p) ||
                              register_commonjs_export(p) || register_deferred(p))) continue;
            int kind = p->lex.token.kind;
            if (kind == TS_ENUM || kind == TS_CONST || kind == TS_LET || kind == TS_VAR) {
                advance(&p->lex);
                if (kind != TS_ENUM && take(p, '{')) {
                    destructure_require(p, false, exported);
                    continue;
                }
                bool writable = kind == TS_LET || kind == TS_VAR;
                do {
                    TsToken name = name_token(p);
                    if (!register_global(p, name, exported, kind == TS_ENUM, writable)) break;
                } while (true);
            } else if (!exported && (kind == TS_CONSOLE || kind == TS_NAME || kind == TS_IF ||
                                     kind == TS_FOR || kind == TS_WHILE || kind == TS_SWITCH ||
                                     kind == TS_TRY || kind == TS_THROW || kind == TS_STRING || kind == '{' ||
                                     kind == TS_NEW || kind == TS_IMPORT || kind == TS_VOID || kind == TS_AWAIT || kind == '(' || kind == '[')) {
                uint32_t init_index = initializer_count++;
                initializers[init_index] = (TsInitializer){.lex = p->lex, .file = file, .global = -1};
                if (kind == TS_CONSOLE) {
                    console_log_start(p);
                    skip_to_closing(p, '(', ')');
                    console_log_end(p);
                    syntax_end(p);
                } else {
                    p->syntax_only = true;
                    syntax_statement(p);
                    p->syntax_only = false;
                }
                initializers[init_index].end = p->lex.token.text.ptr;
                initializers[init_index].closures = initializer_range_closures(
                    initializers[init_index].lex.token.text.ptr, p->lex.token.text.ptr);
            } else {
                ts_die(p->lex.token.line, "unsupported top-level token '%.*s'",
                       CF_STR_FMT(p->lex.token.text));
            }
        }
    }
    if (files[file].wrapped) end_module_wrapper(p);
    /* Forward structural names have a known boxed ABI. Never silently
     * change the calling convention of a later scalar alias. */
    for (uint32_t i = first_forward; i < p->forward_count; i++) {
        TsToken name = forward_types[i];
        const TsBinding *type = find_binding(file, name.text);
        if (!type || (type->kind != TS_CLASS_DECL && type->kind != TS_ENUM_OBJECT &&
                      !(type->kind == TS_TYPE && !type->id)))
            ts_die(name.line, "unsupported type '%.*s'", CF_STR_FMT(name.text));
    }
    p->forward_count = first_forward;
    for (uint32_t i = 0; i < export_count; i++) {
        TsExport *item = &exports[i];
        if (item->file != file) continue;
        if (find_export(file, item->name.text))
            ts_die(item->name.line, "duplicate export '%.*s'", CF_STR_FMT(item->name.text));
        item->binding = item->source == UINT32_MAX ? NULL :
                        item->local.kind == '*' ? &namespace_exports[item->source] :
                        item->source == file ? find_binding(file, item->local.text)
                                             : find_export(item->source, item->local.text);
        /* An ordinary named import can use a re-exported type. Preserve
         * primitive aliases, without turning a class into a value export. */
        if (item->type_only && (!item->binding || item->binding->kind != TS_TYPE)) {
            static const TsBinding erased = {.kind = TS_TYPE};
            item->binding = &erased;
        }
        if (!item->binding)
            ts_die(item->local.line, "unknown export '%.*s'", CF_STR_FMT(item->local.text));
    }
    resolve_stars(p, first_star);
    if (files[file].commonjs && !find_export(file, CF_STR_LIT("default"))) {
        TsToken name = {CF_STR_LIT("default"), TS_DEFAULT, 1};
        bind_name(p, name, TS_NAMESPACE, file, true);
    }
    files[file].loading = false;
    file_order[file_order_count++] = file;
    p->lex = saved;
    p->file = importer;
    g_cf.diagnostic_file = files[importer].path;
}

/* Numeric members install both directions. String members only map the
 * identifier to its value and cannot seed an implicit numeric successor. */
static TsValue enum_object(TsParser *p) {
    expect(p, '{', "'{' before enum members");
    TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    double next = 0;
    bool automatic = true;
    while (p->lex.token.kind != '}') {
        TsToken name = name_token(p);
        TsValue key = ascii_literal(p, name.text);
        bool explicit = take(p, '=');
        if (explicit && p->lex.token.kind == TS_STRING) {
            set_property(p, object, key, string_literal(p, p->lex.token), name.line);
            advance(&p->lex);
            automatic = false;
        } else {
            if (explicit) {
                bool negative = take(p, '-');
                TsToken number = p->lex.token;
                expect(p, TS_NUM, "a string or numeric enum literal");
                next = decimal_literal(number);
                if (negative) next = -next;
                automatic = true;
            } else if (!automatic) {
                ts_die(name.line, "enum member after string requires an initializer");
            }
            set_property(p, object, key, number_value(p, next), name.line);
            char text[CF_TS_NUMBER_TEXT];
            size_t length = cf_ts_format_number(next, text);
            set_property(p, object, ascii_literal(p, cf_str(text, length)), key, name.line);
            next++;
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after enum members");
    return object;
}

static IPCore *begin_entry(TsParser *p) {
    if (g_cf.core_count >= MAX_CORES)
        ts_die(0, "too many functions for a native entry point");
    g_cf.main_core_id = (int32_t)g_cf.core_count++;
    IPCore *core = p->core = &g_cf.cores[g_cf.main_core_id];
    cf_reset_core(core);
    strcpy(core->name, "main");
    core->is_defined = true;
    core->no_fp_contract = true;
    core->ret_type = (CType){.base = TY_I32};
    entry_arguments(p, core);
    core->start_node = g_cf.node_count;
    p->concat_count = 0;
    p->has_closures = true;
    p->borrowed_params = 0;
    p->capture_names = UINT64_MAX;
    return core;
}

/* Top-level code is one function, so a module variable that no function or
 * other file mentions can be a local of it like any other. */
static const TsBinding *promotable(TsParser *p, const TsInitializer *init) {
    uint32_t id = (uint32_t)init->global;
    if (!ts_inferring || init->is_enum || init->empty || global_shared[id] || global_captured[id] ||
        global_const_str[id].text.ptr || p->local_count >= MAX_LOCALS / 4) return NULL;
    const TsBinding *found = NULL;
    for (uint32_t i = 0; i < binding_count; i++) {
        const TsBinding *item = &bindings[i];
        if (!global_binding(item) || item->id != id) continue;
        if (found || item->exported || item->file != p->file) return NULL;
        found = item;
    }
    if (!found || !found->name.len) return NULL;
    for (uint32_t i = 0; i < export_count; i++)
        if (exports[i].binding == found) return NULL;
    /* Closures are lowered later. Any mention next to one is enough. */
    for (uint32_t i = 0; i < initializer_count; i++) {
        const TsInitializer *item = &initializers[i];
        if (item->file != p->file || !item->closures || !item->end) continue;
        const char *s = item->lex.token.text.ptr, *last = item->end - found->name.len;
        for (; s && s <= last; s++) {
            s = memchr(s, found->name.ptr[0], (size_t)(last - s) + 1);
            if (!s) break;
            /* AUDIT[BLACK] TS-05 (source): s[-1] reads 1B before source buffer at byte 0 (underflow UB) */
            if (!memcmp(s, found->name.ptr, found->name.len) && !name_start(s[-1]) && !name_start(s[found->name.len]))
                return NULL;
        }
    }
    return found;
}

static void promote_global(TsParser *p, const TsInitializer *init, const TsBinding *binding, TsValue value) {
    uint32_t id = (uint32_t)init->global;
    bool read_only = binding->kind != TS_MUTABLE;
    value = materialize(p, value);
    if (value.type == TS_TYPE_INT) value = coerce(p, 0, TY_F64, value);
    if ((!read_only && global_dynamic[id]) || (value.type != TY_F64 && value.type != TY_BOOL && !managed_type(value.type)))
        value = coerce(p, 0, TS_TYPE_ANY, value);
    uint16_t index = slot(p, value.type);
    write_slot(p, value, index);
    p->locals[p->local_count++] = (TsLocal){.name = binding->name, .slot = index, .type = value.type,
        .elem_type = TY_VOID, .read_only = read_only, .class_id = value.class_id, .global = id + 1};
    global_types[id] = value.type;
    global_promoted[id] = true;
}

/* Put promoted variables back into module memory: all of them for the next
 * initializer group, or at the end of a file those that need a release. */
static void store_promoted(TsParser *p, bool all) {
    for (unsigned i = 0; i < p->local_count; i++) {
        const TsLocal *local = &p->locals[i];
        if (!all && !managed_type(local->type)) continue;
        global_promoted[local->global - 1] = false;
        store_part_word(p, global_address(p, local->global - 1), 0,
                        read_slot(p, local->type, local->slot), local->type == TY_F64);
        global_promoted[local->global - 1] = true;
    }
}

static void load_promoted(TsParser *p) {
    for (unsigned i = 0; i < p->local_count; i++) {
        TsLocal *local = &p->locals[i];
        bool number = local->type == TY_F64;
        global_promoted[local->global - 1] = false;
        uint16_t wire = emit(p, OP_MEM_LD, number ? FLAG_FLOAT : 0, number ? MEM_F64 : MEM_I64,
                             global_address(p, local->global - 1), WIRE_NONE, 0);
        global_promoted[local->global - 1] = true;
        local->slot = slot(p, local->type);
        write_slot(p, ts_value(local->type, local->type == TY_BOOL ? boolean_bit(p, wire) : wire), local->slot);
    }
}

static void finish_initializers(TsParser *p, uint32_t *groups, unsigned *count) {
    store_promoted(p, true);
    IPCore *core = p->core;
    uint32_t id = g_cf.main_core_id;
    snprintf(core->name, sizeof(core->name), ".Lcf_ts_init_%u", id);
    cf_core_origin(core, NULL, 0, "<module top-level code>");
    core->is_static = true;
    core->ret_type = abi_type(TY_VOID);
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    groups[(*count)++] = id;
    cf_native_batch_save(MAX_NODES / 3);
    begin_entry(p);
    load_promoted(p);
}

static void lower_initializers(TsParser *p) {
    uint32_t groups[MAX_CORES];
    unsigned count = 0;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (!functions[i].mutable_slot) continue;
        TsValue fn = function_value(p, i);
        store_part_word(p, global_address(p, functions[i].mutable_slot-1), 0, fn.wire, false);
    }
    for (uint32_t f = 0; f < file_count; f++) {
        if (!files[f].exports_slot) continue;
        TsValue object = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
        store_part_word(p, global_address(p, files[f].exports_slot-1), 0, object.wire, false);
    }
    for (uint32_t id = 1; id <= class_count; id++) {
        if (g_cf.node_count >= MAX_NODES / 3) finish_initializers(p, groups, &count);
        initialize_class(p, id);
    }
    lowering_functions = false;
    /* Dependencies run before their importers, even for an import appearing
     * after the first executable statement of the importing file. */
    for (uint32_t f = 0; f < file_order_count; f++) {
        p->file = file_order[f];
        g_cf.diagnostic_file = files[p->file].path;
        for (uint32_t i = 0; i < initializer_count; i++) {
            TsInitializer init = initializers[i];
            if (init.file != p->file) continue;
            if (g_cf.node_count >= MAX_NODES / 3 || p->core->num_locals > MAX_LOCALS / 2)
                finish_initializers(p, groups, &count);
            p->lex = init.lex;
            p->has_closures = init.closures;
            p->scope_start = p->local_count;
            if (init.global < 0) {
                statement(p);
            } else if (init.prototype_of) {
                initialize_prototype(p, &init);
            } else {
                int line = p->lex.token.line;
                TsValue value = init.empty ? empty_value(p, false) : init.is_enum ? enum_object(p) : expression(p, 1);
                if (!init.empty && !init.is_enum && p->lex.token.kind != ',') syntax_end(p);
                if (!init.empty && init.type != TY_VOID) value = coerce(p, line, init.type, value);
                const TsBinding *binding = promotable(p, &init);
                if (binding) {
                    promote_global(p, &init, binding, value);
                    continue;
                }
                value = coerce(p, line, global_types[init.global], value);
                global_classes[init.global] = value.class_id;
                store_part_word(p, global_address(p, init.global), 0, value.wire, value.type == TY_F64);
                global_ready[init.global] = true;
            }
        }
        store_promoted(p, false);
        p->local_count = p->scope_start = 0;
        if (files[p->file].exports_slot) publish_namespace(p, p->file);
    }
    if (count) {
        finish_initializers(p, groups, &count);
        TsValue args[2];
        load_arguments(p, args);
        for (unsigned i = 0; i < count; i++)
            emit_call(p, OP_CORE_CALL, groups[i], call_signature(OP_CORE_CALL, groups[i]), args);
    }
}

static void release_globals(TsParser *p, uint32_t count) {
    while (count) {
        uint32_t id = --count;
        if (unboxed_global(id) || global_types[id] == TY_VOID) continue;
        bool promoted = global_promoted[id];
        global_promoted[id] = false;
        TsValue value = global_value(p, id);
        value.type = global_types[id];
        release_value(p, value);
        store_part_word(p, global_address(p, id), 0, constant(p, 0, 0), false);
        global_promoted[id] = promoted; /* closures are still to be lowered */
    }
}

/* A host can own several sessions in one loaded library. Their lifetimes
 * overlap, so initialize the module graph once and release it on final close.
 * The host serializes calls just as it does for other JS module state. */
static void library_hook(TsParser *p, CfStr name, uint32_t users, int initializer) {
    if (find_function(0, name) >= 0 || find_extern(name) >= 0)
        ts_die(0, "reserved shared library symbol '%.*s'", CF_STR_FMT(name));
    IPCore *core = begin_entry(p);
    cf_str_terminate(core->name, name);
    core->ret_type = abi_type(TY_VOID);
    uint32_t done = label(p);
    uint16_t address = global_address(p, users);
    uint16_t count = emit(p, OP_MEM_LD, 0, MEM_I64, address, WIRE_NONE, 0);
    if (initializer < 0) branch(p, OP_BRZ, count, done);
    uint16_t next = op(p, initializer >= 0 ? OP_ADD : OP_SUB, 0, count, constant(p, 0, 1));
    store_part_word(p, address, 0, next, false);
    branch(p, OP_BRNZ, initializer >= 0 ? count : next, done);
    if (initializer >= 0) {
        emit_call(p, OP_CORE_CALL, initializer, call_signature(OP_CORE_CALL, initializer), NULL);
    } else {
        if (uses_process) runtime_call(p, CF_STR_LIT("__cf_ts_process_exit"), TY_F64, NULL, 0);
        release_globals(p, users);
    }
    branch(p, OP_LABEL, WIRE_NONE, done);
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    cf_native_batch_save(MAX_NODES / 3);
}

static void lower_library(TsParser *p) {
    begin_entry(p);
    initialize_process(p);
    lower_initializers(p);
    int initializer = g_cf.main_core_id;
    strcpy(p->core->name, ".Lcf_ts_library_init");
    p->core->is_static = true;
    p->core->ret_type = abi_type(TY_VOID);
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    cf_native_batch_save(MAX_NODES / 3);
    uint32_t users = allocate_global(0);
    g_cf.globals[users].type = abi_type(TY_I64);
    library_hook(p, CF_STR_LIT("cf_ts_init"), users, initializer);
    library_hook(p, CF_STR_LIT("cf_ts_fini"), users, -1);
    g_cf.main_core_id = -1;
}

static void lower_entry(TsParser *p, int id) {
    if (find_extern(CF_STR_LIT("main")) >= 0) ts_die(0, "native symbol 'main' conflicts with the entry point");
    begin_entry(p);
    initialize_process(p);
    lower_initializers(p);
    IPCore *core = p->core;
    TsValue value = id >= 0 ? emit_call(p, OP_CORE_CALL, id, call_signature(OP_CORE_CALL, id), NULL) :
                   ts_value(TY_VOID, WIRE_NONE);
    if (uses_process) {
        TsValue code = runtime_call(p, CF_STR_LIT("__cf_ts_process_exit"), TY_F64, NULL, 0);
        if (value.type == TY_VOID) value = code;
    }
    release_globals(p, g_cf.global_count);
    uint16_t status = value.type == TY_VOID ? constant(p, FLAG_NONNEG, 0) : op(p, OP_FTOI, 0, value.wire, WIRE_NONE);
    emit(p, OP_RET, 0, 0, status, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
}
