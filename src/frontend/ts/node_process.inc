static bool uses_process;

static bool process_name(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("Deno")) ||
           cf_str_eq(name, CF_STR_LIT("process")) || cf_str_eq(name, CF_STR_LIT("queueMicrotask")) ||
           cf_str_eq(name, CF_STR_LIT("globalThis")) || cf_str_eq(name, CF_STR_LIT("global"));
}

static void entry_arguments(TsParser *p, IPCore *core) {
    if (!uses_process || (g_cf.cli_flags & CLI_SHARED)) return;
    core->num_params = 2;
    core->param_offset = cf_reserve_param_types(2);
    for (uint32_t i = 0; i < 2; i++) {
        g_cf.param_types[core->param_offset+i] = abi_type(TY_I64);
        slot(p, TY_I64);
    }
}

static void load_arguments(TsParser *p, TsValue *args) {
    if (!uses_process) return;
    if (g_cf.cli_flags & CLI_SHARED) {
        args[0] = args[1] = ts_value(TY_I64, constant(p, 0, 0));
        return;
    }
    for (unsigned i = 0; i < 2; i++) args[i] = ts_value(TY_I64, read_slot(p, TY_I64, i));
}

static void initialize_process(TsParser *p) {
    if (!uses_process) return;
    TsValue args[3];
    load_arguments(p, args);
#ifdef __APPLE__
    args[2] = ascii_literal(p, CF_STR_LIT("darwin"));
#elif defined(_WIN32)
    args[2] = ascii_literal(p, CF_STR_LIT("win32"));
#else
    args[2] = ascii_literal(p, CF_STR_LIT("linux"));
#endif
    runtime_call(p, CF_STR_LIT("__cf_ts_process_init"), TY_VOID, args, 3);
}
