/* Dependency loading, import clauses and export lists. */
static CfStr import_path(TsParser *p) {
    expect_word(p, "from");
    CfStr path = string_text(p, "a module path");
    if (p->syntax_only) syntax_end(p);
    else expect(p, ';', "';' after import");
    return path;
}

static void module_path(const char *source_path, CfStr spec, int line, char *path, size_t capacity) {
    if (!((spec.len >= 2 && !memcmp(spec.ptr, "./", 2)) ||
          (spec.len >= 3 && !memcmp(spec.ptr, "../", 3))) || memchr(spec.ptr, '\\', spec.len))
        cf_die(line, "TypeScript: imports require a plain relative path");
    if (spec.len >= capacity) cf_die(line, "TypeScript: module path is too long");

    const char *slash = source_path ? strrchr(source_path, '/') : NULL;
    size_t dir_len = slash ? (size_t)(slash - source_path + 1) : 0;
    if (dir_len >= capacity) cf_die(line, "TypeScript: module path is too long");
    bool js = spec.len >= 3 && !memcmp(spec.ptr + spec.len - 3, ".js", 3);
    bool ts = spec.len >= 3 && !memcmp(spec.ptr + spec.len - 3, ".ts", 3);
    if (js) spec.len -= 3;
    int n = snprintf(path, capacity, "%.*s%.*s%s", (int)dir_len, dir_len ? source_path : "",
                     CF_STR_FMT(spec), ts ? "" : ".ts");
    if (n < 0 || (size_t)n >= capacity) cf_die(line, "TypeScript: module path is too long");
}

static uint32_t file_order[TS_MAX_FILES], file_order_count;

static void register_file(TsParser *p, const char *source, uint32_t file);

/* Parse each dependency once. Source pointers stored in signatures, defaults
 * and bodies remain valid even after another file has been read. */
static uint32_t load_module(TsParser *p, CfStr spec, int line) {
    char relative[PATH_MAX], path[PATH_MAX];
    uint32_t builtin = load_builtin(p, spec, line);
    if (builtin) return builtin;
    if (spec.len >= 5 && !memcmp(spec.ptr, "node:", 5))
        cf_die(line, "TypeScript: unsupported built-in module '%.*s'", CF_STR_FMT(spec));
    module_path(files[p->file].path, spec, line, relative, sizeof(relative));
    if (!realpath(relative, path)) cf_die(line, "TypeScript: cannot resolve module '%s'", relative);
    for (uint32_t i = 0; i < file_count; i++) {
        if (!files[i].path || strcmp(files[i].path, path)) continue;
        if (files[i].loading) cf_die(line, "TypeScript: circular import of '%s'", path);
        return i;
    }
    if (file_count == TS_MAX_FILES) cf_die(line, "TypeScript: too many imported files");
    size_t size = strlen(path) + 1;
    if (size >= sizeof(import_text) - import_used) cf_die(line, "TypeScript: import buffer full");
    uint32_t id = file_count++;
    files[id].path = memcpy(import_text + import_used, path, size);
    import_used += size;
    FILE *input = fopen(path, "rb");
    if (!input) cf_die(line, "TypeScript: cannot open module '%s'", path);
    char *text = import_text + import_used;
    size_t available = sizeof(import_text) - import_used;
    size_t length = fread(text, 1, available, input);
    bool failed = ferror(input);
    fclose(input);
    if (failed || memchr(text, 0, length)) cf_die(line, "TypeScript: cannot read module '%s'", path);
    if (length == available) cf_die(line, "TypeScript: import buffer full at '%s'", path);
    text[length] = 0;
    import_used += length + 1;
    enter(p);
    register_file(p, text, id);
    p->depth--;
    return id;
}

static void import_binding(TsParser *p, uint32_t module, CfStr spec, TsToken original, TsToken local) {
    if (!module) {
        bind_name(p, local, TS_TYPE, 0, false);
        return;
    }
    const TsBinding *binding = find_export(module, original.text);
    if (!binding)
        cf_die(original.line, "TypeScript: '%.*s' is not exported by '%.*s'",
               CF_STR_FMT(original.text), CF_STR_FMT(spec));
    bind_name(p, local, binding->kind, binding->id, false)->lower = binding->lower;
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
        module = load_module(p, spec, local.kind ? local.line : space.line);
    if (!p->syntax_only && space.kind)
        bind_name(p, space, type_only ? TS_TYPE : TS_NAMESPACE, module, false);
    if (!p->syntax_only && local.kind) {
        TsToken original = {CF_STR_LIT("default"), TS_DEFAULT, local.line};
        import_binding(p, module, spec, original, local);
    }
    if (!named) return;
    TsLexer after = p->lex;
    p->lex = names;
    while (p->lex.token.kind != '}') {
        bool erased = type_only || take_word(p, CF_STR_LIT("type"));
        TsToken original = p->lex.token;
        if (!take(p, TS_DEFAULT)) original = name_token(p);
        TsToken name = original;
        if (take_word(p, CF_STR_LIT("as"))) name = name_token(p);
        else if (original.kind == TS_DEFAULT)
            cf_die(original.line, "TypeScript: default import requires a local name");
        if (!p->syntax_only) {
            if (!erased && !module) module = load_module(p, spec, original.line);
            import_binding(p, erased ? 0 : module, spec, original, name);
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after imports");
    p->lex = after;
}

static void export_list(TsParser *p) {
    while (p->lex.token.kind != '}') {
        TsToken local = name_token(p), name = local;
        if (take_word(p, CF_STR_LIT("as"))) {
            name = p->lex.token;
            if (!take(p, TS_DEFAULT)) name_token(p);
        }
        if (!p->syntax_only) {
            if (export_count == sizeof(exports) / sizeof(*exports))
                cf_die(local.line, "TypeScript: too many exports");
            exports[export_count++] = (TsExport){p->file, local, name, NULL};
        }
        if (!take(p, ',')) break;
    }
    expect(p, '}', "'}' after exports");
    if (p->syntax_only) syntax_end(p);
    else expect(p, ';', "';' after exports");
}
