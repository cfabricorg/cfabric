#include "vala.h"
#include "pkgconfig/pkgconfig.h"

/* Typed foreign declarations for the GIO and GTK 4 subset. The opaque records use
 * the real GObject lifetimes and inheritance rather than Vala-owned layouts. */
enum GtkTypes {
    G_OBJECT, G_PARAM_SPEC, G_APPLICATION, GTK_APPLICATION, GTK_WIDGET, GTK_WINDOW,
    GTK_APPLICATION_WINDOW, GTK_LABEL, GTK_BUTTON, GTK_TYPE_COUNT
};

static const struct {
    const char *space, *name, *signal, *type_function;
    uint16_t parent;
} types[GTK_TYPE_COUNT] = {
    [G_OBJECT] = {"GLib", "Object", NULL, "g_object_get_type", V_NO_RECORD},
    [G_PARAM_SPEC] = {"GLib", "ParamSpec", NULL, NULL, V_NO_RECORD},
    [G_APPLICATION] = {"GLib", "Application", "activate", "g_application_get_type", G_OBJECT},
    [GTK_APPLICATION] = {"Gtk", "Application", NULL, "gtk_application_get_type", G_APPLICATION},
    [GTK_WIDGET] = {"Gtk", "Widget", NULL, "gtk_widget_get_type", G_OBJECT},
    [GTK_WINDOW] = {"Gtk", "Window", NULL, "gtk_window_get_type", GTK_WIDGET},
    [GTK_APPLICATION_WINDOW] = {"Gtk", "ApplicationWindow", NULL, "gtk_application_window_get_type", GTK_WINDOW},
    [GTK_LABEL] = {"Gtk", "Label", NULL, "gtk_label_get_type", GTK_WIDGET},
    [GTK_BUTTON] = {"Gtk", "Button", "clicked", "gtk_button_get_type", GTK_WIDGET},
};

#define GTK_T(type) {.base = TY_STRUCT_BASE + (type)}
#define SCALAR(type) {.base = (type)}

static const struct {
    uint16_t owner;
    const char *name, *symbol;
    VType result;
    VType args[2];
    uint8_t count;
    bool ctor, floating;
} methods[] = {
    {G_OBJECT, "notify_property", "g_object_notify", SCALAR(TY_VOID), {SCALAR(V_STRING)}, 1, false, false},
    {G_PARAM_SPEC, "get_name", "g_param_spec_get_name", {.base = V_STRING, .unowned = true},
        {{0}}, 0, false, false},
    {G_APPLICATION, "", "g_application_new", GTK_T(G_APPLICATION),
        {SCALAR(V_STRING), SCALAR(TY_U32)}, 2, true, false},
    {GTK_APPLICATION, "", "gtk_application_new", GTK_T(GTK_APPLICATION),
        {SCALAR(V_STRING), SCALAR(TY_U32)}, 2, true, false},
    {GTK_APPLICATION_WINDOW, "", "gtk_application_window_new", GTK_T(GTK_APPLICATION_WINDOW),
        {GTK_T(GTK_APPLICATION)}, 1, true, true},
    {GTK_LABEL, "", "gtk_label_new", GTK_T(GTK_LABEL),
        {SCALAR(V_STRING)}, 1, true, true},
    {GTK_BUTTON, "with_label", "gtk_button_new_with_label", GTK_T(GTK_BUTTON),
        {SCALAR(V_STRING)}, 1, true, true},
    {G_APPLICATION, "run", "g_application_run", SCALAR(TY_I32),
        {{.base = V_STRING, .array = true}}, 1, false, false},
    {G_APPLICATION, "quit", "g_application_quit", SCALAR(TY_VOID), {{0}}, 0, false, false},
    {G_APPLICATION, "set_application_id", "g_application_set_application_id", SCALAR(TY_VOID),
        {{.base = V_STRING, .nullable = true}}, 1, false, false},
    {GTK_WINDOW, "set_title", "gtk_window_set_title", SCALAR(TY_VOID),
        {SCALAR(V_STRING)}, 1, false, false},
    {GTK_WINDOW, "set_default_size", "gtk_window_set_default_size", SCALAR(TY_VOID),
        {SCALAR(TY_I32), SCALAR(TY_I32)}, 2, false, false},
    {GTK_WINDOW, "set_application", "gtk_window_set_application", SCALAR(TY_VOID),
        {GTK_T(GTK_APPLICATION)}, 1, false, false},
    {GTK_WINDOW, "set_child", "gtk_window_set_child", SCALAR(TY_VOID),
        {GTK_T(GTK_WIDGET)}, 1, false, false},
    {GTK_WINDOW, "present", "gtk_window_present", SCALAR(TY_VOID), {{0}}, 0, false, false},
    {GTK_WINDOW, "close", "gtk_window_close", SCALAR(TY_VOID), {{0}}, 0, false, false},
};

void vala_import_gobject(VParser *p) {
    bool gtk = cf_pkg_config_has(g_cf.packages, "gtk4");
    bool gio = cf_pkg_config_has(g_cf.packages, "gio-2.0");
    if (!gtk && !gio && !vala_has_glib()) return;
    if (vala_binding_package("gobject-2.0") && (!gtk || vala_binding_package("gtk4")) &&
        (!gio || vala_binding_package("gio-2.0"))) return;
    VUnit *u = p->unit;
    uint16_t limit = gtk ? GTK_TYPE_COUNT : gio ? GTK_APPLICATION : G_APPLICATION;
    for (uint16_t i = 0; i < limit; i++) {
        u->records[u->record_count++] = (VRecord){
            .name = cf_str_cstr(types[i].name), .space = cf_str_cstr(types[i].space),
            .void_signal = types[i].signal, .parent = types[i].parent,
            .type_function = types[i].type_function,
            .is_class = true, .defined = true, .foreign = true, .gobject = i != G_PARAM_SPEC,
        };
    }
    u->records[G_PARAM_SPEC].compact = true;
    u->records[G_PARAM_SPEC].ref_function = CF_STR_LIT("g_param_spec_ref");
    u->records[G_PARAM_SPEC].unref_function = CF_STR_LIT("g_param_spec_unref");
    for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); i++) {
        if (methods[i].owner >= limit) continue;
        VFunction *fn = vala_add_function(p, (VFunction){
            .name = cf_str_cstr(methods[i].name), .space = u->records[methods[i].owner].space,
            .result = methods[i].result, .record = methods[i].owner,
            .params = (uint32_t)u->param_count, .count = methods[i].count,
            .external = true, .receiver = !methods[i].ctor, .ctor = methods[i].ctor,
            .floating_result = methods[i].floating,
        });
        CType params[4];
        uint8_t n = 0;
        if (fn->receiver) params[n++] = vala_abi_type(VP(TY_VOID));
        for (uint8_t k = 0; k < fn->count; k++) {
            VType type = methods[i].args[k];
            u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
            u->params[u->param_count++] = (VParam){.type = type, .length_first = type.array};
            if (type.array) params[n++] = vala_abi_type(VT(TY_I32));
            params[n++] = vala_abi_type(type);
        }
        fn->core = (uint16_t)vala_extern(p, methods[i].symbol, vala_abi_type(fn->result), params, n, false);
    }
    u->native_signals = vala_grow(u->native_signals, &u->native_signal_capacity,
                                  sizeof(*u->native_signals), u->native_signal_count + 1);
    u->native_signals[u->native_signal_count++] = (VNativeSignal){
        .name = CF_STR_LIT("notify"), .record = G_OBJECT, .result = VT(TY_VOID),
        .params = (uint32_t)u->param_count, .count = 1, .flags = V_SIGNAL_DETAILED, .external = true,
    };
    u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 1);
    u->params[u->param_count++] = (VParam){.type = VT(TY_STRUCT_BASE + G_PARAM_SPEC)};
}

bool vala_gobject_constant(VParser *p, CfStr path, VExpr *out) {
    if (!cf_str_eq(path, CF_STR_LIT("GLib.ApplicationFlags.DEFAULT_FLAGS"))) return false;
    if (!cf_pkg_config_has(g_cf.packages, "gio-2.0") && !cf_pkg_config_has(g_cf.packages, "gtk4"))
        return false;
    *out = vala_value(VT(TY_U32), vala_int(p, 0));
    return true;
}
