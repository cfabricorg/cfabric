#include "vala.h"
#include "pkgconfig/pkgconfig.h"

#define PTR {.base = TY_VOID, .stars = 1}
#define TYPE(t) {.base = (t)}

static bool supported_element(VParser *p, VType type, bool gee) {
    if (type.array || type.unowned || type.boxed_value) return false;
    if (type.stars || (type.base >= TY_BOOL && type.base <= TY_U32) || type.base == V_STRING) return true;
    if (!vala_is_class(p, type)) return false;
    if (gee) return vala_is_gobject(p, type);
    if (!vala_is_compact(p, type)) return true;
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    return record->error_type ||
           ((record->ref_function.len || record->dup_function.len) &&
            (record->unref_function.len || record->free_function.len));
}

static bool reference_element(VParser *p, VType type) {
    return type.boxed_value || vala_is_class(p, type) || vala_types_equal(type, VT(V_STRING));
}

static uint16_t collection_record(VParser *p, enum VCollection kind, CfStr name, VType key, VType value) {
    bool gee = kind >= V_COLLECTION_GEE_LIST;
    VUnit *u = p->unit;
    for (uint16_t i = 0; i < u->record_count; i++) {
        const VRecord *record = &u->records[i];
        if (record->collection == kind &&
            vala_types_equal(record->key_type, key) && vala_types_equal(record->element_type, value) &&
            record->element_type.unowned == value.unowned)
            return i;
    }
    if (u->record_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many types");
    uint16_t id = u->record_count++;
    u->records[id] = (VRecord){.name = name, .space = gee ? CF_STR_LIT("Gee") : CF_STR_LIT("GLib"),
        .key_type = key, .element_type = value, .collection = kind,
        .is_class = true, .compact = !gee, .foreign = true, .defined = true,
        .parent = V_NO_RECORD, .release_core = -1,
    };
    if (kind == V_COLLECTION_HASH || kind == V_COLLECTION_SET) {
        u->records[id].ref_function = CF_STR_LIT("g_hash_table_ref");
        u->records[id].unref_function = CF_STR_LIT("g_hash_table_unref");
    } else if (kind == V_COLLECTION_ARRAY) {
        u->records[id].ref_function = CF_STR_LIT("g_ptr_array_ref");
        u->records[id].unref_function = CF_STR_LIT("g_ptr_array_unref");
    } else if (kind == V_COLLECTION_VALUE_ARRAY) {
        u->records[id].ref_function = CF_STR_LIT("g_array_ref");
        u->records[id].unref_function = CF_STR_LIT("g_array_unref");
    } else if (kind == V_COLLECTION_HASH_ITER) {
        VRecord *record = &u->records[id];
        record->is_class = record->compact = false;
        record->native_c_layout = true;
        record->c_name = CF_STR_LIT("GHashTableIter");
        record->c_header = CF_STR_LIT("glib.h");
        vala_native_record_layout(p, record);
    }
    return id;
}

int vala_collection_type(VParser *p, CfStr space, CfStr name) {
    bool gee = cf_str_eq(space, CF_STR_LIT("Gee"));
    if (!space.len && (cf_str_eq(name, CF_STR_LIT("ArrayList")) || cf_str_eq(name, CF_STR_LIT("HashMap")))) {
        gee |= vala_is_imported(p, CF_STR_LIT("Gee"));
    }
    if (gee ? !cf_pkg_config_has(g_cf.packages, "gee-0.8") :
        ((space.len && !cf_str_eq(space, CF_STR_LIT("GLib"))) || !vala_has_glib())) return -1;
    static const char *names[] = {
        [V_COLLECTION_HASH] = "HashTable", [V_COLLECTION_SET] = "GenericSet",
        [V_COLLECTION_LIST] = "List", [V_COLLECTION_SLIST] = "SList",
        [V_COLLECTION_QUEUE] = "Queue", [V_COLLECTION_ARRAY] = "GenericArray",
        [V_COLLECTION_VALUE_ARRAY] = "Array",
        [V_COLLECTION_HASH_ITER] = "HashTableIter",
        [V_COLLECTION_GEE_LIST] = "ArrayList", [V_COLLECTION_GEE_MAP] = "HashMap",
    };
    enum VCollection kind = V_COLLECTION_NONE;
    for (size_t i = 1; i < sizeof(names) / sizeof(*names); i++) {
        if (gee != (i >= V_COLLECTION_GEE_LIST)) continue;
        if (cf_str_eq(name, cf_str_cstr(names[i]))) kind = (enum VCollection)i;
    }
    if (!kind) return -1;
    vala_expect_type_open(p, "'<' after collection type");
    VType key = VT(TY_VOID);
    bool hash = kind == V_COLLECTION_HASH || kind == V_COLLECTION_HASH_ITER;
    bool map = hash || kind == V_COLLECTION_GEE_MAP;
    if (map) {
        key = vala_type(p, true);
        vala_expect(p, ',', "',' between HashTable type arguments");
    }
    VType value = vala_type(p, true);
    vala_type_close(p, "'>' after collection type arguments");
    if (kind == V_COLLECTION_SET) key = value;
    bool list = kind == V_COLLECTION_LIST || kind == V_COLLECTION_SLIST;
    if (kind == V_COLLECTION_VALUE_ARRAY) {
        if (value.array || value.stars || value.boxed_value || !vala_is_numeric(value))
            cf_die(vala_line(p), "Vala: GLib.Array requires a numeric value type");
        return collection_record(p, kind, name, key, value);
    }
    bool boxed_key = hash && vala_owns_value_box(key) && vala_is_numeric(vala_box_contents(key));
    bool boxed_value = hash && vala_owns_value_box(value) &&
                       vala_is_numeric(vala_box_contents(value));
    if ((map && !boxed_key && !supported_element(p, key, gee)) ||
        (!boxed_value && !supported_element(p, value, gee) && !(list && value.unowned && reference_element(p, value))))
        cf_die(vala_line(p), "Vala: collection element type must fit in a pointer and support copying");
    return collection_record(p, kind, name, key, value);
}

int vala_thread_pool_type(VParser *p, CfStr space, CfStr name) {
    CfStr glib = CF_STR_LIT("GLib");
    if (!cf_str_eq(name, CF_STR_LIT("ThreadPool")) || (space.len && !cf_str_eq(space, glib)) ||
        (!space.len && vala_posix_profile()) || !vala_has_glib()) return -1;
    vala_expect_type_open(p, "'<' after ThreadPool");
    VType element = vala_type(p, true);
    vala_type_close(p, "'>' after ThreadPool element type");
    bool managed = !element.array && !element.stars &&
                   (element.base == V_STRING || vala_is_class(p, element));
    if (element.array || element.boxed_value || element.unowned || (!element.stars && !managed))
        cf_die(vala_line(p), "Vala: ThreadPool requires an owned reference or pointer element type");
    VUnit *u = p->unit;
    for (uint16_t i = 0; i < u->record_count; i++) {
        const VRecord *record = &u->records[i];
        if (record->thread_pool && vala_types_equal(record->element_type, element)) return i;
    }
    if (u->record_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many types");
    uint16_t record = u->record_count++;
    u->records[record] = (VRecord){
        .name = name, .space = glib, .element_type = element, .parent = V_NO_RECORD,
        .free_function = CF_STR_LIT("g_thread_pool_free"), .release_core = -1,
        .is_class = true, .compact = true, .foreign = true, .defined = true, .thread_pool = true,
    };
    return record;
}

void vala_declare_thread_pool_members(VParser *p, uint16_t record) {
    VUnit *u = p->unit;
    VRecord *pool = &u->records[record];
    if (pool->thread_pool_members) return;
    if (u->delegate_count == MAX_STRUCTS || u->function_count > V_MAX_FUNCTIONS - 2)
        cf_die(vala_line(p), "Vala: too many types or functions");
    pool->thread_pool_members = true;
    uint16_t callback = u->delegate_count++;
    VType pool_type = VT(TY_STRUCT_BASE + record), callback_type = VT(V_DELEGATE_BASE + callback);
    uint32_t params = (uint32_t)u->param_count;
    u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), params + 6);
    u->delegates[callback] = (VDelegate){
        .name = CF_STR_LIT("<ThreadPool worker>"), .result = VT(TY_VOID),
        .params = params, .count = 1, .no_target = true,
    };
    const VParam item = {.type = pool->element_type, .owned_value = !pool->element_type.stars};
    u->params[u->param_count++] = item;
    u->params[u->param_count++] = (VParam){.type = callback_type};
    u->params[u->param_count++] = (VParam){.type = VT(TY_I32)};
    u->params[u->param_count++] = (VParam){.type = VT(TY_BOOL)};
    u->params[u->param_count++] = (VParam){.type = VP(TY_VOID)};
    u->params[u->param_count++] = item;

    int domain = vala_find_record(p, pool->space, CF_STR_LIT("ThreadError"));
    uint32_t errors = (uint32_t)u->error_count;
    vala_add_error_spec(p, (VErrorSpec){.domain = domain < 0 ? u->error_record : (uint16_t)domain});
    CType pointer = vala_abi_type(VP(TY_VOID));
    CType error = {.base = TY_VOID, .ptr_depth = 2};
    CType constructor[] = {pointer, pointer, TYPE(TY_I32), TYPE(TY_BOOL), error};
    vala_add_function(p, (VFunction){
        .name = CF_STR_LIT("with_owned_data"), .record = record, .ctor = true, .external = true,
        .result = pool_type, .params = params + 1, .count = 4, .errors = errors, .error_count = 1,
        .abi_count = 5, .abi_order = {0, 3, 1, 2, 4},
        .core = vala_extern(p, "g_thread_pool_new", constructor[0], constructor, 5, false),
    });
    CType add[] = {pointer, pointer, error};
    vala_add_function(p, (VFunction){
        .name = CF_STR_LIT("add"), .record = record, .receiver = true, .external = true,
        .result = VT(TY_VOID), .params = params + 5, .count = 1, .errors = errors, .error_count = 1,
        .core = vala_extern(p, "g_thread_pool_push", (CType)TYPE(TY_BOOL), add, 3, false),
    });
}

VExpr vala_thread_pool_worker(VParser *p, VType callback) {
    uint16_t *core = &p->unit->thread_pool_worker;
    if (*core == V_NONE) *core = vala_native_core(p, "thread_pool_worker", 2);
    return vala_value(callback, vala_core_pointer(p, *core));
}

void vala_emit_thread_pool_worker(VParser *p) {
    uint16_t id = p->unit->thread_pool_worker;
    if (id == V_NONE) return;
    VParser worker = {.unit = p->unit, .record = V_NO_RECORD, .pos = p->pos, .core = &g_cf.cores[id]};
    VType pointer = VP(TY_VOID);
    VType result = VT(TY_VOID);
    worker.core->ret_type = vala_abi_type(result);
    worker.core->start_node = g_cf.node_count;
    /* GLib's GFunc receives both the work item and the pool's static callback. */
    VExpr item = vala_value(pointer, vala_read_parameter(&worker, pointer));
    uint16_t callback = vala_read_parameter(&worker, pointer);
    vala_call_abi(&worker, OP_CALL_IND, callback, result, &item, 1, 1);
    vala_node(&worker, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    worker.core->end_node = g_cf.node_count;
}

bool vala_glib_callback(VParser *p, CfStr name, VExpr *result) {
    static const VBinding callbacks[] = {
        {"str_hash", "g_str_hash", TYPE(TY_U32), {PTR}, 1, false, V_BIND_GLIB},
        {"str_equal", "g_str_equal", TYPE(TY_I32), {PTR, PTR}, 2, false, V_BIND_GLIB},
        {"direct_hash", "g_direct_hash", TYPE(TY_U32), {PTR}, 1, false, V_BIND_GLIB},
        {"direct_equal", "g_direct_equal", TYPE(TY_I32), {PTR, PTR}, 2, false, V_BIND_GLIB},
        {"int64_hash", "g_int64_hash", TYPE(TY_U32), {PTR}, 1, false, V_BIND_GLIB},
        {"int64_equal", "g_int64_equal", TYPE(TY_I32), {PTR, PTR}, 2, false, V_BIND_GLIB},
    };
    if (!vala_has_glib()) return false;
    bool qualified = name.len > 5 && !memcmp(name.ptr, "GLib.", 5);
    if (qualified) name = cf_str(name.ptr + 5, name.len - 5);
    else if (vala_posix_profile()) return false;
    for (size_t i = 0; i < sizeof(callbacks) / sizeof(*callbacks); i++) {
        if (!cf_str_eq(name, cf_str_cstr(callbacks[i].path))) continue;
        *result = vala_binding_address(p, &callbacks[i]);
        return true;
    }
    return false;
}

static VExpr object_callback(VParser *p, bool retain) {
    uint16_t *id = retain ? &p->unit->collection_retain : &p->unit->collection_release;
    if (!*id) *id = vala_native_core(p, retain ? "collection_ref" : "collection_unref", 1) + 1;
    return vala_value(VP(TY_VOID), vala_node(p, OP_CORE_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, *id - 1));
}

static VExpr element_result(VParser *p, VType type, uint16_t wire);

static void emit_array_sort(VParser *p, const VRecord *record) {
    IPCore *core = p->core = &g_cf.cores[record->collection_sort - 1];
    core->start_node = g_cf.node_count;
    VType pointer = VP(TY_VOID);
    uint16_t left = vala_read_parameter(p, pointer);
    uint16_t right = vala_read_parameter(p, pointer);
    uint16_t context = vala_read_parameter(p, pointer);
    VType compare_type = VT(V_DELEGATE_BASE + record->collection_compare[0] - 1);
    VExpr compare = vala_value(compare_type, vala_load_pointer(p, context, 0));
    compare.length = vala_load_pointer(p, context, cf_ptr_size());
    VExpr args[MAX_CALL_ARGS] = {
        element_result(p, record->element_type, vala_load_pointer(p, left, 0)),
        element_result(p, record->element_type, vala_load_pointer(p, right, 0)),
    };
    uint16_t value = vala_invoke_delegate(p, compare, args, 2, vala_value(pointer, V_NONE));
    vala_node(p, OP_RET, 0, 0, value, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

void vala_emit_collection_helpers(VParser *p) {
    VParser callback = {.unit = p->unit, .record = V_NO_RECORD, .pos = p->pos};
    for (unsigned retain = 0; retain <= 1; retain++) {
        uint16_t id = retain ? p->unit->collection_retain : p->unit->collection_release;
        if (!id) continue;
        IPCore *core = callback.core = &g_cf.cores[id - 1];
        VType pointer = VP(TY_VOID);
        VType result = retain ? pointer : VT(TY_VOID);
        core->ret_type = vala_abi_type(result);
        core->start_node = g_cf.node_count;
        VExpr arg = vala_value(pointer, vala_read_parameter(&callback, pointer));
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(&callback, OP_BRZ, arg.wire, done);
        const char *name = retain ? "g_object_ref" : "g_object_unref";
        VBinding binding = {.path = name, .symbol = name, .result = result,
                            .params = {PTR}, .count = 1, .flags = V_BIND_GOBJECT};
        vala_call_binding(&callback, &binding, &arg, 1);
        vala_branch(&callback, OP_LABEL, V_NONE, done);
        vala_node(&callback, OP_RET, 0, 0, retain ? arg.wire : V_NONE, V_NONE, V_NONE, 0);
        core->end_node = g_cf.node_count;
    }
    for (uint16_t i = 0; i < p->unit->record_count; i++) {
        const VRecord *record = &p->unit->records[i];
        if (record->collection_sort) emit_array_sort(&callback, record);
        uint16_t id = record->collection_destroy;
        if (!id) continue;
        IPCore *core = callback.core = &g_cf.cores[id - 1];
        core->ret_type = vala_abi_type(VT(TY_VOID));
        core->start_node = g_cf.node_count;
        VExpr element = vala_value(VT(TY_STRUCT_BASE + i), vala_read_parameter(&callback, VP(TY_VOID)));
        element.owned_reference = true;
        vala_discard(&callback, element);
        vala_node(&callback, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        core->end_node = g_cf.node_count;
    }
}

VExpr vala_destroy_notify(VParser *p, VType type) {
    static const VBinding release = {"g_free", "g_free", TYPE(TY_VOID), {PTR}, 1, false, V_BIND_GLIB};
    if (vala_is_gobject(p, type)) return object_callback(p, false);
    if (vala_is_class(p, type)) {
        uint16_t *core = &p->unit->records[type.base - TY_STRUCT_BASE].collection_destroy;
        if (!*core) *core = vala_native_core(p, "collection_destroy", 1) + 1;
        return vala_value(VP(TY_VOID), vala_core_pointer(p, *core - 1));
    }
    if (type.boxed_value || vala_types_equal(type, VT(V_STRING))) return vala_binding_address(p, &release);
    return vala_value(VP(TY_VOID), vala_int(p, 0));
}

static void gee_generic_argument(VParser *p, VType type, VExpr *args, VType *types) {
    types[0] = vala_gtype();
    args[0] = vala_typeof(p, type);
    types[1] = types[2] = VP(TY_VOID);
    static const VBinding duplicate = {
        "g_strdup", "g_strdup", TYPE(V_STRING), {TYPE(V_STRING)}, 1, false, V_BIND_GLIB,
    };
    if (vala_is_gobject(p, type)) args[1] = object_callback(p, true);
    else if (vala_types_equal(type, VT(V_STRING))) args[1] = vala_binding_address(p, &duplicate);
    else args[1] = vala_value(VP(TY_VOID), vala_int(p, 0));
    args[2] = vala_destroy_notify(p, type);
}

static VExpr gee_construct(VParser *p, VType type, const VRecord *record) {
    bool map = record->collection == V_COLLECTION_GEE_MAP;
    const char *symbol = map ? "gee_hash_map_new" : "gee_array_list_new";
    VBinding binding = {
        .path = symbol, .symbol = symbol, .result = VP(TY_VOID), .count = map ? 15 : 6, .flags = V_BIND_GLIB,
    };
    VExpr args[15];
    uint16_t null = vala_int(p, 0);
    for (uint8_t i = 0; i < binding.count; i++) {
        binding.params[i] = VP(TY_VOID);
        args[i] = vala_value(VP(TY_VOID), null);
    }
    if (map) gee_generic_argument(p, record->key_type, args, binding.params);
    unsigned element = map ? 3 : 0;
    gee_generic_argument(p, record->element_type, args + element, binding.params + element);
    VExpr value = vala_call_binding(p, &binding, args, binding.count);
    value.type = type;
    value.owned_reference = true;
    return value;
}

static VExpr value_array_construct(VParser *p, VType type, VType element, CfStr name, VExpr *args, uint8_t count) {
    if (name.len || count > 3) cf_die(vala_line(p), "Vala: wrong GLib.Array constructor arguments");
    const VBinding binding = {"GLib.Array", "g_array_new", PTR,
                              {TYPE(TY_BOOL), TYPE(TY_BOOL), TYPE(TY_U32)}, 3, false, V_BIND_GLIB};
    VExpr enabled = vala_value(VT(TY_BOOL), vala_int(p, 1));
    VExpr size = vala_value(VT(TY_U32), vala_int(p, vala_size(p, element)));
    if (count > 2) {
        VExpr requested = vala_convert(p, args[2], VT(TY_U32), true);
        vala_abort_unless(p, vala_equal(p, size, requested));
    }
    VExpr values[] = {count ? args[0] : enabled, count > 1 ? args[1] : enabled, size};
    VExpr result = vala_call_binding(p, &binding, values, 3);
    result.type = type;
    result.owned_reference = true;
    return result;
}

static VType hash_iter_table(VParser *p, const VRecord *iter) {
    return VT(TY_STRUCT_BASE + collection_record(p, V_COLLECTION_HASH, CF_STR_LIT("HashTable"),
                                                 iter->key_type, iter->element_type));
}

static uint16_t hash_iter_storage(VParser *p, const VRecord *record, uint16_t table) {
    uint16_t address = vala_stack(p, record->size, record->align);
    const VBinding init = {"HashTableIter", "g_hash_table_iter_init", TYPE(TY_VOID),
                           {PTR, PTR}, 2, false, V_BIND_GLIB};
    vala_call_binding(p, &init, (VExpr[]){vala_value(VP(TY_VOID), address),
                                        vala_value(VP(TY_VOID), table)}, 2);
    return address;
}

static VExpr hash_iter_construct(VParser *p, VType type, const VRecord *record, CfStr name,
                                VExpr *args, uint8_t count) {
    if (name.len || count != 1 || args[0].argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: HashTableIter expects one hash table");
    VExpr table = vala_convert(p, args[0], hash_iter_table(p, record), false);
    uint16_t address = hash_iter_storage(p, record, table.wire);
    vala_discard(p, table);
    return vala_value(type, address);
}

VExpr vala_collection_construct(VParser *p, VType type, CfStr name, VExpr *args, uint8_t count) {
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    bool set = record->collection == V_COLLECTION_SET;
    if (record->collection == V_COLLECTION_VALUE_ARRAY)
        return value_array_construct(p, type, record->element_type, name, args, count);
    if (record->collection == V_COLLECTION_HASH_ITER)
        return hash_iter_construct(p, type, record, name, args, count);
    if (record->collection != V_COLLECTION_HASH && !set) {
        bool sized_array = record->collection == V_COLLECTION_ARRAY && count == 1;
        if (name.len || (count && !sized_array))
            cf_die(vala_line(p), "Vala: wrong collection constructor arguments");
        if (record->collection >= V_COLLECTION_GEE_LIST) return gee_construct(p, type, record);
        VExpr result = vala_value(type, V_NONE);
        if (record->collection == V_COLLECTION_LIST || record->collection == V_COLLECTION_SLIST) {
            result.wire = vala_int(p, 0);
        } else if (record->collection == V_COLLECTION_QUEUE) {
            static const VBinding queue = {"Queue", "g_queue_new", PTR, {{0}}, 0, false, V_BIND_GLIB};
            result.wire = vala_call_binding(p, &queue, NULL, 0).wire;
        } else {
            static const VBinding array = {"GenericArray", "g_ptr_array_new_full", PTR,
                                            {TYPE(TY_U32), PTR}, 2, false, V_BIND_GLIB};
            VExpr size = sized_array ? vala_convert(p, args[0], VT(TY_U32), false) :
                                       vala_value(VT(TY_U32), vala_int(p, 0));
            VExpr params[] = {size, vala_destroy_notify(p, record->element_type)};
            result.wire = vala_call_binding(p, &array, params, 2).wire;
        }
        result.owned_reference = true;
        return result;
    }
    bool default_destroy = set && count == 3 && args[2].type.base == V_NULL && args[2].argument_mode == V_IN;
    if (name.len || (count != 2 && !default_destroy))
        cf_die(vala_line(p), "Vala: %.*s expects two callback arguments", CF_STR_FMT(record->name));
    static const VBinding create = {
        "g_hash_table_new_full", "g_hash_table_new_full", PTR, {PTR, PTR, PTR, PTR}, 4, false, V_BIND_GLIB,
    };
    VExpr destroy_key = vala_destroy_notify(p, record->key_type);
    VExpr destroy_value = set ? vala_value(VP(TY_VOID), vala_int(p, 0)) :
                                vala_destroy_notify(p, record->element_type);
    VExpr params[] = {args[0], args[1], destroy_key, destroy_value};
    VExpr value = vala_call_binding(p, &create, params, 4);
    value.type = type;
    value.owned_reference = true;
    return value;
}

static VExpr element_argument(VParser *p, VType type, VExpr *arg, bool store) {
    VExpr value = vala_convert(p, *arg, type, false);
    store = store && !type.unowned;
    if (type.boxed_value) {
        if (store) {
            value = vala_own(p, value);
            arg->owned_reference = false;
        } else if (value.owned_reference) {
            *arg = value;
        }
        return vala_value(VP(TY_VOID), value.wire);
    }
    if (store && vala_is_class(p, type)) {
        value = vala_own(p, value);
        arg->owned_reference = false;
    }
    if (store && vala_types_equal(type, VT(V_STRING))) {
        if (value.owned_reference && !vala_posix_profile()) {
            arg->owned_reference = false;
        } else {
            static const VBinding duplicate = {
                "g_strdup", "g_strdup", TYPE(V_STRING), {TYPE(V_STRING)}, 1, false, V_BIND_GLIB,
            };
            value.owned_reference = false;
            value = vala_call_binding(p, &duplicate, &value, 1);
        }
    }
    return vala_value(VP(TY_VOID), value.wire);
}

static VExpr element_result(VParser *p, VType type, uint16_t wire) {
    if (type.stars) return vala_value(type, wire);
    if (reference_element(p, type)) {
        type.unowned = true;
        return vala_value(type, wire);
    }
    if (type.base == TY_BOOL)
        return vala_value(type, vala_op(p, OP_LNOT, vala_op(p, OP_LNOT, wire, V_NONE), V_NONE));
    return vala_convert(p, vala_value(VT(TY_I64), wire), type, true);
}

VType vala_collection_sort_type(VParser *p, VType array, bool no_target) {
    VUnit *u = p->unit;
    VRecord *record = &u->records[array.base - TY_STRUCT_BASE];
    uint16_t *compare = &record->collection_compare[no_target];
    if (!*compare) {
        if (u->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
        uint16_t id = u->delegate_count++;
        u->delegates[id] = (VDelegate){
            .name = no_target ? CF_STR_LIT("CompareFunc") : CF_STR_LIT("CompareDataFunc"),
            .space = CF_STR_LIT("GLib"), .enclosing = V_NO_RECORD, .result = VT(TY_I32),
            .count = 2, .params = (uint32_t)u->param_count, .no_target = no_target,
        };
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 2);
        VType item = record->element_type;
        item.unowned = reference_element(p, item);
        u->params[u->param_count++] = (VParam){.type = item};
        u->params[u->param_count++] = (VParam){.type = item};
        *compare = id + 1;
    }
    return VT(V_DELEGATE_BASE + *compare - 1);
}

void vala_collection_sort(VParser *p, VExpr array, VExpr compare, bool no_target) {
    VRecord *record = &p->unit->records[array.type.base - TY_STRUCT_BASE];
    compare = vala_convert(p, compare, vala_collection_sort_type(p, array.type, no_target), false);
    /* The shared trampoline handles a plain callback via a null target. */
    (void)vala_collection_sort_type(p, array.type, false);
    if (!record->collection_sort) {
        uint16_t id = vala_native_core(p, "array_sort", 3);
        g_cf.cores[id].ret_type = vala_abi_type(VT(TY_I32));
        record->collection_sort = id + 1;
    }
    VType pointer = VP(TY_VOID);
    /* GLib calls the comparator synchronously with pointers to array slots. */
    uint16_t data = vala_stack(p, 2 * cf_ptr_size(), cf_ptr_size());
    vala_store_pointer(p, data, 0, compare.wire);
    vala_store_pointer(p, data, cf_ptr_size(), compare.length == V_NONE ? vala_int(p, 0) : compare.length);
    const VBinding sort = {.path = "GenericArray.sort_with_data", .symbol = "g_ptr_array_sort_with_data",
                           .result = VT(TY_VOID), .params = {pointer, pointer, pointer},
                           .count = 3, .flags = V_BIND_GLIB};
    uint16_t core = vala_core_pointer(p, record->collection_sort - 1);
    VExpr args[] = {vala_value(pointer, array.wire), vala_value(pointer, core), vala_value(pointer, data)};
    vala_call_binding(p, &sort, args, 3);
    vala_discard(p, compare);
    vala_discard(p, array);
}

static VExpr owned_glib_element(VParser *p, VExpr value) {
    if (!reference_element(p, value.type)) return value;
    if (vala_posix_profile() && vala_types_equal(value.type, VT(V_STRING))) {
        VExpr original = vala_value(VP(TY_VOID), value.wire);
        static const VBinding release = {"g_free", "g_free", TYPE(TY_VOID), {PTR}, 1, false, V_BIND_GLIB};
        value = vala_own(p, value);
        vala_call_binding(p, &release, &original, 1);
    }
    value.owned_reference = true;
    return value;
}

enum GeeParam { GEE_END, GEE_INDEX, GEE_KEY, GEE_ELEMENT };

typedef struct {
    const char *name, *symbol;
    VType result;
    enum GeeParam params[2];
    bool discard_output;
} GeeMethod;

static VExpr gee_method(VParser *p, VExpr receiver, CfStr name, VExpr *args, uint8_t count) {
    static const GeeMethod list[] = {
        {"size", "gee_collection_get_size", TYPE(TY_I32), {GEE_END}, false},
        {"get", "gee_list_get", PTR, {GEE_INDEX}, false},
        {"set", "gee_list_set", TYPE(TY_VOID), {GEE_INDEX, GEE_ELEMENT}, false},
        {"insert", "gee_list_insert", TYPE(TY_VOID), {GEE_INDEX, GEE_ELEMENT}, false},
        {"remove_at", "gee_list_remove_at", PTR, {GEE_INDEX}, false},
        {"add", "gee_collection_add", TYPE(TY_BOOL), {GEE_ELEMENT}, false},
        {"contains", "gee_collection_contains", TYPE(TY_BOOL), {GEE_ELEMENT}, false},
        {"remove", "gee_collection_remove", TYPE(TY_BOOL), {GEE_ELEMENT}, false},
        {"clear", "gee_collection_clear", TYPE(TY_VOID), {GEE_END}, false},
        {0},
    };
    static const GeeMethod map[] = {
        {"size", "gee_map_get_size", TYPE(TY_I32), {GEE_END}, false},
        {"get", "gee_map_get", PTR, {GEE_KEY}, false},
        {"set", "gee_map_set", TYPE(TY_VOID), {GEE_KEY, GEE_ELEMENT}, false},
        {"has_key", "gee_map_has_key", TYPE(TY_BOOL), {GEE_KEY}, false},
        {"has", "gee_map_has", TYPE(TY_BOOL), {GEE_KEY, GEE_ELEMENT}, false},
        {"unset", "gee_map_unset", TYPE(TY_BOOL), {GEE_KEY}, true},
        {"clear", "gee_map_clear", TYPE(TY_VOID), {GEE_END}, false},
        {0},
    };
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    const GeeMethod *method = record->collection == V_COLLECTION_GEE_MAP ? map : list;
    while (method->name && !cf_str_eq(name, cf_str_cstr(method->name))) method++;
    if (!method->name) cf_die(vala_line(p), "Vala: unknown Gee collection method '%.*s'", CF_STR_FMT(name));
    uint8_t expected = (method->params[0] != GEE_END) + (method->params[1] != GEE_END);
    if (count != expected) cf_die(vala_line(p), "Vala: wrong Gee collection arguments");
    VBinding binding = {
        .path = method->name, .symbol = method->symbol,
        .result = method->result.base == TY_BOOL ? VT(TY_I32) : method->result,
        .count = count + 1 + method->discard_output, .params = {PTR, PTR, PTR}, .flags = V_BIND_GLIB,
    };
    VExpr params[] = {vala_value(VP(TY_VOID), vala_rvalue(p, receiver).wire), {0}, {0}};
    for (uint8_t i = 0; i < count; i++) {
        if (args[i].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: Gee methods expect value arguments");
        if (method->params[i] == GEE_INDEX) {
            binding.params[i + 1] = VT(TY_I32);
            params[i + 1] = vala_convert(p, args[i], VT(TY_I32), false);
        } else {
            VType type = method->params[i] == GEE_KEY ? record->key_type : record->element_type;
            params[i + 1] = element_argument(p, type, &args[i], false);
        }
    }
    if (method->discard_output) params[count + 1] = vala_value(VP(TY_VOID), vala_int(p, 0));
    VExpr value = vala_call_binding(p, &binding, params, binding.count);
    if (method->result.stars) value = owned_glib_element(p, element_result(p, record->element_type, value.wire));
    else if (method->result.base == TY_BOOL) value = vala_convert(p, value, VT(TY_BOOL), true);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    vala_discard(p, receiver);
    return value;
}

const VHashMethod *vala_hash_method(CfStr name) {
    static const VHashMethod methods[] = {
        {"insert", "g_hash_table_insert", 2, true, TY_BOOL, V_HASH_MUTATE},
        {"set", "g_hash_table_insert", 2, true, TY_BOOL, V_HASH_MUTATE},
        {"replace", "g_hash_table_replace", 2, true, TY_BOOL, V_HASH_MUTATE},
        {"lookup", "g_hash_table_lookup", 1, false, TY_VOID, V_HASH_LOOKUP},
        {"get", "g_hash_table_lookup", 1, false, TY_VOID, V_HASH_LOOKUP},
        {"contains", "g_hash_table_contains", 1, false, TY_BOOL, V_HASH_READ},
        {"remove", "g_hash_table_remove", 1, false, TY_BOOL, V_HASH_MUTATE},
        {"remove_all", "g_hash_table_remove_all", 0, false, TY_VOID, V_HASH_MUTATE},
        {"size", "g_hash_table_size", 0, false, TY_U32, V_HASH_READ},
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); i++)
        if (cf_str_eq(name, cf_str_cstr(methods[i].name))) return &methods[i];
    return NULL;
}

static VExpr hash_entries(VParser *p, VExpr receiver, VType element, bool keys) {
    element.unowned = reference_element(p, element);
    uint16_t list = collection_record(p, V_COLLECTION_LIST, CF_STR_LIT("List"), VT(TY_VOID), element);
    const char *symbol = keys ? "g_hash_table_get_keys" : "g_hash_table_get_values";
    VBinding binding = {.path = symbol, .symbol = symbol, .result = VP(TY_VOID),
                        .params = {PTR}, .count = 1, .flags = V_BIND_GLIB};
    VExpr arg = vala_value(VP(TY_VOID), receiver.wire);
    VExpr result = vala_call_binding(p, &binding, &arg, 1);
    result.type = VT(TY_STRUCT_BASE + list);
    result.owned_reference = true;
    vala_discard(p, receiver);
    return result;
}

static VExpr hash_method(VParser *p, VExpr receiver, CfStr name, VExpr *args, uint8_t count, bool temporary) {
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    bool keys = record->collection == V_COLLECTION_HASH && cf_str_eq(name, CF_STR_LIT("get_keys"));
    if (keys || cf_str_eq(name, CF_STR_LIT("get_values"))) {
        if (count) cf_die(vala_line(p), "Vala: '%.*s' takes no arguments", CF_STR_FMT(name));
        VType element = keys ? record->key_type : record->element_type;
        if (temporary && reference_element(p, element))
            cf_die(vala_line(p), "Vala: bind the hash collection before borrowing its entries");
        return hash_entries(p, receiver, element, keys);
    }
    const VHashMethod *method = vala_hash_method(name);
    if (record->collection == V_COLLECTION_SET) {
        static const VHashMethod add = {"add", "g_hash_table_add", 1, true, TY_BOOL, V_HASH_MUTATE};
        if (cf_str_eq(name, CF_STR_LIT("add"))) method = &add;
        else if (method && (method->effect == V_HASH_LOOKUP || method->count > 1)) method = NULL;
    }
    if (!method)
        cf_die(vala_line(p), "Vala: unknown %.*s method '%.*s'", CF_STR_FMT(record->name), CF_STR_FMT(name));
    if (count != method->count)
        cf_die(vala_line(p), "Vala: wrong number of %.*s arguments", CF_STR_FMT(record->name));
    bool lookup = method->effect == V_HASH_LOOKUP;
    VType result_type = lookup ? VP(TY_VOID) : VT(method->result == TY_BOOL ? TY_I32 : method->result);
    VBinding binding = {
        .path = method->name, .symbol = method->symbol, .result = result_type,
        .params = {PTR, PTR, PTR}, .count = count + 1, .flags = V_BIND_GLIB,
    };
    VExpr params[] = {vala_value(VP(TY_VOID), receiver.wire), {0}, {0}};
    for (uint8_t i = 0; i < count; i++) {
        if (args[i].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: hash collection methods expect value arguments");
        params[i + 1] = element_argument(p, i ? record->element_type : record->key_type, &args[i], method->store);
    }
    VExpr result = vala_call_binding(p, &binding, params, count + 1);
    if (lookup) {
        result = element_result(p, record->element_type, result.wire);
        if (temporary && reference_element(p, result.type)) result = vala_own(p, result);
    } else if (method->result == TY_BOOL) {
        result = vala_convert(p, result, VT(TY_BOOL), true);
    }
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    vala_discard(p, receiver);
    return result;
}

static VExpr pointer_field(VParser *p, uint16_t address, int32_t offset) {
    VExpr value = {.type = VP(TY_VOID), .place = V_MEMORY, .wire = address, .offset = offset};
    return vala_rvalue(p, value);
}

bool vala_is_list(VParser *p, VType type) {
    if (!vala_is_class(p, type)) return false;
    enum VCollection collection = p->unit->records[type.base - TY_STRUCT_BASE].collection;
    return collection == V_COLLECTION_LIST || collection == V_COLLECTION_SLIST;
}

VExpr vala_list_element(VParser *p, VType type, uint16_t node) {
    VType element = p->unit->records[type.base - TY_STRUCT_BASE].element_type;
    return element_result(p, element, pointer_field(p, node, 0).wire);
}

VExpr vala_list_next(VParser *p, uint16_t node) {
    return pointer_field(p, node, cf_ptr_size());
}

bool vala_collection_release(VParser *p, VExpr value) {
    const VRecord *record = &p->unit->records[value.type.base - TY_STRUCT_BASE];
    static const char *releases[][2] = {
        [V_COLLECTION_LIST] = {"g_list_free", "g_list_free_full"},
        [V_COLLECTION_SLIST] = {"g_slist_free", "g_slist_free_full"},
        [V_COLLECTION_QUEUE] = {"g_queue_free", "g_queue_free_full"},
    };
    if (record->collection < V_COLLECTION_LIST || record->collection > V_COLLECTION_QUEUE) return false;
    bool destroy_elements = !record->element_type.unowned && reference_element(p, record->element_type);
    const char *symbol = releases[record->collection][destroy_elements];
    VBinding binding = {
        .path = symbol, .symbol = symbol, .result = VT(TY_VOID),
        .params = {PTR, PTR}, .count = 1 + destroy_elements, .flags = V_BIND_GLIB,
    };
    VExpr args[2] = {vala_value(VP(TY_VOID), vala_rvalue(p, value).wire)};
    if (destroy_elements) args[1] = vala_destroy_notify(p, record->element_type);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, args[0].wire, done);
    vala_call_binding(p, &binding, args, binding.count);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return true;
}

static VExpr copy_pointer_array(VParser *p, VExpr view, bool transfer) {
    VType integer = VT(TY_I32), element = vala_array_element(view.type);
    VExpr copy = vala_new_array(p, view);
    VExpr cursor = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    vala_assign(p, cursor, vala_value(integer, vala_int(p, 0)), true);
    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, loop);
    uint16_t index = vala_rvalue(p, cursor).wire;
    uint16_t complete = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, index, view.length, V_NONE, 0);
    vala_branch(p, OP_BRNZ, complete, done);
    uint16_t offset = vala_op(p, OP_MUL, index, vala_int(p, cf_ptr_size()));
    uint16_t address = vala_op(p, OP_ADD, view.wire, offset);
    VExpr value = element_result(p, element, pointer_field(p, address, 0).wire);
    if (transfer) value = owned_glib_element(p, value);
    vala_assign(p, vala_array_item(p, copy, index), value, true);
    vala_assign(p, cursor, vala_value(integer, vala_op(p, OP_ADD, index, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, loop);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return copy;
}

static VType collection_array_type(VType element) {
    element.array = 1;
    element.element_nullable = element.nullable;
    element.nullable = false;
    return element;
}

static VExpr collection_array_data(VParser *p, VExpr receiver, VType element, bool packed) {
    receiver = vala_rvalue(p, receiver);
    VExpr length = {.type = VT(TY_U32), .place = V_MEMORY, .wire = receiver.wire, .offset = (int32_t)cf_ptr_size()};
    VType type = collection_array_type(element);
    type.unowned = true;
    VExpr view = vala_value(type, pointer_field(p, receiver.wire, 0).wire);
    view.length = vala_convert(p, length, VT(TY_I32), true).wire;
    if (packed || element.stars || reference_element(p, element)) {
        if (receiver.owned_reference) view = vala_own(p, view);
    } else {
        /* GPtrArray stores scalars in pointer-sized slots. */
        view = copy_pointer_array(p, view, false);
    }
    vala_discard(p, receiver);
    return view;
}

static VExpr steal_pointer_array(VParser *p, VExpr receiver, VType element) {
    const VBinding steal = {"GenericArray.steal", "g_ptr_array_steal", PTR, {PTR, PTR}, 2, false, V_BIND_GLIB};
    const VBinding release = {"g_free", "g_free", TYPE(TY_VOID), {PTR}, 1, false, V_BIND_GLIB};
    VType size = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64), pointer = VP(TY_VOID);
    uint16_t address = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    VExpr args[] = {vala_value(pointer, receiver.wire), vala_value(pointer, address)};
    VExpr data = vala_call_binding(p, &steal, args, 2);
    vala_discard(p, receiver);
    VExpr length = vala_rvalue(p, (VExpr){.type = size, .place = V_MEMORY, .wire = address});
    vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS,
                                  length.wire, vala_int(p, INT32_MAX), V_NONE, 0));
    VExpr view = vala_value(collection_array_type(element), data.wire);
    view.length = vala_convert(p, length, VT(TY_I32), true).wire;
    VExpr slot = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    vala_assign(p, slot, data, true);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, data.wire, done);
    /* Move entries into ordinary Vala storage, with room for its terminator. */
    VExpr array = copy_pointer_array(p, view, true);
    vala_assign(p, slot, vala_value(pointer, array.wire), false);
    vala_call_binding(p, &release, &data, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
    view.wire = vala_rvalue(p, slot).wire;
    view.owned_reference = true;
    return view;
}

bool vala_collection_property(VParser *p, VExpr receiver, CfStr name, VExpr *result) {
    if (!vala_is_class(p, receiver.type)) return false;
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    enum VCollection collection = record->collection;
    bool packed = collection == V_COLLECTION_VALUE_ARRAY;
    if (vala_is_list(p, receiver.type) && cf_str_eq(name, CF_STR_LIT("data"))) {
        receiver = vala_rvalue(p, receiver);
        *result = vala_list_element(p, receiver.type, receiver.wire);
        if (receiver.owned_reference && reference_element(p, result->type)) {
            result->type.unowned = false;
            *result = vala_own(p, *result);
        }
        vala_discard(p, receiver);
        return true;
    }
    if ((collection == V_COLLECTION_ARRAY || packed) && cf_str_eq(name, CF_STR_LIT("data"))) {
        *result = collection_array_data(p, receiver, record->element_type, packed);
        return true;
    }
    if (collection >= V_COLLECTION_GEE_LIST && cf_str_eq(name, CF_STR_LIT("size"))) {
        *result = gee_method(p, receiver, name, NULL, 0);
        return true;
    }
    if (!cf_str_eq(name, CF_STR_LIT("length"))) return false;
    if (collection == V_COLLECTION_SET) {
        *result = hash_method(p, vala_rvalue(p, receiver), CF_STR_LIT("size"), NULL, 0, false);
        return true;
    }
    bool queue = collection == V_COLLECTION_QUEUE;
    if (collection != V_COLLECTION_ARRAY && !packed && !queue) return false;
    receiver = vala_rvalue(p, receiver);
    /* A GQueue stores its length after the head and tail pointers. */
    int32_t offset = (int32_t)cf_ptr_size() * (queue ? 2 : 1);
    VExpr length = {.type = VT(TY_U32), .place = V_MEMORY, .offset = offset, .wire = receiver.wire};
    *result = vala_rvalue(p, length);
    vala_discard(p, receiver);
    return true;
}

bool vala_collection_index(VParser *p, VExpr receiver, VExpr index, bool temporary, VExpr *result) {
    if (!vala_is_class(p, receiver.type)) return false;
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    bool map = record->collection == V_COLLECTION_HASH || record->collection == V_COLLECTION_GEE_MAP;
    if ((map || record->collection == V_COLLECTION_GEE_LIST || record->collection == V_COLLECTION_ARRAY) &&
        vala_kind(p) == '=') {
        VType key = map ? record->key_type : VT(record->collection == V_COLLECTION_ARRAY ? TY_U32 : TY_I32);
        index = vala_convert(p, index, key, false);
        receiver = vala_rvalue(p, receiver);
        *result = (VExpr){.type = record->element_type, .place = V_SUBSCRIPT,
                          .wire = receiver.wire, .length = index.wire, .offset = receiver.type.base,
                          .subscript_owner = receiver.owned_reference, .subscript_key_owner = index.owned_reference};
        return true;
    }
    if (record->collection == V_COLLECTION_HASH) {
        *result = hash_method(p, vala_rvalue(p, receiver), CF_STR_LIT("get"), &index, 1, temporary);
        return true;
    }
    if (record->collection >= V_COLLECTION_GEE_LIST) {
        *result = gee_method(p, receiver, CF_STR_LIT("get"), &index, 1);
        return true;
    }
    if (record->collection != V_COLLECTION_ARRAY) return false;
    if (index.type.boxed_value)
        index = vala_convert(p, index, vala_box_contents(index.type), false);
    if (!vala_is_numeric(index.type) || vala_flags(index.type))
        cf_die(vala_line(p), "Vala: collection index must be an integer");
    receiver = vala_rvalue(p, receiver);
    uint16_t data = pointer_field(p, receiver.wire, 0).wire;
    uint16_t offset = vala_op(p, OP_MUL, index.wire, vala_int(p, cf_ptr_size()));
    uint16_t address = vala_op(p, OP_ADD, data, offset);
    *result = element_result(p, record->element_type, pointer_field(p, address, 0).wire);
    if (temporary && reference_element(p, result->type)) *result = vala_own(p, *result);
    vala_discard(p, receiver);
    return true;
}

VExpr vala_collection_set(VParser *p, VExpr target, VExpr value) {
    VExpr receiver = vala_value(VT((uint16_t)target.offset), target.wire);
    receiver.owned_reference = target.subscript_owner;
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    VType key = record->key_type;
    if (record->collection == V_COLLECTION_GEE_LIST) key = VT(TY_I32);
    if (record->collection == V_COLLECTION_ARRAY) key = VT(TY_U32);
    value = vala_convert(p, value, target.type, false);
    VExpr index = vala_value(key, target.length);
    index.owned_reference = target.subscript_key_owner;
    VExpr args[] = {index, vala_value(value.type, value.wire)};
    vala_collection_method(p, receiver, receiver, CF_STR_LIT("set"), args, 2);
    return value;
}

enum SequenceResult { SEQ_VOID, SEQ_IGNORED_POINTER, SEQ_HEAD, SEQ_REMOVE, SEQ_BORROW, SEQ_TAKE,
                      SEQ_LENGTH, SEQ_BOOL, SEQ_INDEX };
enum SequenceParam { SEQ_END, SEQ_ELEMENT, SEQ_OWNED, SEQ_SIGNED_INDEX, SEQ_UNSIGNED_INDEX };

typedef struct {
    const char *name;
    enum SequenceResult result;
    enum SequenceParam params[2];
} SequenceMethod;

static void remove_owned_list_item(VParser *p, const char *prefix, VExpr storage, VType element, VExpr *args) {
    char symbol[CF_IDENT_SIZE];
    VBinding binding = {.path = "List.remove", .symbol = symbol, .result = VP(TY_VOID),
                        .params = {PTR, PTR}, .count = 2, .flags = V_BIND_GLIB};
    snprintf(symbol, sizeof(symbol), "%sfind", prefix);
    VExpr link = vala_call_binding(p, &binding, args, 2);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, link.wire, done);
    VExpr item = pointer_field(p, link.wire, 0);
    snprintf(symbol, sizeof(symbol), "%sdelete_link", prefix);
    VExpr head = vala_call_binding(p, &binding, (VExpr[]){args[0], link}, 2);
    head.type = storage.type;
    head.owned_reference = true;
    vala_assign(p, storage, head, true);
    VExpr destroy = vala_destroy_notify(p, element);
    vala_call_abi(p, OP_CALL_IND, destroy.wire, VT(TY_VOID), &item, 1, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static VExpr sequence_method(VParser *p, VExpr storage, VExpr receiver, CfStr name, VExpr *args, uint8_t count) {
    static const SequenceMethod list[] = {
        {"append", SEQ_HEAD, {SEQ_OWNED}},
        {"prepend", SEQ_HEAD, {SEQ_OWNED}},
        {"insert", SEQ_HEAD, {SEQ_OWNED, SEQ_SIGNED_INDEX}},
        {"remove", SEQ_REMOVE, {SEQ_ELEMENT}},
        {"reverse", SEQ_HEAD, {SEQ_END}},
        {"nth_data", SEQ_BORROW, {SEQ_UNSIGNED_INDEX}},
        {"length", SEQ_LENGTH, {SEQ_END}},
        {"index", SEQ_INDEX, {SEQ_ELEMENT}},
        {0},
    };
    static const SequenceMethod queue[] = {
        {"push_head", SEQ_VOID, {SEQ_OWNED}},
        {"push_tail", SEQ_VOID, {SEQ_OWNED}},
        {"push_nth", SEQ_VOID, {SEQ_OWNED, SEQ_SIGNED_INDEX}},
        {"peek_head", SEQ_BORROW, {SEQ_END}},
        {"peek_tail", SEQ_BORROW, {SEQ_END}},
        {"peek_nth", SEQ_BORROW, {SEQ_UNSIGNED_INDEX}},
        {"pop_head", SEQ_TAKE, {SEQ_END}},
        {"pop_tail", SEQ_TAKE, {SEQ_END}},
        {"pop_nth", SEQ_TAKE, {SEQ_UNSIGNED_INDEX}},
        {"get_length", SEQ_LENGTH, {SEQ_END}},
        {"is_empty", SEQ_BOOL, {SEQ_END}},
        {"index", SEQ_INDEX, {SEQ_ELEMENT}},
        {"reverse", SEQ_VOID, {SEQ_END}},
        {0},
    };
    static const SequenceMethod array[] = {
        {"add", SEQ_VOID, {SEQ_OWNED}},
        {"insert", SEQ_VOID, {SEQ_SIGNED_INDEX, SEQ_OWNED}},
        {"remove", SEQ_BOOL, {SEQ_ELEMENT}},
        {"remove_fast", SEQ_BOOL, {SEQ_ELEMENT}},
        {"remove_index", SEQ_IGNORED_POINTER, {SEQ_UNSIGNED_INDEX}},
        {"remove_index_fast", SEQ_IGNORED_POINTER, {SEQ_UNSIGNED_INDEX}},
        {"remove_range", SEQ_IGNORED_POINTER, {SEQ_UNSIGNED_INDEX, SEQ_UNSIGNED_INDEX}},
        {"steal_index", SEQ_TAKE, {SEQ_UNSIGNED_INDEX}},
        {"steal_index_fast", SEQ_TAKE, {SEQ_UNSIGNED_INDEX}},
        {0},
    };
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    static const char *prefixes[] = {
        [V_COLLECTION_LIST] = "g_list_", [V_COLLECTION_SLIST] = "g_slist_",
        [V_COLLECTION_QUEUE] = "g_queue_", [V_COLLECTION_ARRAY] = "g_ptr_array_",
    };
    if (record->collection == V_COLLECTION_ARRAY && cf_str_eq(name, CF_STR_LIT("get"))) {
        VExpr result;
        if (count != 1 || args[0].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: get requires one index");
        vala_collection_index(p, receiver, args[0], storage.owned_reference, &result);
        return result;
    }
    if (record->collection == V_COLLECTION_ARRAY && cf_str_eq(name, CF_STR_LIT("steal"))) {
        if (count) cf_die(vala_line(p), "Vala: GenericArray.steal takes no arguments");
        return steal_pointer_array(p, receiver, record->element_type);
    }
    if (record->collection == V_COLLECTION_ARRAY && cf_str_eq(name, CF_STR_LIT("set"))) {
        if (count != 2 || args[0].argument_mode != V_IN || args[1].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: set requires an index and an element");
        /* Match GenericArray.set: the appended entry replaces the removed one. */
        VExpr owner = receiver;
        receiver.owned_reference = false;
        sequence_method(p, receiver, receiver, CF_STR_LIT("add"), args + 1, 1);
        sequence_method(p, receiver, receiver, CF_STR_LIT("remove_index_fast"), args, 1);
        vala_discard(p, owner);
        return vala_value(VT(TY_VOID), V_NONE);
    }
    const SequenceMethod *method = record->collection == V_COLLECTION_QUEUE ? queue :
                                   record->collection == V_COLLECTION_ARRAY ? array : list;
    while (method->name && !cf_str_eq(name, cf_str_cstr(method->name))) method++;
    if (!method->name) cf_die(vala_line(p), "Vala: unknown collection method '%.*s'", CF_STR_FMT(name));
    unsigned expected = (method->params[0] != SEQ_END) + (method->params[1] != SEQ_END);
    if (count != expected) cf_die(vala_line(p), "Vala: wrong collection method arguments");
    if ((method->result == SEQ_HEAD || method->result == SEQ_REMOVE) &&
        (storage.place == V_VALUE || storage.read_only || storage.type.unowned))
        cf_die(vala_line(p), "Vala: list mutation requires an owning variable");
    char symbol[CF_IDENT_SIZE];
    snprintf(symbol, sizeof(symbol), "%s%s", prefixes[record->collection], method->name);
    static const VType results[] = {
        [SEQ_VOID] = TYPE(TY_VOID), [SEQ_IGNORED_POINTER] = PTR, [SEQ_HEAD] = PTR, [SEQ_REMOVE] = PTR,
        [SEQ_BORROW] = PTR, [SEQ_TAKE] = PTR, [SEQ_LENGTH] = TYPE(TY_U32),
        [SEQ_BOOL] = TYPE(TY_I32), [SEQ_INDEX] = TYPE(TY_I32),
    };
    VBinding binding = {.path = method->name, .symbol = symbol, .result = results[method->result],
                        .params = {PTR, PTR, PTR}, .count = count + 1, .flags = V_BIND_GLIB};
    VExpr params[] = {vala_value(VP(TY_VOID), receiver.wire), {0}, {0}};
    for (uint8_t i = 0; i < count; i++) {
        if (args[i].argument_mode != V_IN) cf_die(vala_line(p), "Vala: collection methods expect value arguments");
        enum SequenceParam param = method->params[i];
        if (param == SEQ_UNSIGNED_INDEX || param == SEQ_SIGNED_INDEX) {
            binding.params[i + 1] = VT(param == SEQ_UNSIGNED_INDEX ? TY_U32 : TY_I32);
            params[i + 1] = vala_convert(p, args[i], binding.params[i + 1], false);
        } else {
            params[i + 1] = element_argument(p, record->element_type, &args[i], param == SEQ_OWNED);
        }
    }
    if (method->result == SEQ_REMOVE && !record->element_type.unowned && reference_element(p, record->element_type)) {
        remove_owned_list_item(p, prefixes[record->collection], storage, record->element_type, params);
        vala_discard(p, args[0]);
        return vala_value(VT(TY_VOID), V_NONE);
    }
    VExpr result = vala_call_binding(p, &binding, params, count + 1);
    switch (method->result) {
    case SEQ_HEAD: case SEQ_REMOVE: {
        /* GLib returns the same list with a possibly different head. */
        VExpr head = vala_value(storage.type, result.wire);
        head.owned_reference = true;
        vala_assign(p, storage, head, true);
        result = vala_value(VT(TY_VOID), V_NONE);
        break;
    }
    case SEQ_IGNORED_POINTER:
        result = vala_value(VT(TY_VOID), V_NONE);
        break;
    case SEQ_BORROW:
        result = element_result(p, record->element_type, result.wire);
        if (storage.owned_reference && reference_element(p, result.type)) result = vala_own(p, result);
        break;
    case SEQ_TAKE:
        result = owned_glib_element(p, element_result(p, record->element_type, result.wire));
        break;
    case SEQ_BOOL:
        result = vala_convert(p, result, VT(TY_BOOL), true);
        break;
    default:
        break;
    }
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    vala_discard(p, receiver);
    return result;
}

static VExpr value_array_method(VParser *p, VExpr receiver, VType element, CfStr name, VExpr *args, uint8_t count) {
    if (!cf_str_eq(name, CF_STR_LIT("append_val")) || count != 1 || args[0].argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: expected append_val with one GLib.Array element");
    uint16_t address = vala_stack(p, vala_size(p, element), vala_align(p, element));
    vala_assign(p, (VExpr){.type = element, .place = V_MEMORY, .wire = address}, args[0], true);
    const VBinding append = {"GLib.Array.append_val", "g_array_append_vals", PTR,
                             {PTR, PTR, TYPE(TY_U32)}, 3, false, V_BIND_GLIB};
    VExpr values[] = {vala_value(VP(TY_VOID), vala_rvalue(p, receiver).wire),
                      vala_value(VP(TY_VOID), address), vala_value(VT(TY_U32), vala_int(p, 1))};
    vala_call_binding(p, &append, values, 3);
    vala_discard(p, receiver);
    return vala_value(VT(TY_VOID), V_NONE);
}

static VExpr hash_iter_step(VParser *p, VExpr *arguments) {
    const VBinding next = {"HashTableIter.next", "g_hash_table_iter_next", TYPE(TY_BOOL),
                           {PTR, PTR, PTR}, 3, false, V_BIND_GLIB};
    return vala_call_binding(p, &next, arguments, 3);
}

static VExpr hash_iter_next(VParser *p, const VRecord *iter, VExpr receiver, VExpr *args, uint8_t count) {
    if (count != 2) cf_die(vala_line(p), "Vala: HashTableIter.next expects key and value outputs");
    VType element[] = {iter->key_type, iter->element_type};
    VType pointer = VP(TY_VOID);
    VExpr values[] = {receiver, {0}, {0}};
    for (uint8_t i = 0; i < 2; i++) {
        if (args[i].type.base == V_NULL) {
            values[i + 1] = args[i];
            continue;
        }
        VType destination = element[i];
        destination.stars++;
        if (args[i].argument_mode != V_OUT || !vala_types_equal(args[i].type, destination))
            cf_die(vala_line(p), "Vala: HashTableIter.next output type does not match the hash table");
        uint16_t address = vala_stack(p, cf_ptr_size(), cf_ptr_size());
        vala_store_pointer(p, address, 0, vala_int(p, 0));
        values[i + 1] = vala_value(pointer, address);
    }
    VExpr result = hash_iter_step(p, values);
    for (uint8_t i = 0; i < 2; i++) {
        if (args[i].type.base == V_NULL) continue;
        VExpr item = element_result(p, element[i], vala_load_pointer(p, values[i + 1].wire, 0));
        item.type.unowned = args[i].type.unowned;
        vala_assign_output(p, args[i], item);
    }
    return result;
}

static const VBinding hash_iter_remove = {
    "HashTableIter.remove", "g_hash_table_iter_remove", TYPE(TY_VOID), {PTR}, 1, false, V_BIND_GLIB,
};

VType vala_collection_foreach_type(VParser *p, VType type, bool remove) {
    VUnit *u = p->unit;
    VRecord *record = &u->records[type.base - TY_STRUCT_BASE];
    uint16_t *visitor = &record->collection_visit[remove];
    if (!*visitor) {
        if (u->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
        uint16_t id = u->delegate_count++;
        *visitor = id + 1;
        uint8_t count = record->collection == V_COLLECTION_SET ? 1 : 2;
        u->delegates[id] = (VDelegate){.name = remove ? CF_STR_LIT("foreach_remove") : CF_STR_LIT("foreach"),
            .space = CF_STR_LIT("GLib"), .enclosing = V_NO_RECORD,
            .result = VT(remove ? TY_BOOL : TY_VOID), .count = count,
            .params = (uint32_t)u->param_count};
        u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + count);
        VType types[] = {record->key_type, record->element_type};
        for (uint8_t i = 0; i < count; i++) {
            VType item = types[i];
            item.unowned = reference_element(p, item);
            u->params[u->param_count++] = (VParam){.type = item};
        }
    }
    return VT(V_DELEGATE_BASE + *visitor - 1);
}

VExpr vala_collection_foreach(VParser *p, VExpr table, VExpr callback, bool remove) {
    const VRecord *record = &p->unit->records[table.type.base - TY_STRUCT_BASE];
    callback = vala_convert(p, callback, vala_collection_foreach_type(p, table.type, remove), false);
    uint16_t iter = collection_record(p, V_COLLECTION_HASH_ITER, CF_STR_LIT("HashTableIter"),
                                      record->key_type, record->element_type);
    uint16_t address = hash_iter_storage(p, &p->unit->records[iter], table.wire);
    uint8_t count = record->collection == V_COLLECTION_SET ? 1 : 2;
    VType pointer = VP(TY_VOID);
    VExpr arguments[] = {
        vala_value(pointer, address),
        vala_value(pointer, vala_stack(p, cf_ptr_size(), cf_ptr_size())),
        vala_value(pointer, count == 2 ? vala_stack(p, cf_ptr_size(), cf_ptr_size()) : vala_int(p, 0)),
    };
    VType integer = VT(TY_U32);
    VExpr removed = {.type = integer, .place = V_SLOT};
    if (remove) {
        removed.wire = vala_slot(p, integer);
        vala_assign(p, removed, vala_value(integer, vala_int(p, 0)), true);
    }
    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, loop);
    VExpr found = hash_iter_step(p, arguments);
    vala_branch(p, OP_BRZ, found.wire, done);
    VType types[] = {record->key_type, record->element_type};
    VExpr items[2];
    for (uint8_t i = 0; i < count; i++)
        items[i] = element_result(p, types[i], vala_load_pointer(p, arguments[i + 1].wire, 0));
    VExpr borrowed = callback;
    borrowed.owned_reference = false;
    VExpr matched = vala_call_delegate(p, borrowed, items, count);
    if (remove) {
        vala_branch(p, OP_BRZ, matched.wire, loop);
        vala_call_binding(p, &hash_iter_remove, arguments, 1);
        uint16_t total = vala_rvalue(p, removed).wire;
        vala_assign(p, removed, vala_value(integer, vala_op(p, OP_ADD, total, vala_int(p, 1))), false);
    }
    vala_branch(p, OP_JMP, V_NONE, loop);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, callback);
    vala_discard(p, table);
    return remove ? vala_rvalue(p, removed) : matched;
}

static VExpr hash_iter_method(VParser *p, const VRecord *record, VExpr receiver, CfStr name,
                              VExpr *args, uint8_t count) {
    VExpr address = vala_value(VP(TY_VOID), receiver.wire);
    if (cf_str_eq(name, CF_STR_LIT("next"))) return hash_iter_next(p, record, address, args, count);
    const char *symbol;
    VType result = VT(TY_VOID);
    if (cf_str_eq(name, CF_STR_LIT("remove"))) symbol = hash_iter_remove.symbol;
    else if (cf_str_eq(name, CF_STR_LIT("steal"))) symbol = "g_hash_table_iter_steal";
    else if (cf_str_eq(name, CF_STR_LIT("get_hash_table"))) {
        symbol = "g_hash_table_iter_get_hash_table";
        result = hash_iter_table(p, record);
        result.unowned = true;
    } else {
        cf_die(vala_line(p), "Vala: unknown HashTableIter method '%.*s'", CF_STR_FMT(name));
    }
    if (count) cf_die(vala_line(p), "Vala: unexpected HashTableIter method arguments");
    const VBinding binding = {symbol, symbol, result, {PTR}, 1, false, V_BIND_GLIB};
    return vala_call_binding(p, &binding, &address, 1);
}

VExpr vala_collection_method(VParser *p, VExpr storage, VExpr receiver, CfStr name, VExpr *args, uint8_t count) {
    const VRecord *record = &p->unit->records[receiver.type.base - TY_STRUCT_BASE];
    enum VCollection collection = record->collection;
    if (collection == V_COLLECTION_VALUE_ARRAY)
        return value_array_method(p, receiver, record->element_type, name, args, count);
    if (collection == V_COLLECTION_HASH_ITER)
        return hash_iter_method(p, record, receiver, name, args, count);
    if (collection == V_COLLECTION_HASH || collection == V_COLLECTION_SET)
        return hash_method(p, receiver, name, args, count, storage.owned_reference);
    if (collection >= V_COLLECTION_GEE_LIST) return gee_method(p, receiver, name, args, count);
    return sequence_method(p, storage, receiver, name, args, count);
}
