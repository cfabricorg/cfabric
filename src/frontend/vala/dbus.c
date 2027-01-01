#include "vala.h"
#include "pkgconfig/pkgconfig.h"
#include <ctype.h>

static VExpr text(VParser *p, CfStr value) {
    char literal[CF_IDENT_SIZE];
    if (value.len >= sizeof(literal)) cf_die(vala_line(p), "Vala: D-Bus name is too long");
    cf_str_terminate(literal, value);
    uint16_t wire = vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE,
                              cf_store_literal(literal, value.len + 1));
    return vala_value(VT(V_STRING), wire);
}

static VExpr native(VParser *p, const char *name, VType type, VExpr *args, uint8_t count) {
    VBinding binding = {.path = name, .symbol = name, .result = type, .count = count};
    for (uint8_t i = 0; i < count; i++) binding.params[i] = args[i].type;
    return vala_call_binding(p, &binding, args, count);
}

static VErrorSpec io_error(VParser *p) {
    int domain = vala_find_record(p, CF_STR_LIT("GLib"), CF_STR_LIT("IOError"));
    return (VErrorSpec){.domain = domain < 0 ? p->unit->error_record : (uint16_t)domain};
}

VExpr vala_dbus_proxy(VParser *p, VType type, VExpr *args, uint8_t count) {
    if (!cf_pkg_config_has(g_cf.packages, "gio-2.0") || type.nullable || type.unowned ||
        !vala_is_gobject(p, type) ||
        !p->unit->records[type.base - TY_STRUCT_BASE].dbus_name.len)
        cf_die(vala_line(p), "Vala: Bus.get_proxy_sync requires gio-2.0 and a D-Bus interface type");
    if (count < 3 || count > 5)
        cf_die(vala_line(p), "Vala: Bus.get_proxy_sync expects a bus, name, path and optional flags and cancellable");
    vala_check_error_effect(p, io_error(p));
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    VExpr zero = vala_value(VT(TY_I32), vala_int(p, 0));
    VExpr nil = vala_value(VP(TY_VOID), zero.wire);
    VExpr error = vala_error_argument(p);
    VExpr name = args[1], path = args[2], cancellable = count > 4 ? args[4] : nil;
    name.owned_reference = path.owned_reference = cancellable.owned_reference = false;
    name = vala_convert(p, name, VT(V_STRING), false);
    path = vala_convert(p, path, VT(V_STRING), false);
    cancellable = vala_convert(p, cancellable, VP(TY_VOID), true);
    VExpr proxy = native(p, "g_dbus_proxy_new_for_bus_sync", type,
        (VExpr[]){vala_convert(p, args[0], VT(TY_I32), true),
                  count > 3 ? vala_convert(p, args[3], VT(TY_I32), true) : zero,
                  nil, name, path, text(p, record->dbus_name), cancellable, error}, 8);
    vala_check_call_error(p, error.wire, nil, args, count, NULL, 0);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    proxy.owned_reference = true;
    return proxy;
}

static CfStr method_name(VParser *p, const VFunction *fn, char buffer[CF_IDENT_SIZE]) {
    if (fn->dbus_name.len) return fn->dbus_name;
    if (fn->name.len >= CF_IDENT_SIZE) cf_die(vala_line(p), "Vala: D-Bus method name is too long");
    size_t length = 0;
    bool upper = true;
    for (size_t i = 0; i < fn->name.len; i++) {
        unsigned char c = fn->name.ptr[i];
        if (c == '_') {
            upper = true;
        } else {
            buffer[length++] = upper ? toupper(c) : c;
            upper = false;
        }
    }
    return cf_str(buffer, length);
}

/* AUDIT[ORANGE] VALA-15 (source): D-Bus proxy limited to 0-arg sync void/string[] methods */
VExpr vala_dbus_call(VParser *p, const VFunction *fn, VExpr receiver) {
    bool strv = vala_is_strv(fn->result) && !fn->result.unowned;
    if (fn->count || fn->async || !fn->error_count ||
        (!strv && !vala_types_equal(fn->result, VT(TY_VOID))))
        cf_die(vala_line(p), "Vala: unsupported synchronous D-Bus method signature");
    for (uint32_t i = 0; i < fn->error_count; i++)
        vala_check_error_effect(p, p->unit->error_specs[fn->errors + i]);
    VType pointer = VP(TY_VOID);
    VExpr zero = vala_value(VT(TY_I32), vala_int(p, 0));
    VExpr nil = vala_value(pointer, zero.wire);
    VExpr error = vala_error_argument(p);
    char name[CF_IDENT_SIZE];
    VExpr reply = native(p, "g_dbus_proxy_call_sync", pointer,
        (VExpr[]){vala_value(pointer, vala_rvalue(p, receiver).wire), text(p, method_name(p, fn, name)),
                  nil, zero, vala_value(VT(TY_I32), vala_int(p, -1)), nil, error}, 7);
    vala_check_call_error(p, error.wire, receiver, NULL, 0, NULL, 0);
    vala_discard(p, receiver);

    VExpr signature = text(p, strv ? CF_STR_LIT("(as)") : CF_STR_LIT("()"));
    signature.type = pointer;
    VExpr valid = native(p, "g_variant_is_of_type", VT(TY_BOOL), (VExpr[]){reply, signature}, 2);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRNZ, valid.wire, done);
    native(p, "g_variant_unref", VT(TY_VOID), &reply, 1);
    VExpr domain = native(p, "g_io_error_quark", VT(TY_U32), NULL, 0);
    int64_t invalid_data = vala_native_constant(p, CF_STR_LIT("gio/gio.h"), CF_STR_LIT("G_IO_ERROR_INVALID_DATA"));
    VExpr invalid = native(p, "g_error_new_literal", vala_error_type(p),
        (VExpr[]){domain, vala_value(VT(TY_I32), vala_int(p, invalid_data)),
                  text(p, CF_STR_LIT("Unexpected D-Bus reply type"))}, 3);
    invalid.owned_reference = true;
    vala_raise(p, invalid);
    vala_branch(p, OP_LABEL, V_NONE, done);

    VExpr result = vala_value(fn->result, V_NONE);
    if (strv) {
        VExpr child = native(p, "g_variant_get_child_value", pointer,
                             (VExpr[]){reply, vala_value(VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64), zero.wire)}, 2);
        result.wire = native(p, "g_variant_dup_strv", pointer, (VExpr[]){child, nil}, 2).wire;
        native(p, "g_variant_unref", VT(TY_VOID), &child, 1);
        result.length = vala_terminated_array_length(p, result);
        result.owned_reference = true;
    }
    native(p, "g_variant_unref", VT(TY_VOID), &reply, 1);
    return result;
}
