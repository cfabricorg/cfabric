/* Lower each callback to an ordinary native core. The first three slots
 * borrow the capture array, receiver and argument array for this invocation. */
typedef struct {
    uint32_t first, count, named, constructor;
    bool active, resume, expression_name;
} TsClosure;
static TsClosure closures[MAX_CORES];
static TsLocal captures[MAX_CORES * 2];
static uint32_t capture_count;

static TsValue callback_item(TsParser *p, uint16_t index, unsigned i) {
    TsValue args[] = {ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index)), number_value(p, i)};
    return runtime_call(p, CF_STR_LIT("__cf_ts_item"), TS_TYPE_ANY, args, 2);
}

/* Box mutable lexical bindings before branching, so sibling callbacks and
 * the enclosing function always see the same value. */
static void share_local(TsParser *p, TsLocal *local) {
    if (!p->has_closures || local->read_only || local->cell || local->type == TS_TYPE_HANDLE) return;
    if ((local->type == TY_F64 || local->type == TY_BOOL) &&
        !(p->capture_names & capture_bit(local->name))) return;
    TsValue value = ts_value(local->type, read_slot(p, local->type, local->slot));
    TsValue cell = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    append_array_item(p, cell, value, p->lex.token.line);
    local->slot = slot(p, TS_TYPE_ANY);
    local->cell = true;
    write_slot(p, cell, local->slot);
}

static uint32_t callback_core(TsParser *p, TsLexer start, uint32_t named) {
    if (g_cf.core_count == MAX_CORES) ts_die(start.token.line, "too many callbacks");
    uint32_t id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_ts_cb_%u", id);
    cf_core_origin(core, files[p->file].path, start.token.line, "<callback>");
    core->is_static = true;
    core->no_fp_contract = true;
    core->ret_type = abi_type(TS_TYPE_ANY);
    core->num_params = 3;
    core->param_offset = cf_reserve_param_types(3);
    for (unsigned i = 0; i < 3; i++) g_cf.param_types[core->param_offset + i] = abi_type(TS_TYPE_ANY);
    functions[id] = (TsFunction){.file = p->file, .body = start, .type_params = p->type_params};
    closures[id] = (TsClosure){.first = capture_count, .named = named, .active = true};
    return id;
}

static TsValue closure_value(TsParser *p, uint32_t id, TsValue context) {
    uint16_t code = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)id);
    TsValue args[] = {ts_value(TS_TYPE_ANY, code), context};
    TsValue result = runtime_call(p, CF_STR_LIT("__cf_ts_closure"), TS_TYPE_ANY, args, 2);
    release_value(p, context);
    return result;
}

static TsValue function_value(TsParser *p, uint32_t fn) {
    uint32_t id = fn;
    if (!functions[fn].dynamic) {
        if (!functions[fn].wrapper) functions[fn].wrapper = callback_core(p, p->lex, fn + 1);
        id = functions[fn].wrapper;
    }
    TsValue args[] = {closure_value(p, id, empty_value(p, false)), ascii_literal(p, functions[fn].name)};
    return call_builtin(p, CF_STR_LIT("__cf_ts_named_function"), TS_TYPE_ANY, args, 2);
}

static TsValue make_inline_closure(TsParser *p, bool expression_name) {
    TsLexer start = p->lex;
    bool ordinary = start.token.kind == TS_FUNCTION || start.token.kind == '*';
    p->syntax_only = true;
    if (take(p, TS_FUNCTION) || start.token.kind == '*') syntax_function(p, true);
    else syntax_expr(p, 1);
    p->syntax_only = false;
    uint32_t id = callback_core(p, start, 0);
    TsValue context = runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0);
    /* Scan only the body. Ignore names used solely as dotted properties. */
    TsLexer lex = start;
    CfStr inner = {0};
    if (ordinary) {
        advance(&lex);
        if (lex.token.kind == '*') advance(&lex);
        if (lex.token.kind == TS_NAME) {
            if (expression_name) inner = lex.token.text;
            advance(&lex);
        }
    }
    if (lex.token.kind == '<') generic_parameters_ahead(&lex);
    if (lex.token.kind == '(') {
        unsigned depth = 1;
        advance(&lex);
        while (depth && lex.token.kind) {
            if (lex.token.kind == '(') depth++;
            if (lex.token.kind == ')') depth--;
            advance(&lex);
        }
    } else advance(&lex);
    bool used[MAX_LOCALS] = {0};
    int prev = 0;
    bool body = ordinary;
    while (lex.token.kind && lex.token.text.ptr < p->lex.token.text.ptr) {
        /* Object methods have no function keyword. As in skip_to_closing,
         * a control block may conservatively keep extra bindings shared. */
        if (lex.token.kind == TS_ARROW || lex.token.kind == TS_FUNCTION ||
            (prev == ')' && lex.token.kind == '{')) {
            if (body) functions[id].has_closures = true;
            body = true;
        }
        if ((lex.token.kind == TS_NAME || (!ordinary && lex.token.kind == TS_THIS)) && prev != '.' && prev != TS_OPTIONAL) {
            TsLocal *local = find_local(p, lex.token.text);
            if (local && !cf_str_eq(local->name, inner)) used[local - p->locals] = true;
        }
        if (lex.token.kind == TS_VAR) functions[id].has_var = true;
        prev = lex.token.kind;
        advance(&lex);
    }
    /* Module variables are shared through their own memory, not captured. */
    bool escapes = false;
    for (unsigned i = 0; i < p->local_count; i++)
        if (used[i] && p->locals[i].global) escapes = global_captured[p->locals[i].global - 1] = true;
    if (escapes) longjmp(ts_restart, 1);
    for (unsigned i = 0; i < p->local_count; i++) {
        if (!used[i]) continue;
        TsLocal local = p->locals[i];
        if (local.type == TS_TYPE_HANDLE)
            ts_die(start.token.line, "cannot capture a borrowed NativeHandle");
        if (capture_count == sizeof(captures)/sizeof(*captures))
            ts_die(start.token.line, "too many captured bindings");
        uint8_t type = local.cell ? TS_TYPE_ANY : local.type;
        TsValue value = ts_value(type, read_slot(p, type, local.slot));
        append_array_item(p, context, retain_value(p, value), start.token.line);
        captures[capture_count++] = local;
        closures[id].count++;
    }
    TsValue fn = closure_value(p, id, context);
    if (!inner.len) return fn;
    closures[id].expression_name = true;
    TsValue args[] = {fn, ascii_literal(p, inner)};
    return call_builtin(p, CF_STR_LIT("__cf_ts_named_function"), TS_TYPE_ANY, args, 2);
}

static TsValue inline_closure(TsParser *p) {
    return make_inline_closure(p, false);
}

static TsValue append_arguments(TsParser *p, TsValue args) {
    while (p->lex.token.kind != ')') {
        int line = p->lex.token.line;
        if (take(p, TS_SPREAD)) copy_items(p, args, true, line);
        else append_array_item(p, args, expression(p, 1), line);
        if (!take(p, ',')) break;
    }
    expect(p, ')', "')' after arguments");
    return args;
}

static TsValue argument_array(TsParser *p) {
    return append_arguments(p, runtime_call(p, CF_STR_LIT("__cf_ts_any_array"), TS_TYPE_ANY, NULL, 0));
}
