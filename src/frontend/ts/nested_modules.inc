/* A literal require inside a body can refer to the module that imports it.
 * Resolve those edges after registering the static dependency graph. */
typedef struct {
    CfStr spec;
    uint32_t importer, module;
    int line;
    bool dynamic;
} TsNestedModule;

static TsNestedModule nested_modules[MAX_CORES];
static uint32_t nested_count;

static void record_reference(TsParser *p) {
    if (process_name(p->lex.token.text)) uses_process = true;
    if (js_class_file(files[p->file].path) && peek_kind(p) == '=') {
        TsBinding *item = find_binding(p->file, p->lex.token.text);
        if (item && item->kind == TS_FUNC && functions[item->id].file == p->file) {
            uint32_t slot = allocate_global(p->lex.token.line);
            functions[item->id].mutable_slot = slot+1;
            item->kind = TS_MUTABLE;
            item->id = slot;
        }
    }
    bool dynamic = p->lex.token.kind == TS_IMPORT;
    if (!dynamic && !cf_str_eq(p->lex.token.text, CF_STR_LIT("require"))) return;
    TsLexer lex = p->lex;
    advance(&lex);
    if (lex.token.kind != '(') return;
    if (dynamic) uses_import_call = true;
    advance(&lex);
    if (lex.token.kind != TS_STRING) return;
    CfStr spec = cf_str(lex.token.text.ptr+1, lex.token.text.len-2);
    for (uint32_t i = 0; i < nested_count; i++)
        if (nested_modules[i].importer == p->file && nested_modules[i].dynamic == dynamic &&
            cf_str_eq(nested_modules[i].spec, spec)) return;
    if (nested_count == MAX_CORES) ts_die(lex.token.line, "too many literal imports");
    nested_modules[nested_count++] = (TsNestedModule){spec, p->file, 0, lex.token.line, dynamic};
}

static void load_nested_modules(TsParser *p) {
    uint32_t saved = p->file;
    for (uint32_t i = 0; i < nested_count; i++) {
        TsNestedModule *edge = &nested_modules[i];
        p->file = edge->importer;
        if (!edge->dynamic && find_binding(p->file, CF_STR_LIT("require"))) continue;
        uint32_t previous = file_order_count;
        g_cf.diagnostic_file = files[p->file].path;
        edge->module = load_module(p, edge->spec, edge->line, edge->dynamic ? TS_ES_IMPORT : TS_REQUIRE);
        /* A literal import can be awaited at top level. Run the new
         * dependency group before its importer, in registration order. */
        if (edge->dynamic && previous < file_order_count) {
            uint32_t pos = 0, group[TS_MAX_FILES];
            while (pos < previous && file_order[pos] != edge->importer) pos++;
            uint32_t count = file_order_count - previous;
            memcpy(group, file_order + previous, count * sizeof(*group));
            memmove(file_order + pos + count, file_order + pos, (previous - pos) * sizeof(*group));
            memcpy(file_order + pos, group, count * sizeof(*group));
        }
        if (edge->dynamic && !files[edge->module].exports_slot)
            files[edge->module].exports_slot = allocate_global(edge->line)+1;
    }
    p->file = saved;
    g_cf.diagnostic_file = files[saved].path;
}

static TsValue runtime_binding(TsParser *p, const TsBinding *item) {
    if (global_binding(item)) return retain_value(p, global_value(p, item->id));
    if (item->kind == TS_FUNC) return function_value(p, item->id);
    if (item->kind == TS_CLASS_DECL) return class_value(p, item->id);
    if (item->kind == TS_NAMESPACE) return namespace_value(p, item->id);
    ts_die(p->lex.token.line, "unavailable module value '%.*s'", CF_STR_FMT(item->name));
}

static TsValue namespace_value(TsParser *p, uint32_t file) {
    if (p->lex.token.kind == '.') {
        TsLexer saved = p->lex;
        advance(&p->lex);
        TsToken property = p->lex.token;
        const TsBinding *item = find_export(file, property.text);
        advance(&p->lex);
        if (item && !is_update(p->lex.token, property.line, true) && item->kind != TS_NAMESPACE)
            return runtime_binding(p, item);
        p->lex = saved;
    }
    if (files[file].exports_slot) return retain_value(p, global_value(p, files[file].exports_slot-1));
    TsValue path = ascii_literal(p, cf_str_cstr(files[file].path));
    return call_builtin(p, CF_STR_LIT("__cf_ts_node_namespace"), TS_TYPE_ANY, &path, 1);
}

static void publish_namespace(TsParser *p, uint32_t file) {
    TsValue object = global_value(p, files[file].exports_slot-1);
    bool full = uses_import_call || files[file].namespace_object;
    for (uint32_t i = 0; i < export_count; i++) {
        TsExport *item = &exports[i];
        if (item->file != file || (!full && item->name.kind == TS_DEFAULT) || !item->binding ||
            item->binding->kind == TS_TYPE ||
            (item->binding->kind == TS_NAMESPACE && !files[item->binding->id].namespace_object) ||
            item->binding->kind == TS_BUILTIN) continue;
        TsValue value = runtime_binding(p, item->binding);
        set_property(p, object, ascii_literal(p, item->name.text), value, item->name.line);
    }
    if (!full) return;
    for (uint32_t i = 0; i < binding_count; i++) {
        const TsBinding *item = &bindings[i];
        if (item->file != file || !item->exported || item->kind == TS_TYPE ||
            item->kind == TS_NAMESPACE || item->kind == TS_BUILTIN) continue;
        set_property(p, object, ascii_literal(p, item->name), runtime_binding(p, item), 0);
    }
    if (!uses_import_call) return;
    if (files[file].path) {
        TsValue args[] = {ascii_literal(p, cf_str_cstr(files[file].path)), object};
        runtime_call(p, CF_STR_LIT("__cf_ts_publish_module"), TY_VOID, args, 2);
    }
    for (uint32_t i = 0; i < nested_count; i++) {
        if (!nested_modules[i].dynamic || nested_modules[i].module != file) continue;
        TsValue args[] = {ascii_literal(p, nested_modules[i].spec), object};
        runtime_call(p, CF_STR_LIT("__cf_ts_publish_module"), TY_VOID, args, 2);
    }
}

static TsValue require_value(TsParser *p) {
    int line = p->lex.token.line;
    CfStr spec = string_text(p, "a literal module name in require()");
    expect(p, ')', "')' after require argument");
    for (uint32_t i = 0; i < nested_count; i++) {
        const TsNestedModule *edge = &nested_modules[i];
        if (edge->dynamic || edge->importer != p->file || !cf_str_eq(edge->spec, spec)) continue;
        const TsBinding *item = find_export(edge->module, CF_STR_LIT("default"));
        return item ? runtime_binding(p, item) : namespace_value(p, edge->module);
    }
    ts_die(line, "unresolved literal require '%.*s'", CF_STR_FMT(spec));
}

/* TypeScript's CommonJS export-star helper publishes all named exports. */
static bool register_export_star(TsParser *p) {
    TsLexer saved = p->lex;
    if (!take_word(p, CF_STR_LIT("__exportStar"))) return false;
    if (!take(p, '(') || !take_word(p, CF_STR_LIT("require")) || !take(p, '(') ||
        p->lex.token.kind != TS_STRING) goto ordinary;
    CfStr spec = string_text(p, "a module specifier");
    if (!take(p, ')') || !take(p, ',') || !take_word(p, CF_STR_LIT("exports")) || !take(p, ')'))
        goto ordinary;
    syntax_end(p);
    uint32_t source = load_module(p, spec, saved.token.line, TS_REQUIRE);
    uint32_t end = export_count;
    for (uint32_t i = 0; i < end; i++) {
        TsExport *item = &exports[i];
        if (item->file != source || item->name.kind == TS_DEFAULT ||
            cf_str_eq(item->name.text, CF_STR_LIT("__esModule"))) continue;
        bool exists = false;
        for (uint32_t j = 0; j < export_count; j++)
            if (exports[j].file == p->file && cf_str_eq(exports[j].name.text, item->name.text)) exists = true;
        if (!exists) add_export(p, source, item->name, item->name);
    }
    files[p->file].commonjs = true;
    return true;
ordinary:
    p->lex = saved;
    return false;
}
