#include "swift_internal.h"



/* Arena objects keep their address after deinit. Serialize weak promotion
 * with the last release and drop the lock before running user code. */
/* AUDIT[RED] SWIFT-14 (source): weak-ref lock hardcodes macOS os_unfair_lock; ARC refcount non-atomic */
static void sw_ref_lock(SwiftParser *p, uint16_t obj, int off, int lock, int line) {
    uint16_t address = sw_node(OP_ADD, FLAG_PURE, 0, obj, sw_const(off + 8), WIRE_NONE, 0);
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    sw_extern_call(p, lock ? "os_unfair_lock_lock" : "os_unfair_lock_unlock",
                   (CType){.base = TY_VOID}, &address, 1, &ptr, line);
}

SwVal sw_load_weak(SwiftParser *p, int type, uint16_t obj, int line) {
    SwClass *cd = &p->classes[p->types[type].ref];
    if (cd->view_dealloc) sw_die(line, "weak NSView captures require native weak storage");
    if (cd->url_protocol) {
        CType ptr = {.base = TY_VOID, .ptr_depth = 1};
        uint16_t native = sw_extern_call(p, "objc_loadWeakRetained", ptr, &obj, 1, &ptr, line);
        uint16_t offset = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(cd->objc_class_off), WIRE_NONE, WIRE_NONE, 8);
        uint16_t state = sw_node(OP_ADD, FLAG_PURE, 0, native, offset, WIRE_NONE, 0);
        uint16_t live = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, native, sw_const(0), WIRE_NONE, 0);
        uint16_t value = sw_node(OP_MUX, FLAG_PURE, 0, state, sw_const(0), live, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {live, value}};
    }
    int off = cd->total_nvals * 8;
    sw_ref_lock(p, obj, off, 1, line);
    uint16_t refs = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, off);
    uint16_t live = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, refs, sw_const(0), WIRE_NONE, 0);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, refs, live, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, next, off);
    sw_ref_lock(p, obj, off, 0, line);
    uint16_t value = sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), live, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {live, value}};
}

/* Borrow parameters and self. Bindings and returned values each own one
 * reference per managed field, including copies of the enclosing struct. */
static void sw_ref_change(SwiftParser *p, SwClass *cd, uint16_t obj, int retain, int line) {
    /* Native references use Objective-C ownership, including nil messages. */
    if (!cd) {
        sw_objc_reference(p, obj, retain);
        return;
    }
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, obj, WIRE_NONE, WIRE_NONE, done);
    if (cd->url_protocol || cd->view_dealloc) {
        uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, 0);
        sw_objc_reference(p, native, retain);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return;
    }
    int off = cd->total_nvals * 8;
    if (p->weak_captures && !cd->nsobject) sw_ref_lock(p, obj, off, 1, line);
    uint16_t n = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, off);
    n = sw_node(retain ? OP_ADD : OP_SUB, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, n, off);
    if (p->weak_captures && !cd->nsobject) sw_ref_lock(p, obj, off, 0, line);
    if (!retain) {
        sw_node(OP_BRNZ, 0, 0, n, WIRE_NONE, WIRE_NONE, done);
        if (cd->has_children) {
            uint16_t tag = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, (cd->class_tag - 1) * 8);
            for (int i = 0; i < p->class_count; i++) {
                SwClass *child = &p->classes[i];
                if (child->swift_parent != cd->type_id) continue;
                uint32_t next = cf_new_label(line);
                uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(child->type_id), WIRE_NONE, 0);
                sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
                sw_call_raw(p, child->deinit.core, &obj, 1, line);
                sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
            }
        }
        sw_call_raw(p, cd->deinit.core, &obj, 1, line);
        if (cd->nsobject) sw_objc_reference(p, obj, 0);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

static int sw_managed_case(SwiftParser *p, const SwEnumCase *ec) {
    for (int i = 0; i < ec->nfields; i++)
        if (sw_managed_type(p, ec->field_types[i])) return 1;
    return 0;
}

int sw_managed_type(SwiftParser *p, int type) {
    if (!p->has_deinit || type < 0) return 0;
    SwType t = p->types[type];
    if (t.kind == SW_T_ENUMERATED || t.kind == SW_T_LAZY_COMPACT || t.kind == SW_T_REVERSED_ARRAY) return sw_managed_type(p, t.ref);
    if (p->imports_appkit && t.kind == SW_T_ANY) return 1;
    if (sw_objc_kind(t.kind) || t.kind == SW_T_SESSION_BYTES) return 1;
    if (t.kind == SW_T_VALUE_ARRAY || t.kind == SW_T_DICT) {
        if (p->checking_refs[type]) return 0;
        p->checking_refs[type] = 1;
        int managed = sw_managed_type(p, t.inner) || (t.kind == SW_T_DICT && sw_managed_type(p, t.ref));
        p->checking_refs[type] = 0;
        return managed;
    }
    if (t.kind == SW_T_CLASS) return p->classes[t.ref].deinit.name[0] != 0;
    if (t.kind == SW_T_PROTOCOL) {
        if (sw_delegate_protocol(p->protocols[t.ref].name)) return 1;
        /* Parent constraints may still be pending during owner discovery. */
        if (p->protocols[t.ref].resolution == 2 && !p->protocols[t.ref].class_only) return 0;
        for (int i = 0; i < p->class_count; i++) {
            SwClass *cd = &p->classes[i];
            if (cd->deinit.name[0] && sw_type_conforms(p, cd->type_id, t.ref)) return 1;
        }
        return 0;
    }
    if (t.kind == SW_T_OPTIONAL || t.kind == SW_T_EFFECT_RESULT)
        return sw_managed_type(p, t.inner);
    if (t.kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[t.ref];
        for (int i = 0; i < en->ncases; i++)
            if (sw_managed_case(p, &en->cases[i])) return 1;
    }
    if (t.kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t.ref];
        for (int i = 0; i < sd->nfields; i++)
            if (!sd->fields[i].is_weak && !sd->fields[i].unsafe_unowned && sw_managed_type(p, sd->fields[i].type)) return 1;
    }
    return 0;
}

enum SwOwnership { SW_RETAIN, SW_RELEASE, SW_TEMPORARY };

/* A value-array snapshot owns one reference to each managed element.
 * Share the traversal across bindings, including recursively nested arrays. */
static void sw_array_refs(SwiftParser *p, int type, const uint16_t *words, int retain, int line) {
    unsigned *id = &p->array_refs[retain][type];
    if (!*id) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many array ownership helpers");
        *id = g_cf.core_count++;
    }
    sw_call_raw(p, *id, words, 2, line);
}

static int sw_refs(SwiftParser *p, int type, const uint16_t *words, enum SwOwnership op, int line) {
    if (!p->has_deinit || type < 0) return 0;
    SwType t = p->types[type];
    if (t.kind == SW_T_ENUMERATED || t.kind == SW_T_LAZY_COMPACT || t.kind == SW_T_REVERSED_ARRAY) return sw_refs(p, t.ref, words, op, line);
    if (t.kind == SW_T_OPTIONAL || t.kind == SW_T_EFFECT_RESULT) {
        /* Absent optionals carry a zero-filled payload. */
        return sw_refs(p, t.inner, words + 1, op, line);
    }
    if (p->imports_appkit && t.kind == SW_T_ANY) {
        /* Only native sender tags carry an Objective-C reference. */
        int menu = sw_named_type(p, "NSMenuItem");
        int object = sw_named_type(p, "NSObjectProtocol");
        uint16_t a = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, words[0], sw_const(menu), WIRE_NONE, 0);
        uint16_t b = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, words[0], sw_const(object), WIRE_NONE, 0);
        uint16_t native = sw_node(OP_OR, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        uint16_t ref = sw_node(OP_MUX, FLAG_PURE, 0, words[1], sw_const(0), native, 0);
        return sw_refs(p, object, &ref, op, line);
    }
    if (t.kind == SW_T_SESSION_BYTES) {
        int object = sw_type_intern(p, SW_T_NATIVE_DELEGATE, 0, 0);
        sw_refs(p, object, words, op, line);
        sw_refs(p, object, words + 1, op, line);
        return 1;
    }
    if (t.kind == SW_T_PROTOCOL && p->protocols[t.ref].class_only) {
        /* The second word is the class reference. Match the concrete tag
         * before touching its layout, including for nil optional payloads. */
        int managed = 0;
        if (sw_delegate_protocol(p->protocols[t.ref].name)) {
            /* Tag zero denotes a Foundation object without Swift field storage. */
            uint32_t skip = cf_new_label(line);
            sw_node(OP_BRNZ, 0, 0, words[0], WIRE_NONE, WIRE_NONE, skip);
            sw_refs(p, sw_type_intern(p, SW_T_NATIVE_DELEGATE, 0, 0), words + 1, op, line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
            managed = 1;
        }
        for (int i = 0; i < p->class_count; i++) {
            SwClass *cd = &p->classes[i];
            if (!cd->deinit.name[0] || !sw_type_conforms(p, cd->type_id, t.ref)) continue;
            uint32_t skip = cf_new_label(line);
            uint16_t active = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, words[0],
                                      sw_const(sw_type_tag(p, cd->type_id)), WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, active, WIRE_NONE, WIRE_NONE, skip);
            sw_refs(p, cd->type_id, words + 1, op, line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
            managed = 1;
        }
        return managed;
    }
    if (t.kind == SW_T_ENUM) {
        /* Cases share payload words. Only the active tag tells us which
         * words hold references. Temporary masks follow the same branch. */
        SwEnum *en = &p->enums[t.ref];
        int managed = 0;
        for (int i = 0; i < en->ncases; i++) {
            SwEnumCase *ec = &en->cases[i];
            if (!sw_managed_case(p, ec)) continue;
            uint32_t skip = cf_new_label(line);
            uint16_t active = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                      words[0], sw_const(ec->value), WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, active, WIRE_NONE, WIRE_NONE, skip);
            for (int j = 0; j < ec->nfields; j++)
                sw_refs(p, ec->field_types[j], words + 1 + ec->field_off[j], op, line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
            managed = 1;
        }
        return managed;
    }
    if (t.kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t.ref];
        int managed = 0;
        for (int i = 0; i < sd->nfields; i++)
            if (!sd->fields[i].is_weak && !sd->fields[i].unsafe_unowned)
                managed |= sw_refs(p, sd->fields[i].type, words + sd->field_off[i], op, line);
        return managed;
    }
    int array = t.kind == SW_T_VALUE_ARRAY || t.kind == SW_T_DICT;
    if (array) {
        if (!sw_managed_type(p, type)) return 0;
        if (op != SW_TEMPORARY) {
            sw_array_refs(p, type, words, op == SW_RETAIN, line);
            return 1;
        }
    }
    SwClass *cd = NULL;
    if (t.kind == SW_T_CLASS) {
        cd = &p->classes[t.ref];
        if (!cd->deinit.name[0]) return 0;
    } else if (!array && !sw_objc_kind(t.kind)) return 0;
    if (op != SW_TEMPORARY) {
        sw_ref_change(p, cd, *words, op == SW_RETAIN, line);
        return 1;
    }
    SwCleanup *scope = p->cleanup;
    if (!scope || scope->core != p->core)
        sw_die(line, "managed class result outside a cleanup scope");
    if (scope->count == 32) sw_die(line, "too many temporary references in one statement");
    unsigned i = scope->count++;
    scope->classes[i] = cd;
    scope->array_type[i] = array ? type : 0;
    if (array) {
        scope->array_count[i] = sw_new_slot(p->core);
        sw_write_slot(scope->array_count[i], words[1]);
    }
    scope->slots[i] = sw_new_slot(p->core);
    sw_write_slot(scope->slots[i], *words);
    sw_write_slot(scope->mask, sw_node(OP_OR, FLAG_PURE, 0, sw_read_slot(scope->mask),
                                       sw_const(1LL << i), WIRE_NONE, 0));
    return 1;
}

void sw_emit_array_refs(SwiftParser *p) {
    IPCore *saved = p->core;
    for (int retain = 0; retain <= 1; retain++) {
        unsigned char emitted[SW_MAX_TYPES] = {0};
        for (;;) {
            int type = 0;
            while (type < p->type_count && (!p->array_refs[retain][type] || emitted[type])) type++;
            if (type == p->type_count) break;
            emitted[type] = 1;
            int elem = p->types[type].inner;
            int key = p->types[type].kind == SW_T_DICT ? p->types[type].ref : -1;
            int prefix = key < 0 ? 0 : sw_type_nvals(p, key);
            int stride = prefix + sw_type_nvals(p, elem);
            IPCore *core = &g_cf.cores[p->array_refs[retain][type]];
            cf_reset_core(core);
            snprintf(core->name, sizeof(core->name), "__swift_array_%s_%d", retain ? "retain" : "release", type);
            core->is_static = core->is_defined = true;
            core->ret_type = (CType){.base = TY_I64};
            core->num_params = 2;
            core->param_offset = cf_reserve_param_types(2);
            for (int j = 0; j < 2; j++) {
                g_cf.param_types[core->param_offset+j] = (CType){.base = TY_I64};
                (void)sw_new_slot(core);
            }
            p->core = core;
            core->start_node = g_cf.node_count;
            uint32_t loop = cf_new_label(0), done = cf_new_label(0);
            unsigned index = sw_new_slot(core);
            sw_write_slot(index, sw_const(0));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
            uint16_t i = sw_read_slot(index);
            uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, sw_read_slot(1), WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
            sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
            uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(stride), WIRE_NONE, 0);
            uint16_t addr = sw_array_elem_addr(p, sw_read_slot(0), offset, 0);
            uint16_t words[2 * SW_MAX_WIRES];
            if (stride > 2 * SW_MAX_WIRES) sw_die(0, "collection entry exceeds wire limit");
            for (int j = 0; j < stride; j++)
                words[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, j*8);
            if (prefix) sw_refs(p, key, words, retain ? SW_RETAIN : SW_RELEASE, 0);
            sw_refs(p, elem, words + prefix, retain ? SW_RETAIN : SW_RELEASE, 0);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
            core->end_node = g_cf.node_count;
            sw_batch_boundary();
        }
    }
    p->core = saved;
}

/* Read the displaced value after RHS evaluation. Publish all new words
 * before releasing the old references, since deinit can observe the store. */
void sw_store_binding(SwiftParser *p, SwVal lv, SwVal value, int line) {
    if (!lv.lv_mem && (lv.lv_off < 0 || lv.lv_off + lv.n > SW_MAX_WIRES))
        sw_die(line, "lvalue slot offset is out of bounds");
    unsigned observer = lv.lv_mem ? lv.class_observer : 0;
    if (observer && p->core == &g_cf.cores[observer]) observer = 0;
    int replacing = !lv.lv_weak && (lv.lv_mem || lv.lv_var->owns_refs) &&
                    sw_refs(p, lv.type, value.w, SW_RETAIN, line);
    uint16_t old[SW_MAX_WIRES];
    uint8_t aux = sw_mem_aux_i64();
    for (int j = 0; j < lv.n; j++) {
        if (lv.lv_mem) {
            int off = lv.lv_byte_off + j * 8;
            if (replacing || observer)
                old[j] = sw_node(OP_MEM_LD, 0, aux, lv.lv_base, WIRE_NONE, WIRE_NONE, off);
            sw_node(OP_MEM_ST, 0, aux, lv.lv_base, WIRE_NONE, value.w[j], off);
        } else {
            int slot = lv.lv_var->slots[lv.lv_off + j];
            if (replacing) old[j] = sw_read_slot(slot);
            sw_write_slot(slot, value.w[j]);
        }
    }
    /* Keep the previous value alive until the observer returns. */
    if (observer) {
        SwVal previous = {.type = lv.type, .n = lv.n};
        memcpy(previous.w, old, lv.n * sizeof(*old));
        if (lv.lv_weak) previous = sw_promote_weak_field(p, lv.type, old[1], line);
        uint16_t args[MAX_CALL_ARGS] = {lv.lv_base};
        if (sw_value_arg_count(lv.n) >= MAX_CALL_ARGS) sw_die(line, "too many arguments for didSet");
        unsigned count = sw_value_args(p, &previous, args + 1, line);
        sw_call_raw(p, observer, args, 1 + count, line);
    }
    if (replacing) sw_refs(p, lv.type, old, SW_RELEASE, line);
}

void sw_retain_value(SwiftParser *p, SwVal value, int line) {
    sw_refs(p, value.type, value.w, SW_RETAIN, line);
}

void sw_release_value(SwiftParser *p, SwVal value, int line) {
    sw_refs(p, value.type, value.w, SW_RELEASE, line);
}

void sw_owned_result(SwiftParser *p, SwVal value, int line) {
    sw_refs(p, value.type, value.w, SW_TEMPORARY, line);
}

void sw_cleanup_begin(SwiftParser *p, SwCleanup *scope) {
    if (!p->has_deinit) return;
    scope->outer = p->cleanup;
    scope->core = p->core;
    scope->count = 0;
    scope->mask = sw_new_slot(p->core);
    sw_write_slot(scope->mask, sw_const(0));
    p->cleanup = scope;
}

static void sw_release_temps(SwiftParser *p, SwCleanup *scope, int line) {
    for (unsigned i = scope->count; i-- > 0;) {
        uint32_t done = cf_new_label(line);
        uint16_t live = sw_node(OP_AND, FLAG_PURE, 0, sw_read_slot(scope->mask),
                                sw_const(1LL << i), WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, live, WIRE_NONE, WIRE_NONE, done);
        if (scope->array_type[i]) {
            uint16_t words[] = {sw_read_slot(scope->slots[i]), sw_read_slot(scope->array_count[i])};
            sw_array_refs(p, scope->array_type[i], words, 0, line);
        } else sw_ref_change(p, scope->classes[i], sw_read_slot(scope->slots[i]), 0, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    }
    if (scope->count) sw_write_slot(scope->mask, sw_const(0));
}

void sw_cleanup_end(SwiftParser *p, SwCleanup *scope, int line) {
    if (!p->has_deinit) return;
    sw_release_temps(p, scope, line);
    p->cleanup = scope->outer;
}

/* Expand a deferred block at each exit that crosses its declaration.
 * Its lexical prefix is still live. Save the suffix because the block
 * can declare locals in those same parser slots. */
static void sw_run_defer(SwiftParser *p, unsigned index, int line) {
    SwSave body = p->vars[index].local_function;
    SwLexer resume = p->lex;
    unsigned count = p->var_count;
    size_t bytes = (count - index) * sizeof(SwVar);
    SwVar *saved = malloc(bytes);
    if (!saved) sw_die(line, "cannot save deferred scope");
    memcpy(saved, &p->vars[index], bytes);
    p->var_count = index;
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    p->lex.pos = body.pos;
    p->lex.line = body.line;
    p->lex.t = body.t;
    p->in_defer++;
    sw_function_block(p, 0);
    p->in_defer--;
    p->lex = resume;
    p->break_floor = floor;
    memcpy(&p->vars[index], saved, bytes);
    p->var_count = count;
    free(saved);
}

void sw_release_locals(SwiftParser *p, unsigned first, int line) {
    for (unsigned i = p->var_count; i-- > first;) {
        SwVar *v = &p->vars[i];
        if (v->is_defer) sw_run_defer(p, i, line);
        if (v->capture_offset)
            for (int j = 0; j < v->n; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_read_slot(v->capture_base), WIRE_NONE,
                        sw_read_slot(v->slots[j]), v->capture_offset + 8 * j);
        if (!p->has_deinit || !v->owns_refs) continue;
        /* Deferred managed optionals have nil storage even on paths
         * that exit before initialization. Only cleanup may read it. */
        uint16_t wires[SW_MAX_WIRES];
        for (int j = 0; j < v->n; j++) wires[j] = sw_read_slot(v->slots[j]);
        sw_refs(p, v->type, wires, SW_RELEASE, line);
    }
}

static void sw_leave_function(SwiftParser *p, SwVal result, int line) {
    if (!p->has_deinit) {
        sw_release_locals(p, 0, line);
        return;
    }
    /* Secure the result before dropping aliases. Run user code before
     * writing the shared return buffer, which a deinitializer can reuse. */
    sw_refs(p, result.type, result.w, SW_RETAIN, line);
    for (SwCleanup *s = p->cleanup; s && s->core == p->core; s = s->outer)
        sw_release_temps(p, s, line);
    sw_release_locals(p, 0, line);
    /* User code in deinit can still read or replace stored properties. */
    if (!sw_is_class(p, p->type_scope)) return;
    SwClass *cd = &p->classes[p->types[p->type_scope].ref];
    uint32_t done = 0;
    if (p->class_init_mask_slot && p->core == p->class_init_core) {
        /* Failed construction runs user deinit only after every field
         * was initialized. Partial objects still own their assigned fields. */
        done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, sw_effect_success(result.w[0]), WIRE_NONE, WIRE_NONE, done);
        uint32_t partial = cf_new_label(line);
        for (int i = 0; i * 64 < cd->nfields; i++) {
            uint16_t full = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    sw_read_slot(p->class_init_mask_slot + i),
                                    sw_const(sw_field_mask(cd, i)), WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, full, WIRE_NONE, WIRE_NONE, partial);
        }
        sw_ref_change(p, cd, sw_read_slot(0), 0, line);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, partial);
    } else if (!cd->deinit.name[0] || p->core != &g_cf.cores[cd->deinit.core]) return;
    for (int i = 0; i < cd->nfields - cd->inherited_fields; i++) {
        if (cd->fields[i].is_weak || cd->fields[i].unsafe_unowned || !sw_managed_type(p, cd->fields[i].type)) continue;
        /* Implicit destruction owns the storage even in nonisolated deinit.
         * User expressions still pass through sw_class_load_field. */
        SwVal field = sw_read_class_storage(p, cd, i, sw_read_slot(0), line);
        sw_refs(p, field.type, field.w, SW_RELEASE, line);
    }
    if (!done && cd->swift_parent) {
        SwClass *base = &p->classes[p->types[cd->swift_parent].ref];
        uint16_t obj = sw_read_slot(0);
        sw_call_raw(p, base->deinit.core, &obj, 1, line);
    }
    if (done && cd->nsobject) sw_objc_reference(p, sw_read_slot(0), 0);
    if (done) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

static void sw_initialized_field(SwiftParser *p, int index) {
    unsigned slot = p->class_init_mask_slot;
    if (!slot || index < 0) return;
    slot += index / 64;
    sw_write_slot(slot, sw_node(OP_OR, FLAG_PURE, 0, sw_read_slot(slot), sw_const(UINT64_C(1) << (index % 64)), WIRE_NONE, 0));
}

/* Struct returns use a transient global return buffer: the callee stores the
 * flattened fields and returns its address; the caller immediately loads them
 * into SSA wires, so a later call can reuse the buffer safely. */
void sw_emit_return(SwiftParser *p, int has_value, SwVal value, int line) {
    /* Evaluate the return expression before running defers. A mutable
     * String or Int array may otherwise alias the local's backing store. */
    if (has_value && value.type >= 0) {
        for (unsigned i = 0; i < p->var_count; i++) {
            if (!p->vars[i].is_defer) continue;
            value = sw_copy_aggregate_field(p, value, value.type, line);
            break;
        }
    }
    if (p->class_init_core && p->core == p->class_init_core && p->cur_ret_type == SW_TYPE_BOOL) {
        if (has_value && value.type != SW_TYPE_NIL)
            sw_die(line, "init? may only return nil or return without a value");
        value = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(!has_value)}};
        has_value = 1;
    }
    if (p->cur_ret_type == SW_TYPE_VOID && has_value) sw_die(line, "deinit cannot return a value");
    /* Effectful calls return a success tag followed by the ordinary payload.
     * A cancellation already carries its own (zero) tag. */
    if (p->cur_ret_type >= 0 && p->types[p->cur_ret_type].kind == SW_T_EFFECT_RESULT &&
        (!has_value || value.type != p->cur_ret_type)) {
        int inner = p->types[p->cur_ret_type].inner;
        int n = sw_type_nvals(p, inner);
        SwVal tagged = {.type = p->cur_ret_type, .n = n + 1};
        tagged.w[0] = sw_const(1);
        if (has_value && value.type != SW_TYPE_VOID) {
            value = sw_convert(p, value, inner, line);
            for (int j = 0; j < n; j++) tagged.w[j+1] = value.w[j];
        } else {
            for (int j = 0; j < n; j++) tagged.w[j+1] = sw_const(0);
        }
        value = tagged;
        has_value = 1;
    }
    if (p->in_mutating_method && p->mut_self_n >= 0) {
        int self_n = p->mut_self_n;
        int ret_n = sw_type_nvals(p, p->cur_ret_type);
        if (self_n + ret_n > SW_RETBUF_WORDS)
            sw_die(line, "mutating method result exceeds the return buffer");
        SwVal v;
        memset(&v, 0, sizeof(v));
        if (has_value) {
            v = sw_convert(p, value, p->cur_ret_type, line);
            if (v.n != ret_n)
                sw_die(line, "mutating method return has the wrong shape");
        } else {
            v.type = p->cur_ret_type;
            v.n = ret_n;
            for (int i = 0; i < ret_n; i++) v.w[i] = sw_const(0);
        }
        sw_ensure_retbuf(p);
        sw_leave_function(p, v, line);
        uint8_t aux = (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_RESULT);
        for (int i = 0; i < self_n; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    sw_read_slot(p->vars[0].slots[i]), i * 8);
        }
        for (int i = 0; i < ret_n; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    v.w[i], (self_n + i) * 8);
        }
        uint16_t base = sw_retbuf_addr(p);
        sw_node(OP_RET, 0, 0, base, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    int nret = sw_type_nvals(p, p->cur_ret_type);
    if (p->in_actor_method) {
        if (has_value && p->types[p->cur_ret_type].kind == SW_T_UNIT)
            sw_die(line, "actor deinit cannot return a value");
        if (has_value) {
            value = sw_convert(p, value, p->cur_ret_type, line);
            if (value.n != nret) sw_die(line, "actor return has the wrong shape");
        }
        sw_leave_function(p, value, line);
        for (int i = 0; i < nret; i++)
            sw_write_slot(p->actor_ret_slots[i], has_value ? value.w[i] : sw_const(0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)p->actor_ret_label);
        return;
    }
    int nwb = p->ninout_count;
    if (nret > 1 || nwb > 0) {
        if (nret + nwb > SW_RETBUF_WORDS)
            sw_die(line, "inout write-back exceeds the return buffer");
        sw_ensure_retbuf(p);
        SwVal v;
        memset(&v, 0, sizeof(v));
        if (has_value) {
            v = sw_convert(p, value, p->cur_ret_type, line);
            if (v.n != nret) sw_die(line, "return value has the wrong shape");
        } else {
            v.type = p->cur_ret_type;
            v.n = nret;
            for (int i = 0; i < nret; i++) v.w[i] = sw_const(0);
        }
        sw_leave_function(p, v, line);
        uint8_t aux = (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_RESULT);
        for (int i = 0; i < nret; i++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, v.w[i], (int32_t)(i * 8));
        }
        /* Return live array counts and flattened struct fields. */
        for (int k = 0; k < nwb; k++) {
            uint16_t base = sw_retbuf_addr(p);
            sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE,
                    sw_read_slot(p->inout_slots[k]),
                    (int32_t)((nret + k) * 8));
        }
        uint16_t base = sw_retbuf_addr(p);
        sw_node(OP_RET, 0, 0, base, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    SwVal v;
    memset(&v, 0, sizeof(v));
    if (has_value) {
        v = sw_convert(p, value, p->cur_ret_type, line);
        /* Empty structs have no payload, but OP_RET takes one wire. */
        if (!nret && !v.n && sw_is_struct(p, v.type))
            v.w[0] = sw_const(0);
        else if (v.n != 1)
            sw_die(line, "scalar return has the wrong shape");
    } else {
        v.type = p->cur_ret_type;
        v.n = 1;
        v.w[0] = sw_const(0);
    }
    sw_leave_function(p, v, line);
    sw_node(OP_RET, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, 0);
}



static void sw_statement(SwiftParser *p, int implicit_return);

void sw_block(SwiftParser *p) {
    sw_function_block(p, 0);
}

int sw_function_block(SwiftParser *p, int has_result) {
    int line = p->lex.t.line;
    sw_expect_sym(p, "{");
    return sw_block_contents(p, has_result, line);
}

static int sw_block_body(SwiftParser *p, int has_result, int line, SwClass *delegating, int subclass) {
    int forwarded = 0;
    int exits = 0;
    sw_nest_enter(p, line);
    unsigned saved = p->var_count;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            sw_die(p->lex.t.line, "unterminated block");
        if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "return") ||
            !strcmp(p->lex.t.text, "throw") || !strcmp(p->lex.t.text, "break") ||
            !strcmp(p->lex.t.text, "continue"))) exits = 1;
        if (subclass && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "super")) {
            if (forwarded) sw_die(line, "duplicate super.init");
            SwCleanup scope;
            sw_cleanup_begin(p, &scope);
            sw_super_init(p, 0, line);
            sw_cleanup_end(p, &scope, line);
            forwarded = 1;
            continue;
        }
        if (delegating && !subclass && p->lex.t.kind == SW_ID) {
            SwLexer look = p->lex;
            if (!strcmp(look.t.text, "try")) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "!")) sw_next(&look);
            }
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "self")) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                    sw_next(&look);
                    if (look.t.kind == SW_ID && !strcmp(look.t.text, "init")) {
                        if (forwarded) sw_die(look.line, "duplicate initializer delegation");
                        sw_delegate_class_init(p, delegating, look.line);
                        forwarded = 1;
                        continue;
                    }
                }
            }
        }
        sw_statement(p, has_result);
        has_result = 0;
    }
    if (delegating && !forwarded) sw_die(line, subclass ? "subclass initializer requires super.init" : "convenience initializer requires self.init");
    sw_expect_sym(p, "}");
    sw_release_locals(p, saved, line);
    p->var_count = saved;
    sw_nest_leave(p);
    return exits;
}

int sw_block_contents(SwiftParser *p, int has_result, int line) {
    return sw_block_body(p, has_result, line, NULL, 0);
}

void sw_convenience_block(SwiftParser *p, SwClass *cd, int line) {
    sw_expect_sym(p, "{");
    (void)sw_block_body(p, 0, line, cd, 0);
}

void sw_subclass_block(SwiftParser *p, SwClass *cd, int line) {
    sw_expect_sym(p, "{");
    (void)sw_block_body(p, 0, line, cd, 1);
}

void sw_array_copy_dynamic(SwiftParser *p, uint16_t dest, uint16_t src,
                                    uint16_t count, int line) {
    uint16_t args[3] = { dest, src, count };
    (void)sw_cap_call(p, CF_RT_CAP_BLOCK_COPY8, args, 3, line);
}



int sw_array_const_count(uint16_t count, long long *out) {
    return sw_const_eval(count, out, 0);
}



void sw_array_copy_count(SwiftParser *p, uint16_t dest, uint16_t src,
                                uint16_t count, int capacity, int line) {
    long long known;
    if (sw_array_const_count(count, &known)) {
        if (known < 0 || known > capacity)
            sw_die(line, "array value exceeds the %d-element capacity",
                   capacity);
        sw_array_copy(p, dest, src, (int)known, line);
    } else {
        sw_array_copy_dynamic(p, dest, src, count, line);
    }
}



void sw_array_store(SwiftParser *p, SwVar *v, SwVal value, int line) {
    uint16_t dest = sw_read_slot(v->slots[0]);
    sw_write_slot(v->slots[1], value.w[1]);
    sw_array_copy_count(p, dest, value.w[0], value.w[1], SW_MAX_ARRAY, line);
}



void sw_add_local(SwiftParser *p, const char *name, int type, SwVal value,
                         int line) {
    if (p->var_count == SW_MAX_VARS) sw_die(line, "too many variables");
    int n = sw_type_nvals(p, type);
    if (n > SW_MAX_WIRES) sw_die(line, "value exceeds the flattened wire limit");
    SwVar *v = &p->vars[p->var_count];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = type;
    v->n = n;
    for (int i = 0; i < n; i++) v->slots[i] = sw_new_slot(p->core);
    p->var_count++;
    if (value.type == -2) return;
    if (sw_is_array(p, type)) {
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array local", line);
        value = sw_convert(p, value, type, line);
        sw_write_slot(v->slots[0], sw_glob_addr(off));
        sw_write_slot(v->slots[1], value.w[1]);
        sw_array_copy_count(p, sw_read_slot(v->slots[0]), value.w[0],
                            value.w[1], SW_MAX_ARRAY, line);
        return;
    }
    if (sw_is_string(p, type) || (type >= 0 && p->types[type].kind == SW_T_NSSTRING)) {
        uint32_t off = sw_string_alloc_site(p, p->string_limit, "string local", line);
        value = sw_convert(p, value, type, line);
        if (value.n != 2) sw_die(line, "malformed String value");
        sw_write_slot(v->slots[0], sw_glob_addr(off));
        sw_string_store(p, v, value, line);
        return;
    }
    int opt_leaf = sw_optional_aggregate_leaf(p, type);
    if (opt_leaf >= 0) {
        int tags = n - 2;
        uint32_t off = sw_is_string(p, opt_leaf)
            ? sw_string_alloc_site(p, p->string_limit, "optional string local", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "optional array local", line);
        value = sw_convert(p, value, type, line);
        if (value.n != n)
            sw_die(line, "malformed optional aggregate value");
        uint16_t count = sw_optional_safe_count_wires(p, type, value, line);
        uint16_t dst = sw_glob_addr(off);
        if (sw_is_string(p, opt_leaf)) dst = sw_string_buffer(p, dst, count, line);
        sw_array_copy_dynamic(p, dst, value.w[n - 2], count, line);
        for (int i = 0; i < tags; i++)
            sw_write_slot(v->slots[i], value.w[i]);
        sw_write_slot(v->slots[tags], dst);
        sw_write_slot(v->slots[tags + 1], count);
        return;
    }
    sw_write_var(p, v, value);
    if (sw_managed_type(p, type)) {
        SwVal bound = sw_read_var(p, v);
        v->owns_refs = sw_refs(p, type, bound.w, SW_RETAIN, line);
    }
}



int sw_parse_pattern(SwiftParser *p, SwPat *pat) {
    int line = p->lex.t.line;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        sw_next(&p->lex);
        if (pat->count >= 32) sw_die(line, "pattern too large");
        int self = pat->count++;
        pat->nodes[self].kind = 1;
        pat->nodes[self].line = line;
        pat->nodes[self].child_count = 0;
        while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            if (pat->nodes[self].child_count == SW_MAX_FIELDS)
                sw_die(line, "tuple pattern has too many elements");
            int ch = sw_parse_pattern(p, pat);
            pat->nodes[self].child[pat->nodes[self].child_count++] = ch;
            if (!sw_accept_sym(p, ",")) break;
        }
        sw_expect_sym(p, ")");
        return self;
    }
    if (p->lex.t.kind != SW_ID)
        sw_die(line, "expected a binding name or tuple pattern");
    if (pat->count >= 32) sw_die(line, "pattern too large");
    int self = pat->count++;
    memset(&pat->nodes[self], 0, sizeof(pat->nodes[self]));
    pat->nodes[self].line = line;
    cf_str_copy(pat->nodes[self].name, sizeof(pat->nodes[self].name), p->lex.t.text);
    pat->nodes[self].kind = !strcmp(p->lex.t.text, "_") ? 2 : 0;
    sw_next(&p->lex);
    return self;
}



void sw_bind_pattern(SwiftParser *p, const SwPat *pat, int node,
                            SwVal value, int type, int line) {
    const SwPatNode *n = &pat->nodes[node];
    if (n->kind == 2) return;
    if (n->kind == 0) {
        sw_add_local(p, n->name, type, value, line);
        return;
    }
    if (!sw_is_struct(p, type))
        sw_die(n->line, "tuple pattern requires a tuple value");
    SwStruct *sd = &p->structs[p->types[type].ref];
    if (!sd->is_tuple || n->child_count != sd->nfields)
        sw_die(n->line, "tuple pattern does not match the value shape");
    for (int i = 0; i < n->child_count; i++) {
        int ft = sd->fields[i].type;
        int fn = sw_type_nvals(p, ft);
        SwVal fv;
        memset(&fv, 0, sizeof(fv));
        fv.type = ft;
        fv.n = fn;
        for (int j = 0; j < fn; j++)
            fv.w[j] = value.w[sd->field_off[i] + j];
        sw_bind_pattern(p, pat, n->child[i], fv, ft, n->line);
    }
}



int sw_pattern_assign_ahead(const SwLexer *lex) {
    SwLexer tmp = *lex;
    if (!(tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "("))) return 0;
    int depth = 0;
    for (;;) {
        if (tmp.t.kind == SW_EOF) return 0;
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "(")) {
            depth++;
        } else if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ")")) {
            depth--;
            if (depth == 0) {
                sw_next(&tmp);
                return tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "=");
            }
            if (depth < 0) return 0;
        } else if (tmp.t.kind != SW_ID &&
                   !(tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ","))) {
            return 0;
        }
        sw_next(&tmp);
    }
}



static void sw_initialize_local(SwiftParser *p, SwVar *receiver, SwVal value, int line) {
    int type = receiver->type;
    int repeated = receiver->is_var && p->break_depth > 0 &&
                   p->repeat_exits[p->break_depth - 1] && receiver->declaration_loop + 1 == p->loop_depth;
    if ((!receiver->is_var && receiver->deferred != SW_LOCAL_EMPTY) ||
        (!repeated && receiver->declaration_loop != p->loop_depth))
        sw_die(line, "constant '%s' may only be initialized once", receiver->name);
    if (receiver->is_var && sw_is_array(p, type)) {
        uint16_t base = sw_glob_addr(sw_array_alloc_site(p, SW_MAX_ARRAY, "array local", line));
        sw_array_copy_count(p, base, value.w[0], value.w[1], SW_MAX_ARRAY, line);
        value.w[0] = base;
        sw_write_var(p, receiver, value);
    } else if (receiver->is_var && sw_is_string(p, type)) {
        uint32_t off = sw_string_alloc_site(p, p->string_limit, "string local", line);
        sw_write_slot(receiver->slots[0], sw_glob_addr(off));
        sw_string_store(p, receiver, value, line);
    } else if (receiver->owns_refs) {
        SwVal target = {.type = type, .n = receiver->n, .lv_var = receiver};
        sw_store_binding(p, target, value, line);
    } else sw_write_var(p, receiver, sw_copy_aggregate_field(p, value, type, line));
    receiver->deferred = SW_LOCAL_SET;
}

void sw_assign_pattern(SwiftParser *p, const SwPat *pat, int node,
                              SwVal value, int type, int line) {
    const SwPatNode *n = &pat->nodes[node];
    if (n->kind == 2) return;
    if (n->kind == 0) {
        SwVar *v = sw_var(p, n->name, n->line);
        if (v->is_pending)
            sw_die(n->line, "cannot assign to async let value '%s'", v->name);
        SwVal cv = sw_convert(p, value, v->type, n->line);
        if (v->deferred != SW_LOCAL_READY && !(v->is_var && v->deferred == SW_LOCAL_SET)) {
            sw_initialize_local(p, v, cv, n->line);
            return;
        }
        if (!v->is_var) sw_die(n->line, "cannot assign to immutable value '%s'", v->name);
        if (sw_is_string(p, v->type)) {
            sw_string_store(p, v, cv, n->line);
            return;
        }
        if (v->owns_refs) {
            sw_store_binding(p, sw_read_var(p, v), cv, n->line);
            return;
        }
        if (sw_is_array(p, v->type)) {
            sw_array_store(p, v, cv, n->line);
            (void)line;
            return;
        }
        if (sw_optional_aggregate_leaf(p, v->type) >= 0) {
            sw_store_optional_aggregate(p, v, cv, n->line);
            (void)line;
            return;
        }
        if (cv.n != v->n)
            sw_die(n->line, "assignment pattern value has the wrong shape");
        for (int i = 0; i < v->n; i++) sw_write_slot(v->slots[i], cv.w[i]);
        (void)line;
        return;
    }
    if (!sw_is_struct(p, type))
        sw_die(n->line, "tuple assignment pattern requires a tuple value");
    SwStruct *sd = &p->structs[p->types[type].ref];
    if (!sd->is_tuple || n->child_count != sd->nfields)
        sw_die(n->line, "tuple pattern does not match the value shape");
    for (int i = 0; i < n->child_count; i++) {
        int ft = sd->fields[i].type;
        int fn = sw_type_nvals(p, ft);
        SwVal fv;
        memset(&fv, 0, sizeof(fv));
        fv.type = ft;
        fv.n = fn;
        for (int j = 0; j < fn; j++)
            fv.w[j] = value.w[sd->field_off[i] + j];
        sw_assign_pattern(p, pat, n->child[i], fv, ft, n->line);
    }
}



/* A later clause may fail after earlier optional bindings acquired owners. */
static void sw_condition_check(SwiftParser *p, uint16_t test, uint32_t fail,
                               unsigned before, int line) {
    for (unsigned i = before; i < p->var_count; i++) {
        if (!p->vars[i].owns_refs) continue;
        uint32_t pass = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, test, WIRE_NONE, WIRE_NONE, pass);
        sw_release_locals(p, before, line);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, pass);
        return;
    }
    sw_node(OP_BRZ, 0, 0, test, WIRE_NONE, WIRE_NONE, fail);
}

void sw_condition_clauses(SwiftParser *p, uint32_t fail_label) {
    p->in_condition++;
    unsigned before = p->var_count;
    for (;;) {
        int line = p->lex.t.line;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")) {
            sw_next(&p->lex);
            SwLexer pattern = p->lex;
            /* The scrutinee supplies the type for a leading-dot pattern. */
            while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="))) {
                if (p->lex.t.kind == SW_EOF || !strcmp(p->lex.t.text, "{"))
                    sw_die(line, "expected '=' in case condition");
                sw_next(&p->lex);
            }
            sw_next(&p->lex);
            SwVal input = sw_expr(p, 1);
            if (input.type < 0) sw_die(line, "case condition requires a typed value");
            SwLexer end = p->lex;
            p->lex = pattern;
            SwSPat pat = {0};
            SwBindings bindings = {0};
            int root = sw_switch_pattern(p, &pat, input.type, 0);
            sw_expect_sym(p, "=");
            p->lex = end;
            uint16_t match = sw_match_pattern(p, &pat, root, input.type, input, &bindings);
            sw_condition_check(p, match, fail_label, before, line);
            for (int i = 0; i < bindings.count; i++) {
                SwBinding *b = &bindings.items[i];
                sw_add_local(p, b->name, b->type, b->val, line);
                p->vars[p->var_count-1].is_var = b->is_var;
            }
        } else if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "var"))) {
            int mutable = !strcmp(p->lex.t.text, "var");
            sw_next(&p->lex);
            SwLexer binding = p->lex;
            SwPat pat;
            memset(&pat, 0, sizeof(pat));
            int root = sw_parse_pattern(p, &pat);
            int annotated = -1;
            if (sw_accept_sym(p, ":")) annotated = sw_parse_type(p);
            SwVal val;
            if (sw_accept_sym(p, "=")) {
                val = sw_expr(p, 1);
            } else {
                if (annotated >= 0 || pat.nodes[root].kind != 0)
                    sw_die(line, "shorthand optional binding requires a single name");
                /* Read the outer binding before introducing its unwrapped shadow. */
                p->lex = binding;
                val = sw_primary(p);
            }
            SwVal optval;
            int inner = -1;
            if (annotated >= 0 && sw_is_optional(p, annotated)) {
                optval = sw_convert(p, val, annotated, line);
                inner = p->types[annotated].inner;
            } else if (val.type >= 0 && sw_is_optional(p, val.type)) {
                optval = val;
                inner = p->types[val.type].inner;
                if (annotated >= 0 && annotated != inner)
                    sw_die(line, "optional binding type annotation does not match the optional payload");
            } else {
                sw_die(line, "optional binding requires an optional value");
            }
            int inner_n = sw_type_nvals(p, inner);
            if (optval.n != 1 + inner_n)
                sw_die(line, "optional value has the wrong shape");
            sw_condition_check(p, optval.w[0], fail_label, before, line);
            SwVal bound;
            memset(&bound, 0, sizeof(bound));
            bound.type = inner;
            bound.n = inner_n;
            for (int i = 0; i < inner_n; i++) bound.w[i] = optval.w[1 + i];
            unsigned first = p->var_count;
            sw_bind_pattern(p, &pat, root, bound, inner, line);
            for (unsigned j = first; j < p->var_count; j++) p->vars[j].is_var = mutable;
        } else {
            SwVal cond = sw_expr(p, 1);
            uint16_t cw = sw_cond(p, cond, line);
            sw_condition_check(p, cw, fail_label, before, line);
        }
        if (!sw_accept_sym(p, ",")) break;
    }
    p->in_condition--;
}



int sw_if(SwiftParser *p) {
    int line = p->lex.t.line;
    uint32_t else_label = cf_new_label(line);
    uint32_t end_label = cf_new_label(line);
    unsigned saved = p->var_count;
    sw_condition_clauses(p, else_label);
    uint64_t before = p->initialized_fields, possible = p->possible_fields;
    unsigned char initial[SW_MAX_VARS], assigned[SW_MAX_VARS];
    for (unsigned i = 0; i < saved; i++) initial[i] = p->vars[i].deferred;
    int then_exits = sw_function_block(p, 0), else_exits = 0;
    for (unsigned i = 0; i < saved; i++) {
        assigned[i] = p->vars[i].deferred;
        p->vars[i].deferred = initial[i];
    }
    uint64_t then_fields = p->initialized_fields, then_possible = p->possible_fields;
    p->possible_fields = possible;
    p->initialized_fields = before;
    sw_release_locals(p, saved, line);
    p->var_count = saved;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "else")) {
        sw_next(&p->lex);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if")) {
            sw_next(&p->lex);
            else_exits = sw_if(p);
        } else {
            else_exits = sw_function_block(p, 0);
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
    } else {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_label);
    }
    /* A returning branch cannot initialize a field on the path that
     * continues after the conditional. */
    if (!then_exits && else_exits) {
        p->initialized_fields = then_fields;
        p->possible_fields = then_possible;
    } else if (!then_exits) {
        p->initialized_fields &= then_fields;
        p->possible_fields |= then_possible;
    }
    for (unsigned i = 0; i < saved; i++) {
        if (initial[i] == SW_LOCAL_READY || then_exits) continue;
        if (else_exits) p->vars[i].deferred = assigned[i];
        else if (p->vars[i].deferred != assigned[i]) p->vars[i].deferred = SW_LOCAL_MAYBE;
    }
    return then_exits && else_exits;
}



int sw_spat_add(SwSPat *sp, SwSKind kind, int line) {
    if (sp->count >= SW_SWPAT_MAX)
        sw_die(line, "switch pattern too large");
    int id = sp->count++;
    memset(&sp->nodes[id], 0, sizeof(sp->nodes[id]));
    sp->nodes[id].kind = kind;
    sp->nodes[id].line = line;
    return id;
}



static long long sw_pattern_integer(SwiftParser *p, int type) {
    int neg = sw_accept_sym(p, "-");
    if (p->lex.t.kind != SW_INT) sw_die(p->lex.t.line, "expected an integer pattern in case");
    long long value = p->lex.t.value;
    if (type != SW_TYPE_INT && (neg || (uint64_t)value >
        (p->types[type].kind == SW_T_UINT8 ? UINT8_MAX : UINT32_MAX)))
        sw_die(p->lex.t.line, "integer pattern out of range");
    sw_next(&p->lex);
    return neg ? (long long)(0ULL - (uint64_t)value) : value;
}

int sw_switch_pattern(SwiftParser *p, SwSPat *sp, int type, int bind_mode) {
    int line = p->lex.t.line;
    if (p->lex.t.kind == SW_ID &&
        (!strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "var"))) {
        bind_mode = !strcmp(p->lex.t.text, "var") ? 2 : 1;
        sw_next(&p->lex);
    }
    int base = sw_is_optional(p, type) ? p->types[type].inner : type;
    if (base >= 0 && p->types[base].kind == SW_T_ANY && p->lex.t.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        int test = !strcmp(p->lex.t.text, "is");
        if (test || ((bind_mode || !strcmp(p->lex.t.text, "_")) &&
                     look.t.kind == SW_ID && !strcmp(look.t.text, "as"))) {
            int id = sw_spat_add(sp, SW_SK_CAST, line);
            SwSPatNode *node = &sp->nodes[id];
            if (!test && strcmp(p->lex.t.text, "_")) {
                cf_str_copy(node->name, sizeof(node->name), p->lex.t.text);
                node->is_var = bind_mode == 2;
            }
            p->lex = look;
            if (!test) sw_next(&p->lex);
            node->value = sw_parse_base_type(p);
            return id;
        }
    }
    if (sw_is_optional(p, type)) {
        int inner = p->types[type].inner;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
            sw_next(&p->lex);
            return sw_spat_add(sp, SW_SK_NIL, line);
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            SwLexer start = p->lex;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(p->lex.t.line, "expected .none or .some in optional pattern");
            char name[48];
            int ln = p->lex.t.line;
            cf_str_copy(name, sizeof(name), p->lex.t.text);
            sw_next(&p->lex);
            if (!strcmp(name, "none"))
                return sw_spat_add(sp, SW_SK_NIL, ln);
            int explicit_some = !strcmp(name, "some");
            if (explicit_some || sw_is_enum(p, inner)) {
                if (explicit_some) sw_expect_sym(p, "(");
                else p->lex = start;
                int child = sw_switch_pattern(p, sp, inner, bind_mode);
                if (explicit_some) sw_expect_sym(p, ")");
                else (void)sw_accept_sym(p, "?");
                int id = sw_spat_add(sp, SW_SK_SOME, ln);
                sp->nodes[id].child[0] = child;
                sp->nodes[id].child_count = 1;
                return id;
            }
            sw_die(ln, "optional switch only supports .none and .some patterns");
        }
        if (p->lex.t.kind == SW_ID) {
            char name[48];
            int ln = p->lex.t.line;
            cf_str_copy(name, sizeof(name), p->lex.t.text);
            sw_next(&p->lex);
            if (!sw_accept_sym(p, "?")) {
                if (!strcmp(name, "_")) return sw_spat_add(sp, SW_SK_WILD, ln);
                if (!bind_mode)
                    sw_die(ln, "optional binding pattern '%s' must be followed by '?'", name);
                int id = sw_spat_add(sp, SW_SK_BIND, ln);
                sp->nodes[id].is_var = bind_mode == 2;
                snprintf(sp->nodes[id].name, sizeof(sp->nodes[id].name), "%s", name);
                return id;
            }
            int child;
            if (!strcmp(name, "_"))
                child = sw_spat_add(sp, SW_SK_WILD, ln);
            else {
                child = sw_spat_add(sp, SW_SK_BIND, ln);
                sp->nodes[child].is_var = bind_mode == 2;
                snprintf(sp->nodes[child].name, sizeof(sp->nodes[child].name), "%s", name);
            }
            int id = sw_spat_add(sp, SW_SK_SOME, ln);
            sp->nodes[id].child[0] = child;
            sp->nodes[id].child_count = 1;
            return id;
        }
        int neg = 0;
        if (sw_accept_sym(p, "-")) neg = 1;
        if (p->lex.t.kind == SW_INT) {
            int ln = p->lex.t.line;
            long long value = p->lex.t.value;
            sw_next(&p->lex);
            if (!sw_accept_sym(p, "?"))
                sw_die(ln, "optional literal pattern must end with '?'");
            int child = sw_spat_add(sp, SW_SK_INT, ln);
            sp->nodes[child].value = neg ? -value : value;
            int id = sw_spat_add(sp, SW_SK_SOME, ln);
            sp->nodes[id].child[0] = child;
            sp->nodes[id].child_count = 1;
            return id;
        }
        sw_die(p->lex.t.line, "expected nil, .none, .some(...), let x? or an integer? pattern");
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        if (!sw_is_enum(p, type))
            sw_die(line, "enum case pattern requires an enum value");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected an enum case after '.'");
        char name[48];
        int ln = p->lex.t.line;
        cf_str_copy(name, sizeof(name), p->lex.t.text);
        sw_next(&p->lex);
        SwEnum *en = &p->enums[p->types[type].ref];
        int ci = sw_enum_case_index(p, en, name, ln);
        SwEnumCase *ec = &en->cases[ci];
        int id = sw_spat_add(sp, SW_SK_ENUM, ln);
        sp->nodes[id].case_idx = ci;
        sp->nodes[id].value = ec->value;
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            if (ec->nfields == 0)
                sw_die(ln, "enum case '%s' has no associated values", ec->name);
            sw_next(&p->lex);
            int fi = 0;
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                for (;;) {
                    if (fi >= ec->nfields)
                        sw_die(p->lex.t.line, "too many associated values for '%s'", ec->name);
                    sp->nodes[id].child[fi] =
                        sw_switch_pattern(p, sp, ec->field_types[fi], bind_mode);
                    fi++;
                    if (!sw_accept_sym(p, ",")) break;
                }
            }
            sw_expect_sym(p, ")");
            if (fi != ec->nfields)
                sw_die(ln, "case '%s' expects %d associated value(s)", ec->name, ec->nfields);
            sp->nodes[id].child_count = fi;
        }
        return id;
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        if (!sw_is_struct(p, type))
            sw_die(line, "tuple pattern requires a tuple value");
        SwStruct *sd = &p->structs[p->types[type].ref];
        if (!sd->is_tuple)
            sw_die(line, "tuple pattern requires a tuple value");
        sw_next(&p->lex);
        int id = sw_spat_add(sp, SW_SK_TUPLE, line);
        int fi = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (fi >= sd->nfields)
                    sw_die(p->lex.t.line, "too many tuple pattern elements");
                sp->nodes[id].child[fi] =
                    sw_switch_pattern(p, sp, sd->fields[fi].type, bind_mode);
                fi++;
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        if (fi != sd->nfields)
            sw_die(line, "tuple pattern does not match the value shape");
        sp->nodes[id].child_count = fi;
        return id;
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "_")) {
        sw_next(&p->lex);
        return sw_spat_add(sp, SW_SK_WILD, line);
    }
    if (p->lex.t.kind == SW_ID && bind_mode) {
        int id = sw_spat_add(sp, SW_SK_BIND, line);
        sp->nodes[id].is_var = bind_mode == 2;
        cf_str_copy(sp->nodes[id].name, sizeof(sp->nodes[id].name), p->lex.t.text);
        sw_next(&p->lex);
        return id;
    }
    if (sw_is_struct(p, type) && p->structs[p->types[type].ref].array_pattern_core &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
        int id = sw_spat_add(sp, SW_SK_ARRAY_EXPR, line);
        int array = sw_array_type(p, SW_TYPE_INT, line);
        SwVal literal = sw_convert(p, sw_primary(p), array, line);
        sp->nodes[id].operand[0] = literal.w[0];
        sp->nodes[id].operand[1] = literal.w[1];
        return id;
    }
    if (sw_is_string(p, type) && p->lex.t.kind == SW_STR) {
        int id = sw_spat_add(sp, SW_SK_STRING, line);
        SwVal literal = sw_primary(p);
        sp->nodes[id].operand[0] = literal.w[0];
        sp->nodes[id].operand[1] = literal.w[1];
        return id;
    }
    if ((type == SW_TYPE_INT || sw_fixed_integer(p, type)) &&
        (p->lex.t.kind == SW_ID || (sw_fixed_integer(p, type) &&
         p->types[type].kind != SW_T_UINT8 && p->types[type].kind != SW_T_UINT32))) {
        int id = sw_spat_add(sp, SW_SK_INTEGER_EXPR, line);
        SwVal operand = sw_convert(p, sw_typed_expr(p, type), type, line);
        sp->nodes[id].operand[0] = operand.w[0];
        return id;
    }
    if (type == SW_TYPE_INT || (type >= 0 && (p->types[type].kind == SW_T_UINT32 ||
                                             p->types[type].kind == SW_T_UINT8))) {
        int id = sw_spat_add(sp, SW_SK_INT, line);
        SwSPatNode *node = &sp->nodes[id];
        node->value = sw_pattern_integer(p, type);
        node->closed = sw_accept_sym(p, "...");
        node->range = node->closed || sw_accept_sym(p, "..<");
        if (node->range) {
            node->upper = sw_pattern_integer(p, type);
            if (node->upper < node->value) sw_die(line, "invalid integer pattern range");
        }
        return id;
    }
    sw_die(p->lex.t.line, "expected a pattern in case");
    return 0;
}



static uint16_t sw_match_active(SwiftParser *p, const SwSPat *sp, int idx,
                                int type, SwVal value, SwBindings *binds, uint16_t active) {
    const SwSPatNode *n = &sp->nodes[idx];
    switch (n->kind) {
    case SW_SK_WILD:
        return sw_const(1);
    case SW_SK_CAST:
    case SW_SK_BIND: {
        uint16_t match = sw_const(1);
        if (n->kind == SW_SK_CAST) {
            type = (int)n->value;
            if (!n->name[0]) return sw_any_project(p, value, type, 1, 0, n->line).w[0];
            SwVal cast = sw_any_project(p, value, type, 0, 0, n->line);
            match = cast.w[0];
            value = (SwVal){.type = type, .n = cast.n - 1};
            for (int j = 0; j < value.n; j++) value.w[j] = cast.w[j + 1];
        }
        if (binds->count >= SW_MAX_BINDS)
            sw_die(n->line, "too many bindings in a switch case");
        SwBinding *b = &binds->items[binds->count++];
        snprintf(b->name, sizeof(b->name), "%s", n->name);
        b->type = type;
        b->val = value;
        b->is_var = n->is_var;
        return match;
    }
    case SW_SK_ARRAY_EXPR: {
        SwVal pattern = {.type = sw_array_type(p, SW_TYPE_INT, n->line), .n = 2,
                         .w = {n->operand[0], n->operand[1]}};
        if (active == WIRE_NONE) return sw_binary(p, pattern, "~=", value, n->line).w[0];
        unsigned slot = sw_new_slot(p->core);
        uint32_t done = cf_new_label(n->line);
        sw_write_slot(slot, sw_const(0));
        sw_node(OP_BRZ, 0, 0, active, WIRE_NONE, WIRE_NONE, done);
        sw_write_slot(slot, sw_binary(p, pattern, "~=", value, n->line).w[0]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return sw_read_slot(slot);
    }
    case SW_SK_INTEGER_EXPR:
        return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                       n->operand[0], WIRE_NONE, 0);
    case SW_SK_STRING: {
        /* Inactive enum payloads may contain unrelated pointer bits. */
        if (active != WIRE_NONE)
            value.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, value.w[1], sw_const(0), active, 0);
        SwVal literal = {.type = SW_TYPE_STRING, .n = 2, .w = {n->operand[0], n->operand[1]}};
        return sw_string_compare(p, value, literal, "==", n->line).w[0];
    }
    case SW_SK_INT:
        if (type != SW_TYPE_INT && p->types[type].kind != SW_T_UINT32 && p->types[type].kind != SW_T_UINT8)
            sw_die(n->line, "integer pattern requires an Int value");
        if (value.n != 1)
            sw_die(n->line, "malformed integer pattern value");
        if (n->range) {
            uint16_t lo = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, value.w[0], sw_const(n->value), WIRE_NONE, 0);
            uint16_t hi = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, n->closed ? CC_LE : CC_LT,
                                  value.w[0], sw_const(n->upper), WIRE_NONE, 0);
            return sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, lo, hi, WIRE_NONE, 0);
        }
        return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                       sw_const(n->value), WIRE_NONE, 0);
    case SW_SK_NIL:
    case SW_SK_SOME: {
        if (!sw_is_optional(p, type))
            sw_die(n->line, "optional pattern requires an optional value");
        int inner = p->types[type].inner;
        int inner_n = sw_type_nvals(p, inner);
        if (value.n != 1 + inner_n)
            sw_die(n->line, "malformed optional value in switch");
        if (n->kind == SW_SK_NIL)
            return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                           sw_const(0), WIRE_NONE, 0);
        uint16_t tag = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                               sw_const(1), WIRE_NONE, 0);
        SwVal iv;
        memset(&iv, 0, sizeof(iv));
        iv.type = inner;
        iv.n = inner_n;
        for (int i = 0; i < inner_n; i++) iv.w[i] = value.w[1 + i];
        if (active != WIRE_NONE) tag = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active, tag, WIRE_NONE, 0);
        uint16_t sub = sw_match_active(p, sp, n->child[0], inner, iv, binds, tag);
        return sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, tag, sub, WIRE_NONE, 0);
    }
    case SW_SK_TUPLE: {
        if (!sw_is_struct(p, type))
            sw_die(n->line, "tuple pattern requires a tuple value");
        SwStruct *sd = &p->structs[p->types[type].ref];
        if (!sd->is_tuple || n->child_count != sd->nfields)
            sw_die(n->line, "tuple pattern does not match the value shape");
        uint16_t cond = sw_const(1);
        for (int i = 0; i < sd->nfields; i++) {
            int ft = sd->fields[i].type;
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[sd->field_off[i] + j];
            uint16_t sub = sw_match_active(p, sp, n->child[i], ft, fv, binds, active);
            cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cond, sub, WIRE_NONE, 0);
        }
        return cond;
    }
    case SW_SK_ENUM: {
        if (!sw_is_enum(p, type))
            sw_die(n->line, "enum case pattern requires an enum value");
        SwEnum *en = &p->enums[p->types[type].ref];
        if (n->case_idx < 0 || n->case_idx >= en->ncases)
            sw_die(n->line, "bad enum case in switch");
        SwEnumCase *ec = &en->cases[n->case_idx];
        if (value.n != 1 + en->payload_nvals)
            sw_die(n->line, "malformed payload enum value in switch");
        if (n->child_count && n->child_count != ec->nfields)
            sw_die(n->line, "enum payload pattern arity mismatch");
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                                sw_const(ec->value), WIRE_NONE, 0);
        if (active != WIRE_NONE) cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active, cond, WIRE_NONE, 0);
        /* A bare case pattern tests only the tag. */
        for (int fi = 0; fi < n->child_count; fi++) {
            int ft = ec->field_types[fi];
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[1 + ec->field_off[fi] + j];
            uint16_t sub = sw_match_active(p, sp, n->child[fi], ft, fv, binds, cond);
            cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cond, sub, WIRE_NONE, 0);
        }
        return cond;
    }
    }
    sw_die(n->line, "invalid switch pattern node");
    return sw_const(0);
}

uint16_t sw_match_pattern(SwiftParser *p, const SwSPat *sp, int idx,
                          int type, SwVal value, SwBindings *binds) {
    return sw_match_active(p, sp, idx, type, value, binds, WIRE_NONE);
}



typedef struct {
    unsigned count;
    int reachable;
    unsigned char initial[SW_MAX_VARS], merged[SW_MAX_VARS];
} SwSwitchLocals;

static void sw_merge_switch_locals(SwiftParser *p, SwSwitchLocals *locals, int exits) {
    for (unsigned i = 0; i < locals->count; i++) {
        int state = p->vars[i].deferred;
        if (!exits) {
            if (!locals->reachable) locals->merged[i] = state;
            else if (locals->merged[i] != state) locals->merged[i] = SW_LOCAL_MAYBE;
        }
        p->vars[i].deferred = locals->initial[i];
    }
    if (!exits) locals->reachable = 1;
}

static void sw_switch_arm(SwiftParser *p, int expression, int expected, SwVal *result,
                          unsigned *slots, SwSwitchLocals *locals, int line) {
    if (!expression && expected >= 0) {
        sw_enum_init_path(p, expected, 0);
        return;
    }
    if (expression) {
        int type = result->type >= 0 ? result->type : expected;
        SwVal value = sw_typed_expr(p, type);
        if (type < 0) type = value.type;
        if (type < 0) sw_die(line, "cannot infer switch expression type");
        value = sw_convert(p, value, type, line);
        if (result->type < 0) {
            result->type = type;
            result->n = value.n;
            for (int i = 0; i < value.n; i++) slots[i] = sw_new_slot(p->core);
        }
        if (sw_managed_type(p, type)) sw_retain_value(p, value, line);
        for (int i = 0; i < value.n; i++) sw_write_slot(slots[i], value.w[i]);
        (void)sw_accept_sym(p, ";");
        return;
    }
    int exits = 0;
    while (!(p->lex.t.kind == SW_ID &&
             (!strcmp(p->lex.t.text, "case") || !strcmp(p->lex.t.text, "default"))) &&
           !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated switch arm");
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) break;
        if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "throw") ||
            !strcmp(p->lex.t.text, "return") || !strcmp(p->lex.t.text, "continue"))) exits = 1;
        sw_stmt(p);
    }
    sw_merge_switch_locals(p, locals, exits);
}

static int sw_pattern_covers_all(const SwSPat *sp, int idx) {
    const SwSPatNode *node = &sp->nodes[idx];
    if (node->kind == SW_SK_WILD || node->kind == SW_SK_BIND) return 1;
    if (node->kind != SW_SK_TUPLE) return 0;
    for (int i = 0; i < node->child_count; i++)
        if (!sw_pattern_covers_all(sp, node->child[i])) return 0;
    return 1;
}

static SwVal sw_lower_switch(SwiftParser *p, int expression, int expected) {
    unsigned slots[SW_MAX_WIRES];
    SwVal result = {.type = SW_TYPE_INVALID};
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* switch */
    SwVal scrut = sw_expr(p, 1);
    if (scrut.type >= 0 && (p->types[scrut.type].kind == SW_T_CHARACTER || p->types[scrut.type].kind == SW_T_SCALAR ||
        p->types[scrut.type].kind == SW_T_SUBSTRING)) scrut.type = SW_TYPE_STRING;
    if (scrut.type < 0)
        sw_die(line, "switch value has no type");
    if (scrut.n < 1 || (sw_is_struct(p, scrut.type) && !p->structs[p->types[scrut.type].ref].is_tuple &&
        !p->structs[p->types[scrut.type].ref].array_pattern_core))
        sw_die(line, "switch requires a scalar, enum, tuple or optional value");
    if (sw_is_array(p, scrut.type))
        sw_die(line, "switch on an array is not in the S6a subset");
    if (sw_is_range(p, scrut.type))
        sw_die(line, "switch on a range is not in the S6c subset");
    if (sw_is_bool(p, scrut.type))
        sw_die(line, "switch on Bool is not in the subset");
    uint32_t end_label = cf_new_label(line);
    if (p->break_depth == SW_MAX_BREAK)
        sw_die(line, "nested switch/while too deep");
    p->break_vars[p->break_depth] = p->var_count;
    p->break_cleanup[p->break_depth] = p->cleanup;
    p->continue_labels[p->break_depth] = 0;
    p->break_labels[p->break_depth++] = end_label;
    sw_expect_sym(p, "{");
    SwEnum *en = sw_is_enum(p, scrut.type) ? &p->enums[p->types[scrut.type].ref] : NULL;
    unsigned char seen[SW_MAX_ENUM_CASES] = {0};
    int catch_all = 0;
    int saw_default = 0;
    SwSwitchLocals locals = {.count = p->var_count};
    for (unsigned i = 0; i < locals.count; i++) locals.initial[i] = p->vars[i].deferred;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated switch");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")) {
            if (saw_default) sw_die(p->lex.t.line, "'default' must be last in switch");
            int cline = p->lex.t.line;
            sw_next(&p->lex);
            uint16_t matched = WIRE_NONE;
            uint32_t next = cf_new_label(cline);
            SwSPat spat;
            memset(&spat, 0, sizeof(spat));
            int npats = 0;
            SwBindings binds;
            memset(&binds, 0, sizeof(binds));
            for (;;) {
                if (npats == SW_MAX_FIELDS)
                    sw_die(cline, "too many patterns in one case");
                int optional_string = p->lex.t.kind == SW_STR && sw_is_optional(p, scrut.type) &&
                                      sw_is_string(p, p->types[scrut.type].inner);
                if ((optional_string || sw_is_string(p, scrut.type)) &&
                    !(p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "_") ||
                      !strcmp(p->lex.t.text, "let") || !strcmp(p->lex.t.text, "var")))) {
                    if (binds.count) sw_die(cline, "inconsistent case bindings");
                    SwVal subject = scrut;
                    if (optional_string) {
                        subject.type = p->types[scrut.type].inner;
                        subject.n = 2;
                        subject.w[0] = scrut.w[1];
                        subject.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, scrut.w[2], sw_const(0), scrut.w[0], 0);
                    }
                    SwVal pattern = sw_convert(p, sw_typed_expr(p, subject.type), subject.type, cline);
                    uint16_t cond = sw_string_compare(p, subject, pattern, "==", cline).w[0];
                    if (optional_string)
                        cond = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, scrut.w[0], cond, WIRE_NONE, 0);
                    matched = npats ? sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, matched, cond, WIRE_NONE, 0) : cond;
                    npats++;
                    if (!sw_accept_sym(p, ",")) break;
                    continue;
                }
                int root = sw_switch_pattern(p, &spat, scrut.type, 0);
                SwSPatNode *pattern = &spat.nodes[root];
                int guarded = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where");
                /* AUDIT[BLACK] SWIFT-08 (verified): marks payload enum case seen on literal sub-pattern */
                if (!guarded && pattern->kind == SW_SK_ENUM) seen[pattern->case_idx] = 1;
                if (!guarded && sw_pattern_covers_all(&spat, root)) catch_all = 1;
                SwBindings pb;
                memset(&pb, 0, sizeof(pb));
                uint16_t cond = sw_match_pattern(p, &spat, root, scrut.type,
                                                 scrut, &pb);
                if (!npats) {
                    binds = pb;
                    matched = cond;
                } else {
                    if (pb.count != binds.count) sw_die(cline, "inconsistent case bindings");
                    for (int j = 0; j < binds.count; j++) {
                        SwBinding *b = &binds.items[j];
                        int k = 0;
                        while (k < pb.count && strcmp(b->name, pb.items[k].name)) k++;
                        if (k == pb.count || b->type != pb.items[k].type || b->is_var != pb.items[k].is_var)
                            sw_die(cline, "inconsistent case binding '%s'", b->name);
                        for (int w = 0; w < b->val.n; w++) {
                            uint16_t other = pb.items[k].val.w[w];
                            if (b->val.w[w] != other)
                                b->val.w[w] = sw_node(OP_MUX, FLAG_PURE, 0, b->val.w[w], other, matched, 0);
                        }
                    }
                    matched = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, matched, cond, WIRE_NONE, 0);
                }
                npats++;
                if (!sw_accept_sym(p, ",")) break;
            }
            sw_node(OP_BRZ, 0, 0, matched, WIRE_NONE, WIRE_NONE, next);
            unsigned saved_vars = p->var_count;
            if (binds.count) {
                for (int bi = 0; bi < binds.count; bi++) {
                    SwBinding *b = &binds.items[bi];
                    sw_add_local(p, b->name, b->type, b->val, cline);
                    p->vars[p->var_count-1].is_var = b->is_var;
                }
            }
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
                if (npats != 1) sw_die(cline, "where requires a single case pattern");
                sw_next(&p->lex);
                SwCleanup scope;
                sw_cleanup_begin(p, &scope);
                uint16_t test = sw_bool_wire(p, sw_expr(p, 1), "case where", cline);
                sw_cleanup_end(p, &scope, cline);
                sw_condition_check(p, test, next, saved_vars, cline);
            }
            sw_expect_sym(p, ":");
            sw_switch_arm(p, expression, expected, &result, slots, &locals, cline);
            sw_release_locals(p, saved_vars, cline);
            p->var_count = saved_vars;
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            continue;
        }
        if (sw_accept_sym(p, "@")) {
            sw_expect_word(p, "unknown");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "default"))
                sw_die(line, "expected default after @unknown");
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "default")) {
            if (saw_default) sw_die(p->lex.t.line, "duplicate default");
            saw_default = 1;
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            unsigned before_default = p->var_count;
            sw_switch_arm(p, expression, expected, &result, slots, &locals, line);
            sw_release_locals(p, before_default, line);
            p->var_count = before_default;
            continue;
        }
        sw_die(p->lex.t.line, "expected 'case' or 'default' in switch");
    }
    if (!expression && expected >= 0 && !en && !saw_default && !catch_all)
        sw_die(line, "enum initializer switch requires exhaustive cases");
    if (sw_is_string(p, scrut.type) && !saw_default && !catch_all)
        sw_die(line, "non-exhaustive String switch requires a default case");
    if (!expression && expected < 0) {
        if (!en && !saw_default && !catch_all) sw_merge_switch_locals(p, &locals, 0);
        if (locals.reachable)
            for (unsigned i = 0; i < locals.count; i++) p->vars[i].deferred = locals.merged[i];
    }
    /* Check outer case coverage even when payload patterns are nested. */
    if (en && !saw_default && !catch_all)
        for (int i = 0; i < en->ncases; i++)
            if (!seen[i]) sw_die(line, "non-exhaustive switch: missing case '.%s'", en->cases[i].name);
    sw_expect_sym(p, "}");
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_label);
    p->break_depth--;
    if (expression) {
        if (result.type < 0 || (!en && !saw_default && !catch_all))
            sw_die(line, "switch expression requires exhaustive cases");
        for (int i = 0; i < result.n; i++) result.w[i] = sw_read_slot(slots[i]);
        if (sw_managed_type(p, result.type)) sw_owned_result(p, result, line);
    }
    return result;
}

void sw_enum_init_switch(SwiftParser *p, int owner) {
    (void)sw_lower_switch(p, 0, owner);
}

void sw_switch(SwiftParser *p) {
    (void)sw_lower_switch(p, 0, SW_TYPE_INVALID);
}

SwVal sw_switch_expression(SwiftParser *p, int expected) {
    return sw_lower_switch(p, 1, expected);
}



void sw_async_let_stmt(SwiftParser *p, int line) {
    if (!p->in_top_level) {
        int ret = p->cur_ret_type;
        if (ret < 0 || p->types[ret].kind != SW_T_EFFECT_RESULT ||
            !(p->types[ret].ref & SW_ASYNC))
            sw_die(line, "async let requires an async function");
        /* Ordinary async calls currently complete inline. Keep the await
           requirement on each binding even when its result is ready. */
        unsigned first = p->var_count;
        p->awaiting++;
        sw_stmt(p);
        p->awaiting--;
        for (unsigned i = first; i < p->var_count; i++)
            p->vars[i].is_pending = -1;
        return;
    }
    sw_next(&p->lex);                       /* let */
    if (p->lex.t.kind != SW_ID)
        sw_die(p->lex.t.line, "expected a name after 'async let'");
    char name[48];
    int nline = p->lex.t.line;
    cf_str_copy(name, sizeof(name), p->lex.t.text);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        int declared = sw_parse_type(p);
        if (declared != SW_TYPE_INT)
            sw_die(nline, "async let value must be Int in the S5d subset");
    }
    sw_expect_sym(p, "=");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "await"))
        sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID)
        sw_die(nline, "async let initializer must be an actor method call");
    SwToken recv = p->lex.t;
    SwVar *rv = sw_find_var(p, recv.text);
    if (!rv || !sw_is_actor(p, rv->type))
        sw_die(recv.line, "async let initializer must be an actor method call");
    if (rv->is_pending)
        sw_die(recv.line, "async let value '%s' must be awaited with 'await'",
               rv->name);
    sw_next(&p->lex);
    if (!sw_accept_sym(p, "."))
        sw_die(recv.line, "async let initializer must be an actor method call");
    if (p->lex.t.kind != SW_ID)
        sw_die(recv.line, "expected an actor method name");
    char mname[48];
    int mline = p->lex.t.line;
    cf_str_copy(mname, sizeof(mname), p->lex.t.text);
    sw_next(&p->lex);
    SwActor *ac = &p->actors[p->types[rv->type].ref];
    int mi = sw_actor_method_index(ac, mname);
    if (mi < 0)
        sw_die(mline, "actor '%s' has no method '%s'", ac->name, mname);
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))
        sw_die(mline, "async let initializer must be an actor method call");
    if (ac->scalar_storage) {
        SwVal value = sw_actor_call_method(p, ac, mi, sw_read_var(p, rv), mline);
        if (value.type != SW_TYPE_INT) sw_die(mline, "async let requires a nonthrowing Int actor result");
        sw_add_local(p, name, value.type, value, nline);
        p->vars[p->var_count - 1].is_pending = -1;
        (void)sw_accept_sym(p, ";");
        return;
    }
    SwVal args[64];
    unsigned nargs = 0;
    mi = sw_actor_method_args(p, ac, mi, args, &nargs, mline);
    SwFunc *m = &ac->methods[mi];
    if (m->inout_mask) sw_die(mline, "async let cannot borrow inout arguments");
    for (int i = 0; i < m->nparams; i++)
        if (sw_managed_type(p, m->ptypes[i]))
            sw_die(mline, "async let cannot borrow a managed actor argument");
    if (m->ret_type != SW_TYPE_INT)
        sw_die(mline, "async let requires a nonthrowing Int actor result");
    uint16_t flat[SW_MAX_WIRES];
    unsigned words = sw_actor_prepare_args(p, ac, m, args, nargs, mline, flat);
    if (p->lex.t.kind == SW_SYM) {
        const char *tail = p->lex.t.text;
        if (!strcmp(tail, ".") || !strcmp(tail, "+") || !strcmp(tail, "-") ||
            !strcmp(tail, "*") || !strcmp(tail, "/") || !strcmp(tail, "%") ||
            !strcmp(tail, "==") || !strcmp(tail, "!=") || !strcmp(tail, "<") ||
            !strcmp(tail, "<=") || !strcmp(tail, ">") || !strcmp(tail, ">=") ||
            !strcmp(tail, "&&") || !strcmp(tail, "||") || !strcmp(tail, "??"))
            sw_die(mline, "async let initializer must be a single actor method call");
    }
    if (p->pending_count >= SW_MAX_PENDING)
        sw_die(line, "at most %d async let calls are supported in the S5d subset",
               SW_MAX_PENDING);
    if (p->var_count == SW_MAX_VARS)
        sw_die(nline, "too many variables");
    int sid = p->pending_count++;
    if (p->loop_depth > 0)
        sw_actor_wait_slot_if_pending(p, sid, line);
    sw_write_slot(p->pending_token_slot[sid], sw_const(0));
    sw_write_slot(p->pending_ready_slot[sid], sw_const(0));
    sw_write_slot(p->pending_result_slot[sid], sw_const(0));
    uint16_t token = sw_const(sid + 1);
    sw_write_slot(p->pending_token_slot[sid], token);
    uint16_t handle = sw_actor_norm(sw_read_slot(rv->slots[0]), 64, false);
    sw_actor_send_method(p, ac, mi + 1, handle, flat, words, token, mline);
    (void)sw_accept_sym(p, ";");
    SwVar *v = &p->vars[p->var_count++];
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    v->type = SW_TYPE_INT;
    v->n = 1;
    v->slots[0] = p->pending_result_slot[sid];
    v->is_pending = 1;
    v->pending_id = sid;
}



static void sw_loop_body(SwiftParser *p, int line) {
    int filtered = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where");
    uint32_t skip = 0;
    if (filtered) {
        sw_next(&p->lex);
        SwCleanup scope;
        sw_cleanup_begin(p, &scope);
        uint16_t test = sw_bool_wire(p, sw_expr(p, 1), "where", line);
        sw_cleanup_end(p, &scope, line);
        skip = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, test, WIRE_NONE, WIRE_NONE, skip);
    }
    p->loop_depth++;
    sw_block(p);
    p->loop_depth--;
    if (filtered) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
}

void sw_for(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    int throwing = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "try");
    if (throwing) sw_next(&p->lex);
    int async = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "await");
    if (async) sw_next(&p->lex);
    else if (throwing) sw_die(line, "expected await after for try");
    int case_url = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case");
    if (case_url) sw_next(&p->lex);
    int mutable = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var");
    if (mutable || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "let"))) sw_next(&p->lex);
    SwPat pat = {0};
    int root = sw_parse_pattern(p, &pat);
    if (case_url) {
        sw_expect_word(p, "as");
        sw_expect_word(p, "URL");
    }
    if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "in")))
        sw_die(line, "expected 'in' in for loop");
    sw_next(&p->lex);
    SwVal iter = sw_expr(p, 1);
    unsigned saved_vars = p->var_count;
    if (case_url || async) {
        unsigned cursor = 0;
        int bytes = async && iter.type >= 0 && p->types[iter.type].kind == SW_T_SESSION_BYTES;
        if (bytes) {
            if (case_url || !throwing) sw_die(line, "session bytes require for try await");
            iter = sw_session_byte_buffer(p, iter);
            cursor = sw_new_slot(p->core);
            sw_write_slot(cursor, sw_const(0));
        } else if (async) {
            if (case_url || iter.type < 0 || p->types[iter.type].kind != SW_T_STREAM)
                sw_die(line, "for await requires an async stream");
        } else if (iter.type < 0 || p->types[iter.type].kind != SW_T_DIRECTORY_ENUMERATOR)
            sw_die(line, "expected a URL directory enumerator");
        if (p->break_depth == SW_MAX_BREAK) sw_die(line, "nested loop/switch too deep");
        uint32_t next = cf_new_label(line), done = cf_new_label(line);
        p->break_vars[p->break_depth] = saved_vars;
        p->break_cleanup[p->break_depth] = p->cleanup;
        p->continue_labels[p->break_depth] = next;
        p->break_labels[p->break_depth++] = done;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        SwVal entry;
        if (bytes) {
            uint16_t index = sw_read_slot(cursor);
            uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, index, iter.w[1], WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
            uint16_t addr = sw_node(OP_ADD, FLAG_PURE, 0, iter.w[0], index, WIRE_NONE, 0);
            uint16_t byte = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), addr, WIRE_NONE, WIRE_NONE, 0);
            sw_write_slot(cursor, sw_node(OP_ADD, FLAG_PURE, 0, index, sw_const(1), WIRE_NONE, 0));
            int type = sw_type_intern(p, SW_T_UINT8, 0, 0);
            entry = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {more, byte}};
        } else if (async) {
            int mode = p->try_mode;
            p->try_mode = throwing ? 3 : 0;
            p->awaiting++;
            entry = sw_stream_next(p, iter, line);
            p->awaiting--;
            p->try_mode = mode;
        } else entry = sw_directory_next(p, iter, line);
        sw_node(OP_BRZ, 0, 0, entry.w[0], WIRE_NONE, WIRE_NONE, done);
        SwVal item = sw_optional_payload(p, entry, line);
        sw_bind_pattern(p, &pat, root, item, item.type, line);
        for (unsigned j = saved_vars; j < p->var_count; j++) p->vars[j].is_var = mutable;
        sw_loop_body(p, line);
        p->break_depth--;
        sw_release_locals(p, saved_vars, line);
        p->var_count = saved_vars;
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return;
    }
    int reverse = iter.type >= 0 && p->types[iter.type].kind == SW_T_REVERSED_RANGE;
    int stride = iter.type >= 0 && p->types[iter.type].kind == SW_T_STRIDE;
    if (stride || reverse || sw_is_range(p, iter.type)) {
        int bound = p->types[iter.type].ref;
        if (bound != SW_TYPE_INT && p->types[bound].kind != SW_T_UINT32)
            sw_die(line, "integer range required for range start");
        uint16_t lo = iter.w[0], hi = iter.w[1];
        int inclusive = p->types[iter.type].inner != 0;
        SwVal init;
        memset(&init, 0, sizeof(init));
        init.type = bound;
        init.n = 1;
        init.w[0] = lo;
        unsigned cursor = sw_new_slot(p->core);
        uint16_t step = stride ? iter.w[2] : sw_const(1);
        uint16_t descending = stride ? sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                               step, sw_const(0), WIRE_NONE, 0) : WIRE_NONE;
        sw_write_slot(cursor, reverse ? hi : lo);
        uint32_t start_label = cf_new_label(line);
        uint32_t end_label = cf_new_label(line);
        if (p->break_depth == SW_MAX_BREAK)
            sw_die(line, "nested loop/switch too deep");
        p->break_vars[p->break_depth] = p->var_count;
        p->break_cleanup[p->break_depth] = p->cleanup;
        p->continue_labels[p->break_depth] = cf_new_label(line);
        p->break_labels[p->break_depth++] = end_label;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        uint16_t cur = sw_read_slot(cursor);
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                inclusive ? CC_LE : CC_LT,
                                reverse ? lo : cur, reverse ? cur : hi, WIRE_NONE, 0);
        if (stride) {
            uint16_t down = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, inclusive ? CC_GE : CC_GT,
                                    cur, hi, WIRE_NONE, 0);
            cond = sw_node(OP_MUX, FLAG_PURE, 0, down, cond, descending, 0);
        }
        sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        init.w[0] = reverse && !inclusive ?
            sw_node(OP_SUB, FLAG_PURE, 0, cur, sw_const(1), WIRE_NONE, 0) : cur;
        sw_bind_pattern(p, &pat, root, init, bound, line);
        for (unsigned j = saved_vars; j < p->var_count; j++) p->vars[j].is_var = mutable;
        sw_loop_body(p, line);
        p->break_depth--;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->continue_labels[p->break_depth]);
        uint16_t cur2 = sw_read_slot(cursor);
        if (inclusive) {
            uint16_t last = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cur2, reverse ? lo : hi, WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, last, WIRE_NONE, WIRE_NONE, end_label);
        }
        uint16_t next = sw_node(reverse ? OP_SUB : OP_ADD, FLAG_PURE, 0, cur2, step, WIRE_NONE, 0);
        if (stride) {
            /* Stop on signed wraparound before the cursor can reenter the range. */
            uint16_t decreased = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, next, cur2, WIRE_NONE, 0);
            uint16_t wrapped = sw_node(OP_XOR, FLAG_PURE, 0, decreased, descending, WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, wrapped, WIRE_NONE, WIRE_NONE, end_label);
        }
        sw_write_slot(cursor, next);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        p->var_count = saved_vars;
        return;
    }
    int dict = iter.type >= 0 && p->types[iter.type].kind == SW_T_DICT;
    int keys = iter.type >= 0 && p->types[iter.type].kind == SW_T_KEYS;
    int values = iter.type >= 0 && p->types[iter.type].kind == SW_T_VALUES;
    int utf8 = iter.type >= 0 && p->types[iter.type].kind == SW_T_UTF8;
    int data = utf8 || (iter.type >= 0 && p->types[iter.type].kind == SW_T_DATA);
    int indices = iter.type >= 0 && p->types[iter.type].kind == SW_T_STRING_INDICES;
    int slice = indices || (iter.type >= 0 && p->types[iter.type].kind == SW_T_VALUE_SLICE);
    int enumerated = iter.type >= 0 && p->types[iter.type].kind == SW_T_ENUMERATED;
    int backwards = iter.type >= 0 && p->types[iter.type].kind == SW_T_REVERSED_ARRAY;
    if (backwards && p->types[p->types[iter.type].ref].kind == SW_T_ENUMERATED) enumerated = 1;
    int typed = backwards || enumerated || dict || slice || (iter.type >= 0 && (p->types[iter.type].kind == SW_T_VALUE_ARRAY ||
                                   p->types[iter.type].kind == SW_T_SET));
    int scalars = iter.type >= 0 && (p->types[iter.type].kind == SW_T_SCALAR_VIEW ||
        p->types[iter.type].kind == SW_T_SCALAR_ARRAY || p->types[iter.type].kind == SW_T_SCALAR_SLICE);
    int text = scalars || indices || sw_is_string(p, iter.type) || (iter.type >= 0 && p->types[iter.type].kind == SW_T_SUBSTRING);
    if (sw_is_array(p, iter.type) || keys || values || data || typed || text) {
        if (iter.n != (slice ? 3 : 2)) sw_die(line, "malformed array in for loop");
        unsigned idx_slot = sw_new_slot(p->core);
        sw_write_slot(idx_slot, slice ? iter.w[2] : sw_const(0));
        uint32_t start_label = cf_new_label(line);
        uint32_t end_label = cf_new_label(line);
        if (p->break_depth == SW_MAX_BREAK)
            sw_die(line, "nested loop/switch too deep");
        p->break_vars[p->break_depth] = p->var_count;
        p->break_cleanup[p->break_depth] = p->cleanup;
        p->continue_labels[p->break_depth] = cf_new_label(line);
        p->break_labels[p->break_depth++] = end_label;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        uint16_t idx = sw_read_slot(idx_slot);
        uint16_t cond = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                idx, iter.w[1], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        unsigned before_bind = p->var_count;
        uint16_t after = WIRE_NONE;
        if (text) {
            uint16_t addr = sw_array_elem_addr(p, iter.w[0], idx, line);
            uint16_t lead = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
            after = sw_utf8_next(idx, lead);
            if (pat.nodes[root].kind != 2) {
                int type = sw_type_intern(p, scalars ? SW_T_SCALAR : SW_T_CHARACTER, 0, 0);
                uint16_t count = sw_node(OP_SUB, FLAG_PURE, 0, after, idx, WIRE_NONE, 0);
                SwVal item = {.type = type, .n = 2, .w = {addr, count}};
                if (indices) item = (SwVal){.type = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0),
                                            .n = 1, .w = {idx}};
                sw_bind_pattern(p, &pat, root, item, item.type, line);
                for (unsigned j = before_bind; j < p->var_count; j++) p->vars[j].is_var = mutable;
            }
        } else if (pat.nodes[root].kind != 2) {
            int type = data ? sw_type_intern(p, SW_T_UINT8, 0, 0) :
                       keys ? p->types[iter.type].ref :
                       (values || typed) ? p->types[iter.type].inner : SW_TYPE_INT;
            if (dict) {
                int types[] = {p->types[iter.type].ref, type};
                char labels[][48] = {"key", "value"};
                type = sw_tuple_type(p, types, labels, 2, line);
            }
            int offset = values ? sw_type_nvals(p, p->types[iter.type].ref) : 0;
            SwVal item = {.type = type, .n = sw_type_nvals(p, type)};
            uint16_t source = idx;
            if (backwards) {
                uint16_t last = sw_node(OP_SUB, FLAG_PURE, 0, iter.w[1], sw_const(1), WIRE_NONE, 0);
                source = sw_node(OP_SUB, FLAG_PURE, 0, last, idx, WIRE_NONE, 0);
            }
            int stride = offset + item.n;
            if (keys) stride += sw_type_nvals(p, p->types[iter.type].inner);
            uint16_t position = stride == 1 ? source :
                sw_node(OP_MUL, FLAG_PURE, 0, source, sw_const(stride), WIRE_NONE, 0);
            uint16_t addr = sw_array_elem_addr(p, iter.w[0], position, line);
            for (int j = 0; j < item.n; j++)
                item.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                                     WIRE_NONE, WIRE_NONE, (offset + j) * 8);
            if (enumerated) {
                int types[] = {SW_TYPE_INT, type};
                char labels[][48] = {"offset", "element"};
                type = sw_tuple_type(p, types, labels, 2, line);
                memmove(item.w + 1, item.w, item.n * sizeof(item.w[0]));
                item.w[0] = source;
                item.n++;
                item.type = type;
            }
            sw_bind_pattern(p, &pat, root, item, type, line);
            for (unsigned j = before_bind; j < p->var_count; j++) p->vars[j].is_var = mutable;
        }
        sw_loop_body(p, line);
        p->break_depth--;
        sw_release_locals(p, before_bind, line);
        p->var_count = before_bind;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->continue_labels[p->break_depth]);
        uint16_t next = text ? after : sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                                WIRE_NONE, 0);
        sw_write_slot(idx_slot, next);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)start_label);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)end_label);
        p->var_count = saved_vars;
        return;
    }
    sw_die(line, "for loop requires a range or array value");
}



/* S12: assignment statements whose lvalue chain uses force-unwrap (possibly
 * with fields/subscripts) need the lvalue descriptor before evaluating the
 * RHS. A small lexer lookahead selects that path without disturbing the
 * existing direct-variable assignment fast paths. */
/* Value arrays share snapshots. Copy the live words once, then use the
 * ordinary field store on the new element before publishing the array. */
void sw_assign_element_field(SwiftParser *p, SwVal array, SwVal index, int line) {
    int elem = p->types[array.type].inner;
    if (p->types[array.type].kind == SW_T_VALUE_ARRAY && sw_is_class(p, elem)) {
        /* Even a let array can reference mutable objects. Hold the selected
         * instance while evaluating a RHS that could replace the array. */
        SwClass *cd = &p->classes[p->types[elem].ref];
        int fi = sw_class_field_index(cd, p->lex.t.text);
        if (fi < 0 || cd->fields[fi].is_let || !sw_class_setter_visible(p, cd, fi, line))
            sw_die(line, "expected a writable class field");
        uint16_t pos = sw_value_array_index(p, array, index, line);
        uint16_t addr = sw_array_elem_addr(p, array.w[0], pos, line);
        uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        SwVal owner = {.type = elem, .n = 1, .w = {obj}};
        sw_retain_value(p, owner, line);
        SwVal field = sw_class_load_field(p, cd, fi, obj, line);
        field.lv_mem = 1;
        field.lv_base = obj;
        field.lv_byte_off = cd->field_off[fi] * 8;
        sw_next(&p->lex);
        sw_expect_sym(p, "=");
        SwVal value = sw_convert(p, sw_typed_expr(p, field.type), field.type, line);
        sw_store_binding(p, field, value, line);
        sw_release_value(p, owner, line);
        return;
    }
    int subscript = p->types[array.type].kind == SW_T_DICT && sw_accept_sym(p, "[");
    if (subscript && p->types[elem].kind != SW_T_DICT && p->types[elem].kind != SW_T_VALUE_ARRAY &&
        !sw_is_array(p, elem)) sw_die(line, "expected a nested collection");
    if (!subscript && !sw_is_struct(p, elem)) sw_die(line, "expected a struct array element");
    if (!array.lv_var || (!array.lv_var->is_var &&
        !(p->in_mutating_method && !strcmp(array.lv_var->name, "self"))))
        sw_die(line, "element assignment requires a mutable array");
    uint32_t missing = UINT32_MAX;
    uint16_t i;
    int prefix = 0;
    if (p->types[array.type].kind == SW_T_DICT) {
        missing = cf_new_label(line);
        uint16_t found = sw_dict_position(p, array, index, &i, line);
        sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, missing);
        prefix = sw_type_nvals(p, p->types[array.type].ref);
    } else i = sw_value_array_index(p, array, index, line);
    uint16_t width = sw_const(prefix + sw_type_nvals(p, elem));
    uint16_t off = sw_node(OP_MUL, FLAG_PURE, 0, i, width, WIRE_NONE, 0);
    if (prefix) off = sw_node(OP_ADD, FLAG_PURE, 0, off, sw_const(prefix), WIRE_NONE, 0);
    SwVal item = {.type = elem, .lv_mem = 1, .n = sw_type_nvals(p, elem)};
    char op[2] = {0};
    while (!subscript) {
        if (!sw_is_struct(p, item.type)) sw_die(line, "expected a stored struct field");
        SwStruct *sd = &p->structs[p->types[item.type].ref];
        int fi = sw_struct_field_index(sd, p->lex.t.text);
        if (fi < 0 || sd->fields[fi].is_let || !sw_struct_setter_visible(p, sd, fi, line))
            sw_die(line, "expected a writable array element field");
        item = sw_struct_field(p, item, fi);
        sw_next(&p->lex);
        if (sw_accept_sym(p, "=")) break;
        if (p->types[item.type].kind == SW_T_DICT && sw_accept_sym(p, "[")) {
            subscript = 1;
            break;
        }
        if (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "+=") ||
            !strcmp(p->lex.t.text, "-=") || !strcmp(p->lex.t.text, "*=") ||
            !strcmp(p->lex.t.text, "/="))) {
            op[0] = p->lex.t.text[0];
            sw_next(&p->lex);
            break;
        }
        if (sd->did_set[fi]) sw_die(line, "nested assignment through an observed field is unsupported");
        if (sw_accept_sym(p, "?")) {
            if (!sw_is_optional(p, item.type)) sw_die(line, "expected an optional field");
            if (missing == UINT32_MAX) missing = cf_new_label(line);
            /* Test the original snapshot before evaluating the RHS or
             * copying any element storage. All nil paths share one exit. */
            uint16_t src = sw_array_elem_addr(p, array.w[0], off, line);
            uint16_t present = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, item.lv_byte_off);
            sw_node(OP_BRZ, 0, 0, present, WIRE_NONE, WIRE_NONE, missing);
            item.type = p->types[item.type].inner;
            item.lv_byte_off += 8;
        }
        sw_expect_sym(p, ".");
    }
    SwCleanup scope;
    if (missing != UINT32_MAX) sw_cleanup_begin(p, &scope);
    SwVal key = {0};
    int dict = p->types[item.type].kind == SW_T_DICT;
    if (subscript) {
        key = sw_typed_expr(p, dict ? p->types[item.type].ref : SW_TYPE_INT);
        sw_expect_sym(p, "]");
        sw_expect_sym(p, "=");
    }
    int expected = sw_is_array(p, item.type) ? SW_TYPE_INT : p->types[item.type].inner;
    SwVal value = sw_typed_expr(p, subscript ? expected : item.type);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, array.w[1], width, WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, base, array.w[0], words, line);
    SwVal updated = {.type = array.type, .n = 2, .w = {base, array.w[1]}};
    /* The field store can release the displaced payload. Give the
     * independent copy its own references until it is published. */
    if (sw_managed_type(p, array.type)) sw_retain_value(p, updated, line);
    item.lv_base = sw_array_elem_addr(p, base, off, line);
    if (item.observer_owner || subscript || op[0]) {
        for (int j = 0; j < item.n; j++)
            item.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), item.lv_base, WIRE_NONE, WIRE_NONE, item.lv_byte_off + j*8);
    }
    if (subscript && dict) sw_dict_access(p, item, key, &value, line);
    else if (subscript) sw_array_assign_lvalue(p, item, key, value, line);
    else {
        if (op[0]) value = sw_binary(p, item, op, value, line);
        sw_lv_store_value(p, item, value, line);
    }
    sw_lv_store_wires(p, array, updated, line);
    if (sw_managed_type(p, array.type)) sw_release_value(p, updated, line);
    if (missing != UINT32_MAX) {
        sw_cleanup_end(p, &scope, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, missing);
    }
    (void)sw_accept_sym(p, ";");
}

int sw_assignment_ahead(const SwLexer *lex, int direct) {
    SwLexer tmp = *lex;
    if (tmp.t.kind != SW_ID) return 0;
    sw_next(&tmp);
    int saw_field = 0, saw_bang = 0, saw_subscript = 0;
    for (;;) {
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, ".")) {
            sw_next(&tmp);
            if (tmp.t.kind != SW_ID && tmp.t.kind != SW_INT) return 0;
            saw_field = 1;
            sw_next(&tmp);
            continue;
        }
        if (tmp.t.kind == SW_SYM && (!strcmp(tmp.t.text, "!") || !strcmp(tmp.t.text, "?"))) {
            saw_bang = 1;
            sw_next(&tmp);
            continue;
        }
        if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "[")) {
            saw_subscript = 1;
            int depth = 0;
            do {
                if (tmp.t.kind == SW_EOF) return 0;
                if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "[")) depth++;
                if (tmp.t.kind == SW_SYM && !strcmp(tmp.t.text, "]")) depth--;
                sw_next(&tmp);
            } while (depth > 0);
            continue;
        }
        break;
    }
    if (tmp.t.kind != SW_SYM) return 0;
    if (!strcmp(tmp.t.text, "="))
        return direct || saw_bang || (saw_field && saw_subscript);
    if (!strcmp(tmp.t.text, "^=") || !strcmp(tmp.t.text, "&+=") || !strcmp(tmp.t.text, "&-=") || !strcmp(tmp.t.text, "&*="))
        return 1;
    if (!strcmp(tmp.t.text, "+=") || !strcmp(tmp.t.text, "-=") ||
        !strcmp(tmp.t.text, "*=") || !strcmp(tmp.t.text, "/="))
        return direct || saw_bang || saw_field || !saw_subscript;
    return 0;
}



/* Parse a field/force-unwrap lvalue chain, returning the loaded current value
 * plus its slot or indirect-memory destination descriptor. */
SwVal sw_parse_place_base(SwiftParser *p, int *saw_field, int *saw_bang, uint32_t *missing) {
    if (p->lex.t.kind != SW_ID)
        sw_die(p->lex.t.line, "expected a variable in assignment");
    SwToken name = p->lex.t;
    SwVar *plain = sw_find_var(p, name.text);
    SwVal v;
    if (!plain) {
        v = sw_primary(p);
        /* A static let reference can still provide mutable instance fields. */
        if (!sw_lv_valid(v) && !(sw_is_class(p, v.type) && !strcmp(p->lex.t.text, ".")))
            sw_die(name.line, "cannot assign to '%s'", name.text);
        if (v.lv_var && p->in_value_method && !p->in_mutating_method)
            sw_die(name.line, "mutating self in struct/enum methods requires 'mutating'");
        *saw_field = 1;
    } else {
        if (plain->is_pending)
            sw_die(name.line, "cannot assign to async let value '%s'", name.text);
        v = sw_read_var(p, plain);
        sw_next(&p->lex);
    }
    for (;;) {
        if (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "!") || !strcmp(p->lex.t.text, "?"))) {
            int conditional = p->lex.t.text[0] == '?';
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (!sw_is_optional(p, v.type))
                sw_die(line, "postfix '!' requires an optional value");
            if (conditional) {
                if (strcmp(p->lex.t.text, ".") && strcmp(p->lex.t.text, "["))
                    sw_die(line, "expected member or subscript after '?'");
                if (*missing == UINT32_MAX) *missing = cf_new_label(line);
                sw_node(OP_BRZ, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, *missing);
            }
            v = sw_optional_payload(p, v, line);
            *saw_bang = 1;
            continue;
        }
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))) break;
        int line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT)
            sw_die(line, "expected a field name after '.'");
        char field[48];
        cf_str_copy(field, sizeof(field), p->lex.t.text);
        sw_next(&p->lex);
        if (sw_is_struct(p, v.type)) {
            SwStruct *sd = &p->structs[p->types[v.type].ref];
            int fi = sw_struct_field_index(sd, field);
            if (fi < 0)
                sw_die(line, "struct '%s' has no field '%s'", sd->name, field);
            if (!sw_struct_setter_visible(p, sd, fi, line))
                sw_die(line, "setter for '%s' is private", field);
            v = sw_struct_field(p, v, fi);
        } else if (sw_is_actor(p, v.type)) {
            SwActor *ac = &p->actors[p->types[v.type].ref];
            v = sw_actor_isolated_field(p, v.lv_var, sw_actor_field_index(ac, field), line);
        } else if (sw_is_class(p, v.type)) {
            if (v.n != 1) sw_die(line, "malformed class value");
            SwClass *cd = &p->classes[p->types[v.type].ref];
            int fi = sw_class_field_index(cd, field);
            if (fi < 0)
                sw_die(line, "class '%s' has no field '%s'", cd->name, field);
            if (!sw_class_setter_visible(p, cd, fi, line))
                sw_die(line, "setter for '%s' is private", field);
            uint16_t obj = v.w[0];
            v = sw_class_load_field(p, cd, fi, obj, line);
            v.lv_mem = 1;
            v.lv_base = obj;
            v.lv_byte_off = cd->field_off[fi] * 8;
        } else {
            if (v.type >= 0 && p->types[v.type].kind == SW_T_JSON_DECODER && !strcmp(field, "userInfo") && p->json_user_info)
                v = sw_decoder_info(p, v, line);
            else sw_die(line, "member assignment on a non-struct value");
        }
        *saw_field = 1;
    }
    return v;
}



void sw_stmt(SwiftParser *p) {
    sw_statement(p, 0);
}

/* Without a contextual unsigned type, Swift defaults an integer literal to Int. */
static void sw_check_default_integer(SwiftParser *p, SwVal value, int line) {
    if (value.integer_literal && value.type >= 0 && p->types[value.type].kind == SW_T_UINT64)
        sw_die(line, "integer literal is too large for Int");
}

static void sw_transform_return(SwiftParser *p, SwTransformScope *transform, SwVal result, int type, int line) {
    uint32_t target = transform->done;
    if (transform->compact && type < 0 && result.type == SW_TYPE_NIL) {
        /* Earlier nil exits share a block once a payload fixes the width. */
        if (!transform->pending_nil) transform->nil_label = cf_new_label(line);
        transform->pending_nil = 1;
        target = transform->nil_label;
    } else {
        if (type < 0) type = result.type;
        if (type < 0 || type == SW_TYPE_VOID) sw_die(line, "expected a transform result");
        if (transform->compact && !sw_is_optional(p, type))
            type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
        result = sw_convert(p, result, type, line);
        if (!transform->returns) {
            transform->type = type;
            for (int i = 0; i < result.n; i++) transform->slots[i] = sw_new_slot(p->core);
        }
        transform->returns++;
        if (sw_managed_type(p, type)) sw_retain_value(p, result, line);
        for (int i = 0; i < result.n; i++) sw_write_slot(transform->slots[i], result.w[i]);
    }
    if (p->has_deinit)
        for (SwCleanup *s = p->cleanup; s && s != transform->cleanup; s = s->outer)
            sw_release_temps(p, s, line);
    sw_release_locals(p, transform->first, line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, target);
}

uint16_t sw_error_status(SwiftParser *p, SwVal error, int line) {
    if (error.type >= 0 && p->types[error.type].kind == SW_T_CAUGHT_ERROR) return error.w[0];
    if (sw_is_error(p, error.type)) return error.w[1];
    SwProtocol *pr = sw_protocol_find(p, "Error");
    if (error.type < 0 || (p->types[error.type].kind != SW_T_COCOA_ERROR && p->types[error.type].kind != SW_T_URL_ERROR &&
        p->types[error.type].kind != SW_T_NS_ERROR &&
        (!pr || !sw_type_conforms(p, error.type, (int)(pr - p->protocols)))))
        sw_die(line, "value does not conform to Error");
    /* Error records hold a description, nominal type, then the
     * value payload for typed catches across call boundaries. */
    int width = sw_managed_type(p, error.type) ? 0 : error.n;
    uint16_t status = sw_field_arena_alloc_words(p, sw_const(3 + width), line);
    SwVal text = sw_string_value(p, "The operation could not be completed.", 37, line);
    if (p->types[error.type].kind == SW_T_URL_ERROR || p->types[error.type].kind == SW_T_NS_ERROR)
        text = (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {error.w[1], error.w[2]}};
    if (sw_is_enum(p, error.type)) {
        SwEnum *en = &p->enums[p->types[error.type].ref];
        SwFunc *getter = sw_find_getter(en->methods, en->nmethods, "errorDescription");
        if (getter && sw_is_optional(p, getter->ret_type) &&
            p->types[getter->ret_type].inner == SW_TYPE_STRING) {
            SwVal desc = sw_value_call_method(p, error.type, en->name, getter, error, line);
            for (int j = 0; j < 2; j++)
                text.w[j] = sw_node(OP_MUX, FLAG_PURE, 0, desc.w[j+1], text.w[j], desc.w[0], 0);
        }
    }
    text = sw_copy_aggregate_field(p, text, text.type, line);
    for (int j = 0; j < 2; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), status, WIRE_NONE, text.w[j], j * 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), status, WIRE_NONE, sw_const(error.type), 16);
    if (width) error = sw_copy_aggregate_field(p, error, error.type, line);
    for (int j = 0; j < width; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), status, WIRE_NONE, error.w[j], 24 + j * 8);
    return status;
}

void sw_catch_jump(SwiftParser *p, uint16_t status, int line) {
    SwCatch *handler = p->handler;
    sw_write_slot(handler->status, status);
    for (unsigned i = 0; i < handler->first; i++) {
        int state = p->vars[i].deferred;
        if (!handler->reached) handler->deferred[i] = state;
        else if (handler->deferred[i] != state) handler->deferred[i] = SW_LOCAL_MAYBE;
    }
    handler->reached = 1;
    if (p->has_deinit)
        for (SwCleanup *s = p->cleanup; s && s != handler->cleanup; s = s->outer)
            sw_release_temps(p, s, line);
    sw_release_locals(p, handler->first, line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, handler->label);
}

void sw_error_match(SwiftParser *p, uint16_t status, int type, uint32_t next) {
    (void)p;
    uint16_t record = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, status, sw_const(SW_CANCELLED), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, record, WIRE_NONE, WIRE_NONE, next);
    uint16_t tag = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, 16);
    uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, sw_const(type), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
}

static void sw_do_catch(SwiftParser *p, int line) {
    /* A plain do introduces lexical scope only. Preserve the enclosing
     * handler and cleanup chain for every throw out of that scope. */
    SwLexer start = p->lex;
    sw_skip_block(p);
    int catches = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "catch");
    p->lex = start;
    if (!catches) {
        sw_block(p);
        return;
    }
    SwCatch handler = {.label = cf_new_label(line), .first = p->var_count,
                       .status = sw_new_slot(p->core), .cleanup = p->cleanup};
    SwCatch *outer = p->handler;
    int *failure = p->task_failure;
    p->handler = &handler;
    p->task_failure = &handler.label;
    int exits = sw_function_block(p, 0);
    p->handler = outer;
    p->task_failure = failure;
    sw_expect_word(p, "catch");
    uint32_t done = cf_new_label(line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, handler.label);
    unsigned char success[SW_MAX_VARS];
    for (unsigned i = 0; i < handler.first; i++) {
        success[i] = p->vars[i].deferred;
        if (handler.reached) p->vars[i].deferred = handler.deferred[i];
    }
    uint16_t status = sw_read_slot(handler.status);
    for (;;) {
        int bind = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "let");
        int cocoa = p->imports_foundation && cf_target_darwin() && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "CocoaError");
        int pattern = p->lex.t.kind == SW_ID && !bind && !cocoa && strcmp(p->lex.t.text, "is") &&
                      strcmp(p->lex.t.text, "where") ? sw_named_type(p, p->lex.t.text) : SW_TYPE_INVALID;
        int enum_case = sw_is_enum(p, pattern);
        int typed = enum_case || cocoa || bind || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "is"));
        uint32_t next = cf_new_label(line);
        if (typed) {
            sw_next(&p->lex);
            SwToken name = p->lex.t;
            if (bind) {
                if (name.kind != SW_ID) sw_die(line, "expected error binding");
                sw_next(&p->lex);
                sw_expect_word(p, "as");
            }
            if (!strcmp(p->lex.t.text, "CancellationError")) {
                if (bind) sw_die(line, "use catch is CancellationError");
                sw_next(&p->lex);
                uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, status, sw_const(SW_CANCELLED), WIRE_NONE, 0);
                sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
            } else {
                int type = enum_case ? pattern : cocoa ? sw_type_intern(p, SW_T_COCOA_ERROR, 0, 0) : sw_parse_type(p);
                sw_error_match(p, status, type, next);
                if (cocoa || enum_case) {
                    uint16_t expected;
                    if (enum_case) {
                        SwEnum *en = &p->enums[p->types[type].ref];
                        sw_expect_sym(p, ".");
                        int index = sw_enum_case_index(p, en, p->lex.t.text, line);
                        sw_next(&p->lex);
                        if (sw_managed_type(p, type)) sw_die(line, "managed error patterns are unsupported");
                        expected = sw_const(en->cases[index].value);
                    } else expected = sw_cocoa_error_code(p, line).w[0];
                    uint16_t code = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, 24);
                    uint16_t same = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, code, expected, WIRE_NONE, 0);
                    sw_node(OP_BRZ, 0, 0, same, WIRE_NONE, WIRE_NONE, next);
                }
                if (bind) {
                    if (sw_managed_type(p, type)) sw_die(line, "managed error bindings are unsupported");
                    SwVal value = {.type = type, .n = sw_type_nvals(p, type)};
                    for (int j = 0; j < value.n; j++)
                        value.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, 24 + j * 8);
                    sw_add_local(p, name.text, type, value, line);
                }
            }
        } else {
            int type = sw_type_intern(p, SW_T_CAUGHT_ERROR, 0, 0);
            SwVal error = {.type = type, .n = 1, .w = {status}};
            sw_add_local(p, "error", type, error, line);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
            sw_next(&p->lex);
            uint16_t test = sw_bool_wire(p, sw_expr(p, 1), "catch where", line);
            sw_node(OP_BRZ, 0, 0, test, WIRE_NONE, WIRE_NONE, next);
            typed = 1;
        }
        int catch_exits = sw_function_block(p, 0);
        p->var_count = handler.first;
        if (handler.reached && !catch_exits) {
            for (unsigned i = 0; i < handler.first; i++) {
                if (exits) success[i] = p->vars[i].deferred;
                else if (success[i] != p->vars[i].deferred) success[i] = SW_LOCAL_MAYBE;
            }
            exits = 0;
        }
        if (!typed) break;
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        if (handler.reached)
            for (unsigned i = 0; i < handler.first; i++) p->vars[i].deferred = handler.deferred[i];
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "catch")) {
            sw_propagate(p, status, line);
            break;
        }
        sw_next(&p->lex);
    }
    for (unsigned i = 0; i < handler.first; i++) p->vars[i].deferred = success[i];
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

/* A switch can be the sole expression of a getter or function. Keep
 * explicit return/throw arms on the ordinary statement path. */
static int sw_implicit_switch(SwLexer look) {
    int depth = 0;
    while (look.t.kind != SW_EOF) {
        if (depth == 1 && look.t.kind == SW_ID &&
            (!strcmp(look.t.text, "return") || !strcmp(look.t.text, "throw") ||
             !strcmp(look.t.text, "break") || !strcmp(look.t.text, "continue"))) return 0;
        if (look.t.kind == SW_SYM) {
            if (!strcmp(look.t.text, "{")) depth++;
            if (!strcmp(look.t.text, "}") && --depth == 0) {
                sw_next(&look);
                return look.t.kind == SW_SYM && !strcmp(look.t.text, "}");
            }
        }
        sw_next(&look);
    }
    return 0;
}

static void sw_statement_body(SwiftParser *p, int implicit_return);

static void sw_statement(SwiftParser *p, int implicit_return) {
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    sw_statement_body(p, implicit_return);
    sw_cleanup_end(p, &scope, p->lex.t.line);
}

static int sw_return_terminator(const SwToken *next) {
    return next->kind == SW_EOF ||
           (next->kind == SW_SYM && (!strcmp(next->text, ";") || !strcmp(next->text, "}"))) ||
           (next->kind == SW_ID && (!strcmp(next->text, "case") || !strcmp(next->text, "default")));
}

static int sw_return_context(SwiftParser *p) {
    int type = p->cur_ret_type;
    return type >= 0 && p->types[type].kind == SW_T_EFFECT_RESULT ? p->types[type].inner : type;
}

static void sw_statement_body(SwiftParser *p, int implicit_return) {
    /* An inout shorthand parameter is also a writable binding. Present
     * its two tokens as one name to the ordinary assignment parser. */
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "$")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_INT && look.t.value < 16) {
            look.t.kind = SW_ID;
            snprintf(look.t.text, sizeof(look.t.text), "$%d", (int)look.t.value);
            if (sw_find_var(p, look.t.text) && sw_assignment_ahead(&look, 1)) p->lex = look;
        }
    }
    SwToken tok = p->lex.t;
    if (tok.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
            sw_next(&look);
            if (look.t.kind == SW_ID && (!strcmp(look.t.text, "while") || !strcmp(look.t.text, "repeat") ||
                !strcmp(look.t.text, "for") || !strcmp(look.t.text, "switch"))) {
                int depth = p->break_depth;
                if (depth == SW_MAX_BREAK) sw_die(tok.line, "too many nested statements");
                p->break_names[depth] = tok.text;
                p->lex = look;
                sw_statement_body(p, 0);
                p->break_names[depth] = NULL;
                return;
            }
        }
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "defer")) {
        if (p->in_top_level && !p->break_depth) sw_die(tok.line, "expected a local defer scope");
        if (p->var_count >= SW_MAX_VARS) sw_die(tok.line, "too many deferred blocks");
        sw_next(&p->lex);
        SwVar *marker = &p->vars[p->var_count++];
        memset(marker, 0, sizeof(*marker));
        marker->is_defer = 1;
        marker->local_function = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        sw_skip_block(p);
        return;
    }
    if (p->in_defer && tok.kind == SW_ID && (!strcmp(tok.text, "return") || !strcmp(tok.text, "throw")))
        sw_die(tok.line, "cannot transfer control out of a defer block");
    if (tok.kind == SW_ID && !strcmp(tok.text, "errno") && (p->imports_foundation || p->imports_darwin) &&
        cf_target_darwin() && !sw_find_var(p, tok.text)) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "=")) {
            p->lex = look;
            sw_next(&p->lex);
            SwVal value = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_INT32, 0, 0), tok.line);
            sw_node(OP_MEM_ST, 0, MEM_I32, sw_errno_address(p, tok.line), WIRE_NONE, value.w[0], 0);
            (void)sw_accept_sym(p, ";");
            return;
        }
    }
    if (p->initializing_value && tok.kind == SW_ID && sw_initializer_assignment(p)) return;
    if (CF_DEBUG) cf_debug_location(NULL, tok.line);
    if (tok.kind == SW_SYM && !strcmp(tok.text, ";")) {
        sw_next(&p->lex);
        return;
    }
    if (p->pending_shared_fields && (tok.kind != SW_ID || strcmp(tok.text, "self")))
        sw_die(tok.line, "initialize nonisolated fields with direct self assignments first");
    if (tok.kind == SW_ID && !strcmp(tok.text, "async")) {
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "let")) {
            sw_async_let_stmt(p, tok.line);
            return;
        }
        p->lex.pos = save.pos;
        p->lex.line = save.line;
        p->lex.t = save.t;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "do")) {
        sw_next(&p->lex);
        sw_do_catch(p, tok.line);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "throw")) {
        if (p->gen_active_generic >= 0 && p->generics[p->gen_active_generic].rethrows_param)
            sw_die(tok.line, "a rethrows function cannot throw independently");
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "DecodingError") &&
            !sw_find_var(p, "DecodingError")) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            int context = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "dataCorrupted");
            sw_expect_word(p, context ? "dataCorrupted" : "dataCorruptedError");
            sw_expect_sym(p, "(");
            if (context) {
                sw_expect_sym(p, ".");
                sw_expect_word(p, "init");
                sw_expect_sym(p, "(");
                sw_expect_word(p, "codingPath");
                sw_expect_sym(p, ":");
                if (sw_accept_sym(p, "[")) sw_expect_sym(p, "]");
                else {
                    if (p->lex.t.kind != SW_ID) sw_die(tok.line, "expected a decoder");
                    SwVar *decoder = sw_var(p, p->lex.t.text, tok.line);
                    if (decoder->type < 0 || p->types[decoder->type].kind != SW_T_DECODER)
                        sw_die(tok.line, "expected a decoder");
                    sw_next(&p->lex);
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "codingPath");
                }
            } else {
                SwToken key = {0};
                int dynamic_key = SW_TYPE_INVALID;
                int keyed = !strcmp(p->lex.t.text, "forKey");
                if (keyed) {
                    sw_next(&p->lex);
                    sw_expect_sym(p, ":");
                    if (sw_accept_sym(p, ".")) {
                        key = p->lex.t;
                        if (key.kind != SW_ID) sw_die(tok.line, "expected a coding key");
                        sw_next(&p->lex);
                    } else dynamic_key = sw_expr(p, 1).type;
                    sw_expect_sym(p, ",");
                }
                sw_expect_word(p, "in");
                sw_expect_sym(p, ":");
                SwVal container = sw_expr(p, 1);
                if (keyed) {
                    if (container.type < 0 || p->types[container.type].kind != SW_T_KEYED_DECODING)
                        sw_die(tok.line, "expected a keyed decoding container");
                    int keys = p->types[container.type].inner;
                    if (key.kind == SW_ID) sw_enum_case_index(p, &p->enums[p->types[keys].ref], key.text, key.line);
                    else if (dynamic_key != keys) sw_die(tok.line, "incorrect coding key type");
                } else if (container.type < 0 || (p->types[container.type].kind != SW_T_SINGLE_DECODING &&
                           p->types[container.type].kind != SW_T_UNKEYED_DECODING))
                    sw_die(tok.line, "expected a decoding container");
            }
            sw_expect_sym(p, ",");
            sw_expect_word(p, "debugDescription");
            sw_expect_sym(p, ":");
            SwVal description = sw_expr(p, 1);
            if (description.type != SW_TYPE_STRING) sw_die(tok.line, "expected String debug description");
            sw_expect_sym(p, ")");
            if (context) sw_expect_sym(p, ")");
            sw_propagate(p, sw_corrupt_data(p, description, tok.line), tok.line);
            return;
        }
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "CancellationError")) {
            SwVal error = sw_expr(p, 1);
            if (error.type >= 0 && p->types[error.type].kind == SW_T_CAUGHT_ERROR) {
                sw_propagate(p, error.w[0], tok.line);
                return;
            }
            uint16_t status = sw_error_status(p, error, tok.line);
            sw_propagate(p, status, tok.line);
            return;
        }
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        sw_cancel(p, tok.line);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "return")) {
        SwTransformScope *transform = p->transform;
        if (transform && transform->core == p->core) {
            sw_next(&p->lex);
            int type = transform->type;
            if ((p->in_locked_body == transform || type == SW_TYPE_VOID) && sw_return_terminator(&p->lex.t)) {
                if (transform->returns && type != SW_TYPE_VOID)
                    sw_die(tok.line, "bare return in a value-producing withLock closure");
                transform->type = SW_TYPE_VOID;
                transform->returns++;
                if (p->has_deinit)
                    for (SwCleanup *s = p->cleanup; s && s != transform->cleanup; s = s->outer)
                        sw_release_temps(p, s, tok.line);
                sw_release_locals(p, transform->first, tok.line);
                sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, transform->done);
            } else {
                if (type == SW_TYPE_VOID) sw_die(tok.line, "unexpected return value in void closure");
                if (type < 0 && !strcmp(p->lex.t.text, ".")) type = transform->hint;
                SwVal result = sw_typed_expr(p, type);
                sw_transform_return(p, transform, result, type, tok.line);
            }
            (void)sw_accept_sym(p, ";");
            return;
        }
        if (p->in_continuation) sw_die(tok.line, "return inside a continuation closure is unsupported");
        sw_next(&p->lex);
        if (sw_return_terminator(&p->lex.t)) {
            (void)sw_accept_sym(p, ";");
            if (p->initializing_value) sw_emit_return(p, 1, sw_initialized_self(p, tok.line), tok.line);
            else sw_emit_return(p, 0, (SwVal){0}, tok.line);
            return;
        }
        int result = sw_return_context(p);
        int closure = result >= 0 && (p->types[result].kind == SW_T_CALLBACK ||
                      p->types[result].kind == SW_T_MAIN_CALLBACK) && !strcmp(p->lex.t.text, "{");
        SwVal value = closure ? sw_return_closure(p, result, tok.line) : sw_typed_expr(p, result);
        (void)sw_accept_sym(p, ";");
        sw_emit_return(p, 1, value, tok.line);
        return;
    }
    /* AUDIT[RED] SWIFT-15 (source): guard rejects top-level loops/fatalError & leaks early guard-let refs */
    if (tok.kind == SW_ID && !strcmp(tok.text, "guard")) {
        if (p->in_top_level && !p->in_locked_body && !p->transform) sw_die(tok.line, "guard requires a function");
        sw_next(&p->lex);
        uint32_t fail = cf_new_label(tok.line);
        uint32_t success = cf_new_label(tok.line);
        unsigned before = p->var_count;
        sw_condition_clauses(p, fail);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)success);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fail);
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "else"))
            sw_die(p->lex.t.line, "expected else after guard conditions");
        sw_next(&p->lex);
        sw_expect_sym(p, "{");
        /* Keep the success slots intact while compiling failure-path locals.
         * Hidden bindings own no references on the failure path. */
        unsigned bound = p->var_count;
        char initial[SW_MAX_VARS];
        int owned[SW_MAX_VARS];
        for (unsigned i = before; i < bound; i++) {
            initial[i] = p->vars[i].name[0];
            owned[i] = p->vars[i].owns_refs;
            p->vars[i].name[0] = 0;
            p->vars[i].owns_refs = 0;
        }
        sw_nest_enter(p, tok.line);
        int exits = 0;
        while (!sw_accept_sym(p, "}")) {
            if (p->lex.t.kind == SW_EOF) sw_die(tok.line, "unterminated guard else");
            if (sw_accept_sym(p, ";")) continue;
            exits = p->lex.t.kind == SW_ID &&
                    (!strcmp(p->lex.t.text, "return") || !strcmp(p->lex.t.text, "throw") ||
                     !strcmp(p->lex.t.text, "break") || !strcmp(p->lex.t.text, "continue"));
            sw_stmt(p);
        }
        sw_nest_leave(p);
        if (!exits) sw_die(tok.line, "guard else must exit its enclosing scope");
        for (unsigned i = before; i < bound; i++) {
            p->vars[i].name[0] = initial[i];
            p->vars[i].owns_refs = owned[i];
        }
        p->var_count = bound;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)success);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "if")) {
        sw_next(&p->lex);
        sw_if(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "switch")) {
        if (implicit_return && sw_implicit_switch(p->lex)) {
            int type = p->cur_ret_type;
            if (type >= 0 && p->types[type].kind == SW_T_EFFECT_RESULT) type = p->types[type].inner;
            SwVal result = sw_switch_expression(p, type);
            sw_emit_return(p, 1, result, tok.line);
            return;
        }
        uint64_t before = p->initialized_fields;
        sw_switch(p);
        p->initialized_fields = before;
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "break") || !strcmp(tok.text, "continue"))) {
        int next = !strcmp(tok.text, "continue");
        sw_next(&p->lex);
        int depth = (int)p->break_depth - 1;
        if (p->lex.t.kind == SW_ID && p->lex.t.line == tok.line) {
            while (depth >= p->break_floor &&
                   (!p->break_names[depth] || strcmp(p->break_names[depth], p->lex.t.text))) depth--;
            if (depth < p->break_floor || (next && !p->continue_labels[depth]))
                sw_die(tok.line, "invalid target label '%s'", p->lex.t.text);
            sw_next(&p->lex);
        } else if (next) {
            while (depth >= p->break_floor && !p->continue_labels[depth]) depth--;
        }
        (void)sw_accept_sym(p, ";");
        if (depth < p->break_floor)
            sw_die(tok.line, next ? "'continue' outside a loop" : "'break' outside a loop or switch");
        if (p->repeat_exits[depth]) {
            for (unsigned i = 0; i < p->break_vars[depth]; i++)
                if (p->vars[i].deferred == SW_LOCAL_EMPTY || p->vars[i].deferred == SW_LOCAL_MAYBE)
                    p->repeat_exits[depth][i] = SW_LOCAL_MAYBE;
        }
        if (p->has_deinit)
            for (SwCleanup *s = p->cleanup; s && s != p->break_cleanup[depth]; s = s->outer)
                sw_release_temps(p, s, tok.line);
        sw_release_locals(p, p->break_vars[depth], tok.line);
        uint32_t target = next ? p->continue_labels[depth] : p->break_labels[depth];
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)target);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "for")) {
        uint64_t before = p->initialized_fields;
        sw_for(p);
        p->initialized_fields = before;
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "while") || !strcmp(tok.text, "repeat"))) {
        int repeat = !strcmp(tok.text, "repeat");
        sw_next(&p->lex);
        uint32_t start = cf_new_label(tok.line);
        uint32_t end = cf_new_label(tok.line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
        unsigned saved = p->var_count;
        if (!repeat) sw_condition_clauses(p, end);
        if (p->break_depth == SW_MAX_BREAK)
            sw_die(tok.line, "nested switch/while too deep");
        /* A repeat body executes at least once. Record branches that
         * bypass a deferred initialization before its condition or exit. */
        unsigned char skipped[SW_MAX_VARS] = {0};
        if (repeat) p->repeat_exits[p->break_depth] = skipped;
        p->break_vars[p->break_depth] = saved;
        p->break_cleanup[p->break_depth] = p->cleanup;
        p->continue_labels[p->break_depth] = cf_new_label(tok.line);
        p->break_labels[p->break_depth++] = end;
        uint64_t before = p->initialized_fields;
        p->loop_depth++;
        sw_block(p);
        p->loop_depth--;
        p->initialized_fields = before;
        p->break_depth--;
        if (repeat) {
            p->repeat_exits[p->break_depth] = NULL;
            for (unsigned i = 0; i < saved; i++)
                if (skipped[i]) p->vars[i].deferred = SW_LOCAL_MAYBE;
        }
        sw_release_locals(p, saved, tok.line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->continue_labels[p->break_depth]);
        p->var_count = saved;
        uint16_t test = WIRE_NONE;
        if (repeat) {
            /* continue jumps here, so even that path tests the condition. */
            sw_expect_word(p, "while");
            test = sw_cond(p, sw_expr(p, 1), tok.line);
            (void)sw_accept_sym(p, ";");
        }
        if (p->has_deinit) sw_release_temps(p, p->cleanup, tok.line);
        sw_node(repeat ? OP_BRNZ : OP_JMP, 0, 0, test, WIRE_NONE, WIRE_NONE, (int32_t)start);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "lazy")) {
        sw_lazy_local(p, tok.line);
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "struct") || !strcmp(tok.text, "enum"))) {
        sw_local_type(p);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "func")) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID) sw_die(tok.line, "expected local function name");
        if (p->var_count >= SW_MAX_VARS) sw_die(tok.line, "too many local bindings");
        SwVar *local = &p->vars[p->var_count++];
        memset(local, 0, sizeof(*local));
        local->type = SW_TYPE_VOID;
        cf_str_copy(local->name, sizeof(local->name), p->lex.t.text);
        sw_next(&p->lex);
        local->local_function = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        SwGenMethod signature = {0};
        sw_local_signature(p, &signature, tok.line);
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    if (tok.kind == SW_ID && (!strcmp(tok.text, "let") || !strcmp(tok.text, "var"))) {
        sw_next(&p->lex);
        int line = p->lex.t.line;
        SwPat pat;
        memset(&pat, 0, sizeof(pat));
        int root = sw_parse_pattern(p, &pat);
        int declared = -1;
        if (sw_accept_sym(p, ":")) declared = sw_parse_type(p);
        if (declared >= 0 && pat.nodes[root].kind == 0 && strcmp(p->lex.t.text, "=")) {
            int mutable = !strcmp(tok.text, "var");
            int nil = mutable && sw_is_optional(p, declared);
            int managed = sw_managed_type(p, declared);
            if (managed && !sw_is_optional(p, declared)) sw_die(line, "deferred managed bindings are unsupported");
            SwVal initial = (nil || managed) ? sw_optional_none(p, declared, line) : (SwVal){.type = SW_TYPE_INVALID};
            sw_add_local(p, pat.nodes[root].name, declared, initial, line);
            SwVar *local = &p->vars[p->var_count-1];
            local->is_var = mutable;
            local->declaration_loop = p->loop_depth;
            if (!nil) local->deferred = SW_LOCAL_EMPTY;
            (void)sw_accept_sym(p, ";");
            return;
        }
        sw_expect_sym(p, "=");
        SwVal value = sw_typed_expr(p, declared);
        if (value.type == SW_TYPE_VOID)
            sw_die(line, "a Void array method result cannot be assigned");
        if (declared >= 0) {
            value = sw_convert(p, value, declared, line);
            if (sw_is_array(p, declared) && sw_is_array(p, value.type))
                declared = value.type;
        } else {
            sw_check_default_integer(p, value, line);
            if (value.type == SW_TYPE_EMPTY_ARRAY)
                sw_die(line, "cannot infer element type of empty array");
            if (value.type < 0)
                sw_die(line, "cannot infer the type of 'nil'/'.none'/'.some(nil)'");
            if (pat.nodes[root].kind == 1 && !sw_is_struct(p, value.type))
                sw_die(line, "tuple pattern requires a tuple value");
            declared = value.type;
        }
        (void)sw_accept_sym(p, ";");
        if (value.type == -2) sw_die(line, "invalid initializer");
        unsigned first = p->var_count;
        sw_bind_pattern(p, &pat, root, value, declared, line);
        for (unsigned i = first; i < p->var_count; i++)
            p->vars[i].is_var = !strcmp(tok.text, "var");
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "fatalError") && !sw_find_var(p, tok.text)) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_print_text(p, "Fatal error");
        if (!sw_accept_sym(p, ")")) {
            SwVal message = sw_typed_expr(p, SW_TYPE_STRING);
            sw_expect_sym(p, ")");
            if (message.type != SW_TYPE_STRING) sw_die(tok.line, "fatalError expects a String");
            sw_print_text(p, ": ");
            sw_print_value(p, message.type, message, tok.line);
        }
        sw_print_text(p, "\n");
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "print")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        SwVal values[16];
        int nvalues = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (nvalues == 16) sw_die(tok.line, "too many print arguments");
                values[nvalues] = sw_expr(p, 1);
                sw_check_default_integer(p, values[nvalues++], tok.line);
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        int has_string = 0;
        for (int i = 0; i < nvalues; i++)
            if (sw_is_string(p, values[i].type)) has_string = 1;
        for (int i = 0; i < nvalues; i++) {
            if (i > 0) {
                if (has_string) sw_emit_putchar(p, sw_const(' '));
                else sw_print_text(p, " ");
            }
            sw_print_value(p, values[i].type, values[i], tok.line);
        }
        if (has_string) sw_emit_putchar(p, sw_const('\n'));
        else sw_print_text(p, "\n");
        return;
    }
    if (tok.kind == SW_SYM && !strcmp(tok.text, "(") &&
        sw_pattern_assign_ahead(&p->lex)) {
        SwPat pat;
        memset(&pat, 0, sizeof(pat));
        int root = sw_parse_pattern(p, &pat);
        sw_expect_sym(p, "=");
        SwVal value = sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        if (value.type < 0)
            sw_die(tok.line, "cannot assign an untyped optional value");
        /* An early store may release a reference needed by a later target. */
        sw_retain_value(p, value, tok.line);
        sw_assign_pattern(p, &pat, root, value, value.type, tok.line);
        sw_release_value(p, value, tok.line);
        return;
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "_")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "=");
        (void)sw_expr(p, 1);
        (void)sw_accept_sym(p, ";");
        return;
    }
    /* S12: force-unwrapped/field/subscript lvalue chains. */
    int observed_path = 0;
    if (p->has_observers && tok.kind == SW_ID) {
        SwVar *root = sw_find_var(p, tok.text);
        if (root && (sw_is_struct(p, root->type) || sw_is_class(p, root->type))) {
            SwLexer look = p->lex;
            sw_next(&look);
            observed_path = look.t.kind == SW_SYM && !strcmp(look.t.text, ".");
        }
    }
    SwVar *receiver = tok.kind == SW_ID ? sw_find_var(p, tok.text) : NULL;
    if (receiver && receiver->deferred != SW_LOCAL_READY &&
        !(receiver->is_var && receiver->deferred == SW_LOCAL_SET)) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) {
            p->lex = look;
            sw_next(&p->lex);
            int type = receiver->type;
            SwVal value = sw_convert(p, sw_typed_expr(p, type), type, tok.line);
            sw_initialize_local(p, receiver, value, tok.line);
            (void)sw_accept_sym(p, ";");
            return;
        }
    }
    if (receiver && receiver->lazy_site) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "=")) {
            p->lex = look;
            sw_next(&p->lex);
            SwVal value = sw_typed_expr(p, receiver->type);
            sw_store_lazy(p, receiver, value, tok.line);
            (void)sw_accept_sym(p, ";");
            return;
        }
    }
    if (receiver && receiver->type >= 0) {
        SwLexer look = p->lex;
        sw_next(&look);
        int type = receiver->type, fi = -1;
        if (!strcmp(look.t.text, ".") && sw_is_struct(p, type)) {
            sw_next(&look);
            SwStruct *sd = &p->structs[p->types[type].ref];
            fi = sw_struct_field_index(sd, look.t.text);
            if (fi >= 0) type = sd->fields[fi].type;
            sw_next(&look);
        }
        if (type >= 0 && p->types[type].kind == SW_T_STREAM_WRITER && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (!strcmp(look.t.text, "onTermination")) {
                p->lex = look;
                sw_next(&p->lex);
                sw_expect_sym(p, "=");
                SwVal writer = sw_read_var(p, receiver);
                if (fi >= 0) writer = sw_struct_field(p, writer, fi);
                sw_stream_termination(p, writer, tok.line);
                (void)sw_accept_sym(p, ";");
                return;
            }
        }
    }
    if (tok.kind == SW_ID && p->readability_used) {
        SwLexer look = p->lex;
        sw_next(&look);
        while (!strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind != SW_ID) break;
            int handler = !strcmp(look.t.text, "readabilityHandler");
            sw_next(&look);
            if (!handler || strcmp(look.t.text, "=")) continue;
            SwVal handle = sw_postfix(p, SW_T_FILE_HANDLE);
            if (handle.type < 0 || p->types[handle.type].kind != SW_T_FILE_HANDLE)
                sw_die(tok.line, "expected a FileHandle");
            sw_expect_sym(p, ".");
            sw_expect_word(p, "readabilityHandler");
            sw_expect_sym(p, "=");
            sw_readability_set(p, handle, tok.line);
            (void)sw_accept_sym(p, ";");
            return;
        }
    }
    if (!receiver && tok.kind == SW_ID && !strcmp(tok.text, "view") && sw_is_class(p, p->type_scope) &&
        p->classes[p->types[p->type_scope].ref].appkit_controller == SW_VIEW_CONTROLLER) {
        SwVar *self = sw_find_var(p, "self");
        SwLexer saved = p->lex;
        sw_next(&p->lex);
        if (self && sw_accept_sym(p, "=")) {
            sw_controller_set_view(p, self, tok.line);
            (void)sw_accept_sym(p, ";");
            return;
        }
        p->lex = saved;
    }
    int typed_array = receiver && receiver->type >= 0 && p->types[receiver->type].kind == SW_T_VALUE_ARRAY;
    int subscript_setter = 0;
    if (receiver && (sw_is_struct(p, receiver->type) || sw_is_class(p, receiver->type))) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "[")) {
            int ref = p->types[receiver->type].ref;
            subscript_setter = sw_is_class(p, receiver->type)
                ? sw_class_method_index(&p->classes[ref], "[]") >= 0
                : sw_struct_method_index(&p->structs[ref], "[]=") >= 0;
        }
    }
    SwStaticLet *shared = !receiver && p->static_owner && tok.kind == SW_ID ?
        sw_static_let(p, p->static_owner, tok.text) : NULL;
    if (!receiver && !shared && tok.kind == SW_ID && p->lex.t.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            int owner = sw_named_type(p, tok.text);
            if (owner >= 0 && look.t.kind == SW_ID) shared = sw_static_let(p, owner, look.t.text);
        }
    }
    if (tok.kind == SW_ID && sw_assignment_ahead(&p->lex,
            (shared && shared->mutable_storage) || subscript_setter || observed_path || typed_array || (!receiver && sw_find_var(p, "self")))) {
        int saw_field = 0, saw_bang = 0;
        uint32_t missing = UINT32_MAX;
        SwVal lv = sw_parse_place_base(p, &saw_field, &saw_bang, &missing);
        SwCleanup scope;
        if (missing != UINT32_MAX) sw_cleanup_begin(p, &scope);
        SwVar *rootv = sw_find_var(p, tok.text);
        if (p->in_value_method && !p->in_mutating_method && rootv && !strcmp(rootv->name, "self") &&
            (sw_is_struct(p, rootv->type) || sw_is_enum(p, rootv->type)))
            sw_die(tok.line,
                   "mutating self in struct/enum methods requires 'mutating'");
        if (rootv && !rootv->is_var && lv.lv_var == rootv && saw_field &&
            !(p->in_mutating_method && !strcmp(rootv->name, "self")))
            sw_die(tok.line, "cannot assign to immutable value '%s'", tok.text);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            if (sw_is_class(p, lv.type)) {
                (void)sw_class_subscript(p, lv, 1, tok.line);
                (void)sw_accept_sym(p, ";");
                goto assigned;
            }
            if (sw_is_struct(p, lv.type)) {
                SwStruct *sd = &p->structs[p->types[lv.type].ref];
                int si = sw_struct_method_index(sd, "[]=");
                if (si < 0) sw_die(tok.line, "cannot assign to a read-only subscript");
                if (rootv && !rootv->is_var && lv.lv_var == rootv &&
                    !(p->in_mutating_method && !strcmp(rootv->name, "self")))
                    sw_die(tok.line, "cannot assign to immutable value '%s'", tok.text);
                sw_value_call_method(p, lv.type, sd->name, &sd->methods[si], lv, tok.line);
                (void)sw_accept_sym(p, ";");
                goto assigned;
            }
            int line = p->lex.t.line;
            sw_next(&p->lex);
            SwVal index = lv.type >= 0 && p->types[lv.type].kind == SW_T_DICT ?
                sw_typed_expr(p, p->types[lv.type].ref) : sw_expr(p, 1);
            if (lv.type >= 0 && p->types[lv.type].kind == SW_T_DICT && sw_accept_sym(p, ",")) {
                sw_dict_default_modify(p, lv, index, line);
                goto assigned;
            }
            sw_expect_sym(p, "]");
            if (lv.type >= 0 && p->types[lv.type].kind == SW_T_DICT && sw_accept_sym(p, "?")) {
                if (strcmp(p->lex.t.text, "[")) sw_expect_sym(p, ".");
                sw_assign_element_field(p, lv, index, line);
                goto assigned;
            }
            if (lv.type >= 0 && p->types[lv.type].kind == SW_T_VALUE_ARRAY && sw_accept_sym(p, ".")) {
                sw_assign_element_field(p, lv, index, line);
                goto assigned;
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
                sw_next(&p->lex);
                SwType collection = p->types[lv.type];
                int expected = collection.kind == SW_T_VALUE_ARRAY || collection.kind == SW_T_DICT ?
                               collection.inner : SW_TYPE_INT;
                SwVal value = sw_typed_expr(p, expected);
                (void)sw_accept_sym(p, ";");
                if (p->types[lv.type].kind == SW_T_DICT)
                    sw_dict_access(p, lv, index, &value, line);
                else
                    sw_array_assign_lvalue(p, lv, index, value, line);
                goto assigned;
            }
            if (p->lex.t.kind == SW_SYM &&
                (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
                 !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/="))) {
                if (lv.type < 0 || p->types[lv.type].kind != SW_T_VALUE_ARRAY)
                    sw_die(line, "compound assignment requires a typed array element");
                char op[] = {p->lex.t.text[0], 0};
                sw_next(&p->lex);
                int type = p->types[lv.type].inner;
                SwVal item = {.type = type, .n = sw_type_nvals(p, type)};
                uint16_t pos = sw_value_array_index(p, lv, index, line);
                uint16_t addr = sw_sequence_address(p, lv, pos, item.n, line);
                for (int j = 0; j < item.n; j++)
                    item.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, j*8);
                SwVal rhs = sw_typed_expr(p, type);
                sw_array_assign_lvalue(p, lv, index, sw_binary(p, item, op, rhs, line), line);
                (void)sw_accept_sym(p, ";");
                goto assigned;
            }
            sw_die(line, "expected '=' after lvalue subscript");
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            SwVal value = sw_typed_expr(p, lv.type);
            (void)sw_accept_sym(p, ";");
            sw_lv_store_value(p, lv, value, line);
            if (p->class_init_mask_slot && lv.lv_mem && (!rootv || rootv == &p->vars[0])) {
                SwClass *cd = &p->classes[p->types[p->type_scope].ref];
                for (int i = 0; i < cd->nfields; i++)
                    if (cd->field_off[i] * 8 == lv.lv_byte_off && cd->fields[i].type == lv.type)
                        sw_initialized_field(p, i);
            }
            goto assigned;
        }
        if (p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "^=") || !strcmp(p->lex.t.text, "&+=") || !strcmp(p->lex.t.text, "&-=") ||
             !strcmp(p->lex.t.text, "&*="))) {
            if (lv.type != SW_TYPE_INT && p->types[lv.type].kind != SW_T_UINT64)
                sw_die(tok.line, "wrapping assignment requires Int or UInt64");
            if (!lv.lv_mem && (!lv.lv_var || !lv.lv_var->is_var))
                sw_die(tok.line, "wrapping assignment requires a mutable variable");
            char op[] = {p->lex.t.text[0] == '^' ? '^' : p->lex.t.text[1], 0};
            sw_next(&p->lex);
            SwVal rhs = sw_convert(p, sw_expr(p, 1), lv.type, tok.line);
            sw_lv_store_value(p, lv, sw_binary(p, lv, op, rhs, tok.line), tok.line);
            (void)sw_accept_sym(p, ";");
            goto assigned;
        }
        if (p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
             !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/="))) {
            int line = p->lex.t.line;
            if (rootv && !saw_field && !saw_bang && !rootv->is_var)
                sw_die(line, "cannot assign to immutable value '%s'", tok.text);
            char op[4];
            cf_str_copy(op, sizeof(op), p->lex.t.text);
            sw_next(&p->lex);
            SwVal rhs = sw_expr(p, 1);
            (void)sw_accept_sym(p, ";");
            if (!strcmp(op, "+=") && lv.type >= 0 && p->types[lv.type].kind == SW_T_VALUE_ARRAY) {
                sw_lv_store_value(p, lv, sw_binary(p, lv, "+", rhs, line), line);
                goto assigned;
            }
            if (sw_is_string(p, lv.type)) {
                if (strcmp(op, "+=") != 0)
                    sw_die(line, "operator '%s' is not supported for String in the S7e subset", op);
                /* Substring shares the pointer/length layout and += copies its bytes. */
                if (rhs.type >= 0 && p->types[rhs.type].kind == SW_T_SUBSTRING) rhs.type = SW_TYPE_STRING;
                SwVal add = sw_convert(p, rhs, SW_TYPE_STRING, line);
                if (add.n != 2) sw_die(line, "malformed String value");
                SwVal sum = sw_string_concat(p, lv, add, line);
                sw_lv_store_value(p, lv, sum, line);
                goto assigned;
            }
            if (lv.type == SW_TYPE_DOUBLE || lv.type == SW_TYPE_FLOAT) {
                char binary[] = {op[0], 0};
                SwVal value = sw_convert(p, rhs, lv.type, line);
                sw_lv_store_value(p, lv, sw_binary(p, lv, binary, value, line), line);
                goto assigned;
            }
            if (lv.type == SW_TYPE_INT || (lv.type >= 0 && p->types[lv.type].kind == SW_T_INT64)) {
                uint16_t a = sw_int_wire(p, lv, op, line);
                SwVal rv = sw_convert(p, rhs, lv.type, line);
                uint16_t b = sw_int_wire(p, rv, op, line);
                SwVal result;
                memset(&result, 0, sizeof(result));
                result.type = lv.type;
                result.n = 1;
                if (!strcmp(op, "+="))
                    result.w[0] = sw_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else if (!strcmp(op, "-="))
                    result.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else if (!strcmp(op, "*="))
                    result.w[0] = sw_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                else
                    result.w[0] = sw_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                sw_lv_store_value(p, lv, result, line);
                goto assigned;
            }
            sw_die(line, "unsupported compound assignment for this type");
        }
        sw_die(tok.line, "expected assignment after lvalue");
assigned:
        if (missing != UINT32_MAX) {
            sw_cleanup_end(p, &scope, tok.line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, missing);
        }
        return;
    }
    /* Assignment (possibly to a nested/tuple field) or expression statement. */
    if (tok.kind == SW_ID) {
        SwSave array_save = {p->lex.pos, p->lex.line, p->lex.t};
        SwToken array_name = p->lex.t;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            SwVar *av = sw_find_var(p, array_name.text);
            if (av && !sw_is_struct(p, av->type) && p->types[av->type].kind != SW_T_VALUE_ARRAY) {
                if (p->types[av->type].kind != SW_T_DICT && !sw_is_array(p, av->type))
                    sw_die(array_name.line, "subscript requires an array value");
                int sline = p->lex.t.line;
                sw_next(&p->lex);
                SwVal index = sw_expr(p, 1);
                if (p->types[av->type].kind == SW_T_DICT && sw_accept_sym(p, ",")) {
                    sw_dict_default_modify(p, sw_read_var(p, av), index, sline);
                    return;
                }
                sw_expect_sym(p, "]");
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
                    sw_next(&p->lex);
                    SwType collection = p->types[av->type];
                    SwVal value = sw_typed_expr(p, collection.kind == SW_T_DICT ? collection.inner : SW_TYPE_INT);
                    (void)sw_accept_sym(p, ";");
                    if (p->types[av->type].kind == SW_T_DICT) {
                        sw_dict_access(p, sw_read_var(p, av), index, &value, sline);
                        return;
                    }
                    index = sw_convert(p, index, SW_TYPE_INT, sline);
                    value = sw_convert(p, value, SW_TYPE_INT, sline);
                    uint16_t iw = sw_int_wire(p, index, "array subscript", sline);
                    uint16_t vw = sw_int_wire(p, value, "array element", sline);
                    int capacity = p->types[av->type].inner;
                    sw_array_check_index(p, capacity, index, sline);
                    uint8_t aux = sw_mem_aux_i64();
                    uint16_t base = sw_read_slot(av->slots[0]);
                    uint16_t addr = sw_array_elem_addr(p, base, iw, sline);
                    sw_node(OP_MEM_ST, 0, aux, addr, WIRE_NONE, vw, 0);
                    return;
                }
                if (p->lex.t.kind == SW_SYM &&
                    (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
                     !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/=")))
                    sw_die(p->lex.t.line,
                           "array element compound assignment is not in the S6a subset");
            }
            p->lex.pos = array_save.pos;
            p->lex.line = array_save.line;
            p->lex.t = array_save.t;
        } else {
            p->lex.pos = array_save.pos;
            p->lex.line = array_save.line;
            p->lex.t = array_save.t;
        }
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        SwToken name = p->lex.t;
        sw_next(&p->lex);
        char path[SW_MAX_FIELDS][48];
        int path_n = 0;
        int path_line = name.line;
        int ok = 1;
        while (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            path_line = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT) { ok = 0; break; }
            if (path_n == SW_MAX_FIELDS) { ok = 0; break; }
            cf_str_copy(path[path_n], sizeof(path[0]), p->lex.t.text);
            path_n++;
            sw_next(&p->lex);
        }
        if (ok && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "=")) {
            sw_next(&p->lex);
            if (path_n == 1 && !strcmp(path[0], "dateDecodingStrategy")) {
                SwVar *decoder = sw_var(p, name.text, name.line);
                if (decoder->type >= 0 && p->types[decoder->type].kind == SW_T_JSON_DECODER) {
                    sw_json_date_strategy(p, sw_read_var(p, decoder), path_line);
                    (void)sw_accept_sym(p, ";");
                    return;
                }
            }
            if (path_n == 1 && (!strcmp(path[0], "dateEncodingStrategy") || !strcmp(path[0], "outputFormatting"))) {
                SwVar *encoder = sw_var(p, name.text, name.line);
                if (encoder->type >= 0 && p->types[encoder->type].kind == SW_T_JSON_ENCODER) {
                    SwVal target = sw_read_var(p, encoder);
                    if (!strcmp(path[0], "outputFormatting")) {
                        int options = sw_json_options(p, 1, 1, path_line);
                        sw_node(OP_MEM_ST, 0, MEM_I64, target.w[0], WIRE_NONE, sw_const(options), 8);
                    } else sw_json_date_strategy(p, target, path_line);
                    (void)sw_accept_sym(p, ";");
                    return;
                }
            }
            SwVar *v = sw_var(p, name.text, name.line);
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_URL_REQUEST &&
                sw_objc_kind(SW_T_URL_REQUEST)) {
                if (!v->is_var) sw_die(path_line, "URLRequest mutation requires a variable");
                sw_request_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_SESSION_CONFIGURATION) {
                sw_session_config_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_CA_LAYER) {
                sw_layer_property(p, sw_read_var(p, v), path[0], 1, path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            int property = path_n != 1 ? -1 : !strcmp(path[0], "frame") ? SW_FRAME :
                           !strcmp(path[0], "isHidden") ? SW_HIDDEN : !strcmp(path[0], "isEnabled") ? SW_ENABLED : -1;
            SwClass *view = sw_is_class(p, v->type) ? &p->classes[p->types[v->type].ref] : NULL;
            int native = view && view->view_dealloc && !view->appkit_controller ? view->view_base : v->type;
            if (property >= 0 && native >= 0 && p->types[native].kind == SW_T_NS_VIEW &&
                (property != SW_ENABLED || p->types[native].ref == 4)) {
                sw_view_property_set(p, sw_read_var(p, v), property, path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_NS_WINDOW &&
                (!strcmp(path[0], "level") || !strcmp(path[0], "styleMask"))) {
                sw_window_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_NS_PATH && !strcmp(path[0], "lineWidth")) {
                sw_path_width(p, sw_read_var(p, v), path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_NS_ALERT) {
                sw_alert_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_MTL_DESCRIPTOR) {
                sw_texture_descriptor_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_NOTIFICATION_CONTENT) {
                sw_notification_set(p, sw_read_var(p, v), path[0], path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_DATE_FORMATTER &&
                p->types[v->type].ref && !strcmp(path[0], "formatOptions")) {
                SwVal value = sw_iso_options(p, path_line);
                sw_formatter_set(p, sw_read_var(p, v), path[0], value, path_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            int expected = v->type;
            for (int i = 0; i < path_n; i++) {
                if (sw_is_struct(p, expected)) {
                    SwStruct *sd = &p->structs[p->types[expected].ref];
                    int fi = sw_struct_field_index(sd, path[i]);
                    expected = fi < 0 ? SW_TYPE_INVALID : sd->fields[fi].type;
                } else if (sw_is_class(p, expected)) {
                    SwClass *cd = &p->classes[p->types[expected].ref];
                    int fi = sw_class_field_index(cd, path[i]);
                    expected = fi < 0 ? SW_TYPE_INVALID : cd->fields[fi].type;
                    if (fi < 0 && i + 1 == path_n) {
                        int mi = sw_class_method_index(cd, path[i]);
                        if (mi >= 0 && cd->methods[mi].setter_core) expected = cd->methods[mi].ret_type;
                    }
                } else {
                    expected = SW_TYPE_INVALID;
                    break;
                }
            }
            SwVal value = sw_typed_expr(p, expected);
            (void)sw_accept_sym(p, ";");
            if (v->is_pending)
                sw_die(name.line, "cannot assign to async let value '%s'", v->name);
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_CALENDAR &&
                !strcmp(path[0], "timeZone")) {
                if (!v->is_var) sw_die(path_line, "cannot change an immutable calendar");
                SwVal cal = sw_read_var(p, v);
                sw_store_binding(p, cal, sw_calendar_zone(p, cal, value, path_line), path_line);
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_DATE_FORMATTER) {
                sw_formatter_set(p, sw_read_var(p, v), path[0], value, path_line);
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_URL_COMPONENTS) {
                if (!v->is_var) sw_die(path_line, "cannot change immutable URL components");
                SwVal target = sw_read_var(p, v);
                sw_store_binding(p, target, sw_components_set(p, target, path[0], value, path_line), path_line);
                return;
            }
            if (path_n == 1 && !strcmp(path[0], "delegate") && v->type >= 0 &&
                (p->types[v->type].kind == SW_T_URL_DATA_TASK || p->types[v->type].kind == SW_T_URL_TASK)) {
                sw_task_delegate_set(p, sw_read_var(p, v), value, path_line);
                return;
            }
            if (path_n == 1 && v->type >= 0 && p->types[v->type].kind == SW_T_PROCESS) {
                sw_process_set(p, sw_read_var(p, v), path[0], value, path_line);
                return;
            }
            if (sw_is_string(p, v->type) || (v->type >= 0 && p->types[v->type].kind == SW_T_NSSTRING)) {
                if (path_n != 0)
                    sw_die(path_line, "String members are not assignable in S7a");
                value = sw_convert(p, value, v->type, path_line);
                if (value.n != 2)
                    sw_die(path_line, "malformed String value");
                sw_string_store(p, v, value, path_line);
                return;
            }
            if (sw_is_array(p, v->type)) {
                if (path_n != 0)
                    sw_die(path_line, "array members are not assignable in S6a");
                value = sw_convert(p, value, v->type, path_line);
                sw_array_store(p, v, value, path_line);
                return;
            }
            if (sw_optional_aggregate_leaf(p, v->type) >= 0) {
                if (path_n != 0)
                    sw_die(path_line, "optional members are not assignable");
                sw_store_optional_aggregate(p, v, value, path_line);
                return;
            }
            if (p->in_value_method && !p->in_mutating_method &&
                !strcmp(name.text, "self") &&
                (sw_is_struct(p, v->type) || sw_is_enum(p, v->type)))
                sw_die(path_line,
                       "mutating self in struct/enum methods requires 'mutating'");
            if (sw_is_protocol(p, v->type)) {
                SwProtocol *pr = &p->protocols[p->types[v->type].ref];
                if (path_n == 0) {
                    value = sw_convert(p, value, v->type, path_line);
                    if (value.n != 2)
                        sw_die(path_line, "assigned protocol value has the wrong shape");
                    for (int j = 0; j < 2; j++)
                        sw_write_slot(v->slots[j], value.w[j]);
                    return;
                }
                if (path_n == 1) {
                    int pi = sw_protocol_prop_index(pr, path[0]);
                    if (pi < 0)
                        sw_die(path_line, "protocol '%s' has no property '%s'",
                               pr->name, path[0]);
                    SwProtoProp *prop = &pr->props[pi];
                    if (!prop->is_settable)
                        sw_die(path_line, "protocol property '%s.%s' is get-only",
                               pr->name, prop->name);
                    value = sw_convert(p, value, prop->type, path_line);
                    if (value.n != sw_type_nvals(p, prop->type))
                        sw_die(path_line, "assigned protocol property has the wrong shape");
                    SwVal receiver;
                    memset(&receiver, 0, sizeof(receiver));
                    receiver.type = v->type;
                    receiver.n = 2;
                    receiver.w[0] = sw_read_slot(v->slots[0]);
                    receiver.w[1] = sw_read_slot(v->slots[1]);
                    receiver.lv_var = v;
                    receiver.lv_off = 0;
                    uint16_t new_ptr = sw_proto_set_property(p, pr, prop, receiver,
                                                             value, path_line);
                    sw_write_slot(v->slots[0], receiver.w[0]);
                    sw_write_slot(v->slots[1], new_ptr);
                    return;
                }
                sw_die(path_line,
                       "nested protocol property assignment is not in the S4c subset");
            }
            if (sw_is_actor(p, v->type) && path_n > 0) {
                if (!p->in_actor_method || v != &p->vars[0])
                    sw_die(path_line, "actor fields are isolated; mutate them only inside actor methods");
                SwActor *ac = &p->actors[p->types[v->type].ref];
                int off = 0, weak = 0;
                int cur_type = v->type;
                for (int i = 0; i < path_n; i++) {
                    if (i == 0) {
                        int fi = sw_actor_field_index(ac, path[i]);
                        if (fi < 0)
                            sw_die(path_line, "actor '%s' has no field '%s'",
                                   ac->name, path[i]);
                        if (ac->nonisolated[fi]) {
                            uint64_t bit = UINT64_C(1) << fi;
                            if (!(p->pending_shared_fields & bit) || path_n != 1)
                                sw_die(path_line, "cannot assign to nonisolated let '%s'", path[i]);
                            value = sw_convert(p, value, ac->fields[fi].type, path_line);
                            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_glob_addr(ac->shared_off[fi]),
                                    WIRE_NONE, value.w[0], p->actor_self_id * 8);
                            p->pending_shared_fields &= ~bit;
                            return;
                        }
                        v = &ac->inst[p->actor_self_id].state[fi];
                        cur_type = ac->fields[fi].type;
                    } else if (sw_is_struct(p, cur_type)) {
                        SwStruct *sd = &p->structs[p->types[cur_type].ref];
                        int fi = sw_struct_field_index(sd, path[i]);
                        if (fi < 0)
                            sw_die(path_line, "struct '%s' has no field '%s'",
                                   sd->name, path[i]);
                        if (!sw_struct_setter_visible(p, sd, fi, path_line))
                            sw_die(path_line, "setter for '%s' is private", sd->fields[fi].name);
                        weak = sd->fields[fi].is_weak;
                        off += sd->field_off[fi];
                        cur_type = sd->fields[fi].type;
                    } else {
                        sw_die(path_line, "field assignment on a non-aggregate value");
                    }
                }
                value = sw_convert(p, value, cur_type, path_line);
                int vn = sw_type_nvals(p, cur_type);
                if (value.n != vn)
                    sw_die(path_line, "assigned value has the wrong shape");
                value = sw_copy_aggregate_field(p, value, cur_type, path_line);
                SwVal target = {.type = cur_type, .n = vn, .lv_var = v, .lv_off = off, .lv_weak = weak};
                sw_store_binding(p, target, value, path_line);
                return;
            }
            if (sw_is_class(p, v->type) && path_n > 0) {
                uint16_t base = sw_read_slot(v->slots[0]);
                int byte_off = 0, weak = 0;
                unsigned observer = 0;
                int cur_type = v->type;
                for (int i = 0; i < path_n; i++) {
                    if (sw_is_class(p, cur_type)) {
                        SwClass *cd = &p->classes[p->types[cur_type].ref];
                        sw_check_class_isolation(p, cd, path_line);
                        int fi = sw_class_field_index(cd, path[i]);
                        if (fi < 0 && i + 1 == path_n) {
                            int mi = sw_class_method_index(cd, path[i]);
                            if (mi >= 0 && cd->methods[mi].setter_core) {
                                SwFunc *getter = &cd->methods[mi];
                                SwVar *receiver = sw_find_var(p, "self");
                                if ((getter->private_set && (!receiver || receiver->type != cd->type_id)) ||
                                    (getter->setter_file && getter->setter_file != sw_source_file(path_line)))
                                    sw_die(path_line, "setter for '%s' is private", path[i]);
                                SwVal arg = sw_convert(p, value, getter->ret_type, path_line);
                                uint16_t args[MAX_CALL_ARGS] = {base};
                                unsigned n = sw_value_args(p, &arg, args + 1, path_line);
                                sw_call_raw(p, getter->setter_core, args, n + 1, path_line);
                                return;
                            }
                        }
                        if (fi < 0)
                            sw_die(path_line, "class '%s' has no field '%s'",
                                   cd->name, path[i]);
                        if (!sw_class_setter_visible(p, cd, fi, path_line) &&
                            (i + 1 == path_n || !sw_is_class(p, cd->fields[fi].type)))
                            sw_die(path_line, "setter for '%s' is private", path[i]);
                        if (i + 1 == path_n && !(p->class_init_core == p->core && v == &p->vars[0] && !i))
                            observer = cd->did_set[fi];
                        weak = cd->fields[fi].is_weak || cd->fields[fi].unsafe_unowned;
                        byte_off += cd->field_off[fi] * 8;
                        cur_type = cd->fields[fi].type;
                        if (i + 1 < path_n && sw_is_class(p, cur_type)) {
                            uint8_t aux = sw_mem_aux_i64();
                            base = sw_node(OP_MEM_LD, FLAG_PURE, aux, base,
                                           WIRE_NONE, WIRE_NONE, byte_off);
                            byte_off = 0;
                        }
                    } else if (sw_is_struct(p, cur_type)) {
                        SwStruct *sd = &p->structs[p->types[cur_type].ref];
                        int fi = sw_struct_field_index(sd, path[i]);
                        if (fi < 0)
                            sw_die(path_line, "struct '%s' has no field '%s'",
                                   sd->name, path[i]);
                        if (!sw_struct_setter_visible(p, sd, fi, path_line))
                            sw_die(path_line, "setter for '%s' is private", sd->fields[fi].name);
                        weak = sd->fields[fi].is_weak;
                        byte_off += sd->field_off[fi] * 8;
                        cur_type = sd->fields[fi].type;
                        if (i + 1 < path_n && sw_is_class(p, cur_type)) {
                            uint8_t aux = sw_mem_aux_i64();
                            base = sw_node(OP_MEM_LD, FLAG_PURE, aux, base,
                                           WIRE_NONE, WIRE_NONE, byte_off);
                            byte_off = 0;
                        }
                    } else {
                        sw_die(path_line, "field assignment on a non-aggregate value");
                    }
                }
                value = sw_convert(p, value, cur_type, path_line);
                int vn = sw_type_nvals(p, cur_type);
                if (value.n != vn)
                    sw_die(path_line, "assigned value has the wrong shape");
                value = sw_copy_aggregate_field(p, value, cur_type, path_line);
                SwVal target = {.type = cur_type, .n = vn, .lv_mem = 1, .lv_weak = weak,
                                .lv_base = base, .lv_byte_off = byte_off, .class_observer = observer};
                sw_lv_store_wires(p, target, value, path_line);
                if (p->class_init_mask_slot && v == &p->vars[0] && path_n == 1)
                    sw_initialized_field(p, sw_class_field_index(&p->classes[p->types[v->type].ref], path[0]));
                return;
            }
            int off = 0, weak = 0;
            int cur_type = v->type;
            for (int i = 0; i < path_n; i++) {
                if (!sw_is_struct(p, cur_type))
                    sw_die(path_line, "field assignment on a non-aggregate value");
                SwStruct *sd = &p->structs[p->types[cur_type].ref];
                int fi = sw_struct_field_index(sd, path[i]);
                if (fi < 0)
                    sw_die(path_line, "struct '%s' has no field '%s'", sd->name, path[i]);
                if (!sw_struct_setter_visible(p, sd, fi, path_line))
                    sw_die(path_line, "setter for '%s' is private", sd->fields[fi].name);
                weak = sd->fields[fi].is_weak;
                off += sd->field_off[fi];
                cur_type = sd->fields[fi].type;
            }
            value = sw_convert(p, value, cur_type, path_line);
            int vn = sw_type_nvals(p, cur_type);
            if (value.n != vn)
                sw_die(path_line, "assigned value has the wrong shape");
            value = sw_copy_aggregate_field(p, value, cur_type, path_line);
            SwVal target = {.type = cur_type, .n = vn, .lv_var = v, .lv_off = off, .lv_weak = weak};
            sw_lv_store_wires(p, target, value, path_line);
            return;
        }
        if (ok && p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "+=") || !strcmp(p->lex.t.text, "-=") ||
             !strcmp(p->lex.t.text, "*=") || !strcmp(p->lex.t.text, "/="))) {
            int op_line = p->lex.t.line;
            const char *op = p->lex.t.text;
            if (path_n > 0)
                sw_die(op_line,
                       "compound assignment on a field is not in the S10b subset");
            SwVar *sv = sw_find_var(p, name.text);
            if (sv && !strcmp(op, "+=") && sv->type >= 0 && p->types[sv->type].kind == SW_T_VALUE_ARRAY) {
                if (!sv->is_var || sv->is_pending) sw_die(op_line, "append requires mutable storage");
                sw_next(&p->lex);
                SwVal rhs = sw_typed_expr(p, sv->type);
                SwVal cur = sw_read_var(p, sv);
                sw_lv_store_value(p, cur, sw_binary(p, cur, "+", rhs, op_line), op_line);
                (void)sw_accept_sym(p, ";");
                return;
            }
            if (sv && sw_is_string(p, sv->type)) {
                if (path_n != 0)
                    sw_die(op_line,
                           "String members are not assignable in S7a");
                if (strcmp(op, "+=") != 0)
                    sw_die(op_line,
                           "operator '%s' is not supported for String in the S7e subset",
                           op);
                sw_next(&p->lex);
                SwVal rhs = sw_expr(p, 1);
                (void)sw_accept_sym(p, ";");
                if (sv->is_pending)
                    sw_die(name.line,
                           "cannot assign to async let value '%s'", sv->name);
                SwVal cur = sw_read_var(p, sv);
                SwVal add = sw_convert(p, rhs, sv->type, op_line);
                if (add.n != 2) sw_die(op_line, "malformed String value");
                SwVal sum = sw_string_concat(p, cur, add, op_line);
                sw_string_store(p, sv, sum, op_line);
                return;
            }
        }
        p->lex.pos = save.pos;
        p->lex.line = save.line;
        p->lex.t = save.t;
    }
    SwVal value = implicit_return ? sw_typed_expr(p, sw_return_context(p)) : sw_expr(p, 1);
    (void)sw_accept_sym(p, ";");
    if (implicit_return && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}")) {
        if (p->transform && p->transform->core == p->core)
            sw_transform_return(p, p->transform, value, p->transform->type, tok.line);
        else sw_emit_return(p, 1, value, tok.line);
    }
}

