#include "vala.h"

static bool static_constant(VParser *p, const VField *field) {
    VType type = field->type;
    return (vala_is_numeric(type) || vala_is_enum(type) || vala_types_equal(type, VT(TY_BOOL)) ||
            (type.unowned && vala_types_equal(type, VT(V_STRING)))) &&
           vala_constant_initializer(p, field->initializer_end);
}

static void initialize_namespace_value(VParser *p, VType type, uint32_t offset) {
    if (vala_is_pointer(type) && vala_take_word(p, CF_STR_LIT("null"))) {
        vala_initialize_global(offset, (VConstant){.type = type});
        return;
    }
    if (vala_is_struct(p, type)) {
        const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
        vala_expect(p, '{', "'{' for a namespace struct initializer");
        for (uint32_t i = 0; vala_kind(p) != '}'; i++) {
            if (i == record->field_count)
                cf_die(vala_line(p), "Vala: too many namespace struct initializer values");
            const VField *field = &p->unit->fields[record->first_field + i];
            initialize_namespace_value(p, field->type, offset + field->offset);
            if (!vala_take(p, ',')) break;
        }
        vala_expect(p, '}', "'}' after namespace struct initializer");
        return;
    }
    if (type.array || vala_owns_storage(p, type))
        cf_die(vala_line(p), "Vala: owned namespace fields must be initialized inside a function");
    vala_initialize_global(offset, vala_constant_expression(p, type));
}

void vala_prepare_global_fields(VParser *p) {
    uint32_t pos = p->pos;
    CfStr space = p->space;
    for (size_t i = 0; i < p->unit->global_field_count; i++) {
        VGlobalField *decl = &p->unit->global_fields[i];
        VField *field = &decl->field;
        p->space = decl->space;
        if (vala_find_constant(p, p->space, V_NO_RECORD, field->name) ||
            vala_function(p, V_NO_RECORD, p->space, field->name, false))
            cf_die(vala_line(p), "Vala: duplicate namespace declaration '%.*s'", CF_STR_FMT(field->name));
        uint32_t size = vala_field_size(p, field->type);
        field->global_offset = vala_global_storage(p, "namespace_field", size, field->initializer != 0);
        GlobalVar *global = &g_cf.globals[g_cf.global_count - 1];
        global->runtime_state = false;
        global->is_static = field->private;
        if (decl->c_name.len) {
            vala_symbol(p, global->name, decl->c_name);
        } else {
            size_t used = 0;
            if (p->space.len) {
                used = vala_native_words(p, global->name, used, sizeof(global->name) - 2, p->space);
                global->name[used++] = '_';
            }
            if (field->name.len >= sizeof(global->name) - used)
                cf_die(vala_line(p), "Vala: namespace field name is too long");
            cf_str_terminate(global->name + used, field->name);
        }
        if (field->initializer) {
            p->pos = field->initializer;
            initialize_namespace_value(p, field->type, field->global_offset);
            vala_expect(p, ';', "';' after namespace field initializer");
        }
    }
    p->pos = pos;
    p->space = space;
}

void vala_prepare_static_fields(VParser *p) {
    uint32_t pos = p->pos;
    CfStr space = p->space;
    uint16_t owner = p->record;
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        VRecord *record = &p->unit->records[id];
        record->static_init_core = V_NONE;
        p->record = id;
        p->space = record->space;
        bool initialize = record->static_construct_block != 0;
        for (uint32_t i = 0; i < record->field_count; i++) {
            VField *field = &p->unit->fields[record->first_field + i];
            if (!field->static_member) continue;
            if (field->locked)
                field->lock_offset = vala_global_storage(p, "static_mutex", cf_ptr_size() + 8, false);
            if (!field->storage) continue;
            field->managed_string = vala_owns_string(field->type);
            p->pos = field->initializer;
            bool constant = field->initializer && static_constant(p, field);
            field->global_offset = vala_global_storage(p, "static_field", vala_field_size(p, field->type), constant);
            g_cf.globals[g_cf.global_count - 1].runtime_state = false;
            if (constant) {
                vala_initialize_global(field->global_offset, vala_constant_expression(p, field->type));
                vala_expect(p, ';', "';' after static initializer");
                field->initializer = 0;
            } else if (field->initializer && field->initializer_end == field->initializer + 1 &&
                       vala_at_word(p, CF_STR_LIT("null")) && vala_is_pointer(field->type)) {
                field->initializer = 0;
            }
            initialize |= field->initializer != 0;
        }
        if (!initialize || record->gobject || record->fundamental) continue;
        if (record->compact || record->interface || !vala_posix_profile() || cf_target_windows() ||
            (g_cf.cli_flags & CLI_BARE_METAL) || g_cf.target_arch == ARCH_WASM)
            cf_die(vala_line(p), "Vala: runtime static initialization requires a native class");

        /* pthread_once_t is a zero-initialized int on Linux. Darwin uses
         * a long signature followed by eight zero bytes. */
        bool darwin = g_cf.target_os == CF_OS_DARWIN;
        record->static_init_core = vala_native_core(p, "static_init", 0);
        record->static_once = vala_global_storage(p, "static_once", darwin ? cf_ptr_size() + 8 : 4, darwin);
        if (darwin) {
            cf_record_global_initializer((GlobalInit){record->static_once,
                cf_ptr_size() == 4 ? MEM_U32 : MEM_I64, INIT_VALUE, 0, 0x30b1bcba, 0});
        }
    }
    p->pos = pos;
    p->space = space;
    p->record = owner;
}

void vala_initialize_static_fields(VParser *p, uint16_t id) {
    const VRecord *record = &p->unit->records[id];
    uint32_t pos = p->pos;
    CfStr space = p->space;
    uint16_t owner = p->record, self = p->self, locals = p->local_count;
    p->record = id;
    p->space = record->space;
    p->self = V_NONE;
    p->local_count = 0;
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        if (!field->static_member || !field->initializer) continue;
        p->pos = field->initializer;
        VExpr value = vala_expected_expr(p, field->type);
        vala_expect(p, ';', "';' after static initializer");
        vala_assign(p, vala_field_storage(p, field, V_NONE), value, false);
    }
    if (record->static_construct_block) {
        uint16_t core = p->unit->functions[record->static_construct_block - 1].core;
        vala_call_abi(p, OP_CORE_CALL, core, VT(TY_VOID), NULL, 0, 0);
    }
    p->pos = pos;
    p->space = space;
    p->record = owner;
    p->self = self;
    p->local_count = locals;
}

void vala_emit_static_fields(VParser *p) {
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        const VRecord *record = &p->unit->records[id];
        if (record->static_init_core == V_NONE) continue;
        IPCore *core = p->core = &g_cf.cores[record->static_init_core];
        core->start_node = g_cf.node_count;
        vala_initialize_static_fields(p, id);
        vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        core->end_node = g_cf.node_count;
    }
}

void vala_run_static_init(VParser *p, uint16_t id) {
    const VRecord *record = &p->unit->records[id];
    if (record->parent != V_NO_RECORD) vala_run_static_init(p, record->parent);
    if (record->static_init_core == V_NONE) return;
    const VBinding once = {.path = "pthread_once", .symbol = "pthread_once", .result = VT(TY_I32),
                           .params = {VP(TY_VOID), VP(TY_VOID)}, .count = 2};
    VExpr args[] = {vala_value(VP(TY_VOID), vala_global_address(p, record->static_once)),
                    vala_value(VP(TY_VOID), vala_core_pointer(p, record->static_init_core))};
    vala_call_binding(p, &once, args, 2);
}
