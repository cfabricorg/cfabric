#include "vala.h"
#include "cf_str.h"
#include "pkgconfig/pkgconfig.h"

#define T(t) {.base = (t)}
#define PTR {.base = TY_VOID, .stars = 1}
#define FORMAT(path, symbol, result, flags) {path, symbol, T(result), {T(V_STRING)}, 1, true, flags}

/* These names and signatures are part of the frontend's supported subset.
 * Native symbols are resolved by the same backend used for C externs. */
static const VBinding bindings[] = {
    FORMAT("print", "printf", TY_VOID, false),
    FORMAT("stdout.printf", "printf", TY_I32, false),
    FORMAT("Posix.stdout.printf", "printf", TY_I32, false),
    FORMAT("Posix.printf", "printf", TY_VOID, false),
    FORMAT("GLib.print", "g_print", TY_VOID, V_BIND_GLIB),
    FORMAT("GLib.printerr", "g_printerr", TY_VOID, V_BIND_GLIB),
    FORMAT("printerr", "g_printerr", TY_VOID, V_BIND_GLIB),
    {"Posix.getpid", "getpid", T(TY_I32), {{0}}, 0, false, false},
    {"Posix.getppid", "getppid", T(TY_I32), {{0}}, 0, false, false},
    {"Posix.getuid", "getuid", T(TY_U32), {{0}}, 0, false, false},
    {"Posix.close", "close", T(TY_I32), {T(TY_I32)}, 1, false, false},
    {"Posix.dup", "dup", T(TY_I32), {T(TY_I32)}, 1, false, false},
    {"Posix.dup2", "dup2", T(TY_I32), {T(TY_I32), T(TY_I32)}, 2, false, false},
    {"Posix.isatty", "isatty", T(TY_BOOL), {T(TY_I32)}, 1, false, false},
    {"Posix.unlink", "unlink", T(TY_I32), {T(V_STRING)}, 1, false, false},
    {"Posix.chdir", "chdir", T(TY_I32), {T(V_STRING)}, 1, false, false},
    {"Posix.access", "access", T(TY_I32), {T(V_STRING), T(TY_I32)}, 2, false, false},
    {"Posix.open", "open", T(TY_I32), {T(V_STRING), T(TY_I32)}, 2, true, false},
    {"Posix.openat", "openat", T(TY_I32), {T(TY_I32), T(V_STRING), T(TY_I32)}, 3, true, false},
    {"Posix.read", "read", T(TY_I64), {T(TY_I32), PTR, T(TY_U64)}, 3, false, false},
    {"Posix.write", "write", T(TY_I64), {T(TY_I32), PTR, T(TY_U64)}, 3, false, false},
    {"Posix.strlen", "strlen", T(TY_U64), {T(V_STRING)}, 1, false, false},
    {"Posix.strcmp", "strcmp", T(TY_I32), {T(V_STRING), T(V_STRING)}, 2, false, false},
    {"Posix.sleep", "sleep", T(TY_U32), {T(TY_U32)}, 1, false, false},
    {"Posix.exit", "exit", T(TY_VOID), {T(TY_I32)}, 1, false, false},
    {"Posix.malloc", "malloc", PTR, {T(TY_U64)}, 1, false, false},
    {"Posix.free", "free", T(TY_VOID), {PTR}, 1, false, false},
    {"GLib.Signal.emit_by_name", "g_signal_emit_by_name", T(TY_VOID),
     {PTR, T(V_STRING)}, 2, true, V_BIND_GOBJECT},
    {"GLib.Signal.stop_emission_by_name", "g_signal_stop_emission_by_name", T(TY_VOID),
     {PTR, T(V_STRING)}, 2, false, V_BIND_GOBJECT},
    {"GLib.strcmp", "g_strcmp0", T(TY_I32), {T(V_STRING), T(V_STRING)}, 2, false, V_BIND_GLIB},
    {"GLib.str_hash", "g_str_hash", T(TY_U32), {T(V_STRING)}, 1, false, V_BIND_GLIB},
    {"GLib.get_monotonic_time", "g_get_monotonic_time", T(TY_I64), {{0}}, 0, false, V_BIND_GLIB},
    {"GLib.get_real_time", "g_get_real_time", T(TY_I64), {{0}}, 0, false, V_BIND_GLIB},
    {"GLib.Environment.get_variable", "g_getenv", T(V_STRING), {T(V_STRING)}, 1, false, V_BIND_GLIB},
    {"GLib.Environment.set_variable", "g_setenv", T(TY_BOOL), {T(V_STRING), T(V_STRING), T(TY_BOOL)}, 3, false, V_BIND_GLIB},
    {"GLib.Environment.unset_variable", "g_unsetenv", T(TY_VOID), {T(V_STRING)}, 1, false, V_BIND_GLIB},
    {"GLib.Math.sqrt", "sqrt", T(TY_F64), {T(TY_F64)}, 1, false, false},
    {"GLib.Math.pow", "pow", T(TY_F64), {T(TY_F64), T(TY_F64)}, 2, false, false},
    {"GLib.Math.sin", "sin", T(TY_F64), {T(TY_F64)}, 1, false, false},
    {"GLib.Math.cos", "cos", T(TY_F64), {T(TY_F64)}, 1, false, false},
    {"GLib.Math.floor", "floor", T(TY_F64), {T(TY_F64)}, 1, false, false},
    {"GLib.Math.ceil", "ceil", T(TY_F64), {T(TY_F64)}, 1, false, false},
};

static const struct {
    VType receiver;
    VBinding binding;
} methods[] = {
    {T(V_STRING), FORMAT("printf", "asprintf", V_STRING, V_BIND_OUT_STRING)},
    {T(TY_I32), {"abs", "abs", T(TY_I32), {T(TY_I32)}, 1, false, false}},
    {T(TY_I64), {"abs", "llabs", T(TY_I64), {T(TY_I64)}, 1, false, false}},
    {T(TY_F32), {"abs", "fabsf", T(TY_F32), {T(TY_F32)}, 1, false, false}},
    {T(TY_F64), {"abs", "fabs", T(TY_F64), {T(TY_F64)}, 1, false, false}},
};

bool vala_has_glib(void) {
    return !vala_posix_profile() || cf_pkg_config_has(g_cf.packages, "glib-2.0");
}

const VBinding *vala_method_binding(VType receiver, CfStr name) {
    static const VBinding gtype[] = {
        {.path = "name", .symbol = "g_type_name", .result = {.base = V_STRING, .unowned = true},
         .params = {{.base = V_GTYPE, .enum_kind = 3}}, .count = 1, .flags = V_BIND_GOBJECT},
        {.path = "is_a", .symbol = "g_type_is_a", .result = T(TY_BOOL),
         .params = {{.base = V_GTYPE, .enum_kind = 3}, {.base = V_GTYPE, .enum_kind = 3}},
         .count = 2, .flags = V_BIND_GOBJECT},
    };
    if (receiver.base == V_GTYPE && vala_is_enum(receiver))
        for (size_t i = 0; i < sizeof(gtype) / sizeof(*gtype); i++)
            if (cf_str_eq(name, cf_str_cstr(gtype[i].path))) return &gtype[i];
    static const VBinding glib_printf =
        FORMAT("printf", "g_strdup_printf", V_STRING, V_BIND_GLIB | V_BIND_OWNED_RESULT);
    if (!vala_posix_profile() && vala_types_equal(receiver, VT(V_STRING)) &&
        cf_str_eq(name, CF_STR_LIT("printf"))) return &glib_printf;
    for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); i++)
        if (vala_types_equal(receiver, methods[i].receiver) &&
            cf_str_eq(name, cf_str_cstr(methods[i].binding.path))) return &methods[i].binding;
    return NULL;
}

VExpr vala_typeof(VParser *p, VType type) {
    if (!vala_has_glib()) cf_die(vala_line(p), "Vala: typeof requires the GObject bindings");
    if (type.base == V_TYPE_PARAMETER)
        return vala_generic_metadata(p, type, V_NONE, V_GENERIC_TYPE);
    if (vala_is_error(p, type)) {
        const VBinding error_type = {.path = "typeof", .symbol = "g_error_get_type",
                                     .result = vala_gtype(), .flags = V_BIND_GOBJECT};
        return vala_call_binding(p, &error_type, NULL, 0);
    }
    bool native_boxed = (vala_is_compact(p, type) || vala_is_struct(p, type)) &&
        p->unit->records[type.base - TY_STRUCT_BASE].type_function;
    if (native_boxed || vala_has_gtype(p, type) || (vala_is_enum(type) && type.base >= TY_STRUCT_BASE)) {
        VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
        const char *symbol = record->type_function;
        if (symbol) {
            VBinding binding = {.path = "typeof", .symbol = symbol, .result = vala_gtype(),
                                .flags = V_BIND_GOBJECT};
            return vala_call_binding(p, &binding, NULL, 0);
        }
        if (!record->foreign && !record->enum_kind)
            return vala_value(vala_gtype(), vala_call_abi(p, OP_CORE_CALL, record->type_core,
                                                         vala_gtype(), NULL, 0, 0));
        if (record->enum_kind) {
            if (vala_enum_has_gtype(p, type)) return vala_source_enum_gtype(p, record);
            if (record->no_type_id || vala_posix_profile()) type = vala_enum_integer(type);
        }
    }
    static const uint8_t ids[] = {
        [TY_VOID] = 1, [TY_BOOL] = 5, [TY_I8] = 3, [TY_U8] = 4,
        [TY_I16] = 6, [TY_U16] = 7, [TY_I32] = 6, [TY_U32] = 7,
        [TY_I64] = 10, [TY_U64] = 11, [TY_F32] = 14, [TY_F64] = 15,
    };
    unsigned id = type.stars ? 17 : vala_types_equal(type, VT(V_STRING)) ? 16 :
                  !type.array && type.base < sizeof(ids) ? ids[type.base] : 0;
    if (!id) cf_die(vala_line(p), "Vala: type has no registered GType");
    return vala_value(vala_gtype(), vala_int(p, id << 2));
}

const VBinding *vala_binding(CfStr path, bool posix) {
    if (!vala_posix_profile() && cf_str_eq(path, CF_STR_LIT("print")))
        path = CF_STR_LIT("GLib.print");
    for (size_t i = 0; i < sizeof(bindings) / sizeof(*bindings); i++) {
        const VBinding *entry = &bindings[i];
        bool glib = CF_CSTR_PREFIX(entry->path, "GLib.");
        if ((glib || (entry->flags & V_BIND_GLIB)) && !vala_has_glib()) continue;
        if (cf_str_eq(path, cf_str_cstr(entry->path))) return entry;
        if ((posix || vala_posix_profile()) && CF_CSTR_PREFIX(entry->path, "Posix.") &&
            cf_str_eq(path, cf_str_cstr(entry->path + 6))) return entry;
        if (glib && !vala_posix_profile() &&
            cf_str_eq(path, cf_str_cstr(entry->path + 5))) return entry;
    }
    return NULL;
}

bool vala_posix_constant(CfStr name, int64_t *value) {
    static const struct { const char *name; int value; } constants[] = {
        {"STDIN_FILENO", 0}, {"STDOUT_FILENO", 1}, {"STDERR_FILENO", 2},
        {"EXIT_SUCCESS", 0}, {"EXIT_FAILURE", 1},
        {"F_OK", 0}, {"X_OK", 1}, {"W_OK", 2}, {"R_OK", 4},
        {"O_RDONLY", 0}, {"O_WRONLY", 1}, {"O_RDWR", 2},
    };
    for (size_t i = 0; i < sizeof(constants) / sizeof(*constants); i++) {
        if (cf_str_eq(name, cf_str_cstr(constants[i].name))) {
            *value = constants[i].value;
            return true;
        }
    }
    return false;
}
