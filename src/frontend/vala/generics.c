#include "vala.h"

#include <ctype.h>

VType vala_type_parameter(uint16_t record, unsigned index) {
    return (VType){.base = V_TYPE_PARAMETER, .generic = record * V_MAX_GENERIC_PARAMS + index};
}

bool vala_owns_parameter(VType type) {
    return type.base == V_TYPE_PARAMETER && !type.stars && !type.array && !type.unowned;
}

VType vala_instantiate(VParser *p, uint16_t record, const VType *arguments) {
    VUnit *u = p->unit;
    unsigned count = u->records[record].type_param_count;
    VType type = vala_record_type(p, record);
    for (size_t i = 0; i < u->instantiation_count; i++) {
        const VInstantiation *entry = &u->instantiations[i];
        if (entry->record != record) continue;
        unsigned j = 0;
        while (j < count && vala_types_equal(arguments[j], entry->arguments[j]) &&
               arguments[j].nullable == entry->arguments[j].nullable) j++;
        if (j == count) {
            type.generic = (uint16_t)(i + 1);
            return type;
        }
    }
    if (u->instantiation_count == UINT16_MAX)
        cf_die(vala_line(p), "Vala: too many generic type instantiations");
    u->instantiations = vala_grow(u->instantiations, &u->instantiation_capacity,
                                 sizeof(*u->instantiations), u->instantiation_count + 1);
    VInstantiation *entry = &u->instantiations[u->instantiation_count++];
    entry->record = record;
    memcpy(entry->arguments, arguments, count * sizeof(*arguments));
    type.generic = (uint16_t)u->instantiation_count;
    return type;
}

VType vala_generic_argument(VParser *p, VType type, unsigned index) {
    if (type.generic) return p->unit->instantiations[type.generic - 1].arguments[index];
    return vala_type_parameter(type.base - TY_STRUCT_BASE, index);
}

static VType substitute(VParser *p, VType type, VType receiver, bool inherit) {
    if (type.base == V_TYPE_PARAMETER) {
        uint16_t owner = type.generic / V_MAX_GENERIC_PARAMS;
        if (inherit) receiver = vala_class_view(p, receiver, owner);
        if (!receiver.generic || receiver.base != TY_STRUCT_BASE + owner) return type;
        VType argument = vala_generic_argument(p, receiver, type.generic % V_MAX_GENERIC_PARAMS);
        argument.unowned = type.unowned;
        argument.nullable |= type.nullable;
        return argument;
    }
    if (!type.generic) return type;
    VInstantiation entry = p->unit->instantiations[type.generic - 1];
    unsigned count = p->unit->records[entry.record].type_param_count;
    for (unsigned i = 0; i < count; i++)
        entry.arguments[i] = substitute(p, entry.arguments[i], receiver, inherit);
    type.generic = vala_instantiate(p, entry.record, entry.arguments).generic;
    return type;
}

VType vala_parent_type(VParser *p, VType type) {
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    if (!record->parent_type.generic) return vala_record_type(p, record->parent);
    return substitute(p, record->parent_type, type, false);
}

VType vala_interface_type(VParser *p, VType receiver, const VInterface *entry) {
    VType type = vala_record_type(p, entry->record);
    type.generic = entry->generic;
    return type.generic ? substitute(p, type, receiver, false) : type;
}

VType vala_class_view(VParser *p, VType type, uint16_t owner) {
    while (vala_is_class(p, type)) {
        if (type.base == TY_STRUCT_BASE + owner) return type;
        const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
        if (owner != V_NO_RECORD && p->unit->records[owner].interface) {
            for (unsigned i = 0; i < record->interface_count; i++) {
                const VInterface *entry = &p->unit->interfaces[record->first_interface + i];
                if (entry->record == owner) return vala_interface_type(p, type, entry);
            }
            if (record->interface) for (unsigned i = 0; i < record->interface_count; i++) {
                const VInterface *entry = &p->unit->interfaces[record->first_interface + i];
                VType view = vala_class_view(p, vala_interface_type(p, type, entry), owner);
                if (view.base != TY_VOID) return view;
            }
        }
        type = vala_parent_type(p, type);
    }
    return VT(TY_VOID);
}

VType vala_generic_view(VParser *p, VType type, VType receiver) {
    if (!vala_is_class(p, receiver)) return type;
    return substitute(p, type, receiver, true);
}

VType vala_formal_type(VParser *p, uint16_t record) {
    VType type = vala_record_type(p, record);
    if (record == V_NO_RECORD || !p->unit->records[record].type_param_count) return type;
    VType arguments[V_MAX_GENERIC_PARAMS];
    unsigned count = p->unit->records[record].type_param_count;
    for (unsigned i = 0; i < count; i++) arguments[i] = vala_type_parameter(record, i);
    return vala_instantiate(p, record, arguments);
}

VType vala_self_type(VParser *p) {
    return vala_formal_type(p, p->record);
}

static int32_t metadata_offset(const VRecord *record, unsigned word) {
    return (int32_t)(record->type_param_offset + word * cf_ptr_size());
}

CfStr vala_generic_property_name(VParser *p, const VRecord *record, unsigned word, char *name) {
    static const char *const suffix[V_GENERIC_WORDS] = {"-type", "-dup-func", "-destroy-func"};
    CfStr param = record->type_params[word / V_GENERIC_WORDS];
    int length = snprintf(name, CF_IDENT_SIZE, "%.*s%s", CF_STR_FMT(param), suffix[word % V_GENERIC_WORDS]);
    if (length < 0 || length >= CF_IDENT_SIZE) cf_die(vala_line(p), "Vala: generic property name is too long");
    for (size_t i = 0; i < param.len; i++)
        name[i] = name[i] == '_' ? '-' : (char)tolower((unsigned char)name[i]);
    return cf_str(name, (size_t)length);
}

VExpr vala_generic_metadata(VParser *p, VType parameter, uint16_t instance, unsigned kind) {
    uint16_t owner = parameter.generic / V_MAX_GENERIC_PARAMS;
    unsigned word = (parameter.generic % V_MAX_GENERIC_PARAMS) * V_GENERIC_WORDS + kind;
    VType type = kind == V_GENERIC_TYPE ? vala_gtype() : VP(TY_VOID);
    if (instance == V_NONE && owner == p->record) {
        if (p->constructor_generics) return vala_value(type, p->constructor_generics[word]);
        instance = p->self;
    }
    if (instance == V_NONE) cf_die(vala_line(p), "Vala: a type parameter requires an instance");
    const VRecord *record = &p->unit->records[owner];
    if (record->interface) {
        if (!record->generic_accessors)
            cf_die(vala_line(p), "Vala: interface type metadata requires GenericAccessors");
        return vala_native_interface_metadata(p, owner, instance, word);
    }
    uint16_t storage = vala_native_field_address(p, record, instance);
    return vala_value(type, vala_load_pointer(p, storage, metadata_offset(record, word)));
}

void vala_store_generic_metadata(VParser *p, uint16_t id, uint16_t instance, const uint16_t *metadata) {
    const VRecord *record = &p->unit->records[id];
    if (!record->type_param_count) return;
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, instance, done);
    uint16_t storage = vala_native_field_address(p, record, instance);
    for (unsigned i = 0; i < record->type_param_count * V_GENERIC_WORDS; i++)
        vala_store_pointer(p, storage, metadata_offset(record, i), metadata[i]);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

/* AUDIT[ORANGE] VALA-13 (source): generics reject int64/uint64/float/double/nullable/structs */
bool vala_generic_argument_supported(VParser *p, VType type) {
    return !type.array && !type.boxed_value &&
           (type.base == V_TYPE_PARAMETER || type.base == V_STRING || vala_is_gobject(p, type) ||
            type.stars || vala_is_enum(type) || (type.base >= TY_BOOL && type.base <= TY_U32));
}

VExpr vala_generic_argument_metadata(VParser *p, VType argument, uint16_t instance, unsigned kind) {
    static const VBinding string_copy = {
        .path = "g_strdup", .symbol = "g_strdup", .result = VP(TY_VOID),
        .params = {VP(TY_VOID)}, .count = 1, .flags = V_BIND_GLIB,
    };
    static const VBinding object_copy = {
        .path = "g_object_ref", .symbol = "g_object_ref", .result = VP(TY_VOID),
        .params = {VP(TY_VOID)}, .count = 1, .flags = V_BIND_GOBJECT,
    };
    static const VBinding object_destroy = {
        .path = "g_object_unref", .symbol = "g_object_unref", .result = VT(TY_VOID),
        .params = {VP(TY_VOID)}, .count = 1, .flags = V_BIND_GOBJECT,
    };
    if (!vala_generic_argument_supported(p, argument))
        cf_die(vala_line(p), "Vala: unsupported generic argument representation");
    if (argument.base == V_TYPE_PARAMETER) return vala_generic_metadata(p, argument, instance, kind);
    if (kind == V_GENERIC_TYPE) return vala_typeof(p, argument);
    if (vala_is_gobject(p, argument))
        return vala_binding_address(p, kind == V_GENERIC_COPY ? &object_copy : &object_destroy);
    if (argument.base == V_STRING && !argument.stars)
        return kind == V_GENERIC_COPY ? vala_binding_address(p, &string_copy) : vala_destroy_notify(p, argument);
    return vala_value(VP(TY_VOID), vala_int(p, 0));
}

void vala_generic_arguments(VParser *p, VType type, VExpr *arguments) {
    unsigned count = p->unit->records[type.base - TY_STRUCT_BASE].type_param_count;
    for (unsigned i = 0; i < count; i++, arguments += V_GENERIC_WORDS) {
        VType argument = vala_generic_argument(p, type, i);
        for (unsigned kind = 0; kind < V_GENERIC_WORDS; kind++)
            arguments[kind] = vala_generic_argument_metadata(p, argument, V_NONE, kind);
    }
}

VExpr vala_generic_reference(VParser *p, VExpr value, bool copy) {
    value = vala_rvalue(p, value);
    uint16_t instance = value.generic_receiver ? value.generic_receiver - 1u : V_NONE;
    uint32_t done = cf_new_label(vala_line(p));
    VType pointer = VP(TY_VOID);
    VExpr storage = {0};
    VExpr argument = vala_value(pointer, value.wire);
    if (copy) {
        storage = (VExpr){.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
        vala_assign(p, storage, argument, true);
    }
    vala_branch(p, OP_BRZ, value.wire, done);
    VType parameter = value.type;
    if (value.generic_receiver) parameter.generic = value.generic_parameter;
    VExpr callback = vala_generic_metadata(p, parameter, instance, copy ? V_GENERIC_COPY : V_GENERIC_DESTROY);
    vala_branch(p, OP_BRZ, callback.wire, done);
    VType result = copy ? pointer : VT(TY_VOID);
    uint16_t wire = vala_call_abi(p, OP_CALL_IND, callback.wire, result, &argument, 1, 1);
    if (copy) vala_assign(p, storage, vala_value(pointer, wire), false);
    vala_branch(p, OP_LABEL, V_NONE, done);
    if (copy) value.wire = vala_rvalue(p, storage).wire;
    value.owned_reference = copy;
    return value;
}
