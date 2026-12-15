/* NativeModuleRegistry specs declare external functions with fixed C signatures. */
static int find_method(const TsModule *module, TsToken method) {
    for (uint32_t i = 0; i < module->method_count; i++) {
        int id = native_methods[module->first_method + i];
        if (cf_str_eq(cf_str_cstr(g_cf.externs[id].name + module->prefix_len), method.text)) return id;
    }
    return -1;
}

static bool c_name(CfStr name) {
    for (size_t i = 0; i < name.len; i++) {
        char c = name.ptr[i];
        if (!(name_start(c) && c != '$') && !(i && digit(c))) return false;
    }
    return true;
}

/* A default import alone does not distinguish an ordinary TypeScript file
 * from a native registry spec. Inspect the spec's own module imports. */
static bool native_spec_imports(TsParser *p) {
    TsLexer saved = p->lex;
    bool native = false;
    while (take(p, TS_IMPORT)) {
        bool type_only = take_word(p, CF_STR_LIT("type"));
        if (!take(p, '{')) break;
        skip_to_closing(p, '{', '}');
        if (!take(p, '}') || !take_word(p, CF_STR_LIT("from")) || p->lex.token.kind != TS_STRING)
            break;
        CfStr path = string_text(p, "module path");
        if (!cf_str_eq(path, CF_STR_LIT("cfabric:native"))) break;
        if (!type_only) {
            native = true;
            break;
        }
        if (!take(p, ';')) break;
    }
    p->lex = saved;
    return native;
}

static bool spec_imports(TsParser *p) {
    bool module = false, registry = false, int32 = false;
    while (take(p, TS_IMPORT)) {
        bool type_only = take_word(p, CF_STR_LIT("type"));
        expect(p, '{', "'{' in cfabric:native import");
        do {
            bool is_type = type_only || take_word(p, CF_STR_LIT("type"));
            TsToken binding = name_token(p);
            if (is_type && cf_str_eq(binding.text, CF_STR_LIT("NativeModule")) && !module) module = true;
            else if (is_type && cf_str_eq(binding.text, CF_STR_LIT("Int32")) && !int32) int32 = true;
            else if (is_type && cf_str_eq(binding.text, CF_STR_LIT("NativeHandle")))
                bind_name(p, binding, TS_HANDLE_TYPE, 0, false);
            else if (!is_type && cf_str_eq(binding.text, CF_STR_LIT("NativeModuleRegistry")) && !registry)
                registry = true;
            else cf_die(binding.line, "TypeScript: invalid or duplicate cfabric:native import '%.*s'",
                        CF_STR_FMT(binding.text));
        } while (take(p, ',') && p->lex.token.kind != '}');
        expect(p, '}', "'}' after bindings");
        expect_word(p, "from");
        int line = p->lex.token.line;
        if (!cf_str_eq(string_text(p, "'cfabric:native'"), CF_STR_LIT("cfabric:native")))
            cf_die(line, "TypeScript: native module specs import from 'cfabric:native'");
        expect(p, ';', "';' after import");
    }
    if (!module || !registry)
        cf_die(p->lex.token.line, "TypeScript: native module specs require NativeModule and NativeModuleRegistry imports");
    return int32;
}

static CfStr spec_export(TsParser *p, TsToken interface) {
    expect(p, TS_EXPORT, "'export' before registry call");
    expect(p, TS_DEFAULT, "'default' before registry call");
    expect_word(p, "NativeModuleRegistry");
    expect(p, '.', "'.' before getEnforcing");
    expect_word(p, "getEnforcing");
    expect(p, '<', "'<' before interface name");
    TsToken binding = name_token(p);
    if (!cf_str_eq(binding.text, interface.text))
        cf_die(binding.line, "TypeScript: registry must use interface '%.*s'", CF_STR_FMT(interface.text));
    expect(p, '>', "'>' after interface name");
    expect(p, '(', "'(' before native symbol prefix");
    int line = p->lex.token.line;
    CfStr prefix = string_text(p, "a string prefix for native symbols");
    if (!c_name(prefix)) cf_die(line, "TypeScript: invalid C symbol prefix");
    take(p, ',');
    expect(p, ')', "')' after native symbol prefix");
    expect(p, ';', "';' after registry call");
    expect(p, 0, "end of native module spec");
    return prefix;
}

static void register_native_spec(TsParser *p) {
    if (module_count == MAX_CORES) cf_die(p->lex.token.line, "TypeScript: too many native imports");
    bool allow_int32 = spec_imports(p);
    expect(p, TS_EXPORT, "'export' before native module interface");
    expect(p, TS_INTERFACE, "'interface' in native module spec");
    TsToken interface = name_token(p);
    expect(p, TS_EXTENDS, "'extends NativeModule'");
    expect_word(p, "NativeModule");
    TsLexer body = p->lex;
    skip_body(p);
    take(p, ';');
    CfStr prefix = spec_export(p, interface);
    TsLexer end = p->lex;

    TsModule module = {.first_method = method_count, .prefix_len = prefix.len};
    p->lex = body;
    expect(p, '{', "'{' in native module interface");
    while (!take(p, '}')) {
        TsToken method = name_token(p);
        if (!c_name(method.text) || prefix.len + method.text.len >= CF_IDENT_SIZE)
            cf_die(method.line, "TypeScript: invalid C symbol for method '%.*s'", CF_STR_FMT(method.text));
        if (find_method(&module, method) >= 0)
            cf_die(method.line, "TypeScript: duplicate native method '%.*s'", CF_STR_FMT(method.text));
        CfStr names[TS_MAX_PARAMS];
        CType params[TS_MAX_PARAMS];
        uint8_t count;
        uint8_t result = parse_signature(p, method, names, params, &count, true, allow_int32, NULL, NULL);
        expect(p, ';', "';' after native method signature");
        if (method_count == MAX_EXTERNS) cf_die(method.line, "TypeScript: too many native methods");
        char symbol[CF_IDENT_SIZE];
        memcpy(symbol, prefix.ptr, prefix.len);
        memcpy(symbol + prefix.len, method.text.ptr, method.text.len);
        int id = register_extern(cf_str(symbol, prefix.len + method.text.len), abi_type(result),
                                 params, count, method.line);
        native_methods[method_count++] = (uint16_t)id;
        module.method_count++;
    }
    p->lex = end;
    TsToken binding = {CF_STR_LIT("default"), TS_DEFAULT, interface.line};
    bind_name(p, binding, TS_NATIVE, module_count, true);
    modules[module_count++] = module;
}
