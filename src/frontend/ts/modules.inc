/* Dependency loading, import clauses and export lists. */
static CfStr import_path(TsParser *p) {
    expect_word(p, "from");
    CfStr path = string_text(p, "a module path");
    syntax_end(p);
    return path;
}

#include "packages.inc"

static uint32_t file_order[TS_MAX_FILES], file_order_count;

static void register_file(TsParser *p, const char *source, uint32_t file);

/* Parse each dependency once. Source pointers stored in signatures, defaults
 * and bodies remain valid even after another file has been read. */
enum TsImportKind { TS_ES_IMPORT, TS_ES_NAMESPACE, TS_REQUIRE };

static uint32_t load_module(TsParser *p, CfStr spec, int line, enum TsImportKind kind) {
    char path[PATH_MAX];
    uint32_t builtin = load_builtin(p, spec, line);
    if (builtin) return builtin;
    if (spec.len >= 5 && !memcmp(spec.ptr, "node:", 5))
        ts_die(line, "unsupported built-in module '%.*s'", CF_STR_FMT(spec));
    resolve_module(p, spec, line, path, kind == TS_REQUIRE ? CF_STR_LIT("require") : CF_STR_LIT("import"));
    for (uint32_t i = 0; i < file_count; i++) {
        if (!files[i].path || strcmp(files[i].path, path)) continue;
        if (files[i].loading && !(i != p->file && (kind == TS_ES_NAMESPACE ||
                                                   (kind == TS_REQUIRE && files[i].commonjs))))
            ts_die(line, "circular import of '%s'", path);
        return i;
    }
    if (file_count == TS_MAX_FILES) ts_die(line, "too many imported files");
    size_t size = strlen(path) + 1;
    if (size >= sizeof(import_text) - import_used) ts_die(line, "import buffer full");
    uint32_t id = file_count++;
    files[id].path = memcpy(import_text + import_used, path, size);
    import_used += size;
    cf_safe_check_read(path, "module", line);
    FILE *input = cf_safe_fopen(path);
    if (!input) ts_die(line, "cannot open module '%s'", path);
    char *text = import_text + import_used;
    size_t available = sizeof(import_text) - import_used;
    size_t length = fread(text, 1, available, input);
    bool failed = ferror(input);
    fclose(input);
    if (failed || memchr(text, 0, length)) ts_die(line, "cannot read module '%s'", path);
    if (length == available) ts_die(line, "import buffer full at '%s'", path);
    text[length] = 0;
    import_used += length + 1;
    enter(p);
    register_file(p, text, id);
    p->depth--;
    return id;
}

static void import_binding(TsParser *p, uint32_t module, CfStr spec, TsToken original, TsToken local) {
    if (!module) {
        bool handle = cf_str_eq(spec, CF_STR_LIT("cfabric:native")) &&
                      cf_str_eq(original.text, CF_STR_LIT("NativeHandle"));
        bind_name(p, local, handle ? TS_HANDLE_TYPE : TS_TYPE, 0, false);
        return;
    }
    const TsBinding *binding = find_export(module, original.text);
    if (!binding)
        ts_die(original.line, "'%.*s' is not exported by '%.*s'",
               CF_STR_FMT(original.text), CF_STR_FMT(spec));
    bind_alias(p, local, binding, false);
}

static void register_import(TsParser *p) {
    bool type_only = take_word(p, CF_STR_LIT("type"));
    TsToken local = {0};
    if (p->lex.token.kind == TS_NAME) local = name_token(p);
    bool named = !local.kind || take(p, ',');
    TsToken space = {0};
    if (named && take(p, '*')) {
        expect_word(p, "as");
        space = name_token(p);
        named = false;
    }
    TsLexer names = p->lex;
    if (named) {
        expect(p, '{', "'{' before imports");
        names = p->lex;
        skip_to_closing(p, '{', '}');
        expect(p, '}', "'}' after imports");
    }
    CfStr spec = import_path(p);
    uint32_t module = 0;
    if (!p->syntax_only && !type_only && (local.kind || space.kind))
        module = load_module(p, spec, local.kind ? local.line : space.line, local.kind ? TS_ES_IMPORT : TS_ES_NAMESPACE);
    if (!p->syntax_only && space.kind) {
        enum TsBindingKind kind = files[module].loading ? TS_FORWARD_NAMESPACE : TS_NAMESPACE;
        bind_name(p, space, type_only ? TS_TYPE : kind, module, false);
    }
    if (!p->syntax_only && local.kind) {
        TsToken original = {CF_STR_LIT("default"), TS_DEFAULT, local.line};
        import_binding(p, module, spec, original, local);
    }
    if (!named) return;
    TsLexer after = p->lex;
    p->lex = names;
    /* A value import later in this list can supply scalar aliases for
     * earlier type specifiers. Never load a module solely for a type. */
    if (!p->syntax_only && !type_only && !module) {
        while (take_word(p, CF_STR_LIT("type"))) {
            if (!take(p, TS_DEFAULT)) name_token(p);
            if (take_word(p, CF_STR_LIT("as"))) name_token(p);
            if (!take(p, ',')) break;
        }
        if (p->lex.token.kind != '}') module = load_module(p, spec, p->lex.token.line, TS_ES_IMPORT);
        p->lex = names;
    }
    while (p->lex.token.kind != '}') {
        bool erased = type_only || take_word(p, CF_STR_LIT("type"));
        TsToken original = p->lex.token;
        if (!take(p, TS_DEFAULT)) original = name_token(p);
        TsToken name = original;
        if (take_word(p, CF_STR_LIT("as"))) name = name_token(p);
        else if (original.kind == TS_DEFAULT)
            ts_die(original.line, "default import requires a local name");
        if (!p->syntax_only) {
            const TsBinding *type = erased && module ? find_export(module, original.text) : NULL;
            if (type && type->kind == TS_TYPE) bind_alias(p, name, type, false);
            else import_binding(p, erased ? 0 : module, spec, original, name);
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after imports");
    p->lex = after;
}

static void add_export(TsParser *p, uint32_t source, TsToken local, TsToken name) {
    if (export_count == sizeof(exports) / sizeof(*exports))
        ts_die(local.line, "too many exports");
    exports[export_count++] = (TsExport){p->file, source, local, name, NULL, false};
}

static void export_list(TsParser *p, bool type_only) {
    uint32_t first = export_count;
    bool has_values = false;
    while (p->lex.token.kind != '}') {
        bool erased = type_only || (peek_kind(p) == TS_NAME && take_word(p, CF_STR_LIT("type")));
        has_values |= !erased;
        TsToken local = p->lex.token;
        if (!take(p, TS_DEFAULT)) local = name_token(p);
        TsToken name = local;
        if (take_word(p, CF_STR_LIT("as"))) {
            name = p->lex.token;
            if (!take(p, TS_DEFAULT)) name_token(p);
        }
        if (!p->syntax_only) {
            add_export(p, p->file, local, name);
            exports[export_count-1].type_only = erased;
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after exports");
    if (take_word(p, CF_STR_LIT("from"))) {
        int line = p->lex.token.line;
        CfStr spec = string_text(p, "a module path");
        if (!p->syntax_only) {
            uint32_t last = export_count;
            uint32_t source = has_values || last == first ? load_module(p, spec, line, TS_ES_IMPORT) : UINT32_MAX;
            for (uint32_t i = first; i < last; i++) exports[i].source = source;
        }
    }
    syntax_end(p);
}

/* A star forwards names without declaring them in the importing scope.
 * Defer the merge until all explicit exports (including later ones) exist. */
static bool export_clause(TsParser *p) {
    bool erased = p->lex.token.kind == TS_NAME && (peek_kind(p) == '{' || peek_kind(p) == '*') &&
                  take_word(p, CF_STR_LIT("type"));
    if (take(p, '{')) {
        export_list(p, erased);
        return true;
    }
    TsToken star = p->lex.token;
    if (!take(p, '*')) return false;
    TsToken name = {0};
    if (take_word(p, CF_STR_LIT("as"))) {
        name = p->lex.token;
        if (!take(p, TS_DEFAULT)) name_token(p);
    }
    CfStr spec = import_path(p);
    if (p->syntax_only) return true;
    if (erased) {
        if (name.kind) {
            add_export(p, UINT32_MAX, star, name);
            exports[export_count-1].type_only = true;
        }
        return true;
    }
    uint32_t source = load_module(p, spec, star.line, TS_ES_IMPORT);
    if (name.kind) {
        namespace_exports[source] = (TsBinding){.kind = TS_NAMESPACE, .id = source};
        files[source].namespace_object = true;
        if (!files[source].exports_slot) files[source].exports_slot = allocate_global(star.line) + 1;
        add_export(p, source, star, name);
    } else {
        if (star_count == MAX_CORES) ts_die(star.line, "too many star exports");
        star_sources[star_count++] = source;
    }
    return true;
}

static void forward_export(TsParser *p, uint32_t first, uint32_t source, TsToken name,
                           const TsBinding *binding) {
    if (cf_str_eq(name.text, CF_STR_LIT("default"))) return;
    const TsBinding *local = own_binding(p->file, name.text);
    if (local && local->exported) return;
    for (uint32_t i = 0; i < export_count; i++) {
        TsExport *item = &exports[i];
        if (item->file != p->file || !cf_str_eq(item->name.text, name.text)) continue;
        if (i < first) return;
        /* Two paths to the same binding are fine. Keep ambiguous names
         * unavailable, even when another barrel forwards them again. */
        const TsBinding *prev = item->binding;
        if (prev && (!binding || prev->id != binding->id || prev->lower != binding->lower ||
                     (prev->kind != binding->kind && !(global_binding(prev) && global_binding(binding)))))
            item->binding = NULL;
        return;
    }
    add_export(p, source, name, name);
    exports[export_count-1].binding = binding;
}

static void resolve_stars(TsParser *p, uint32_t start) {
    uint32_t first = export_count;
    for (uint32_t s = start; s < star_count; s++) {
        uint32_t source = star_sources[s];
        for (uint32_t i = 0; i < binding_count; i++) {
            const TsBinding *item = &bindings[i];
            if (item->file == source && item->exported)
                forward_export(p, first, source, (TsToken){item->name, TS_NAME, 1}, item);
        }
        for (uint32_t i = 0; i < first; i++) {
            const TsExport *item = &exports[i];
            if (item->file == source) forward_export(p, first, source, item->name, item->binding);
        }
    }
    star_count = start;
}
