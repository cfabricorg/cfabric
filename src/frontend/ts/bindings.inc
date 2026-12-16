/* File-local bindings, exports and local variable lookup. */
static TsBinding *own_binding(uint32_t file, CfStr name) {
    for (uint32_t i = 0; i < binding_count; i++)
        if (bindings[i].file == file && cf_str_eq(bindings[i].name, name)) return &bindings[i];
    return NULL;
}

static TsBinding *find_binding(uint32_t file, CfStr name) {
    TsBinding *binding = own_binding(file, name);
    if (!binding && namespace_parent[file]) return own_binding(namespace_parent[file] - 1, name);
    return binding;
}

static const TsBinding *find_export(uint32_t file, CfStr name) {
    const TsBinding *binding = own_binding(file, name);
    if (binding && binding->exported) return binding;
    for (uint32_t i = 0; i < export_count; i++)
        if (exports[i].file == file && cf_str_eq(exports[i].name.text, name)) return exports[i].binding;
    return NULL;
}

static TsBinding *bind_name(TsParser *p, TsToken name, enum TsBindingKind kind, uint32_t id, bool exported) {
    if (own_binding(p->file, name.text))
        cf_die(name.line, "TypeScript: duplicate binding '%.*s'", CF_STR_FMT(name.text));
    if (binding_count == sizeof(bindings) / sizeof(*bindings))
        cf_die(name.line, "TypeScript: too many module bindings");
    TsBinding *binding = &bindings[binding_count++];
    *binding = (TsBinding){name.text, p->file, id, kind, exported, NULL, false};
    return binding;
}

static bool global_binding(const TsBinding *binding) {
    return binding && (binding->kind == TS_GLOBAL || binding->kind == TS_MUTABLE ||
                       binding->kind == TS_ENUM_OBJECT);
}

static void bind_alias(TsParser *p, TsToken name, const TsBinding *item, bool exported) {
    enum TsBindingKind kind = item->kind == TS_MUTABLE ? TS_GLOBAL : item->kind;
    bind_name(p, name, kind, item->id, exported)->lower = item->lower;
}

static int find_function(uint32_t file, CfStr name) {
    const TsBinding *binding = find_binding(file, name);
    return binding && binding->kind == TS_FUNC ? (int)binding->id : -1;
}

static const TsModule *find_module(uint32_t file, CfStr name) {
    const TsBinding *binding = find_binding(file, name);
    return binding && binding->kind == TS_NATIVE ? &modules[binding->id] : NULL;
}

static TsLocal *find_local(TsParser *p, CfStr name) {
    for (unsigned i = p->local_count; i > 0; i--)
        if (cf_str_eq(p->locals[i - 1].name, name)) return &p->locals[i - 1];
    return NULL;
}

static void check_runtime_binding(TsParser *p, TsToken name) {
    const TsBinding *binding = find_binding(p->file, name.text);
    if (binding && binding->kind == TS_CJS_PARTIAL)
        cf_die(name.line, "TypeScript: circular require needs a static namespace alias");
    if (binding && binding->kind == TS_AMBIENT)
        cf_die(name.line, "TypeScript: ambient '%.*s' requires a host implementation", CF_STR_FMT(name.text));
}

static bool variable(TsParser *p, CfStr name) {
    const TsBinding *binding = find_binding(p->file, name);
    return find_local(p, name) || global_binding(binding);
}
