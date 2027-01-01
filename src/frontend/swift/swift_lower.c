#include "swift_internal.h"



uint16_t sw_node(uint8_t op, uint8_t flags, uint8_t aux,
                        uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        sw_die(0, "netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}



uint16_t sw_const(int64_t value) {
    return sw_node(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                   WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(value));
}



/* AUDIT[BLACK] SWIFT-07 (source): global __cf_swift_retbuf races across actors/Tasks */
void sw_ensure_retbuf(SwiftParser *p) {
    if (p->retbuf_ready) return;
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    uint32_t size = SW_RETBUF_WORDS * 8u;
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        sw_die(0, "return buffer exceeds the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_I64}, .data_off = off,
                     .byte_size = size, .is_static = true, .alignment = 8,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "__cf_swift_retbuf");
    g_cf.data_used += size;
    p->retbuf_off = off;
    p->retbuf_ready = 1;
}



uint16_t sw_retbuf_addr(SwiftParser *p) {
    sw_ensure_retbuf(p);
    return sw_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                   WIRE_NONE, (int32_t)p->retbuf_off);
}



void sw_ensure_arena(SwiftParser *p) {
    if (p->arena_ready) return;
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    uint32_t size = 8u + (uint32_t)SW_ARENA_WORDS * 8u;
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        sw_die(0, "object arena exceeds the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_I64}, .data_off = off,
                     .byte_size = size, .is_static = true, .alignment = 8,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "__cf_swift_arena");
    g_cf.data_used += size;
    p->arena_off = off;
    p->arena_ready = 1;
}



uint8_t sw_mem_aux_i64(void) {
    return (uint8_t)(MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE);
}



/* AUDIT[RED] SWIFT-10 (source): 512-word global bump arena never frees on deinit (SIGTRAP) */
uint16_t sw_alloc_words(SwiftParser *p, int words, const char *what, int line) {
    sw_ensure_arena(p);
    if (words < 1) words = 1;
    if (words > SW_ARENA_WORDS)
        sw_die(line, "%s is larger than the object arena", what);
    uint16_t args[3] = {
        sw_glob_addr(p->arena_off),
        sw_const(words * 8),
        sw_const(SW_ARENA_WORDS * 8)
    };
    uint16_t obj = sw_cap_call_checked(p, CF_RT_CAP_POOL8_ALLOC, args, 3, line);
    uint16_t fill[3] = { obj, sw_const(words), sw_const(0) };
    (void)sw_cap_call(p, CF_RT_CAP_BLOCK_FILL8, fill, 3, line);
    return obj;
}



/* AUDIT[BLACK] SWIFT-01 (verified): static global __cf_swift_array per site clobbered by recursion */
uint32_t sw_array_alloc_site(SwiftParser *p, int capacity,
                                    const char *what, int line) {
    if (capacity < 1 || capacity > SW_MAX_ARRAY)
        sw_die(line, "%s exceeds the %d-element array limit", what,
               SW_MAX_ARRAY);
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_array_%d", p->array_site_count++);
    return sw_global_alloc(p, name, (uint32_t)capacity * 8u, 8,
                           (CType){.base = TY_I64});
}



uint16_t sw_array_elem_addr(SwiftParser *p, uint16_t base,
                                   uint16_t index, int line) {
    (void)p;
    (void)line;
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, index, WIRE_NONE,
                             WIRE_NONE, 0);
    cf_ir_set_node_bits(bytes, 64, true);
    uint16_t addr = sw_node(OP_ADD, FLAG_PURE, 0, base, bytes, WIRE_NONE, 0);
    cf_ir_set_node_bits(addr, 64, true);
    return addr;
}



void sw_array_copy(SwiftParser *p, uint16_t dest, uint16_t src,
                          int capacity, int line) {
    if (capacity > 4) {
        uint16_t args[3] = { dest, src, sw_const(capacity) };
        (void)sw_cap_call(p, CF_RT_CAP_BLOCK_COPY8, args, 3, line);
        return;
    }
    uint8_t aux = sw_mem_aux_i64();
    for (int i = 0; i < capacity; i++) {
        uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, aux, src, WIRE_NONE,
                                WIRE_NONE, i * 8);
        sw_node(OP_MEM_ST, 0, aux, dest, WIRE_NONE, word, i * 8);
    }
}



int sw_const_eval(uint16_t wire, long long *out, int depth) {
    if (wire == WIRE_NONE || depth > 8) return 0;
    Node *n = &g_cf.nodes[wire];
    if (n->op == OP_CONST) {
        *out = g_cf.consts[n->imm];
        return 1;
    }
    long long a, b;
    if (n->op == OP_ADD && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a + b;
        return 1;
    }
    if (n->op == OP_SUB && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a - b;
        return 1;
    }
    if (n->op == OP_MUL && sw_const_eval(n->in0, &a, depth + 1) &&
        sw_const_eval(n->in1, &b, depth + 1)) {
        *out = a * b;
        return 1;
    }
    if (n->op == OP_SHL_IMM && sw_const_eval(n->in0, &a, depth + 1)) {
        *out = a << (n->aux & 0x3F);
        return 1;
    }
    return 0;
}



void sw_array_check_index(SwiftParser *p, int capacity, SwVal index,
                                 int line) {
    (void)p;
    if (capacity <= 0) return;
    long long value;
    if (!sw_const_eval(index.w[0], &value, 0)) return;
    if (value < 0 || value >= capacity)
        sw_die(line,
               "constant array index %lld is out of bounds for capacity %d",
               value, capacity);
}



uint16_t sw_alloc_object(SwiftParser *p, SwClass *cd, int line) {
    /* Keep field offsets stable. The trailing word owns the temporary
     * reference until its enclosing statement finishes. */
    int managed = cd->deinit.name[0] != 0;
    if (cd->view_dealloc) return sw_view_instance(p, cd, line);
    uint16_t obj = cd->nsobject ? sw_objc_instance(p, cd, line)
                                : sw_alloc_words(p, cd->total_nvals + managed + (managed && p->weak_captures), cd->name, line);
    if (cd->class_tag)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, sw_const(cd->type_id), (cd->class_tag - 1) * 8);
    if (managed)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, sw_const(1), cd->total_nvals * 8);
    return obj;
}



/* The return buffer carries the result, then inout payloads in call order. */
SwVal sw_take_call_result(SwiftParser *p, uint16_t call, int ret_type,
                          SwBorrow *borrowed, unsigned nborrow) {
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = ret_type;
    int nret = sw_type_nvals(p, ret_type);
    if (nret > 1 || nborrow > 0) {
        r.n = nret;
        sw_ensure_retbuf(p);
        uint8_t aux = MEM_AUX(MEM_I64, 0) | MEM_AUX_RESULT;
        for (int i = 0; i < nret; i++)
            r.w[i] = sw_node(OP_MEM_LD, FLAG_PURE, aux, call, WIRE_NONE,
                             WIRE_NONE, (int32_t)(i * 8));
        int offset = nret;
        for (unsigned k = 0; k < nborrow; k++) {
            SwBorrow b = borrowed[k];
            int first = sw_is_array(p, b.type) ? 1 : 0;
            for (int j = first; j < b.width; j++) {
                uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, aux, call,
                                        WIRE_NONE, WIRE_NONE, offset++ * 8);
                sw_write_slot(b.root->slots[b.offset + j], word);
            }
        }
    } else {
        r.n = nret;
        r.w[0] = call;
    }
    return r;
}

SwVal sw_call_target(SwiftParser *p, unsigned core, uint16_t target,
                            const uint16_t *flat, unsigned nf, int ret_type,
                            SwBorrow *borrowed, unsigned nborrow, int line) {
    if (nf > MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
    for (unsigned i = 0; i < nf; i++) {
        uint16_t arg = sw_node(OP_ARG, 0, (uint8_t)i, flat[i], WIRE_NONE,
                               WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    int indirect = target != WIRE_NONE;
    uint16_t call = sw_node(indirect ? OP_CALL_IND : OP_CORE_CALL, 0, (uint8_t)nf,
                            target, WIRE_NONE, WIRE_NONE, indirect ? 1 : (int32_t)core);
    if (indirect) g_cf.nodes[call].next = 0;
    p->core->has_calls = true;
    SwVal r = sw_take_call_result(p, call, ret_type, borrowed, nborrow);
    sw_owned_result(p, r, line);
    return r;
}



SwVal sw_call_flat(SwiftParser *p, unsigned core, const uint16_t *flat,
                   unsigned nf, int ret_type, SwBorrow *borrowed, unsigned nborrow, int line) {
    return sw_call_target(p, core, WIRE_NONE, flat, nf, ret_type, borrowed, nborrow, line);
}

/* A native closure receives its environment last. Class methods receive
 * self first. Share one adapter for each flattened argument width and
 * forward the raw return word (including the aggregate return pointer). */
void sw_emit_method_thunks(SwiftParser *p) {
    IPCore *saved = p->core;
    for (unsigned n = 0; n < MAX_CALL_ARGS; n++) {
        unsigned id = p->method_thunks[n];
        if (!id) continue;
        IPCore *core = &g_cf.cores[id];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), "__swift_bound_method_%u", n);
        core->is_static = core->is_defined = true;
        core->ret_type = (CType){.base = TY_I64};
        core->num_params = n + 1;
        core->param_offset = cf_reserve_param_types(n + 1);
        for (unsigned i = 0; i <= n; i++) {
            g_cf.param_types[core->param_offset + i] = core->ret_type;
            (void)sw_new_slot(core);
        }
        p->core = core;
        core->start_node = g_cf.node_count;
        uint16_t env = sw_read_slot(n), args[MAX_CALL_ARGS];
        uint16_t method = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), env, WIRE_NONE, WIRE_NONE, 8);
        args[0] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), env, WIRE_NONE, WIRE_NONE, 16);
        for (unsigned i = 0; i < n; i++) args[i+1] = sw_read_slot(i);
        SwVal result = sw_call_target(p, 0, method, args, n + 1, SW_TYPE_INT, NULL, 0, 0);
        sw_node(OP_RET, 0, 0, result.w[0], WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    p->core = saved;
}

SwVal sw_call_callback_raw(SwiftParser *p, uint16_t target, SwVal arg, int result, int line, int native) {
    SwBorrow borrow = {arg.lv_var, arg.lv_off, arg.type, arg.n};
    SwVal r;
    if (native && arg.n < MAX_CALL_ARGS && !(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t thin = cf_new_label(line), done = cf_new_label(line);
        unsigned slot = sw_new_slot(p->core);
        uint16_t tagged = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, target, sw_const(0), WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, tagged, WIRE_NONE, WIRE_NONE, thin);
        uint16_t env = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), target, WIRE_NONE, 0);
        uint16_t code = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), env, WIRE_NONE, WIRE_NONE, 0);
        arg.w[arg.n] = env;
        sw_write_slot(slot, sw_call_target(p, 0, code, arg.w, arg.n + 1, SW_TYPE_INT, NULL, 0, line).w[0]);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, thin);
        sw_write_slot(slot, sw_call_target(p, 0, target, arg.w, arg.n, SW_TYPE_INT, NULL, 0, line).w[0]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        r = sw_take_call_result(p, sw_read_slot(slot), result, &borrow, arg.is_borrow);
        sw_owned_result(p, r, line);
    } else {
        r = sw_call_target(p, 0, target, arg.w, arg.n, result, &borrow, arg.is_borrow, line);
    }
    return r;
}

SwVal sw_call_callback(SwiftParser *p, uint16_t target, SwVal arg, int result, int line, int native) {
    SwVal r = sw_call_callback_raw(p, target, arg, result, line, native);
    r = sw_effect_result(p, r, p->try_mode, line);
    /* Generic callbacks can bind their successful Void result to T. */
    if (r.type == SW_TYPE_VOID && result >= 0 && p->types[result].kind == SW_T_EFFECT_RESULT &&
        p->types[p->types[result].inner].kind == SW_T_UNIT)
        r.type = p->types[result].inner;
    if (r.type >= 0) sw_detach_return(p, r.type, &r, line);
    return r;
}

uint16_t sw_call_raw(SwiftParser *p, unsigned core, const uint16_t *flat,
                            unsigned nf, int line) {
    if (nf > MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
    for (unsigned i = 0; i < nf; i++) {
        uint16_t arg = sw_node(OP_ARG, 0, (uint8_t)i, flat[i], WIRE_NONE,
                               WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = sw_node(OP_CORE_CALL, 0, (uint8_t)nf, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, (int32_t)core);
    p->core->has_calls = true;
    return call;
}



uint16_t sw_glob_addr(uint32_t off) {
    return sw_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                   WIRE_NONE, (int32_t)off);
}



uint32_t sw_global_alloc(SwiftParser *p, const char *name, uint32_t size,
                                uint32_t align, CType type) {
    (void)p;
    if (align < 4) align = 4;
    g_cf.data_used = (g_cf.data_used + align - 1u) & ~(align - 1u);
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        sw_die(0, "actor globals exceed the data arena");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = type, .data_off = off, .byte_size = size,
                     .is_static = true, .alignment = align, .has_init = true};
    snprintf(g->name, sizeof(g->name), "%s", name);
    g_cf.data_used += size;
    return off;
}



uint32_t sw_actor_mailbox_alloc(SwiftParser *p, const char *name,
                                       uint32_t depth) {
    uint32_t size = (4u + depth) * 4u;
    char gname[96];
    snprintf(gname, sizeof(gname), "__cf_sw_actor_%s", name);
    return sw_global_alloc(p, gname, size, 4, (CType){.base = TY_U32});
}



uint32_t sw_actor_reply_off(SwiftParser *p) {
    if (!p->actor_reply_ready) {
        p->actor_reply_off = sw_actor_mailbox_alloc(p, "reply", SW_REPLY_DEPTH);
        p->actor_reply_ready = 1;
    }
    return p->actor_reply_off;
}



uint32_t sw_actor_tid_off(SwiftParser *p) {
    if (!p->actor_tid_ready) {
        p->actor_tid_off = sw_global_alloc(p, "__cf_sw_actor_tid", 8, 8,
                                           (CType){.base = TY_U64});
        p->actor_tid_ready = 1;
    }
    return p->actor_tid_off;
}



int sw_cap_core(SwiftParser *p, CfRtCap cap) {
    if (p->cap_cores[cap] >= 0) return p->cap_cores[cap];
    CType ret;
    CType params[CF_RT_MAX_PARAMS];
    uint8_t nparams = 0;
    if (!cf_rt_cap_signature(cap, &ret, params, &nparams))
        sw_die(0, "runtime capability '%s' has no signature",
               cf_rt_cap_name(cap));
    if (g_cf.core_count >= MAX_CORES)
        sw_die(0, "too many functions for a runtime capability");
    int cid = (int)g_cf.core_count++;
    IPCore *c = &g_cf.cores[cid];
    cf_reset_core(c);
    snprintf(c->name, sizeof(c->name), "%s", cf_rt_cap_name(cap));
    c->ret_type = ret;
    c->num_params = nparams;
    c->param_offset = cf_reserve_param_types(nparams);
    for (uint8_t i = 0; i < nparams; i++)
        g_cf.param_types[c->param_offset + i] = params[i];
    static const char *const arg_names[CF_RT_MAX_PARAMS] = { "a0", "a1", "a2", "a3", "a4" };
    CfStr names[CF_RT_MAX_PARAMS];
    for (uint8_t i = 0; i < nparams; i++) names[i] = cf_str_cstr(arg_names[i]);
    c->body_param_offset = cf_save_body_params(names, nparams);
    c->is_defined = 1;
    c->state = CF_CORE_SYNTHESIZED;
    c->is_static = 1;
    for (uint8_t i = 0; i < nparams; i++) {
        cf_flop_count(c, 0);
        (void)cf_add_core_slot(c, (FlopSlot){0});
    }
    c->no_inline = cf_rt_cap_kind(cap) == CF_RT_KIND_PORT ||
                   cf_rt_cap_keep_call(cap);
    c->start_node = 0;
    c->end_node = 0;
    p->cap_cores[cap] = cid;
    p->cap_emitted[cap] = 0;
    return cid;
}



/* Capability bodies are emitted after all source cores so the node ranges of
 * the source functions stay contiguous, while a call can still reference a
 * capability core reserved on first use. */
void sw_emit_cap_bodies(SwiftParser *p) {
    for (int cap = CF_RT_CAP_NONE + 1; cap < CF_RT_CAP_COUNT; cap++) {
        int cid = p->cap_cores[cap];
        if (cid < 0 || p->cap_emitted[cap]) continue;
        IPCore *c = &g_cf.cores[cid];
        c->start_node = g_cf.node_count;
        cf_rt_cap_emit(c, (CfRtCap)cap);
        c->end_node = g_cf.node_count;
        sw_batch_boundary();
        p->cap_emitted[cap] = 1;
    }
}



uint16_t sw_cap_call(SwiftParser *p, CfRtCap cap, const uint16_t *args,
                            unsigned nargs, int line) {
    int cid = p->cap_cores[cap];
    if (cid < 0) cid = sw_cap_core(p, cap);
    SwVal r = sw_call_flat(p, (unsigned)cid, args, nargs, 0, NULL, 0, line);
    return r.w[0];
}



/* Runtime capacity failure: trap instead of continuing with a null or
 * out-of-arena pointer. The helper core returns 0 when full. */
uint16_t sw_cap_call_checked(SwiftParser *p, CfRtCap cap,
                                    const uint16_t *args, unsigned nargs,
                                    int line) {
    uint16_t v = sw_cap_call(p, cap, args, nargs, line);
    uint16_t bad = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v,
                           sw_const(0), WIRE_NONE, 0);
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, bad, WIRE_NONE, WIRE_NONE, (int32_t)ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ok);
    return v;
}



uint16_t sw_actor_norm(uint16_t value, uint8_t bits, bool uns) {
    if (value != WIRE_NONE) cf_ir_set_node_bits(value, bits, uns);
    return value;
}



void sw_actor_send_word(SwiftParser *p, uint32_t mbox_off,
                               uint16_t value, int line) {
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t word = sw_actor_norm(value, 32, true);
    uint16_t args[2] = { sw_glob_addr(mbox_off), word };
    uint16_t sent = sw_cap_call(p, CF_RT_CAP_ACTOR_SEND, args, 2, line);
    sw_node(OP_BRZ, 0, 0, sent, WIRE_NONE, WIRE_NONE, (int32_t)again);
}



uint16_t sw_actor_recv_word(SwiftParser *p, uint32_t mbox_off, int line) {
    sw_actor_wait_ready(p, mbox_off, line);
    uint16_t args[1] = { sw_glob_addr(mbox_off) };
    return sw_cap_call(p, CF_RT_CAP_ACTOR_RECV, args, 1, line);
}



void sw_actor_wait_ready(SwiftParser *p, uint32_t mbox_off, int line) {
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t args[1] = { sw_glob_addr(mbox_off) };
    uint16_t ready = sw_cap_call(p, CF_RT_CAP_ACTOR_READY, args, 1, line);
    sw_node(OP_BRZ, 0, 0, ready, WIRE_NONE, WIRE_NONE, (int32_t)again);
}



uint16_t sw_actor_low32(uint16_t wire) {
    uint16_t norm = sw_actor_norm(wire, 64, false);
    uint16_t w = sw_node(OP_AND, FLAG_PURE, 0, norm, sw_const(0xFFFFFFFFLL),
                         WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, true);
    return w;
}



uint16_t sw_actor_high32(uint16_t wire) {
    uint16_t norm = sw_actor_norm(wire, 64, false);
    uint16_t w = sw_node(OP_LSR_IMM, FLAG_PURE, 32, norm, WIRE_NONE,
                         WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, true);
    return w;
}



void sw_actor_send_int(SwiftParser *p, uint32_t mbox_off,
                              uint16_t value, int line) {
    sw_actor_send_word(p, mbox_off, sw_actor_low32(value), line);
    sw_actor_send_word(p, mbox_off, sw_actor_high32(value), line);
}



unsigned sw_actor_scratch(SwiftParser *p) {
    if (p->actor_scratch_core != p->core) {
        p->actor_scratch_slot = sw_new_slot(p->core);
        p->actor_scratch_core = p->core;
    }
    return p->actor_scratch_slot;
}



uint16_t sw_actor_recv_int(SwiftParser *p, uint32_t mbox_off, int line) {
    uint32_t start = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)start);
    uint16_t lo = sw_actor_recv_word(p, mbox_off, line);
    unsigned lo_slot = sw_actor_scratch(p);
    sw_write_slot(lo_slot, lo);
    uint32_t split = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)split);
    uint16_t hi = sw_actor_recv_word(p, mbox_off, line);
    uint16_t norm_hi = sw_actor_norm(hi, 64, true);
    uint16_t saved_lo = sw_read_slot(lo_slot);
    uint16_t shifted = sw_node(OP_SHL_IMM, FLAG_PURE, 32, norm_hi, WIRE_NONE,
                               WIRE_NONE, 0);
    cf_ir_set_node_bits(shifted, 64, true);
    uint16_t out = sw_node(OP_OR, FLAG_PURE, 0, sw_actor_low32(saved_lo), shifted,
                           WIRE_NONE, 0);
    cf_ir_set_node_bits(out, 64, false);
    return out;
}



/* Each pending slot owns its token until drained, including on loop
 * reuse. Only one blocking request can be outstanding, so it gets a
 * separate token. Zero marks an unused slot. */
void sw_actor_send_request(SwiftParser *p, uint32_t mbox_off,
                                  int method_id, uint16_t token,
                                  const uint16_t *flat, unsigned nargs,
                                  int line) {
    sw_actor_send_word(p, mbox_off, sw_const(method_id), line);
    sw_actor_send_word(p, mbox_off, token, line);
    for (unsigned i = 0; i < nargs; i++)
        sw_actor_send_int(p, mbox_off, flat[i], line);
}



uint16_t sw_actor_recv_token(SwiftParser *p, uint32_t mbox_off, int line) {
    uint16_t tok = sw_actor_recv_word(p, mbox_off, line);
    return sw_actor_norm(tok, 64, true);
}



void sw_actor_store_reply(SwiftParser *p, uint16_t token, uint16_t value) {
    for (int i = 0; i < p->pending_count; i++) {
        uint16_t slot_tok = sw_read_slot(p->pending_token_slot[i]);
        uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                              token, slot_tok, WIRE_NONE, 0);
        uint16_t old_result = sw_read_slot(p->pending_result_slot[i]);
        uint16_t new_result = sw_node(OP_MUX, FLAG_PURE, 0, value, old_result,
                                      eq, 0);
        sw_write_slot(p->pending_result_slot[i], new_result);
        uint16_t old_ready = sw_read_slot(p->pending_ready_slot[i]);
        uint16_t new_ready = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(1),
                                     old_ready, eq, 0);
        sw_write_slot(p->pending_ready_slot[i], new_ready);
    }
}



uint16_t sw_actor_await_token(SwiftParser *p, uint16_t want_token, int line) {
    unsigned result_slot = sw_new_slot(p->core);
    sw_write_slot(result_slot, sw_const(0));
    uint32_t again = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t tok = sw_actor_recv_token(p, sw_actor_reply_off(p), line);
    uint16_t val = sw_actor_recv_int(p, sw_actor_reply_off(p), line);
    sw_actor_store_reply(p, tok, val);
    uint16_t neq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                           tok, want_token, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neq, WIRE_NONE, WIRE_NONE, (int32_t)again);
    sw_write_slot(result_slot, val);
    return sw_read_slot(result_slot);
}



void sw_actor_wait_slot_if_pending(SwiftParser *p, int sid, int line) {
    uint32_t skip = cf_new_label(line);
    uint16_t tok = sw_read_slot(p->pending_token_slot[sid]);
    uint16_t has_tok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               tok, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, has_tok, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    uint16_t ready = sw_read_slot(p->pending_ready_slot[sid]);
    uint16_t done = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                            ready, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, done, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    (void)sw_actor_await_token(p, tok, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip);
}



SwVal sw_actor_await_pending(SwiftParser *p, SwVar *v, int line) {
    if (v->pending_id < 0 || v->pending_id >= p->pending_count)
        sw_die(line, "malformed async let value");
    int sid = v->pending_id;
    uint32_t skip = cf_new_label(line);
    uint16_t ready = sw_read_slot(p->pending_ready_slot[sid]);
    uint16_t is_ready = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                ready, sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, is_ready, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    uint16_t tok = sw_read_slot(p->pending_token_slot[sid]);
    (void)sw_actor_await_token(p, tok, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(p->pending_result_slot[sid]);
    return out;
}



int sw_extern_id(SwiftParser *p, const char *name, CType ret,
                        uint8_t nparams, const CType *params) {
    (void)p;
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        sw_die(0, "too many native symbols");
    unsigned id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    memset(e, 0, sizeof(*e));
    e->ret_type = ret;
    e->num_params = nparams;
    e->param_offset = cf_reserve_param_types(nparams);
    for (uint8_t i = 0; i < nparams; i++)
        g_cf.param_types[e->param_offset + i] = params[i];
    cf_str_terminate(e->name, cf_str_cstr(name));
    return (int)id;
}



uint16_t sw_extern_call(SwiftParser *p, const char *name, CType ret,
                               const uint16_t *args, uint8_t nparams,
                               const CType *ptypes, int line) {
    (void)line;
    return sw_call_import(p, sw_extern_id(p, name, ret, nparams, ptypes), args, nparams);
}

static int sw_import_fp_flags(CType t) {
    if (t.ptr_depth) return 0;
    if (t.base == TY_F32) return FLAG_FLOAT | FLAG_F32;
    return t.base == TY_F64 ? FLAG_FLOAT : 0;
}

uint16_t sw_call_import(SwiftParser *p, int eid, const uint16_t *args, uint8_t nparams) {
    const ExternFn *fn = &g_cf.externs[eid];
    uint8_t integer_index = 0, float_index = 0;
    for (uint8_t i = 0; i < nparams; i++) {
        int fp = 0;
        unsigned size = 8;
        if (i < fn->num_params) {
            CType t = g_cf.param_types[fn->param_offset + i];
            fp = sw_import_fp_flags(t);
            /* Darwin packs fixed arguments at their native width on the stack. */
            if (!ty_is_ptr_or_arr(t) && !ty_is_struct(t)) size = cf_type_size(t);
        }
        uint16_t an = sw_node(OP_ARG, fp, fp ? float_index++ : integer_index++,
                              args[i], WIRE_NONE, WIRE_NONE, size);
        g_cf.nodes[an].next = UINT16_MAX;
    }
    int fp = sw_import_fp_flags(fn->ret_type);
    uint16_t call = sw_node(OP_EXTERN_CALL, fp, nparams, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, eid);
    g_cf.nodes[call].next = 0;
    p->core->has_calls = true;
    return call;
}



unsigned sw_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        sw_die(0, "too many local slots in one function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}



uint16_t sw_read_slot(unsigned slot) {
    return sw_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)slot);
}



void sw_write_slot(unsigned slot, uint16_t value) {
    sw_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}



/* --- IR helpers ---------------------------------------------------------- */

int sw_printf(void) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (strcmp(g_cf.externs[i].name, "printf") == 0) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        sw_die(0, "too many native symbols");
    unsigned id = g_cf.extern_count++;
    CType format = {.base = TY_I8, .ptr_depth = 1};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 1,
                    .is_variadic = 1,
                    .param_offset = cf_reserve_param_types(1)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    g_cf.param_types[e->param_offset] = format;
    (void)format;
    return (int)id;
}



static void sw_emit_printf(SwiftParser *p, const char *text, const char *suffix,
                           uint16_t value) {
    int id = sw_printf();
    char fmt[512];
    int n = snprintf(fmt, sizeof(fmt), "%s%s", text, suffix);
    if (n < 0 || (size_t)n >= sizeof(fmt))
        sw_die(0, "print format string too long");
    uint32_t format = cf_store_literal(fmt, (size_t)n + 1);
    uint16_t address = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, (int32_t)format);
    uint16_t a0 = sw_node(OP_ARG, 0, 0, address, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t call;
    if (*suffix) {
        uint16_t a1 = sw_node(OP_ARG, 0, 1, value, WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a1].next = 0;
        call = sw_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        g_cf.nodes[call].next = 1;
    } else {
        call = sw_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        g_cf.nodes[call].next = 0;
    }
    p->core->has_calls = true;
}



void sw_print_text(SwiftParser *p, const char *text) {
    sw_emit_printf(p, text, "", WIRE_NONE);
}



/* S7b: string output goes through libc putchar natively, and the Verilog
 * backend turns the same call into a simulation-only $write("%c"). */
void sw_emit_putchar(SwiftParser *p, uint16_t value) {
    CType i32 = {.base = TY_I32};
    CType params[1];
    params[0] = i32;
    (void)sw_extern_call(p, "putchar", i32, &value, 1, params, 0);
}



void sw_print_value(SwiftParser *p, int type, SwVal value, int line) {
    if (type == SW_TYPE_VOID)
        sw_die(line, "cannot print a Void array method result");
    if (type < 0)
        sw_die(line, "cannot print an untyped optional value");
    int want = sw_type_nvals(p, type);
    if (value.n != want)
        sw_die(line, "print value has the wrong shape");
    SwType *t = &p->types[type];
    if (type == SW_TYPE_FLOAT) sw_die(line, "printing Float is unsupported");
    if (type == SW_TYPE_DOUBLE) sw_die(line, "printing Double is unsupported");
    if (t->kind == SW_T_INT || t->kind == SW_T_C_CHAR || t->kind == SW_T_UINT8 || t->kind == SW_T_INT64 || t->kind == SW_T_INT32 || t->kind == SW_T_UINT16 || t->kind == SW_T_UINT32 || t->kind == SW_T_UINT64) {
        sw_emit_printf(p, "", t->kind == SW_T_UINT64 ? "%llu" : "%lld", value.w[0]);
        return;
    }
    if (t->kind == SW_T_UUID) {
        sw_print_value(p, SW_TYPE_STRING, sw_uuid_string(p, value, line), line);
        return;
    }
    if (t->kind == SW_T_TASK) sw_die(line, "cannot print a task handle");
    if (t->kind == SW_T_CONTINUATION) sw_die(line, "cannot print a continuation handle");
    if (t->kind == SW_T_UNIT) {
        sw_print_text(p, "()");
        return;
    }
    if (t->kind == SW_T_LOCK) sw_die(line, "cannot print an NSLock");
    if (t->kind == SW_T_CLASS)
        sw_die(line, "print of a class is not in the subset");
    if (t->kind == SW_T_ACTOR)
        sw_die(line, "print of an actor is not in the S5b subset");
    if (t->kind == SW_T_RANGE)
        sw_die(line, "print of a range is not in the S6c subset");
    if (t->kind == SW_T_ARRAY || t->kind == SW_T_DICT || t->kind == SW_T_VALUES || t->kind == SW_T_VALUE_ARRAY || t->kind == SW_T_SET) {
        sw_print_text(p, "[");
        if (t->kind == SW_T_DICT) {
            uint32_t nonempty = cf_new_label(line);
            sw_node(OP_BRNZ, 0, 0, value.w[1], WIRE_NONE, WIRE_NONE, nonempty);
            sw_print_text(p, ":");
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, nonempty);
        }
        unsigned i_slot = sw_new_slot(p->core);
        sw_write_slot(i_slot, sw_const(0));
        uint32_t loop = cf_new_label(line);
        uint32_t body = cf_new_label(line);
        uint32_t sep = cf_new_label(line);
        uint32_t after_sep = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        uint16_t i = sw_read_slot(i_slot);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                                value.w[1], WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        uint16_t nonzero = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, i,
                                   sw_const(0), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, nonzero, WIRE_NONE, WIRE_NONE, (int32_t)sep);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)after_sep);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sep);
        sw_print_text(p, ", ");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)after_sep);
        int key_words = (t->kind == SW_T_ARRAY || t->kind == SW_T_VALUE_ARRAY || t->kind == SW_T_SET) ? 0 : sw_type_nvals(p, t->ref);
        int elem = t->kind == SW_T_ARRAY ? SW_TYPE_INT : t->inner;
        int stride = key_words + sw_type_nvals(p, elem);
        uint16_t index = stride == 1 ? i :
            sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(stride), WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, value.w[0], index, line);
        for (int part = t->kind == SW_T_DICT ? 0 : 1; part < 2; part++) {
            int type_id = part ? elem : t->ref;
            int offset = part ? key_words : 0;
            SwVal item = {.type = type_id, .n = sw_type_nvals(p, type_id)};
            for (int j = 0; j < item.n; j++)
                item.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                                    WIRE_NONE, WIRE_NONE, (offset + j) * 8);
            if (sw_is_string(p, type_id)) sw_emit_putchar(p, sw_const('"'));
            sw_print_value(p, type_id, item, line);
            if (sw_is_string(p, type_id)) sw_emit_putchar(p, sw_const('"'));
            if (!part) sw_print_text(p, ": ");
        }
        sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                      WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_print_text(p, "]");
        return;
    }
    if (t->kind == SW_T_STRING || t->kind == SW_T_CHARACTER || t->kind == SW_T_SCALAR) {
        unsigned i_slot = sw_new_slot(p->core);
        sw_write_slot(i_slot, sw_const(0));
        uint32_t loop = cf_new_label(line);
        uint32_t body = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        uint16_t i = sw_read_slot(i_slot);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                                value.w[1], WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        uint16_t addr = sw_array_elem_addr(p, value.w[0], i, line);
        uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                              WIRE_NONE, WIRE_NONE, 0);
        sw_emit_putchar(p, ch);
        sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                      WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    if (t->kind == SW_T_PROTOCOL)
        sw_die(line, "print of a protocol value is not in the subset");
    if (t->kind == SW_T_BOOL) {
        uint32_t true_lbl = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, (int32_t)true_lbl);
        sw_print_text(p, "false");
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)true_lbl);
        sw_print_text(p, "true");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    if (t->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t->ref];
        if (sd->description_getter || sd->description_field) {
            sw_print_value(p, SW_TYPE_STRING, sw_stringify(p, value, line), line);
            return;
        }
        char head[96];
        if (sd->is_tuple) {
            sw_print_text(p, "(");
        } else {
            snprintf(head, sizeof(head), "%s(",
                     sd->display_name[0] ? sd->display_name : sd->name);
            sw_print_text(p, head);
        }
        for (int i = 0; i < sd->nfields; i++) {
            if (i > 0) sw_print_text(p, ", ");
            if (!sd->is_tuple || sw_is_id_start(sd->fields[i].name[0])) {
                char label[96];
                snprintf(label, sizeof(label), "%s: ", sd->fields[i].name);
                sw_print_text(p, label);
            }
            int ft = sd->fields[i].type;
            int fn = sw_type_nvals(p, ft);
            SwVal fv;
            memset(&fv, 0, sizeof(fv));
            fv.type = ft;
            fv.n = fn;
            for (int j = 0; j < fn; j++)
                fv.w[j] = value.w[sd->field_off[i] + j];
            if (sw_is_string(p, ft)) sw_print_text(p, "\"");
            sw_print_value(p, ft, fv, line);
            if (sw_is_string(p, ft)) sw_print_text(p, "\"");
        }
        sw_print_text(p, ")");
        return;
    }
    if (t->kind == SW_T_OPTIONAL) {
        int inner = t->inner;
        int inner_n = sw_type_nvals(p, inner);
        if (value.n != 1 + inner_n)
            sw_die(line, "malformed optional in print");
        uint32_t some = cf_new_label(line);
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, (int32_t)some);
        sw_print_text(p, "nil");
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)some);
        sw_print_text(p, "Optional(");
        SwVal payload;
        memset(&payload, 0, sizeof(payload));
        payload.type = inner;
        payload.n = inner_n;
        for (int i = 0; i < inner_n; i++) payload.w[i] = value.w[1 + i];
        if (sw_is_string(p, inner)) sw_print_text(p, "\"");
        sw_print_value(p, inner, payload, line);
        if (sw_is_string(p, inner)) sw_print_text(p, "\"");
        sw_print_text(p, ")");
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        return;
    }
    if (t->kind != SW_T_ENUM) sw_die(line, "cannot print this Swift type");
    /* Payload-free and payload enums print the case name and its values. */
    SwEnum *en = &p->enums[t->ref];
    if (en->emitting_print) sw_die(line, "printing recursive enum '%s' is unsupported", en->name);
    en->emitting_print = 1;
    uint32_t done = cf_new_label(line);
    for (int ci = 0; ci < en->ncases; ci++) {
        SwEnumCase *ec = &en->cases[ci];
        int last = ci == en->ncases - 1;
        uint32_t body = 0, next = 0;
        if (!last) {
            body = cf_new_label(line);
            next = cf_new_label(line);
            uint16_t cv = sw_const(ec->value);
            uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                   value.w[0], cv, WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)body);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
        }
        sw_print_text(p, ec->name);
        if (ec->nfields > 0) {
            sw_print_text(p, "(");
            for (int fi = 0; fi < ec->nfields; fi++) {
                if (fi > 0) sw_print_text(p, ", ");
                if (ec->field_names[fi][0]) {
                    char label[64];
                    snprintf(label, sizeof(label), "%s: ", ec->field_names[fi]);
                    sw_print_text(p, label);
                }
                int ft = ec->field_types[fi];
                int fn = sw_type_nvals(p, ft);
                SwVal fv;
                memset(&fv, 0, sizeof(fv));
                fv.type = ft;
                fv.n = fn;
                for (int j = 0; j < fn; j++)
                    fv.w[j] = value.w[1 + ec->field_off[fi] + j];
                if (sw_is_string(p, ft)) sw_print_text(p, "\"");
                sw_print_value(p, ft, fv, line);
                if (sw_is_string(p, ft)) sw_print_text(p, "\"");
            }
            sw_print_text(p, ")");
        }
        if (!last) {
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        }
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    en->emitting_print = 0;
}



/* S9a/S9b: detach a returned String or array from the callee's per-site
 * storage so repeated calls in one expression keep their own values. */
void sw_detach_return(SwiftParser *p, int ret_type, SwVal *r, int line) {
    if (sw_is_string(p, ret_type) || (ret_type >= 0 && p->types[ret_type].kind == SW_T_NSSTRING)) {
        if (r->n != 2) sw_die(line, "malformed String return");
        uint32_t off = sw_string_alloc_site(p, p->string_limit, "string return",
                                            line);
        uint16_t dst = sw_glob_addr(off);
        dst = sw_string_buffer(p, dst, r->w[1], line);
        sw_array_copy_dynamic(p, dst, r->w[0], r->w[1], line);
        r->w[0] = dst;
    } else if (sw_is_array(p, ret_type)) {
        if (r->n != 2) sw_die(line, "malformed array return");
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array return",
                                           line);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, r->w[0], r->w[1], line);
        r->w[0] = dst;
    } else {
        int leaf = sw_optional_aggregate_leaf(p, ret_type);
        if (leaf < 0) return;
        int n = sw_type_nvals(p, ret_type);
        if (r->n != n) sw_die(line, "malformed optional aggregate return");
        uint32_t off = sw_is_string(p, leaf)
            ? sw_string_alloc_site(p, p->string_limit, "optional string return", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "optional array return", line);
        uint16_t count = sw_optional_safe_count_wires(p, ret_type, *r, line);
        uint16_t dst = sw_glob_addr(off);
        if (sw_is_string(p, leaf)) dst = sw_string_buffer(p, dst, count, line);
        sw_array_copy_dynamic(p, dst, r->w[n - 2], count, line);
        r->w[n - 2] = dst;
        r->w[n - 1] = count;
    }
}



SwVal sw_noop_value(SwiftParser *p, int type, int line) {
    int param = p->types[type].ref;
    int width = param ? sw_type_nvals(p, param - 1) : 0;
    if (width > MAX_CALL_ARGS) sw_die(line, "callback argument exceeds the wire limit");
    if (!p->pending_noop[type].line) sw_die(line, "missing empty callback implementation");
    /* Reserve only used widths. Emit after all callers to avoid inserting
     * callback nodes in the middle of a function containing a closure. */
    if (!p->empty_callback_core[width]) {
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many function cores");
        p->empty_callback_core[width] = g_cf.core_count++;
    }
    uint16_t address = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, p->empty_callback_core[width]);
    return (SwVal){.type = type, .n = 1, .w = {address}};
}

SwVal sw_default_argument(SwiftParser *p, SwFunc *f, int index, int line) {
    int type = f->ptypes[index];
    if (p->types[type].kind == SW_T_UINT64) return sw_dispatch_uptime(p, line);
    if (p->types[type].kind == SW_T_CALENDAR) return sw_current_calendar(p, line);
    if (p->types[type].kind == SW_T_DATE) return sw_date_now(p, line);
    if (p->types[type].kind == SW_T_UUID) return sw_make_uuid(p, line);
    if (f->enum_literal_mask & (1u << index)) {
        SwLexer saved = p->lex;
        p->lex.pos = (int)f->default_int[index];
        p->lex.line = line;
        sw_next(&p->lex);
        int inner = sw_is_optional(p, type) ? p->types[type].inner : type;
        SwEnum *en = &p->enums[p->types[inner].ref];
        if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
        sw_expect_sym(p, ".");
        int ci = sw_enum_case_index(p, en, p->lex.t.text, line);
        sw_next(&p->lex);
        sw_nest_enter(p, line);
        SwVal result = sw_enum_value(p, en, ci, line);
        sw_nest_leave(p);
        p->lex = saved;
        return sw_convert(p, result, type, line);
    }
    if (sw_is_enum(p, type)) {
        SwVal value = {.type = type, .n = sw_type_nvals(p, type), .w = {sw_const(f->default_int[index])}};
        for (int i = 1; i < value.n; i++) value.w[i] = sw_const(0);
        return value;
    }
    if (sw_is_actor(p, type))
        return sw_actor_instance(p, &p->actors[p->types[type].ref], (int)f->default_int[index], line);
    if (p->types[type].kind == SW_T_URL) {
        SwLexer saved = p->lex;
        p->lex.pos = (int)f->default_int[index];
        p->lex.line = line;
        sw_next(&p->lex);
        SwVal value = sw_file_url(p, line);
        p->lex = saved;
        return value;
    }
    if (p->types[type].kind == SW_T_FILE_MANAGER || p->types[type].kind == SW_T_URL_SESSION)
        return (SwVal){.type = type, .n = 1, .w = {sw_system_singleton(p, p->types[type].kind, line)}};
    if (sw_is_struct(p, type)) {
        int position = (int)f->default_int[index];
        if (position < 0) return sw_static_value(p, &p->static_lets[-1 - position], line);
        return sw_default_struct(p, type, position, line);
    }
    if (p->types[type].kind == SW_T_DICT && f->default_int[index])
        return sw_process_environment(p, line);
    if (p->types[type].kind == SW_T_SET && f->default_int[index])
        return sw_static_value(p, &p->static_lets[f->default_int[index] - 1], line);
    if (p->types[type].kind == SW_T_SET || p->types[type].kind == SW_T_DICT)
        return (SwVal){.type = type, .n = 2, .w = {sw_const(0), sw_const(0)}};
    if (sw_is_array(p, type) || p->types[type].kind == SW_T_VALUE_ARRAY) {
        int binding = (int)f->default_int[index];
        if (binding) return sw_static_value(p, &p->static_lets[binding - 1], line);
        return (SwVal){.type = type, .n = 2, .w = {sw_const(0), sw_const(0)}};
    }
    if (type == SW_TYPE_STRING) {
        if (f->default_int[index] < 0)
            return sw_static_value(p, &p->static_lets[-1 - f->default_int[index]], line);
        if (!f->default_int[index]) return sw_current_directory(p, line);
        int fallback = (int)(f->default_int[index] >> 32);
        SwLexer literal = p->lex;
        literal.pos = (int)f->default_int[index];
        literal.line = line;
        sw_next(&literal);
        if (literal.t.kind != SW_STR || literal.t.interp) sw_die(line, "invalid string default");
        SwVal key = sw_literal_value(p, &literal.t, line);
        if (!fallback) return key;
        SwVal other = sw_static_value(p, &p->static_lets[fallback - 1], line);
        return sw_environment_string(p, key, other, line);
    }
    if (type == SW_TYPE_INT || type == SW_TYPE_BOOL || type == SW_TYPE_DOUBLE || p->types[type].kind == SW_T_DURATION)
        return (SwVal){.type = type, .n = 1, .w = {sw_const(f->default_int[index])}};
    if (p->types[type].kind == SW_T_CALLBACK) {
        if (f->default_int[index]) {
            uint16_t address = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                       WIRE_NONE, WIRE_NONE, f->default_int[index]);
            return (SwVal){.type = type, .n = 1, .w = {address}};
        }
        return sw_noop_value(p, type, line);
    }
    return sw_optional_none(p, type, line);
}

unsigned sw_fill_defaults(SwiftParser *p, SwFunc *f, SwVal *args, unsigned count, int line) {
    while (count < (unsigned)f->nparams && (f->default_mask & (1u << count))) {
        args[count] = sw_default_argument(p, f, count, line);
        count++;
    }
    return count;
}

SwVal sw_call_argument(SwiftParser *p, SwFunc *f, unsigned i, SwVal arg,
                       SwBorrow *borrowed, unsigned *nborrow, int line) {
    int type = f->ptypes[i];
    if (!((f->inout_mask >> i) & 1u)) {
        if (arg.is_borrow)
            sw_die(line, "argument %u of '%s' is not an inout parameter", i, f->name);
        return sw_convert(p, arg, type, line);
    }
    if (!arg.is_borrow || !arg.lv_var)
        sw_die(line, "parameter %u of '%s' is inout; pass '&variable'", i, f->name);
    SwVar *v = arg.lv_var;
    for (unsigned k = 0; k < *nborrow; k++)
        if (borrowed[k].root == v && arg.lv_off < borrowed[k].offset + borrowed[k].width &&
            borrowed[k].offset < arg.lv_off + arg.n) sw_die(line, "overlapping inout access to '%s'", v->name);
    if (sw_is_array(p, type)) {
        if (!sw_is_array(p, v->type) || arg.n != 2)
            sw_die(line, "inout parameter %u of '%s' requires an array variable", i, f->name);
        if (!v->is_var) sw_die(line, "inout array requires a mutable variable");
        /* Whole-array replacement invalidates the literal capacity. */
        v->type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
    } else if (arg.type != type || !sw_mutable_receiver(p, arg)) {
        sw_die(line, "inout %s requires a mutable variable of the exact parameter type",
               type == SW_TYPE_INT ? "Int" : type == SW_TYPE_STRING ? "String" :
               p->types[type].kind == SW_T_SET ? "Set" :
               p->types[type].kind == SW_T_OPTIONAL ? "Int?" :
               p->types[type].kind == SW_T_STRING_INDEX ? "String.Index" :
               p->types[type].kind == SW_T_VALUE_ARRAY ? "array" : "struct");
    }
    borrowed[(*nborrow)++] = (SwBorrow){v, arg.lv_off, type, arg.n};
    return arg;
}

SwVal sw_call(SwiftParser *p, SwFunc *f, SwVal *args, unsigned nargs,
                     int line) {
    if (f->isolated_param) return sw_isolated_call(p, f, args, nargs, line);
    if (f->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "call to '%s' requires main actor isolation", f->name);
    nargs = sw_fill_defaults(p, f, args, nargs, line);
    if ((int)nargs != f->nparams)
        sw_die(line, "'%s' expects %d arguments, got %u", f->name,
               f->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    SwBorrow borrowed[16];
    unsigned nborrow = 0;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_call_argument(p, f, i, args[i], borrowed, &nborrow, line);
        if (a.n != sw_type_nvals(p, f->ptypes[i]))
            sw_die(line, "argument %u of '%s' has the wrong shape", i, f->name);
        if (f->is_extern) {
            args[i] = a;
            continue;
        }
        if (nf + sw_value_arg_count(a.n) > MAX_CALL_ARGS)
            sw_die(line, "too many flattened arguments");
        nf += sw_value_args(p, &a, flat + nf, line);
    }
    if (f->is_extern) return sw_native_call(p, f, args, line);
    SwVal r = sw_call_flat(p, f->core, flat, nf, f->ret_type, borrowed,
                           nborrow, line);
    r = sw_effect_result(p, r, p->try_mode, line);
    if (r.type >= 0) sw_detach_return(p, r.type, &r, line);
    return r;
}



SwActorInstance *sw_actor_reserve(SwiftParser *p, SwActor *ac, int line) {
    if (ac->ninstances == SW_MAX_ACTOR_INSTANCES)
        sw_die(line, "actor '%s' can have at most %d instances in the S5c subset",
               ac->name, SW_MAX_ACTOR_INSTANCES);
    if (sw_actor_total_instances(p) == SW_MAX_ACTOR_TOTAL)
        sw_die(line, "at most %d actor instances are supported in the S5c subset",
               SW_MAX_ACTOR_TOTAL);
    int id = ac->ninstances++;
    SwActorInstance *inst = &ac->inst[id];
    char name[80];
    snprintf(name, sizeof(name), "%s_%d", ac->name, id);
    inst->mbox_off = sw_actor_mailbox_alloc(p, name, SW_ACTOR_DEPTH);
    return inst;
}

static void sw_actor_resolve_children(SwiftParser *p, SwActor *ac, int *state) {
    int index = (int)(ac - p->actors);
    if (state[index] == 2) return;
    state[index] = 1;
    for (int i = 0; i < ac->init.nparams; i++) {
        if (!ac->init_defaults[i].line || !sw_is_actor(p, ac->init.ptypes[i])) continue;
        SwActor *child = &p->actors[p->types[ac->init.ptypes[i]].ref];
        int line = ac->init_defaults[i].line;
        if (state[child - p->actors] == 1) sw_die(line, "recursive actor default argument");
        if (child->has_init && (child->init.default_mask != (1u << child->init.nparams) - 1 ||
            p->types[child->init.ret_type].kind == SW_T_EFFECT_RESULT))
            sw_die(line, "default actor '%s' requires a nonthrowing zero-argument init", child->name);
        sw_actor_resolve_children(p, child, state);
    }
    for (int i = 0; i < ac->nfields; i++) {
        int line = ac->child_line[i];
        if (!line) continue;
        SwActor *child = &p->actors[p->types[ac->fields[i].type].ref];
        if (state[child - p->actors] == 1) sw_die(line, "recursive actor field initialization");
        if (child->has_init && (child->init.default_mask != (1u << child->init.nparams) - 1 ||
            p->types[child->init.ret_type].kind == SW_T_EFFECT_RESULT))
            sw_die(line, "child actor '%s' requires a nonthrowing zero-argument init", child->name);
        sw_actor_resolve_children(p, child, state);
    }
    state[index] = 2;
}

static void sw_actor_reserve_children(SwiftParser *p, SwActor *ac, SwActorInstance *inst) {
    for (int i = 0; i < ac->init.nparams; i++) {
        if (inst->supplied_mask & (1u << i)) continue;
        if (!ac->init_defaults[i].line || !sw_is_actor(p, ac->init.ptypes[i])) continue;
        SwActor *child = &p->actors[p->types[ac->init.ptypes[i]].ref];
        SwActorInstance *nested = sw_actor_reserve(p, child, ac->init_defaults[i].line);
        inst->default_id[i] = (int)(nested - child->inst);
        sw_actor_reserve_children(p, child, nested);
    }
    for (int i = 0; i < ac->nfields; i++) {
        if (!ac->child_line[i]) continue;
        SwActor *child = &p->actors[p->types[ac->fields[i].type].ref];
        SwActorInstance *nested = sw_actor_reserve(p, child, ac->child_line[i]);
        inst->child_id[i] = (int)(nested - child->inst);
        sw_actor_reserve_children(p, child, nested);
    }
}

void sw_actor_reserve_receiver(SwiftParser *p, SwActor *ac, int line) {
    if (p->in_top_level || p->in_actor_method || g_cf.cores[p->actor_dispatch_core].is_defined)
        sw_die(line, "actor '%s' has no constructed instances", ac->name);
    SwActorInstance *inst = sw_actor_reserve(p, ac, line);
    sw_actor_reserve_children(p, ac, inst);
}

/* Discovery runs before lowering. Inspect only outer argument labels so
 * explicit handles consume no mailbox for their unused default. */
static unsigned sw_actor_supplied_mask(SwLexer look, SwActor *ac) {
    unsigned mask = 0;
    int next = 0;
    sw_next(&look);
    while (look.t.kind != SW_EOF && next < ac->init.nparams) {
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ")")) break;
        const char *label = "_";
        SwToken first = look.t;
        if (first.kind == SW_ID) {
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) label = first.text;
        }
        while (next < ac->init.nparams && strcmp(ac->init_labels[next], label)) next++;
        if (next == ac->init.nparams) break;
        mask |= 1u << next++;
        int depth = 0;
        while (look.t.kind != SW_EOF) {
            if (look.t.kind == SW_SYM) {
                const char *t = look.t.text;
                if (!depth && !strcmp(t, ")")) return mask;
                if (!depth && !strcmp(t, ",")) { sw_next(&look); break; }
                if (!strcmp(t, "(") || !strcmp(t, "[") || !strcmp(t, "{")) depth++;
                if (!strcmp(t, ")") || !strcmp(t, "]") || !strcmp(t, "}")) depth--;
            }
            sw_next(&look);
        }
    }
    return mask;
}

static int sw_scalar_actor(SwiftParser *p, SwActor *ac);

void sw_actor_discover_instances(SwiftParser *p) {
    if (p->actor_count == 0) return;
    int state[SW_MAX_ACTORS] = {0};
    for (int i = 0; i < p->actor_count; i++)
        sw_actor_resolve_children(p, &p->actors[i], state);
    p->lex.pos = 0;
    p->lex.line = 1;
    memset(&p->lex.t, 0, sizeof(p->lex.t));
    sw_next(&p->lex);
    while (p->lex.t.kind != SW_EOF) {
        if (sw_native_decl(p, 0)) continue;
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "enum") || !strcmp(p->lex.t.text, "struct") ||
             !strcmp(p->lex.t.text, "func") || !strcmp(p->lex.t.text, "class") ||
             !strcmp(p->lex.t.text, "protocol") || !strcmp(p->lex.t.text, "actor") ||
             !strcmp(p->lex.t.text, "extension"))) {
            sw_skip_definition(p);
            continue;
        }
        if (p->lex.t.kind == SW_ID) {
            SwClass *cd = sw_class_find(p, p->lex.t.text);
            if (cd && cd->nfields) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) {
                    for (int i = 0; i < cd->nfields; i++) {
                        int type = cd->fields[i].type;
                        if (!sw_field_has_default(cd, i) || !sw_is_actor(p, type)) continue;
                        SwActor *child = &p->actors[p->types[type].ref];
                        if (child->has_init && (child->init.default_mask != (1u << child->init.nparams) - 1 ||
                            p->types[child->init.ret_type].kind == SW_T_EFFECT_RESULT))
                            sw_die(look.t.line, "child actor '%s' requires a nonthrowing zero-argument init", child->name);
                        sw_actor_reserve(p, child, look.t.line);
                    }
                }
            }
            SwActor *ac = sw_actor_find(p, p->lex.t.text);
            if (ac) {
                SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                sw_next(&p->lex);
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                    SwActorInstance *inst = sw_actor_reserve(p, ac, save.t.line);
                    if (ac->init.default_mask)
                        inst->supplied_mask = sw_actor_supplied_mask(p->lex, ac);
                }
                p->lex.pos = save.pos;
                p->lex.line = save.line;
                p->lex.t = save.t;
                sw_next(&p->lex);
                continue;
            }
        }
        sw_next(&p->lex);
    }
    /* Preserve the static and top-level prefix used by next_construct.
     * Newly reserved children are visited recursively, never as roots. */
    int roots[SW_MAX_ACTORS];
    for (int i = 0; i < p->actor_count; i++) roots[i] = p->actors[i].ninstances;
    for (int i = 0; i < p->actor_count; i++)
        for (int k = 0; k < roots[i]; k++)
            sw_actor_reserve_children(p, &p->actors[i], &p->actors[i].inst[k]);
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        for (int j = 0; j < cd->nfields; j++) {
            int type = cd->fields[j].type;
            if (!sw_field_has_default(cd, j) || !sw_is_actor(p, type)) continue;
            SwActor *child = &p->actors[p->types[type].ref];
            child->scalar_storage = sw_scalar_actor(p, child);
        }
    }
}



void sw_actor_send_reply(SwiftParser *p, uint16_t token,
                                 uint16_t value, int line) {
    sw_actor_send_word(p, sw_actor_reply_off(p), token, line);
    sw_actor_send_int(p, sw_actor_reply_off(p), value, line);
}



int sw_actor_collect_instances(SwiftParser *p, SwActorInstance **insts) {
    int n = 0;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            if (n == SW_MAX_ACTOR_TOTAL)
                sw_die(0, "too many actor instances for the dispatcher");
            insts[n++] = &ac->inst[k];
        }
    }
    return n;
}



void sw_actor_dispatch_begin(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    SwActorInstance *insts[SW_MAX_ACTOR_TOTAL];
    int N = sw_actor_collect_instances(p, insts);
    IPCore *c = &g_cf.cores[p->actor_dispatch_core];
    cf_reset_core(c);
    snprintf(c->name, sizeof(c->name), "__actor_dispatch");
    c->is_defined = true;
    c->is_static = true;
    c->ret_type = (CType){.base = TY_I64};
    p->core = c;
    p->var_count = 0;
    p->cur_ret_type = 0;
    p->in_top_level = 0;
    p->in_actor_method = 0;
    c->start_node = g_cf.node_count;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            if (ac->deinit_body.line) {
                inst->initialized_slot = sw_new_slot(c);
                sw_write_slot(inst->initialized_slot, sw_const(0));
            }
            /* A handle is one word regardless of the amount of isolated
             * state. Only the field being accessed needs a SwVal. */
            inst->handle_slot = sw_new_slot(c);
            sw_write_slot(inst->handle_slot, sw_const(k));
            for (int i = 0; i < ac->nfields; i++) {
                if (ac->nonisolated[i]) continue;
                SwVar *field = &inst->state[i];
                field->actor_field = 1;
                field->type = ac->fields[i].type;
                field->is_var = !ac->fields[i].is_let;
                field->owns_refs = sw_managed_type(p, field->type);
                field->n = sw_type_nvals(p, field->type);
                if (field->n > SW_MAX_WIRES)
                    sw_die(0, "actor field '%s.%s' exceeds the wire limit", ac->name, ac->fields[i].name);
                for (int j = 0; j < field->n; j++) {
                    field->slots[j] = sw_new_slot(c);
                    sw_write_slot(field->slots[j], sw_const(0));
                }
            }
        }
    }
    unsigned cursor_slot = sw_new_slot(c);
    sw_write_slot(cursor_slot, sw_const(0));
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            inst->handler_label = cf_new_label(0);
            for (int id = 0; id <= ac->nmethods; id++)
                inst->method_labels[id] = cf_new_label(0);
        }
    }
    p->actor_loop_label = cf_new_label(0);
    p->actor_done_label = cf_new_label(0);
    uint32_t scan[SW_MAX_ACTOR_TOTAL];
    uint32_t grant[SW_MAX_ACTOR_TOTAL];
    for (int i = 0; i < N; i++) {
        scan[i] = cf_new_label(0);
        grant[i] = cf_new_label(0);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
    uint16_t cursor = sw_actor_norm(sw_read_slot(cursor_slot), 64, false);
    for (int s = 0; s < N; s++) {
        uint16_t cs = sw_const(s);
        cf_ir_set_node_bits(cs, 64, false);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               cursor, cs, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)scan[s]);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
    for (int s = 0; s < N; s++) {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)scan[s]);
        for (int t = 0; t < N; t++) {
            int idx = (s + t) % N;
            uint16_t args[1] = { sw_glob_addr(insts[idx]->mbox_off) };
            uint16_t ready = sw_cap_call(p, CF_RT_CAP_ACTOR_READY, args, 1, 0);
            uint16_t nz = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  ready, sw_const(0), WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, nz, WIRE_NONE, WIRE_NONE,
                    (int32_t)grant[idx]);
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)p->actor_loop_label);
    }
    for (int i = 0; i < N; i++) {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)grant[i]);
        sw_write_slot(cursor_slot, sw_const((i + 1) % N));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                (int32_t)insts[i]->handler_label);
    }
}



static SwVal sw_actor_body_scoped(SwiftParser *p, SwActor *ac, SwActorInstance *inst,
                                  SwFunc *f, const uint16_t *direct, int line,
                                  SwActorBlock *argument, SwActorBlock *invoking) {
    if (getenv("CFABRIC_SWIFT_TRACE_PHASES"))
        fprintf(stderr, "swift-actor: %s.%s (%u nodes)\n", ac->name, f ? f->name : "deinit", g_cf.node_count);
    IPCore *core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_method = p->in_actor_method, weak = p->weak_actor_self;
    p->weak_actor_self = 0;
    int outer = p->type_scope;
    p->type_scope = ac->type_id;
    unsigned *saved_ret_slots = p->actor_ret_slots;
    uint32_t saved_ret_label = p->actor_ret_label;
    p->var_count = 0;
    p->cur_ret_type = f ? f->ret_type : sw_type_intern(p, SW_T_UNIT, 0, 0);
    SwVal result = {.type = p->cur_ret_type, .n = sw_type_nvals(p, p->cur_ret_type)};
    if (result.n > SW_MAX_WIRES) sw_die(line, "actor result exceeds the wire limit");
    unsigned slots[SW_MAX_WIRES];
    p->actor_ret_slots = slots;
    for (int i = 0; i < result.n; i++) {
        slots[i] = sw_new_slot(core);
        sw_write_slot(slots[i], sw_const(0));
    }
    p->actor_ret_label = cf_new_label(line);
    p->in_actor_method = 1;
    p->actor_self_id = (int)(inst - ac->inst);
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    int isolated = f ? f->isolated_param : 0;
    snprintf(selfv->name, sizeof(selfv->name), "%s", isolated ? f->pnames[isolated - 1] : "self");
    int saved_static = p->static_owner, saved_isolated = p->in_isolated_function;
    p->in_isolated_function = isolated != 0;
    p->static_owner = isolated ? f->isolated_owner : 0;
    if (isolated) p->type_scope = p->static_owner;
    selfv->type = ac->type_id;
    selfv->n = 1;
    selfv->slots[0] = inst->handle_slot;
    int nparams = f ? f->nparams : 0;
    int words = 0;
    for (int i = 0; i < nparams; i++) {
        if (i + 1 == isolated) continue;
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", f->pnames[i]);
        v->is_var = v->is_inout = (f->inout_mask >> i) & 1u;
        v->type = f->ptypes[i];
        v->n = sw_type_nvals(p, v->type);
        words += v->n;
        if (v->n > SW_MAX_WIRES || words > SW_MAX_WIRES)
            sw_die(line, "invalid actor argument width");
        for (int j = 0; j < v->n; j++) {
            v->slots[j] = sw_new_slot(core);
            uint16_t arg = direct ? *direct++ : sw_actor_recv_int(p, inst->mbox_off, line);
            sw_write_slot(v->slots[j], arg);
        }
    }
    if (argument) p->vars[nparams].actor_block = argument;
    if (invoking) {
        /* Captured slots are borrowed. Their ownership and defers remain
         * with the frame that supplied the nonescaping closure. */
        p->var_count = invoking->count;
        memcpy(p->vars, invoking->locals, invoking->count * sizeof(SwVar));
        for (unsigned i = 0; i < p->var_count; i++) {
            p->vars[i].is_defer = p->vars[i].owns_refs = 0;
            p->vars[i].capture_offset = 0;
        }
    }
    if (f == &ac->init)
        for (int i = 0; i < ac->nfields; i++)
            if (ac->nonisolated[i] && !ac->has_default[i])
                p->pending_shared_fields |= UINT64_C(1) << i;
    sw_function_block(p, f && f->has_result);
    if (p->pending_shared_fields) sw_die(line, "uninitialized nonisolated actor field");
    sw_emit_return(p, 0, (SwVal){0}, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_ret_label);
    for (int i = 0; i < result.n; i++) result.w[i] = sw_read_slot(slots[i]);
    /* The isolated receiver occupies slot zero. All exits join here,
     * including throws. Append updated values in parameter order. */
    if (f && f->inout_mask) {
        for (int i = 0; i < nparams; i++) {
            if (!((f->inout_mask >> i) & 1u)) continue;
            SwVar *v = &p->vars[i + 1];
            if (v->n > SW_MAX_WIRES - result.n) sw_die(line, "actor writeback exceeds the wire limit");
            for (int j = 0; j < v->n; j++) result.w[result.n++] = sw_read_slot(v->slots[j]);
        }
    }
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_actor_method = saved_method;
    p->weak_actor_self = weak;
    p->in_isolated_function = saved_isolated;
    p->static_owner = saved_static;
    p->type_scope = outer;
    p->actor_ret_slots = saved_ret_slots;
    p->actor_ret_label = saved_ret_label;
    return result;
}

static SwVal sw_actor_body(SwiftParser *p, SwActor *ac, SwActorInstance *inst,
                           SwFunc *f, const uint16_t *direct, int line) {
    return sw_actor_body_scoped(p, ac, inst, f, direct, line, NULL, NULL);
}

/* A class created in a function can own independent
 * counters. Synchronous scalar actors need only a per-instance lock and
 * their field words, without a mailbox or a suspension point. */
static int sw_scalar_actor(SwiftParser *p, SwActor *ac) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) || ac->ninstances ||
        ac->has_init || ac->deinit_body.line || !ac->nfields) return 0;
    for (int i = 0; i < ac->nfields; i++) {
        int type = ac->fields[i].type;
        if (ac->nonisolated[i] || !ac->has_default[i] ||
            (type != SW_TYPE_INT && type != SW_TYPE_BOOL && type != SW_TYPE_DOUBLE)) return 0;
    }
    for (int i = 0; i < ac->nmethods; i++) {
        SwFunc *m = &ac->methods[i];
        if (m->is_generic || m->inout_mask || m->isolated_param || m->ret_type < 0 ||
            p->types[m->ret_type].kind == SW_T_EFFECT_RESULT || sw_type_nvals(p, m->ret_type) != 1 ||
            sw_managed_type(p, m->ret_type)) return 0;
    }
    return 1;
}

static void sw_emit_scalar_method(SwiftParser *p, SwActor *ac, int mi) {
    SwFunc *m = &ac->methods[mi];
    int line = m->body_line;
    IPCore *core = &g_cf.cores[ac->scalar_core[mi]];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__swift_isolated_%d_%d", ac->type_id, mi);
    core->is_static = core->is_defined = true;
    core->ret_type = (CType){.base = TY_I64};
    unsigned words = 1;
    for (int i = 0; i < m->nparams; i++) words += sw_type_nvals(p, m->ptypes[i]);
    if (words > MAX_CALL_ARGS) sw_die(line, "too many actor arguments");
    core->num_params = words;
    core->param_offset = cf_reserve_param_types(words);
    for (unsigned i = 0; i < words; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
        (void)sw_new_slot(core);
    }
    core->start_node = g_cf.node_count;
    p->core = core;
    SwActorInstance *inst = &ac->inst[0];
    inst->handle_slot = 0;
    uint16_t handle = sw_read_slot(0);
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    sw_extern_call(p, "os_unfair_lock_lock", (CType){.base = TY_VOID}, &handle, 1, &ptr, line);
    for (int i = 0; i < ac->nfields; i++) {
        SwVar *field = &inst->state[i];
        field->type = ac->fields[i].type;
        field->actor_field = 1;
        field->is_var = !ac->fields[i].is_let;
        field->n = 1;
        field->slots[0] = sw_new_slot(core);
        sw_write_slot(field->slots[0], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), handle, WIRE_NONE, WIRE_NONE, (i+1)*8));
    }
    uint16_t args[MAX_CALL_ARGS];
    for (unsigned i = 1; i < words; i++) args[i-1] = sw_read_slot(i);
    p->lex.pos = m->body_pos;
    p->lex.line = line;
    p->lex.t = m->body_tok;
    SwVal result = sw_actor_body(p, ac, inst, m, args, line);
    for (int i = 0; i < ac->nfields; i++) {
        SwVar *field = &inst->state[i];
        if (field->is_var)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), handle, WIRE_NONE, sw_read_slot(field->slots[0]), (i+1)*8);
    }
    sw_extern_call(p, "os_unfair_lock_unlock", (CType){.base = TY_VOID}, &handle, 1, &ptr, line);
    sw_node(OP_RET, 0, 0, result.w[0], WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

int sw_emit_scalar_actors(SwiftParser *p) {
    int progress = 0;
    IPCore *saved = p->core;
    SwLexer lex = p->lex;
    int self = p->actor_self_id;
    for (int i = 0; i < p->actor_count; i++) {
        SwActor *ac = &p->actors[i];
        if (!ac->scalar_storage) continue;
        for (int j = 0; j < ac->nmethods; j++)
            if (ac->scalar_core[j] && !g_cf.cores[ac->scalar_core[j]].is_defined) {
                sw_emit_scalar_method(p, ac, j);
                progress = 1;
            }
    }
    p->actor_self_id = self;
    p->lex = lex;
    p->core = saved;
    return progress;
}

void sw_actor_writeback(SwiftParser *p, SwFunc *f, SwVal *args, const uint16_t *direct, int line) {
    for (int i = 0; i < f->nparams; i++) {
        if (!((f->inout_mask >> i) & 1u)) continue;
        SwVal value = {.type = f->ptypes[i], .n = sw_type_nvals(p, f->ptypes[i])};
        for (int j = 0; j < value.n; j++)
            value.w[j] = direct ? *direct++ : sw_actor_recv_int(p, sw_actor_reply_off(p), line);
        sw_lv_store_value(p, args[i], value, line);
    }
}

static SwVal sw_inline_isolated(SwiftParser *p, SwActor *ac, SwFunc *method, SwVal *args,
                                uint16_t *flat, SwActorBlock *argument, SwActorBlock *invoking, int line) {
    SwLexer lex = p->lex;
    SwCleanup *cleanup = p->cleanup;
    size_t bytes = p->var_count * sizeof(SwVar);
    SwVar *locals = malloc(bytes);
    if (!locals) sw_die(line, "out of memory saving isolated function locals");
    memcpy(locals, p->vars, bytes);
    if (argument) {
        argument->locals = locals;
        argument->count = p->var_count;
    }
    int mode = p->try_mode, awaiting = p->awaiting, hint = p->expression_type;
    p->try_mode = p->awaiting = 0;
    p->expression_type = SW_TYPE_INVALID;
    SwTransformScope *transform = p->transform;
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    p->transform = NULL;
    p->cleanup = NULL;
    p->lex.pos = method->body_pos;
    p->lex.line = method->body_line;
    p->lex.t = method->body_tok;
    SwVal result = sw_actor_body_scoped(p, ac, &ac->inst[p->actor_self_id], method, flat, line, argument, invoking);
    p->try_mode = mode;
    p->awaiting = awaiting;
    p->expression_type = hint;
    p->transform = transform;
    p->break_floor = floor;
    memcpy(p->vars, locals, bytes);
    free(locals);
    p->cleanup = cleanup;
    p->lex = lex;
    result.n = sw_type_nvals(p, method->ret_type);
    sw_actor_writeback(p, method, args, result.w + result.n, line);
    sw_owned_result(p, result, line);
    return sw_effect_result(p, result, mode, line);
}

SwVal sw_actor_block_call(SwiftParser *p, SwActorBlock *block, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    SwActor *ac = &p->actors[p->types[p->vars[0].type].ref];
    SwFunc body = {.body_pos = block->body.pos, .body_line = block->body.line,
                   .body_tok = block->body.t, .ret_type = block->result, .has_result = 1};
    return sw_inline_isolated(p, ac, &body, NULL, NULL, NULL, block, line);
}

/* Large native dispatchers exceed the 16-bit wire space. Only the
 * dispatcher thread accesses this state. Slot snapshots in outlined
 * handlers borrow the instance's ownership between load and publish. */
static void sw_actor_state(SwActor *ac, SwActorInstance *inst, int store) {
    uint16_t base = sw_glob_addr(inst->state_off);
    int off = 0;
    for (int i = 0; i < ac->nfields; i++) {
        if (ac->nonisolated[i]) continue;
        SwVar *v = &inst->state[i];
        for (int j = 0; j < v->n; j++, off += 8) {
            if (store)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, sw_read_slot(v->slots[j]), off);
            else
                sw_write_slot(v->slots[j], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, off));
        }
    }
}

/* Mailbox tokens start at one. Token zero calls the same handler on
 * the dispatcher thread. Its scratch area is live only at the two call
 * boundaries, so nested calls can safely reuse it. */
static SwVal sw_direct_handler(SwiftParser *p, SwActor *ac, SwActorInstance *inst, int mi,
                               SwVal *args, uint16_t *flat, unsigned words, int line) {
    SwFunc *m = &ac->methods[mi];
    sw_actor_state(ac, inst, 1);
    uint16_t base = sw_glob_addr(inst->call_off);
    for (unsigned i = 0; i < words; i++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, flat[i], 8*i);
    uint16_t token = sw_const(0);
    sw_call_raw(p, inst->handler_core[mi], &token, 1, line);
    sw_actor_state(ac, inst, 0);
    SwVal result = {.type = m->ret_type, .n = sw_type_nvals(p, m->ret_type)};
    int total = result.n;
    for (int i = 0; i < m->nparams; i++)
        if ((m->inout_mask >> i) & 1u) total += sw_type_nvals(p, m->ptypes[i]);
    if (total > SW_MAX_WIRES) sw_die(line, "actor writeback exceeds the wire limit");
    for (int i = 0; i < total; i++)
        result.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, 8*i);
    sw_actor_writeback(p, m, args, result.w + result.n, line);
    sw_owned_result(p, result, line);
    return sw_effect_result(p, result, p->try_mode, line);
}

/* A synchronous call on the isolated receiver must not enqueue a
 * second message or wait for the dispatcher that is executing it. */
SwVal sw_isolated_method(SwiftParser *p, SwActor *ac, int mi, int line) {
    SwVal args[16];
    unsigned n = 0;
    if (!strcmp(p->lex.t.text, "(")) {
        SwLexer look = p->lex;
        sw_next(&look);
        SwToken first = look.t;
        sw_next(&look);
        const char *label = first.kind == SW_ID && !strcmp(look.t.text, ":") ? first.text : "_";
        int match = -1;
        for (int i = 0; i < ac->nmethods; i++) {
            if (ac->template_id[i] || strcmp(ac->methods[i].name, ac->methods[mi].name) ||
                !ac->methods[i].nparams || strcmp(ac->method_labels[i][0], label)) continue;
            if (match >= 0) { match = -1; break; }
            match = i;
        }
        if (match >= 0) mi = match;
    }
    SwFunc *method = &ac->methods[mi], specialized;
    SwActorBlock block = {0};
    int bindings[SW_MAX_GEN_PARAMS] = {0};
    if (method->is_generic) {
        SwGeneric *g = &p->generics[method->gen_index];
        char labels[16][48];
        if (!strcmp(p->lex.t.text, "(")) sw_isolated_args(p, method, labels, args, &n, line);
        if (n + 1 == (unsigned)g->nparams && !strcmp(p->lex.t.text, "{")) {
            int cb = g->ptypes[n], hint = p->expression_type;
            if (hint < 0 && p->cur_ret_type >= 0) {
                int outer = p->cur_ret_type;
                if (p->types[outer].kind == SW_T_EFFECT_RESULT) outer = p->types[outer].inner;
                if (p->types[outer].kind == SW_T_UNIT) hint = outer;
            }
            if (hint < 0 || g->ntypes != 1 || cb < 0 || p->types[cb].kind != SW_T_CALLBACK ||
                p->types[cb].ref || !sw_is_param(p, sw_inference_pattern(p, cb)))
                sw_die(line, "expected contextual result for isolated trailing closure");
            bindings[0] = hint;
            int type = sw_subst_type(p, cb, bindings, 1);
            block.result = p->types[type].inner;
            block.body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            sw_skip_block(p);
            strcpy(labels[n], ac->method_labels[mi][n]);
            args[n++] = (SwVal){.type = type, .n = 1, .w = {sw_const(0)}};
        }
        for (unsigned i = 0; i < n; i++)
            if (strcmp(labels[i], ac->method_labels[mi][i])) sw_die(line, "incorrect isolated argument label");
        sw_generic_infer_types(p, g, args, n, line, bindings);
        specialized = *method;
        specialized.is_generic = 0;
        specialized.has_result = g->has_result;
        specialized.inout_mask = g->inout_mask;
        specialized.body_pos = g->body_pos;
        specialized.body_line = g->body_line;
        specialized.body_tok = g->body_tok;
        specialized.ret_type = sw_subst_type(p, g->ret_type, bindings, g->ntypes);
        for (int i = 0; i < g->nparams; i++)
            specialized.ptypes[i] = sw_subst_type(p, g->ptypes[i], bindings, g->ntypes);
        method = &specialized;
    } else {
        mi = sw_actor_method_args(p, ac, mi, args, &n, line);
        method = &ac->methods[mi];
    }
    uint16_t flat[SW_MAX_WIRES];
    unsigned words = sw_actor_prepare_args(p, ac, method, args, n, line, flat);
    SwActorInstance *inst = &ac->inst[p->actor_self_id];
    if (inst->handler_core[mi] && method != &specialized)
        return sw_direct_handler(p, ac, inst, mi, args, flat, words, line);
    if (ac->active_method[mi]) sw_die(line, "recursive isolated method call");
    ac->active_method[mi] = true;
    int outer = p->gen_active_generic, saved[SW_MAX_GEN_PARAMS];
    memcpy(saved, p->gen_active_types, sizeof(saved));
    if (method == &specialized) {
        p->gen_active_generic = method->gen_index;
        memcpy(p->gen_active_types, bindings, sizeof(bindings));
    }
    SwVal result = sw_inline_isolated(p, ac, method, args, flat, block.body.line ? &block : NULL, NULL, line);
    p->gen_active_generic = outer;
    memcpy(p->gen_active_types, saved, sizeof(saved));
    ac->active_method[mi] = false;
    return result;
}

static void sw_actor_handlers(SwiftParser *p) {
    IPCore *saved = p->core;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            for (int mi = 0; mi < ac->nmethods; mi++) {
                if (!inst->handler_core[mi]) continue;
                SwFunc *m = &ac->methods[mi];
                int line = m->body_line;
                IPCore *core = &g_cf.cores[inst->handler_core[mi]];
                cf_reset_core(core);
                snprintf(core->name, sizeof(core->name), "__swift_actor_%d_%d_%d", ai, k, mi);
                core->is_static = core->is_defined = true;
                core->ret_type = (CType){.base = TY_I64};
                core->num_params = 1;
                core->param_offset = cf_reserve_param_types(1);
                g_cf.param_types[core->param_offset] = (CType){.base = TY_I64};
                (void)sw_new_slot(core);
                core->start_node = g_cf.node_count;
                p->core = core;
                inst->handle_slot = sw_new_slot(core);
                sw_write_slot(inst->handle_slot, sw_const(k));
                for (int i = 0; i < ac->nfields; i++) {
                    if (ac->nonisolated[i]) continue;
                    SwVar *v = &inst->state[i];
                    for (int j = 0; j < v->n; j++) v->slots[j] = sw_new_slot(core);
                }
                sw_actor_state(ac, inst, 0);
                if (ac->template_id[mi]) {
                    p->gen_active_generic = m->gen_index;
                    memcpy(p->gen_active_types, ac->bindings[mi], sizeof(p->gen_active_types));
                }
                p->lex.pos = m->body_pos;
                p->lex.line = line;
                p->lex.t = m->body_tok;
                int words = 0;
                for (int i = 0; i < m->nparams; i++)
                    if (i + 1 != m->isolated_param) words += sw_type_nvals(p, m->ptypes[i]);
                if (words > SW_MAX_WIRES) sw_die(line, "actor arguments exceed the wire limit");
                uint16_t flat[SW_MAX_WIRES];
                uint16_t base = sw_glob_addr(inst->call_off);
                if (words) {
                    uint32_t ready = cf_new_label(line);
                    sw_node(OP_BRZ, 0, 0, sw_read_slot(0), WIRE_NONE, WIRE_NONE, ready);
                    for (int i = 0; i < words; i++) {
                        uint16_t arg = sw_actor_recv_int(p, inst->mbox_off, line);
                        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, arg, 8*i);
                    }
                    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
                    for (int i = 0; i < words; i++)
                        flat[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, 8*i);
                }
                SwVal result = sw_actor_body(p, ac, inst, m, flat, line);
                p->gen_active_generic = -1;
                sw_actor_state(ac, inst, 1);
                uint32_t reply = cf_new_label(line);
                sw_node(OP_BRNZ, 0, 0, sw_read_slot(0), WIRE_NONE, WIRE_NONE, reply);
                for (int i = 0; i < result.n; i++)
                    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, result.w[i], 8*i);
                sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, reply);
                sw_actor_send_reply(p, sw_read_slot(0), result.w[0], line);
                for (int i = 1; i < result.n; i++)
                    sw_actor_send_int(p, sw_actor_reply_off(p), result.w[i], line);
                sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
                core->end_node = g_cf.node_count;
                sw_batch_boundary();
            }
        }
    }
    p->core = saved;
}

static void sw_actor_emit_case(SwiftParser *p, SwActor *ac, SwActorInstance *inst,
                               int method_id, SwFunc *f, uint16_t token, int line) {
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)inst->method_labels[method_id]);
    if (!method_id) {
        for (int i = 0; i < ac->nfields; i++) {
            if (!ac->has_default[i] || ac->nonisolated[i]) continue;
            if (ac->deferred_fields[i].t.kind == SW_STR) {
                SwVal value = sw_literal_value(p, &ac->deferred_fields[i].t, line);
                sw_write_var(p, &inst->state[i], value);
                continue;
            }
            if (ac->deferred_fields[i].t.kind == SW_ID) {
                SwSave site = ac->deferred_fields[i];
                SwLexer saved = p->lex;
                int scope = p->type_scope, actor = p->in_actor_method;
                p->type_scope = ac->type_id;
                p->in_actor_method = 1;
                p->lex.pos = site.pos;
                p->lex.line = site.line;
                p->lex.t = site.t;
                SwCleanup cleanup;
                sw_cleanup_begin(p, &cleanup);
                SwVal value = sw_primary(p);
                if (value.type != ac->fields[i].type || value.n != inst->state[i].n)
                    sw_die(site.line, "actor field initializer type mismatch");
                SwVar *field = &inst->state[i];
                if (field->owns_refs) sw_store_binding(p, sw_read_var(p, field), value, site.line);
                else sw_write_var(p, field, value);
                sw_cleanup_end(p, &cleanup, site.line);
                p->lex = saved;
                p->type_scope = scope;
                p->in_actor_method = actor;
                continue;
            }
            if (p->types[ac->fields[i].type].kind == SW_T_SET ||
                p->types[ac->fields[i].type].kind == SW_T_VALUE_ARRAY ||
                p->types[ac->fields[i].type].kind == SW_T_DICT)
                sw_write_slot(inst->state[i].slots[1], sw_const(0));
            uint16_t value = p->types[ac->fields[i].type].kind == SW_T_INSTANT
                ? sw_clock_now(p, line).w[0] : sw_const(ac->defaults[i]);
            sw_write_slot(inst->state[i].slots[0], value);
        }
    }
    SwVal result = f ? sw_actor_body(p, ac, inst, f, NULL, line) : (SwVal){.n = 1, .w = {sw_const(0)}};
    if (!method_id && ac->deinit_body.line) {
        int throwing = f && p->types[f->ret_type].kind == SW_T_EFFECT_RESULT;
        sw_write_slot(inst->initialized_slot, throwing ? sw_effect_success(result.w[0]) : sw_const(1));
    }
    if (!method_id && inst->state_off) sw_actor_state(ac, inst, 1);
    /* Init sends only its status. Pending async let requests stay scalar,
     * so only a blocking method can have words after its token and result. */
    sw_actor_send_reply(p, token, result.w[0], line);
    if (method_id)
        for (int i = 1; i < result.n; i++)
            sw_actor_send_int(p, sw_actor_reply_off(p), result.w[i], line);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_loop_label);
}



void sw_actor_dispatch_generate(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)inst->handler_label);
            uint16_t header = sw_actor_recv_word(p, inst->mbox_off, 0);
            uint16_t stop_cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                        header, sw_const(SW_ACTOR_STOP), WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, stop_cmp, WIRE_NONE, WIRE_NONE,
                    (int32_t)p->actor_done_label);
            uint16_t token = sw_actor_recv_token(p, inst->mbox_off, 0);
            for (int id = 0; id <= ac->nmethods; id++) {
                if (id && ac->methods[id - 1].is_generic) continue;
                uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                       header, sw_const(id), WIRE_NONE, 0);
                sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE,
                        (int32_t)inst->method_labels[id]);
            }
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)p->actor_loop_label);
            if (ac->nmethods > 12 && !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL))) {
                char name[64];
                snprintf(name, sizeof(name), "__swift_actor_state_%d_%d", ai, k);
                unsigned words = 1;
                for (int i = 0; i < ac->nfields; i++)
                    if (!ac->nonisolated[i]) words += inst->state[i].n;
                inst->state_off = sw_global_alloc(p, name, 8 * words, 8, (CType){.base = TY_I64});
                snprintf(name, sizeof(name), "__swift_actor_call_%d_%d", ai, k);
                inst->call_off = sw_global_alloc(p, name, 8 * SW_MAX_WIRES, 8, (CType){.base = TY_I64});
            }
            if (ac->has_init) {
                SwFunc *init = &ac->init;
                p->lex.pos = init->body_pos;
                p->lex.line = init->body_line;
                p->lex.t = init->body_tok;
                sw_actor_emit_case(p, ac, inst, 0, init, token, init->body_line);
            } else {
                sw_actor_emit_case(p, ac, inst, 0, NULL, token, 0);
            }
            for (int mi = 0; mi < ac->nmethods; mi++) {
                SwFunc *m = &ac->methods[mi];
                if (m->is_generic) continue;
                if (inst->state_off) {
                    if (g_cf.core_count == MAX_CORES) sw_die(m->body_line, "too many actor handlers");
                    inst->handler_core[mi] = g_cf.core_count++;
                    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, inst->method_labels[mi + 1]);
                    sw_call_raw(p, inst->handler_core[mi], &token, 1, m->body_line);
                    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->actor_loop_label);
                    continue;
                }
                if (ac->template_id[mi]) {
                    p->gen_active_generic = m->gen_index;
                    memcpy(p->gen_active_types, ac->bindings[mi], sizeof(p->gen_active_types));
                }
                p->lex.pos = m->body_pos;
                p->lex.line = m->body_line;
                p->lex.t = m->body_tok;
                sw_actor_emit_case(p, ac, inst, mi + 1, m, token, m->body_line);
                p->gen_active_generic = -1;
            }
        }
    }
}



void sw_actor_dispatch_end(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    IPCore *c = &g_cf.cores[p->actor_dispatch_core];
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
            (int32_t)p->actor_done_label);
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++)
            if (ac->inst[k].state_off) sw_actor_state(ac, &ac->inst[k], 0);
    }
    /* Instances live until the dispatcher stops after all pending replies.
     * A skipped construction site or a failed initializer owns no cleanup. */
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        SwSave body = ac->deinit_body;
        if (!body.line) continue;
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            uint32_t skip = cf_new_label(body.line);
            sw_node(OP_BRZ, 0, 0, sw_read_slot(inst->initialized_slot), WIRE_NONE, WIRE_NONE, skip);
            p->lex.pos = body.pos;
            p->lex.line = body.line;
            p->lex.t = body.t;
            (void)sw_actor_body(p, ac, inst, NULL, NULL, body.line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
        }
    }
    /* Keep fields alive through the actor's deinit. Unconstructed
     * instances have zero slots, so their release is a no-op. */
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            for (int i = 0; i < ac->nfields; i++) {
                SwVar *field = &ac->inst[k].state[i];
                if (!field->owns_refs) continue;
                SwVal empty = {.type = field->type, .n = field->n};
                for (int j = 0; j < field->n; j++) empty.w[j] = sw_const(0);
                sw_store_binding(p, sw_read_var(p, field), empty, ac->deferred_fields[i].line);
            }
        }
    }
    sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    c->end_node = g_cf.node_count;
    sw_batch_boundary();
    sw_actor_handlers(p);
}



void sw_actor_main_begin(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    p->pending_count = 0;
    for (int i = 0; i < SW_MAX_PENDING; i++) {
        p->pending_token_slot[i] = sw_new_slot(p->core);
        p->pending_ready_slot[i] = sw_new_slot(p->core);
        p->pending_result_slot[i] = sw_new_slot(p->core);
        sw_write_slot(p->pending_token_slot[i], sw_const(0));
        sw_write_slot(p->pending_ready_slot[i], sw_const(0));
        sw_write_slot(p->pending_result_slot[i], sw_const(0));
    }
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int k = 0; k < ac->ninstances; k++) {
            SwActorInstance *inst = &ac->inst[k];
            if (inst->static_name[0]) {
                inst->ready_slot = sw_new_slot(p->core);
                sw_write_slot(inst->ready_slot, sw_const(0));
            }
            uint16_t args[2] = { sw_glob_addr(ac->inst[k].mbox_off),
                                 sw_const(SW_ACTOR_DEPTH) };
            (void)sw_cap_call(p, CF_RT_CAP_ACTOR_INIT, args, 2, 0);
        }
    }
    uint16_t rargs[2] = { sw_glob_addr(sw_actor_reply_off(p)),
                          sw_const(SW_REPLY_DEPTH) };
    (void)sw_cap_call(p, CF_RT_CAP_ACTOR_INIT, rargs, 2, 0);
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t tid = sw_actor_tid_off(p);
        uint16_t core_addr = sw_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                     p->actor_dispatch_core);
        uint16_t args[4] = { sw_glob_addr(tid), sw_const(0), core_addr,
                             sw_const(0) };
        CType ptr = {.base = TY_VOID, .ptr_depth = 1};
        CType pts[4] = { ptr, ptr, ptr, ptr };
        (void)sw_extern_call(p, "pthread_create", (CType){.base = TY_I32},
                             args, 4, pts, 0);
    }
}



void sw_actor_finish_pending(SwiftParser *p) {
    if (p->pending_count == 0) return;
    uint32_t again = cf_new_label(0);
    uint32_t done = cf_new_label(0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    uint16_t any = sw_const(0);
    for (int i = 0; i < p->pending_count; i++) {
        uint16_t tok = sw_read_slot(p->pending_token_slot[i]);
        uint16_t has_tok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                   tok, sw_const(0), WIRE_NONE, 0);
        uint16_t ready = sw_read_slot(p->pending_ready_slot[i]);
        uint16_t not_ready = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                     ready, sw_const(0), WIRE_NONE, 0);
        uint16_t need = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                                has_tok, not_ready, WIRE_NONE, 0);
        any = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, any, need, WIRE_NONE, 0);
    }
    sw_node(OP_BRZ, 0, 0, any, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t tok = sw_actor_recv_token(p, sw_actor_reply_off(p), 0);
    uint16_t val = sw_actor_recv_int(p, sw_actor_reply_off(p), 0);
    sw_actor_store_reply(p, tok, val);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)again);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}



void sw_actor_main_end(SwiftParser *p) {
    if (sw_actor_total_instances(p) == 0) return;
    sw_actor_finish_pending(p);
    SwActorInstance *first = sw_actor_first_instance(p);
    sw_actor_send_word(p, first->mbox_off, sw_const(SW_ACTOR_STOP), 0);
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t tid = sw_actor_tid_off(p);
        uint8_t aux = sw_mem_aux_i64();
        uint16_t tidv = sw_node(OP_MEM_LD, FLAG_PURE, aux, sw_glob_addr(tid),
                                WIRE_NONE, WIRE_NONE, 0);
        uint16_t args[2] = { tidv, sw_const(0) };
        CType pts[2] = { {.base = TY_U64}, {.base = TY_VOID, .ptr_depth = 1} };
        (void)sw_extern_call(p, "pthread_join", (CType){.base = TY_I32},
                             args, 2, pts, 0);
    }
}

