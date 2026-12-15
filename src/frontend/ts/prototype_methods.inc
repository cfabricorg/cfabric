/* A static assignment to F.prototype identifies a constructor function.
 * Give it the same hidden receiver as a class constructor before lowering
 * any bodies. The original core keeps its source, defaults and parameter names. */
static uint32_t function_class(TsParser *p, TsToken name, TsBinding *binding) {
    if (binding && binding->kind == TS_CLASS_DECL) return binding->id;
    if (!binding || binding->kind != TS_FUNC || functions[binding->id].file != p->file)
        cf_die(name.line, "TypeScript: expected a local constructor function '%.*s'", CF_STR_FMT(name.text));
    uint32_t ctor = binding->id;
    TsFunction *fn = &functions[ctor];
    if (fn->class_id) cf_die(name.line, "TypeScript: constructor alias cannot add prototype methods");
    IPCore *core = &g_cf.cores[ctor];
    uint8_t count = core->num_params;
    if (count >= TS_MAX_PARAMS) cf_die(name.line, "TypeScript: too many constructor parameters");
    CfStr names[TS_MAX_PARAMS] = {CF_STR_LIT("this")};
    for (uint8_t i = 0; i < count; i++) names[i + 1] = g_cf.body_params[core->body_param_offset + i].name;
    uint32_t offset = cf_reserve_param_types(count + 1);
    g_cf.param_types[offset] = abi_type(TS_TYPE_ANY);
    for (uint8_t i = 0; i < count; i++) g_cf.param_types[offset + 1 + i] = g_cf.param_types[core->param_offset + i];
    core->param_offset = offset;
    core->body_param_offset = cf_save_body_params(names, count + 1);
    core->num_params++;
    core->ret_type = abi_type(TY_VOID);
    uint32_t id = new_class(binding, name.line);
    classes[id].first_method = ctor;
    classes[id].end_method = ctor + 1;
    classes[id].function_constructor = true;
    fn->class_id = fn->receiver_class = id;
    fn->name = CF_STR_LIT("constructor");
    fn->required++;
    return id;
}

static bool register_prototype_method(TsParser *p) {
    TsToken name = p->lex.token;
    if (name.kind != TS_NAME) return false;
    TsBinding *binding = find_binding(p->file, name.text);
    if (!binding || (binding->kind != TS_FUNC && binding->kind != TS_CLASS_DECL)) return false;
    TsLexer saved = p->lex;
    advance(&p->lex);
    if (!take(p, '.') || !take_word(p, CF_STR_LIT("prototype")) || !take(p, '.')) {
        p->lex = saved;
        return false;
    }
    TsToken method = name_token(p);
    if (!take(p, '=') || !take(p, TS_FUNCTION)) {
        p->lex = saved;
        return false;
    }
    if (p->lex.token.kind == TS_NAME) name_token(p);
    uint32_t id = function_class(p, name, binding);
    TsClass *info = &classes[id];
    if (!info->function_constructor || functions[info->first_method].file != p->file ||
        own_member(id, method.text, TS_METHOD) >= 0)
        cf_die(name.line, "TypeScript: expected a new method on a local constructor function");
    register_callable(p, method, id, true, -1);
    info->end_method = g_cf.core_count;
    syntax_end(p);
    return true;
}

static bool register_inherits(TsParser *p) {
    if (p->lex.token.kind != TS_NAME) return false;
    const TsBinding *util = find_binding(p->file, p->lex.token.text);
    if (!util || (util->kind != TS_NAMESPACE && util->kind != TS_BUILTIN)) return false;
    TsLexer saved = p->lex;
    advance(&p->lex);
    if (util->kind == TS_NAMESPACE) {
        if (!take(p, '.') || !take_word(p, CF_STR_LIT("inherits"))) goto ordinary;
        util = find_export(util->id, CF_STR_LIT("inherits"));
    }
    if (!util || util->kind != TS_BUILTIN || util->lower != parse_util_call ||
        util->id != UTIL_INHERITS || !take(p, '(')) goto ordinary;
    TsToken child = name_token(p);
    expect(p, ',', "',' before parent constructor");
    TsToken base = name_token(p);
    expect(p, ')', "')' after parent constructor");
    syntax_end(p);
    uint32_t parent = function_class(p, base, find_binding(p->file, base.text));
    uint32_t id = function_class(p, child, find_binding(p->file, child.text));
    if (parent == id || !classes[parent].function_constructor || !classes[id].function_constructor ||
        functions[classes[id].first_method].file != p->file || classes[id].base)
        cf_die(child.line, "TypeScript: invalid constructor pair for util.inherits");
    for (uint32_t i = parent; i; i = classes[i].base)
        if (i == id) cf_die(child.line, "TypeScript: cyclic constructor inheritance");
    classes[id].base = parent;
    return true;
ordinary:
    p->lex = saved;
    return false;
}

static TsValue base_constructor_call(TsParser *p, TsToken name, uint32_t base) {
    if (!classes[base].function_constructor || classes[p->method_class].base != base ||
        !take_word(p, CF_STR_LIT("call")))
        cf_die(name.line, "TypeScript: expected a base constructor call");
    expect(p, '(', "'(' after call");
    expect(p, TS_THIS, "'this' before base arguments");
    if (p->lex.token.kind != ')') expect(p, ',', "',' before base arguments");
    TsValue instance = {TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, p->locals[0].slot), p->locals[0].class_id};
    invoke_constructor(p, name, instance, base);
    return ts_value(TY_VOID, WIRE_NONE);
}
