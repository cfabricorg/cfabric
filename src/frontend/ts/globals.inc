static bool intrinsic_name(CfStr name) {
    static const char *const names[] = {
        "String", "Boolean", "Symbol", "isNaN", "isFinite", "parseInt", "parseFloat", "atob", "btoa",
        "Array", "Reflect", "Function", "Uint8Array", "ArrayBuffer", "DataView", "Date"
    };
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); i++)
        if (cf_str_eq(name, cf_str_cstr(names[i]))) return true;
    return false;
}

static TsValue intrinsic_value(TsParser *p, CfStr name) {
    TsValue key = ascii_literal(p, name);
    return call_builtin(p, CF_STR_LIT("__cf_ts_intrinsic"), TS_TYPE_ANY, &key, 1);
}

static bool known_global(CfStr name) {
    static const char *const names[] = {
        "NaN", "Infinity", "Array", "Object", "JSON", "Math", "RegExp", "Number", "BigInt", "Buffer", "Promise",
        "process", "exports", "require", "module", "queueMicrotask", "Date", "ArrayBuffer",
        "Uint8Array", "DataView", "async"
    };
    if (error_name(name)) return true;
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); i++)
        if (cf_str_eq(name, cf_str_cstr(names[i]))) return true;
    return false;
}

/* JS resolves free names when the expression executes, including in
 * conditional branches for other hosts. TS keeps compile-time diagnostics. */
static TsValue unbound_name(TsParser *p, TsToken name) {
    TsValue key = ascii_literal(p, name.text);
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_unbound"), TS_TYPE_ANY, &key, 1);
}
