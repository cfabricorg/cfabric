#include "vala.h"

static bool same_signature_type(VParser *p, VType actual, VType base, VType receiver) {
    actual = vala_generic_view(p, actual, receiver);
    VType expected = vala_generic_view(p, base, receiver);
    if (base.base == V_TYPE_PARAMETER) {
        if (!vala_generic_argument_supported(p, expected)) return false;
        if (!vala_is_pointer(expected)) expected.unowned = false;
    }
    return vala_types_equal(actual, expected) && actual.unowned == expected.unowned;
}

static bool same_signature(VParser *p, const VFunction *method, const VFunction *base, VType receiver) {
    if (!same_signature_type(p, method->result, base->result, receiver) || method->count != base->count ||
        method->async != base->async)
        return false;
    for (uint8_t i = 0; i < method->count; i++) {
        const VParam *a = &p->unit->params[method->params + i];
        const VParam *b = &p->unit->params[base->params + i];
        if (!same_signature_type(p, a->type, b->type, receiver) ||
            a->mode != b->mode || a->owned_array != b->owned_array || a->owned_value != b->owned_value)
            return false;
    }
    return vala_errors_compatible(p, method->errors, method->error_count, base->errors, base->error_count);
}

bool vala_native_virtual_result_bridge(VParser *p, const VFunction *method) {
    return method->native_virtual && (method->result.array || vala_delegate_has_target(p, method->result));
}

static void check_native_override(VParser *p, const VFunction *base) {
    if (!base->native_virtual) return;
    if (base->variadic) cf_die(vala_line(p), "Vala: native variadic virtual implementations are unsupported");
    bool bridge = vala_native_virtual_result_bridge(p, base);
    for (uint8_t i = 0; i < base->count; i++) {
        const VParam *param = &p->unit->params[base->params + i];
        if (vala_delegate_has_target(p, param->type) || param->native_delegate_ref)
            cf_die(vala_line(p), "Vala: native virtual implementations with callback parameters are unsupported");
        if (vala_native_bool_reference(param))
            cf_die(vala_line(p), "Vala: native virtual implementations with ref or out bool are unsupported");
        if (bridge && (param->type.base == V_TYPE_PARAMETER || (param->no_length && !param->native_terminated_array)))
            cf_die(vala_line(p), "Vala: unsupported parameter ABI for a native virtual result");
    }
    if (bridge) return;
    for (uint8_t i = 0; i < base->abi_count; i++)
        if (base->abi_order[i] != i)
            cf_die(vala_line(p), "Vala: native virtual implementations with reordered parameters are unsupported");
}

const VFunction *vala_dispatch_origin(VParser *p, const VFunction *function) {
    return function->dispatch_origin ? &p->unit->functions[function->dispatch_origin - 1] : function;
}

static bool uses_erased_slot(VParser *p, const VFunction *origin) {
    if ((!origin->virtual_slot && !origin->native_virtual) || origin->async) return false;
    const VRecord *record = &p->unit->records[origin->record];
    if (!record->type_param_count || record->interface) return false;
    if (origin->result.base == V_TYPE_PARAMETER) return true;
    for (unsigned i = 0; i < origin->count; i++)
        if (p->unit->params[origin->params + i].type.base == V_TYPE_PARAMETER) return true;
    return false;
}

const VFunction *vala_virtual_signature(VParser *p, const VFunction *function) {
    const VFunction *origin = vala_dispatch_origin(p, function);
    return origin != function && uses_erased_slot(p, origin) ? origin : function;
}

uint16_t vala_prepare_erased_bridge(VParser *p, uint16_t signature, uint16_t implementation) {
    const IPCore *slot = &g_cf.cores[signature], *body = &g_cf.cores[implementation];
    bool bridge = slot->ret_type.ptr_depth && !body->ret_type.ptr_depth;
    for (unsigned i = 0; i < body->num_params; i++)
        bridge |= g_cf.param_types[slot->param_offset + i].ptr_depth &&
                  !g_cf.param_types[body->param_offset + i].ptr_depth;
    if (!bridge) return 0;
    uint16_t id = vala_native_core(p, "generic_bridge", slot->num_params);
    IPCore *thunk = &g_cf.cores[id];
    thunk->ret_type = slot->ret_type;
    memcpy(g_cf.param_types + thunk->param_offset, g_cf.param_types + slot->param_offset,
           slot->num_params * sizeof(*g_cf.param_types));
    return id + 1;
}

static void prepare_override_thunk(VParser *p, VFunction *method) {
    const VFunction *origin = vala_virtual_signature(p, method);
    if (!method->abstract && origin != method)
        method->override_thunk = vala_prepare_erased_bridge(p, origin->core, method->core);
}

static const VFunction *virtual_implementation(VParser *p, uint16_t record, uint16_t slot) {
    for (; record != V_NO_RECORD; record = p->unit->records[record].parent) {
        for (uint16_t i = 0; i < p->unit->function_count; i++) {
            const VFunction *method = &p->unit->functions[i];
            if (method->record == record && method->virtual_slot &&
                (method->virtual_slot == slot || (method->async && method->virtual_slot + 1 == slot)))
                return method;
        }
    }
    return NULL;
}

static bool lists_interface(VParser *p, const VRecord *record, uint16_t iface) {
    for (uint16_t i = 0; i < record->interface_count; i++)
        if (p->unit->interfaces[record->first_interface + i].record == iface) return true;
    return false;
}

static VFunction *matching_member(VParser *p, uint16_t record, const VFunction *method, bool interfaces) {
    if (!method->property_accessor) {
        return interfaces ? vala_function(p, record, (CfStr){0}, method->name, false) :
                            vala_class_function(p, record, method->name);
    }
    const VField *field = interfaces ? vala_field(p, record, method->name) :
                                      vala_class_field(p, record, method->name);
    if (!field) return NULL;
    uint16_t accessor = method->setter ? field->setter : field->getter;
    return accessor ? &p->unit->functions[accessor - 1] : NULL;
}

bool vala_record_is_a(VParser *p, uint16_t record, uint16_t parent) {
    while (record != V_NO_RECORD) {
        if (record == parent) return true;
        const VRecord *type = &p->unit->records[record];
        if (lists_interface(p, type, parent)) return true;
        if (type->interface) {
            for (uint16_t i = 0; i < type->interface_count; i++)
                if (vala_record_is_a(p, p->unit->interfaces[type->first_interface + i].record, parent)) return true;
        }
        record = type->parent;
    }
    return false;
}

static VFunction *named_implementation(VParser *p, uint16_t record, const VFunction *method) {
    VFunction *found = NULL;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *fn = &p->unit->functions[i];
        if (fn->record != record || fn->interface_implementation != method->record + 1 ||
            !cf_str_eq(fn->name, method->name)) continue;
        if (found) cf_die(vala_line(p), "Vala: duplicate interface implementation '%.*s'", CF_STR_FMT(fn->name));
        found = fn;
    }
    return found;
}

const VFunction *vala_interface_implementation(VParser *p, uint16_t id, const VFunction *method) {
    uint16_t owner = id;
    while (!lists_interface(p, &p->unit->records[owner], method->record))
        owner = p->unit->records[owner].parent;
    VFunction *impl = named_implementation(p, owner, method);
    if (!impl) impl = matching_member(p, owner, method, false);
    if (!impl || !impl->receiver) return method;
    if (impl->property_accessor) {
        const VField *field = &p->unit->fields[impl->accessor_field];
        if (field->private || field->protected) return method;
    } else if (impl->private || impl->protected) {
        return method;
    }
    if (impl->external && p->unit->records[method->record].type_param_count)
        cf_die(vala_line(p), "Vala: a generic interface implementation must have a source definition");
    if (!same_signature(p, impl, method, vala_formal_type(p, owner)))
        cf_die(vala_line(p), "Vala: incompatible implementation of '%.*s'", CF_STR_FMT(method->name));
    check_native_override(p, method);
    return impl->virtual_slot ? virtual_implementation(p, id, impl->virtual_slot) : impl;
}

static VFunction *overridden_interface_method(VParser *p, uint16_t id, const VFunction *candidate) {
    VFunction *found = NULL;
    for (; id != V_NO_RECORD; id = p->unit->records[id].parent) {
        const VRecord *record = &p->unit->records[id];
        for (uint16_t i = 0; i < record->interface_count; i++) {
            uint16_t iface = p->unit->interfaces[record->first_interface + i].record;
            VFunction *method = matching_member(p, iface, candidate, true);
            if (!method || (!method->virtual_slot && !method->native_virtual) ||
                !p->unit->records[method->record].interface) continue;
            if (found && found != method)
                cf_die(vala_line(p), "Vala: ambiguous override '%.*s'", CF_STR_FMT(candidate->name));
            found = method;
        }
    }
    return found;
}

static void check_interfaces(VParser *p, uint16_t id) {
    const VRecord *record = &p->unit->records[id];
    VType receiver = vala_formal_type(p, id);
    for (uint16_t i = 0; i < record->interface_count; i++) {
        const VInterface *entry = &p->unit->interfaces[record->first_interface + i];
        const VRecord *iface = &p->unit->records[entry->record];
        VType iface_type = vala_interface_type(p, receiver, entry);
        if (record->gobject != iface->gobject || record->fundamental != iface->fundamental)
            cf_die(vala_line(p), "Vala: the interface requires a compatible class prerequisite");
        uint16_t parent = iface->parent;
        if (parent != V_NO_RECORD &&
            !vala_is_subtype(p, vala_parent_type(p, receiver), vala_parent_type(p, iface_type)))
            cf_die(vala_line(p), "Vala: '%.*s' requires base class '%.*s'",
                   CF_STR_FMT(iface->name), CF_STR_FMT(p->unit->records[parent].name));
        for (uint16_t j = 0; j < iface->interface_count; j++) {
            const VInterface *requirement = &p->unit->interfaces[iface->first_interface + j];
            if (!vala_is_subtype(p, receiver, vala_interface_type(p, iface_type, requirement)))
                cf_die(vala_line(p), "Vala: '%.*s' requires interface '%.*s'",
                       CF_STR_FMT(iface->name), CF_STR_FMT(p->unit->records[requirement->record].name));
        }
    }
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *method = &p->unit->functions[i];
        if (method->record == id && method->interface_implementation) {
            uint16_t iface = method->interface_implementation - 1;
            VFunction *member = vala_function(p, iface, (CfStr){0}, method->name, false);
            if (!member || member->record != iface || (!member->virtual_slot && !member->native_virtual) ||
                !lists_interface(p, record, iface))
                cf_die(vala_line(p), "Vala: no interface method to implement for '%.*s'", CF_STR_FMT(method->name));
        }
        if (method->record == V_NO_RECORD || !p->unit->records[method->record].interface ||
            (!method->virtual_slot && !method->native_virtual) || !vala_record_is_a(p, id, method->record)) continue;
        if (method->native_virtual && !lists_interface(p, record, method->record)) continue;
        const VFunction *impl = vala_interface_implementation(p, id, method);
        if (method->native_virtual && impl != method) method->native_slot_needed = true;
        if ((impl->abstract && (!record->abstract || impl == method)) ||
            (method->native_required && impl == method && !record->abstract &&
             (record->parent == V_NO_RECORD || !vala_record_is_a(p, record->parent, method->record))))
            cf_die(vala_line(p), "Vala: class '%.*s' must implement '%.*s'",
                   CF_STR_FMT(record->name), CF_STR_FMT(method->name));
    }
}

static void resolve_class(VParser *p, uint16_t id) {
    VRecord *record = &p->unit->records[id];
    if (!record->is_class || record->dispatch_ready) return;
    if (record->resolving_dispatch)
        cf_die(vala_line(p), "Vala: cyclic prerequisite for '%.*s'", CF_STR_FMT(record->name));
    record->resolving_dispatch = true;
    uint16_t parent = record->parent;
    if (parent != V_NO_RECORD) {
        resolve_class(p, parent);
        if (record->interface) {
            record->gobject = p->unit->records[parent].gobject;
            record->fundamental = p->unit->records[parent].fundamental;
        }
        if (!record->interface) record->virtual_count = p->unit->records[parent].virtual_count;
    }
    for (uint16_t i = 0; i < record->interface_count; i++) {
        uint16_t iface = p->unit->interfaces[record->first_interface + i].record;
        resolve_class(p, iface);
        if (record->interface && p->unit->records[iface].gobject) record->gobject = true;
        if (record->interface && p->unit->records[iface].fundamental) record->fundamental = true;
    }
    if (record->interface && record->type_param_count && !record->gobject)
        cf_die(vala_line(p), "Vala: a generic interface requires a GObject prerequisite");
    /* GenericAccessors puts metadata getters before the ordinary method slots. */
    if (record->generic_accessors) record->virtual_count = record->type_param_count * V_GENERIC_WORDS;
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        VFunction *method = &p->unit->functions[i];
        if (method->record != id) continue;
        if (method->async && method->receiver && !method->external && !record->gobject)
            cf_die(vala_line(p), "Vala: async instance methods require a GObject receiver");
        if (method->binding_override) {
            const VFunction *base = matching_member(p, parent, method, false);
            const VFunction *origin = base ? vala_dispatch_origin(p, base) : NULL;
            if (origin && origin->native_virtual && uses_erased_slot(p, origin) &&
                same_signature(p, method, base, vala_formal_type(p, id)))
                method->dispatch_origin = (uint16_t)(origin - p->unit->functions) + 1;
        }
        if (method->override) {
            VFunction *base = matching_member(p, parent, method, false);
            if (!base) base = overridden_interface_method(p, id, method);
            const VFunction *origin = base ? vala_dispatch_origin(p, base) : NULL;
            if (!base || (!base->virtual_slot && !origin->native_virtual))
                cf_die(vala_line(p), "Vala: no virtual method to override for '%.*s'", CF_STR_FMT(method->name));
            if (!same_signature(p, method, base, vala_formal_type(p, id)))
                cf_die(vala_line(p), "Vala: incompatible override of '%.*s'", CF_STR_FMT(method->name));
            check_native_override(p, origin);
            if (method->property_accessor)
                method->accessor_origin = base->accessor_origin ? base->accessor_origin :
                    (uint16_t)(base - p->unit->functions) + 1;
            method->dispatch_origin = base->dispatch_origin ? base->dispatch_origin :
                (uint16_t)(base - p->unit->functions) + 1;
            if (origin->native_virtual && !p->unit->records[origin->record].interface) {
                p->unit->functions[origin - p->unit->functions].native_slot_needed = true;
            } else {
                if (p->unit->records[base->record].interface) {
                    method->virtual_slot = record->virtual_count + 1;
                    record->virtual_count += 1 + method->async;
                } else {
                    method->virtual_slot = base->virtual_slot;
                }
            }
            prepare_override_thunk(p, method);
        } else if (method->virtual_decl) {
            method->virtual_slot = record->virtual_count + 1;
            record->virtual_count += 1 + method->async;
        }
    }
    if (!record->interface && !record->foreign) check_interfaces(p, id);
    if (!record->abstract && !record->interface) {
        for (uint16_t slot = 1; slot <= record->virtual_count; slot++) {
            const VFunction *method = virtual_implementation(p, id, slot);
            if (method->abstract)
                cf_die(vala_line(p), "Vala: class '%.*s' must implement '%.*s'",
                       CF_STR_FMT(record->name), CF_STR_FMT(method->name));
        }
    }
    record->dispatch_ready = true;
    record->resolving_dispatch = false;
}

void vala_resolve_dispatch(VParser *p) {
    for (uint16_t id = 0; id < p->unit->record_count; id++) resolve_class(p, id);
}

static uint8_t pointer_memory(void) { return cf_ptr_size() == 4 ? MEM_U32 : MEM_I64; }

uint32_t vala_global_storage(VParser *p, const char *name, uint32_t size, bool initialized) {
    size = (size + cf_ptr_size() - 1) & ~(cf_ptr_size() - 1u);
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_die(vala_line(p), "Vala: class dispatch storage limit exceeded");
    uint32_t offset = g_cf.data_used;
    GlobalVar *global = &g_cf.globals[g_cf.global_count++];
    *global = (GlobalVar){.type = vala_abi_type(VP(TY_VOID)), .data_off = offset, .byte_size = size,
                          .is_static = true, .alignment = cf_ptr_size(), .has_init = true,
                          .runtime_state = true};
    snprintf(global->name, sizeof(global->name), "__cf_vala_%s_%u", name, g_cf.global_count);
    g_cf.data_used += size;
    if (!initialized)
        cf_record_global_initializer((GlobalInit){offset, pointer_memory(), INIT_VALUE, 0, 0, 0});
    return offset;
}

uint16_t vala_global_address(VParser *p, uint32_t offset) {
    return vala_node(p, OP_GLOB_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, offset);
}

uint16_t vala_core_pointer(VParser *p, uint16_t core) {
    return vala_node(p, OP_CORE_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, core);
}

static uint16_t type_test_table(VParser *p, uint16_t id) {
    VRecord *record = &p->unit->records[id];
    if (!record->type_test_table) {
        uint32_t offset = vala_global_storage(p, "type_tests", p->unit->record_count, true);
        record->type_test_table = offset + 1;
        for (uint16_t type = 0; type < p->unit->record_count; type++) {
            if (vala_record_is_a(p, type, id))
                cf_record_global_initializer((GlobalInit){offset + type, MEM_U8, INIT_VALUE, 0, 1, 0});
        }
    }
    return vala_node(p, OP_GLOB_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, record->type_test_table - 1);
}

uint16_t vala_type_test(VParser *p, VExpr value, VType target) {
    if (!vala_is_class(p, target) || vala_is_compact(p, target) ||
        (value.type.base != V_NULL && (!vala_is_class(p, value.type) || vala_is_compact(p, value.type))))
        cf_die(vala_line(p), "Vala: runtime type checks require non-compact classes or interfaces");
    value = vala_rvalue(p, value);
    if (value.type.base == V_NULL) return vala_int(p, 0);
    if (vala_is_subtype(p, value.type, target))
        return vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, value.wire, vala_int(p, 0), V_NONE, 0);
    bool native = vala_has_gtype(p, value.type);
    if (native != vala_has_gtype(p, target)) return vala_int(p, 0);
    if (native) {
        const VBinding check = {.path = "is", .symbol = "g_type_check_instance_is_a", .result = VT(TY_BOOL),
            .params = {VP(TY_VOID), vala_gtype()}, .count = 2, .flags = V_BIND_GOBJECT};
        VExpr args[] = {vala_value(VP(TY_VOID), value.wire), vala_typeof(p, target)};
        return vala_call_binding(p, &check, args, 2).wire;
    }

    VExpr flag = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = vala_slot(p, VT(TY_BOOL))};
    vala_assign(p, flag, vala_value(flag.type, vala_int(p, 0)), true);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, value.wire, done);
    uint16_t descriptor = vala_load_pointer(p, value.wire, 8);
    uint16_t type = vala_load_pointer(p, descriptor, cf_ptr_size());
    uint16_t table = type_test_table(p, target.base - TY_STRUCT_BASE);
    uint16_t match = vala_node(p, OP_MEM_LD, FLAG_PURE | FLAG_BOOL, MEM_U8,
                              vala_op(p, OP_ADD, table, type), V_NONE, V_NONE, 0);
    vala_assign(p, flag, vala_value(flag.type, match), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_rvalue(p, flag).wire;
}

VExpr vala_safe_cast(VParser *p, VExpr value, VType target) {
    value = vala_rvalue(p, value);
    uint16_t matches = vala_type_test(p, value, target);
    if (value.owned_reference) {
        uint32_t keep = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRNZ, matches, keep);
        vala_discard(p, value);
        vala_branch(p, OP_LABEL, V_NONE, keep);
    }
    VExpr result = vala_value(target, vala_node(p, OP_MUX, FLAG_PURE, 0,
                                              value.wire, vala_int(p, 0), matches, 0));
    result.owned_reference = value.owned_reference;
    return result;
}

uint16_t vala_class_table(VParser *p, uint16_t id) {
    VRecord *record = &p->unit->records[id];
    if (!record->dispatch_table) {
        uint32_t offset = vala_global_storage(p, "class", (record->virtual_count + 2) * cf_ptr_size(), true);
        record->dispatch_table = offset + 1;
        cf_record_global_initializer((GlobalInit){offset, pointer_memory(), INIT_CORE, record->release_core, 0, 0});
        cf_record_global_initializer((GlobalInit){offset + cf_ptr_size(), pointer_memory(), INIT_VALUE, 0, id, 0});
        for (uint16_t slot = 1; slot <= record->virtual_count; slot++) {
            const VFunction *method = virtual_implementation(p, id, slot);
            uint32_t entry = offset + (slot + 1) * cf_ptr_size();
            cf_record_global_initializer((GlobalInit){entry, pointer_memory(), INIT_CORE, method->core, 0, 0});
        }
    }
    return vala_node(p, OP_GLOB_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, record->dispatch_table - 1);
}

uint16_t vala_virtual_target(VParser *p, const VFunction *function, uint16_t receiver) {
    const VRecord *owner = &p->unit->records[function->record];
    if (owner->gobject || owner->fundamental) {
        uint16_t klass = vala_load_pointer(p, receiver, 0);
        if (owner->interface) return vala_native_interface_target(p, function, klass);
        uint16_t entry = vala_native_virtual_address(p, owner, klass, function->virtual_slot);
        return vala_load_pointer(p, entry, 0);
    }
    uint16_t table = vala_load_pointer(p, receiver, 8);
    if (!owner->interface)
        return vala_load_pointer(p, table, (function->virtual_slot + 1) * cf_ptr_size());
    VFunction *method = &p->unit->functions[function - p->unit->functions];
    if (!method->interface_table) {
        uint32_t offset = vala_global_storage(p, "interface", p->unit->record_count * cf_ptr_size(), true);
        method->interface_table = offset + 1;
        for (uint16_t id = 0; id < p->unit->record_count; id++) {
            const VRecord *type = &p->unit->records[id];
            if (!type->is_class || type->interface || type->abstract || !vala_record_is_a(p, id, method->record))
                continue;
            uint16_t target = vala_interface_implementation(p, id, method)->core;
            uint32_t entry = offset + id * cf_ptr_size();
            cf_record_global_initializer((GlobalInit){entry, pointer_memory(), INIT_CORE, target, 0, 0});
        }
    }
    uint16_t type = vala_load_pointer(p, table, cf_ptr_size());
    uint16_t offset = vala_op(p, OP_MUL, type, vala_int(p, cf_ptr_size()));
    uint16_t addresses = vala_node(p, OP_GLOB_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE,
                                  method->interface_table - 1);
    return vala_load_pointer(p, vala_op(p, OP_ADD, addresses, offset), 0);
}

void vala_emit_dispatch_tables(VParser *p) {
    /* Object output materializes these initializers as data relocations,
     * but a JIT link with HOSTED_OBJ batching still executes in-process and
     * needs the init core to populate class dispatch tables. */
    if (!g_cf.global_init_count ||
        ((g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_link_active())) return;
    g_cf.init_core_id = vala_native_core(p, "init_classes", 0);
    IPCore *core = p->core = &g_cf.cores[g_cf.init_core_id];
    core->start_node = g_cf.node_count;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        uint16_t address = vala_node(p, OP_GLOB_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, init->data_off);
        uint8_t flags = init->mem_kind == MEM_F32 ? FLAG_FLOAT | FLAG_F32 :
                        init->mem_kind == MEM_F64 ? FLAG_FLOAT : 0;
        uint16_t value;
        if (init->sym_kind == INIT_CORE) {
            value = vala_core_pointer(p, init->sym_id);
        } else if (init->sym_kind == INIT_STRING) {
            value = vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, (int32_t)init->val);
        } else {
            value = vala_node(p, OP_CONST, FLAG_PURE | flags, 0, V_NONE, V_NONE, V_NONE,
                              (int32_t)cf_add_const(init->val));
        }
        vala_node(p, OP_MEM_ST, flags, init->mem_kind, address, V_NONE, value, 0);
    }
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}
