/* IR construction, call ABI, reference counting and value conversions. */
static int find_extern(CfStr name) {
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        if (cf_str_eq(cf_str_cstr(g_cf.externs[i].name), name)) return (int)i;
    return -1;
}

static int register_extern(CfStr name, CType result, const CType *params, uint8_t count, int line) {
    if ((cf_target_dos32() || g_cf.console_only) && !cf_str_eq(name, CF_STR_LIT("puts")))
        ts_die(line, "%s has no hosted TypeScript runtime for '%.*s'. "
                     "Use runtime-free code and console.log with a string literal",
                     cf_target_dos32() ? "i386-dos" : "this target", CF_STR_FMT(name));
    if (find_function(0, name) >= 0)
        ts_die(line, "native symbol '%.*s' conflicts with a function", CF_STR_FMT(name));
    int id = find_extern(name);
    if (id >= 0) {
        const ExternFn *e = &g_cf.externs[id];
        if (e->ret_type.base != result.base || e->ret_type.ptr_depth != result.ptr_depth ||
            e->num_params != count)
            ts_die(line, "conflicting signatures for '%.*s'", CF_STR_FMT(name));
        for (uint8_t i = 0; i < count; i++) {
            CType previous = g_cf.param_types[e->param_offset + i];
            if (previous.base != params[i].base || previous.ptr_depth != params[i].ptr_depth)
                ts_die(line, "conflicting signatures for '%.*s'", CF_STR_FMT(name));
        }
        return id;
    }
    if (g_cf.extern_count == MAX_EXTERNS) ts_die(line, "too many native symbols");
    id = (int)g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = result, .num_params = count,
                    .param_offset = cf_reserve_param_types(count)};
    cf_str_terminate(e->name, name);
    if (count) memcpy(g_cf.param_types + e->param_offset, params, count * sizeof(*params));
    return id;
}

static uint8_t value_flags(uint8_t type) {
    return type == TY_F64 ? FLAG_FLOAT : type == TY_BOOL ? FLAG_BOOL : 0;
}

static uint16_t emit(TsParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                     uint16_t a, uint16_t b, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) ts_die(p->lex.token.line, "netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, WIRE_NONE, imm);
}

static uint16_t op(TsParser *p, uint8_t kind, uint8_t flags, uint16_t a, uint16_t b) {
    return emit(p, kind, FLAG_PURE | flags, 0, a, b, 0);
}

static uint16_t constant(TsParser *p, uint8_t flags, int64_t bits) {
    return emit(p, OP_CONST, FLAG_PURE | flags, 0, WIRE_NONE, WIRE_NONE,
                (int32_t)cf_add_const(bits));
}

static uint16_t boolean_bit(TsParser *p, uint16_t wire) {
    return emit(p, OP_AND_IMM, FLAG_PURE | FLAG_BOOL, 0, wire, WIRE_NONE,
                (int32_t)cf_add_const(1));
}

static uint16_t slot(TsParser *p, uint8_t type) {
    if (p->core->num_locals >= MAX_LOCALS)
        ts_die(p->lex.token.line, "too many local slots");
    bool fp = type == TY_F64;
    cf_flop_count(p->core, fp);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = fp});
}

static uint16_t read_slot(TsParser *p, uint8_t type, uint16_t index) {
    /* Only field reads may consume a scalar record. An unexpected use
     * (e.g. a capture) retries lowering with ordinary objects. */
    if (type == TS_TYPE_SCALAR) ts_die(p->lex.token.line, "scalar object escaped");
    return emit(p, OP_FFLOP_RD, FLAG_PURE | value_flags(type), 0, WIRE_NONE, WIRE_NONE, index);
}

static void write_slot(TsParser *p, TsValue value, uint16_t index) {
    emit(p, OP_FFLOP_WR, value_flags(value.type), 0, value.wire, WIRE_NONE, index);
}

#define NO_LABEL UINT32_MAX
static uint32_t label(TsParser *p) { return cf_new_label(p->lex.token.line); }

static void branch(TsParser *p, uint8_t kind, uint16_t condition, uint32_t target) {
    emit(p, kind, kind == OP_LABEL && p->seldom ? FLAG_COLD : 0, 0, condition, WIRE_NONE, (int32_t)target);
}

/* The code from here to the next label seldom runs. */
static void rare(TsParser *p, uint32_t target) {
    emit(p, OP_LABEL, FLAG_COLD, 0, WIRE_NONE, WIRE_NONE, (int32_t)target);
}

static void add_local(TsParser *p, TsToken name, uint8_t type, bool read_only) {
    TsLocal *earlier = find_local(p, name.text);
    if (earlier && earlier >= p->locals + p->scope_start)
        ts_die(name.line, "duplicate or shadowing name '%.*s'", CF_STR_FMT(name.text));
    uint16_t index = slot(p, type);
    p->locals[p->local_count++] = (TsLocal){.name = name.text, .slot = index, .type = type,
                                             .elem_type = TY_VOID, .read_only = read_only};
}

static TsSignature call_signature(uint8_t kind, int id) {
    if (kind == OP_EXTERN_CALL) {
        const ExternFn *e = &g_cf.externs[id];
        return (TsSignature){e->param_offset, e->num_params, e->ret_type.base};
    }
    const IPCore *core = &g_cf.cores[id];
    return (TsSignature){core->param_offset, core->num_params, core->ret_type.base};
}

/* A loop keeps the entries and the length of the boxed arrays it indexes in
 * slots. The length is zero while they are not known: after any call that may
 * run other code or change an array, until the next iteration. */
static const TsLocal *viewed_local(TsParser *p, uint16_t wire) {
    if (wire >= g_cf.node_count || g_cf.nodes[wire].op != OP_FFLOP_RD) return NULL;
    for (unsigned i = 0; i < p->local_count; i++)
        if (p->locals[i].view_length && p->locals[i].slot == g_cf.nodes[wire].imm) return &p->locals[i];
    return NULL;
}

static void forget_views(TsParser *p) {
    uint16_t zero = WIRE_NONE;
    for (unsigned i = 0; i < p->local_count; i++) {
        if (!p->locals[i].view_length) continue;
        if (zero == WIRE_NONE) zero = constant(p, FLAG_NONNEG, 0);
        write_slot(p, ts_value(TY_I64, zero), p->locals[i].view_length);
    }
}

/* Runtime helpers that neither run code of the program nor change an array. */
static bool harmless_helper(CfStr name) {
    static const CfStr names[] = {
        CF_STR_INIT("__cf_ts_any_retain"), CF_STR_INIT("__cf_ts_any_release"),
        CF_STR_INIT("__cf_ts_string_retain"), CF_STR_INIT("__cf_ts_string_release"),
        CF_STR_INIT("__cf_ts_any_from_number"), CF_STR_INIT("__cf_ts_any_from_string"),
        CF_STR_INIT("__cf_ts_any_expect_number"), CF_STR_INIT("__cf_ts_any_expect_string"),
        CF_STR_INIT("__cf_ts_any_expect_bool"), CF_STR_INIT("__cf_ts_any_truthy"),
        CF_STR_INIT("__cf_ts_field_at"), CF_STR_INIT("__cf_ts_key_field_at"),
        CF_STR_INIT("__cf_ts_string_equal"), CF_STR_INIT("__cf_ts_string_compare"),
        CF_STR_INIT("__cf_ts_remainder"), CF_STR_INIT("__cf_ts_bitwise"), CF_STR_INIT("pow"),
        CF_STR_INIT("__cf_ts_pending"), CF_STR_INIT("__cf_ts_guard"),
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (cf_str_eq(names[i], name)) return true;
    return false;
}

static TsValue emit_call(TsParser *p, uint8_t kind, int id, TsSignature sig, const TsValue *args) {
    uint16_t wires[TS_MAX_PARAMS];
    for (uint8_t i = 0; i < sig.count; i++) {
        wires[i] = args[i].wire;
        if (g_cf.param_types[sig.param_offset + i].base == TY_I32) {
            uint16_t integer = op(p, OP_FTOI, 0, wires[i], WIRE_NONE);
            wires[i] = op(p, OP_SXTW, 0, integer, WIRE_NONE);
        }
    }
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < sig.count; i++) {
        CType type = g_cf.param_types[sig.param_offset + i];
        bool number = type.base == TY_F64;
        uint16_t arg = emit(p, OP_ARG, value_flags(type.base), number ? fp++ : gp++, wires[i],
                            WIRE_NONE, (int32_t)cf_type_size(type));
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint8_t type = sig.result;
    bool native_bool = kind == OP_EXTERN_CALL && type == TY_BOOL;
    uint16_t wire = emit(p, kind, native_bool ? 0 : value_flags(type), sig.count, WIRE_NONE, WIRE_NONE, id);
    p->core->has_calls = true;
    if (kind == OP_EXTERN_CALL ? !harmless_helper(cf_str_cstr(g_cf.externs[id].name)) : !functions[id].quiet) {
        forget_views(p);
        p->unknown.call = wire;
        p->unknown.end = g_cf.node_count;
    }
    if (type == TY_I32) {
        wire = op(p, OP_SXTW, 0, wire, WIRE_NONE);
        return ts_value(TY_F64, op(p, OP_ITOF, FLAG_FLOAT, wire, WIRE_NONE));
    }
    if (native_bool) wire = boolean_bit(p, wire);
    return ts_value(type, wire);
}

static TsValue runtime_call(TsParser *p, CfStr name, uint8_t result, const TsValue *args, uint8_t count) {
    CType types[TS_MAX_PARAMS];
    for (uint8_t i = 0; i < count; i++)
        types[i] = abi_type(args[i].type == TS_TYPE_BIGINT ? TS_TYPE_ANY : args[i].type);
    int id = register_extern(name, abi_type(result), types, count, p->lex.token.line);
    return emit_call(p, OP_EXTERN_CALL, id, call_signature(OP_EXTERN_CALL, id), args);
}

static uint16_t string_address(TsParser *p, uint32_t offset) {
    return emit(p, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static bool string_is_literal(TsValue value) {
    return value.type == TS_TYPE_STRING && g_cf.nodes[value.wire].op == OP_STR_ADDR;
}

static void release_value(TsParser *p, TsValue value) {
    if (value.type == TS_TYPE_BIGINT && g_cf.nodes[value.wire].op == OP_STR_ADDR) return;
    if (value.type == TS_TYPE_ANY || value.type == TS_TYPE_BIGINT)
        runtime_call(p, CF_STR_LIT("__cf_ts_any_release"), TY_VOID, &value, 1);
    else if (value.type == TS_TYPE_STRING && !string_is_literal(value))
        runtime_call(p, CF_STR_LIT("__cf_ts_string_release"), TY_VOID, &value, 1);
}

static TsValue retain_value(TsParser *p, TsValue value) {
    if (value.type == TS_TYPE_BIGINT && g_cf.nodes[value.wire].op == OP_STR_ADDR) return value;
    if (value.type == TS_TYPE_ANY || value.type == TS_TYPE_BIGINT) {
        uint8_t type = value.type;
        uint8_t elem = value.elem_type;
        uint16_t dense_local = value.dense_local;
        uint32_t class_id = value.class_id;
        TsValue retained = runtime_call(p, CF_STR_LIT("__cf_ts_any_retain"), TS_TYPE_ANY, &value, 1);
        retained.type = type;
        retained.elem_type = elem;
        retained.dense_local = dense_local;
        retained.class_id = class_id;
        return retained;
    }
    if (value.type == TS_TYPE_STRING && !string_is_literal(value))
        return runtime_call(p, CF_STR_LIT("__cf_ts_string_retain"), TS_TYPE_STRING, &value, 1);
    return value;
}

/* A local slot keeps its value alive through an immediate read. Cancel
 * the retain emitted by local_value only for a fresh slot read followed
 * by at most one literal or local key. Calls, writes and control flow
 * during key evaluation must keep the original receiver alive. */
static bool borrow_local_read(TsParser *p, TsValue *value) {
    uint32_t w = value->wire;
    if (w < p->core->start_node + 2 || w + 2 < g_cf.node_count) return false;
    Node *call = &g_cf.nodes[w];
    if (call->op != OP_EXTERN_CALL || call->aux != 1 || call[-1].op != OP_ARG ||
        call[-1].in0 != w - 2 || call[-2].op != OP_FFLOP_RD) return false;
    if (w + 2 == g_cf.node_count && call[1].op != OP_CONST &&
        call[1].op != OP_STR_ADDR && call[1].op != OP_FFLOP_RD) return false;
    CfStr name = cf_str_cstr(g_cf.externs[call->imm].name);
    if (!cf_str_eq(name, CF_STR_LIT("__cf_ts_string_retain")) &&
        !cf_str_eq(name, CF_STR_LIT("__cf_ts_any_retain"))) return false;
    value->wire = call[-1].in0;
    call[-1].op = call->op = OP_NOP;
    call[-1].flags = call->flags = FLAG_DEAD;
    return true;
}

static bool is_extern_call(uint32_t at, uint8_t count, CfStr name) {
    const Node *n = &g_cf.nodes[at];
    return !(n->flags & FLAG_DEAD) && n->op == OP_EXTERN_CALL && n->aux == count &&
           cf_str_eq(cf_str_cstr(g_cf.externs[n->imm].name), name);
}

/* Nothing after node `first` can run user code, change the heap or read `wire`,
 * so a read of borrowed data at `first` gives the same result when done now. */
static bool quiet_since(uint32_t first, uint16_t wire) {
    for (uint32_t k = first + 1; k < g_cf.node_count; k++) {
        const Node *n = &g_cf.nodes[k];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->in0 == wire || n->in1 == wire || n->in2 == wire) return false;
        switch (n->op) {
        case OP_EXTERN_CALL:
            if (is_extern_call(k, 2, CF_STR_LIT("__cf_ts_remainder")) ||
                is_extern_call(k, 3, CF_STR_LIT("__cf_ts_bitwise")) ||
                is_extern_call(k, 2, CF_STR_LIT("pow"))) break;
            return false;
        case OP_CONST: case OP_STR_ADDR: case OP_GLOB_ADDR: case OP_MEM_LD: case OP_ARG:
        case OP_FFLOP_RD: case OP_FFLOP_WR: case OP_LABEL: case OP_JMP: case OP_BRZ: case OP_BRNZ:
        case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_UDIV: case OP_AND: case OP_OR: case OP_XOR:
        case OP_SHL: case OP_LSR: case OP_ASR: case OP_SXTW: case OP_UXTW:
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG: case OP_FABS: case OP_FFLOOR:
        case OP_FTOI: case OP_FTOU: case OP_ITOF: case OP_UTOF: break;
        default: return false;
        }
    }
    return true;
}

static void kill_nodes(uint32_t first, uint32_t count) {
    for (uint32_t k = first; k < first + count; k++) {
        g_cf.nodes[k].op = OP_NOP;
        g_cf.nodes[k].flags = FLAG_DEAD;
    }
}

/* Read a module variable without retaining it: only quiet code ran since, and
 * runtime property reads hold the receiver themselves around a getter. Keep
 * the check for a constant that is not initialized yet. */
static bool borrow_global_read(TsParser *p, TsValue *value) {
    uint32_t w = value->wire;
    if (value->type != TS_TYPE_ANY || w < p->core->start_node + 2 ||
        !is_extern_call(w, 1, CF_STR_LIT("__cf_ts_any_retain")) || g_cf.nodes[w - 1].op != OP_ARG) return false;
    uint16_t source = g_cf.nodes[w - 1].in0;
    if (source != w - 2 || g_cf.nodes[source].op != OP_MEM_LD ||
        g_cf.nodes[g_cf.nodes[source].in0].op != OP_GLOB_ADDR || !quiet_since(w, w)) return false;
    kill_nodes(w - 1, 2);
    value->wire = source;
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, source, ready);
    runtime_call(p, CF_STR_LIT("__cf_ts_any_retain"), TS_TYPE_ANY, value, 1);
    branch(p, OP_LABEL, WIRE_NONE, ready);
    return true;
}

/* Reference counts are touched by compiled code where it matters: in loops, and
 * unless the function is already large. Both strings and boxes start with one. */
static bool inline_counts(TsParser *p) {
    return p->control && g_cf.node_count - p->core->start_node < MAX_NODES / 4;
}

static void retain_inline(TsParser *p, uint16_t wire) {
    uint32_t immortal = label(p);
    uint16_t refs = emit(p, OP_MEM_LD, 0, MEM_I64, wire, WIRE_NONE, 0);
    branch(p, OP_BRZ, refs, immortal);
    uint16_t more = op(p, OP_ADD, 0, refs, constant(p, FLAG_NONNEG, 1));
    uint16_t store = emit(p, OP_MEM_ST, 0, MEM_I64, wire, WIRE_NONE, 0);
    g_cf.nodes[store].in2 = more;
    branch(p, OP_LABEL, WIRE_NONE, immortal);
}

static void release_counted(TsParser *p, TsValue value) {
    if (!inline_counts(p) || (value.type != TS_TYPE_ANY && value.type != TS_TYPE_STRING) || string_is_literal(value)) {
        release_value(p, value);
        return;
    }
    uint32_t last = label(p), done = label(p);
    uint16_t refs = emit(p, OP_MEM_LD, 0, MEM_I64, value.wire, WIRE_NONE, 0);
    branch(p, OP_BRZ, refs, done);
    uint16_t rest = op(p, OP_SUB, 0, refs, constant(p, FLAG_NONNEG, 1));
    branch(p, OP_BRZ, rest, last);
    uint16_t store = emit(p, OP_MEM_ST, 0, MEM_I64, value.wire, WIRE_NONE, 0);
    g_cf.nodes[store].in2 = rest;
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, last);
    release_value(p, value);
    branch(p, OP_LABEL, WIRE_NONE, done);
}

/* The header of a collection is part of its box. */
static uint16_t header_field(TsParser *p, uint16_t box, uint8_t kind, size_t field) {
    return emit(p, OP_MEM_LD, 0, kind, box, WIRE_NONE, (int32_t)(offsetof(TsAggregate, collection) + field));
}

static uint16_t entry_address(TsParser *p, uint16_t entries, uint16_t i) {
    return op(p, OP_ADD, 0, entries, op(p, OP_MUL, 0, i, constant(p, FLAG_NONNEG, sizeof(CfTsProperty))));
}

static void check_array(TsParser *p, uint16_t box, uint32_t slow) {
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, box, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_ARRAY), slow);
}

static uint16_t array_index(TsParser *p, TsValue index, uint32_t slow) {
    const Node *node = &g_cf.nodes[index.wire];
    if (node->op == OP_ITOF) return node->in0;
    uint16_t i = op(p, OP_FTOU, 0, index.wire, WIRE_NONE);
    uint16_t back = op(p, OP_UTOF, FLAG_FLOAT, i, WIRE_NONE);
    branch(p, OP_BRZ, emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, back, index.wire, 0), slow);
    return i;
}

enum { PLACE_BOX = 1, PLACE_FIXED = 2 };

/* Set nodes aside before the outermost loop for the property accesses in it. */
static TsLoopSites reserve_sites(TsParser *p) {
    TsLoopSites sites = {0};
    if (p->control) return sites;
    sites.none = constant(p, 0, -1);
    sites.next = g_cf.node_count;
    for (unsigned i = 0; i < TS_LOOP_SITES; i++) emit(p, OP_NOP, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    kill_nodes(sites.next, TS_LOOP_SITES);
    sites.end = g_cf.node_count;
    return sites;
}

/* The slots of a property access in a loop. An address used twice has one pair. */
static bool site_slots(TsParser *p, uint16_t site, uint16_t *object, uint16_t *place) {
    TsControl *loop = p->control;
    bool repeats = false;
    if (!loop) return false;
    for (; loop->outer; loop = loop->outer) repeats |= !loop->is_switch;
    if (!repeats && loop->is_switch) return false;
    TsLoopSites *sites = &loop->sites;
    unsigned used = TS_LOOP_SITES - (sites->end - sites->next);
    if (!sites->end) return false;
    for (unsigned i = 0; i < used; i++)
        if (sites->known[i].site == site) {
            *object = sites->known[i].object;
            *place = sites->known[i].place;
            return true;
        }
    if (sites->next == sites->end) return false;
    *object = slot(p, TY_I64);
    *place = slot(p, TY_I64);
    Node *n = &g_cf.nodes[sites->next++];
    n->op = OP_FFLOP_WR;
    n->flags = value_flags(TY_I64);
    n->in0 = sites->none;
    n->imm = *object;
    sites->known[used].site = site;
    sites->known[used].object = *object;
    sites->known[used].place = *place;
    return true;
}

/* Find the value of a property where this access found it last time. One
 * comparison tells that the object looks the same; it goes on at `hit` with
 * the place in the slot returned. It is then a number in the object, or with
 * `boxed` a box. Seldom, and then here, the place is known but unlike that:
 * the results are the address and whether there is a box. Outside loops what
 * was seen is not worth keeping in slots. */
static uint16_t find_place(TsParser *p, TsValue object, uint16_t site, uint16_t key, bool boxed,
                           uint32_t hit, uint32_t slow, uint16_t *box) {
    uint16_t saw = 0, place;
    /* Computed keys can change or re-enter this site with another key.
     * Always validate the site's current key before using its offsets. */
    bool kept = key == WIRE_NONE && site_slots(p, site, &saw, &place);
    if (key != WIRE_NONE) {
        uint16_t saved = emit(p, OP_MEM_LD, 0, MEM_I64, site, WIRE_NONE, offsetof(CfTsKeySite, key));
        uint32_t same = label(p);
        branch(p, OP_BRNZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, key, saved, 0), same);
        branch(p, OP_BRZ, saved, slow);
        TsValue args[] = {ts_value(TS_TYPE_STRING, key), ts_value(TS_TYPE_STRING, saved)};
        branch(p, OP_BRZ, runtime_call(p, CF_STR_LIT("__cf_ts_string_equal"), TY_BOOL, args, 2).wire, slow);
        branch(p, OP_LABEL, WIRE_NONE, same);
    }
    if (!kept) place = slot(p, TY_I64);
    uint32_t miss = label(p), found = label(p), other = label(p), outside = label(p), have = label(p);
    uint16_t head = emit(p, OP_MEM_LD, 0, MEM_I64, object.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    if (kept) {
        branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, head, read_slot(p, TY_I64, saw), 0), miss);
        branch(p, OP_JMP, WIRE_NONE, hit);
        rare(p, miss);
        p->seldom++;
    }
    uint16_t at = slot(p, TY_I64), base = slot(p, TY_I64);
    for (int way = 0; way <= CF_TS_SITE_FIXED; way++) {
        uint16_t table = site;
        int off = offsetof(CfTsSite, fixed) + way * sizeof(CfTsSeen);
        if (way == CF_TS_SITE_FIXED) {
            /* The shape occupies the high 32 bits. Scale its low bits by
             * 16 bytes per entry as part of the shift. */
            uint16_t index = op(p, OP_LSR, 0, head, constant(p, FLAG_NONNEG, 28));
            index = op(p, OP_AND, 0, index, constant(p, FLAG_NONNEG, (CF_TS_SITE_BUCKETS - 1) * sizeof(CfTsSeen)));
            table = op(p, OP_ADD, 0, site, index);
            off = 0;
        }
        uint16_t seen = emit(p, OP_MEM_LD, 0, MEM_I64, table, WIRE_NONE, off);
        uint16_t location = emit(p, OP_MEM_LD, 0, MEM_I64, table, WIRE_NONE, off + offsetof(CfTsSeen, place));
        write_slot(p, ts_value(TY_I64, location), at);
        uint16_t match = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, head, seen, 0);
        if (way < CF_TS_SITE_FIXED) branch(p, OP_BRNZ, match, found);
        else branch(p, OP_BRZ, match, slow);
    }
    branch(p, OP_LABEL, WIRE_NONE, found);
    uint16_t where = read_slot(p, TY_I64, at);
    uint16_t kind = op(p, OP_AND, 0, where, constant(p, 0, INT64_MIN | PLACE_BOX | PLACE_FIXED));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, kind, WIRE_NONE, boxed ? PLACE_BOX : 0), other);
    if (kept) write_slot(p, ts_value(TY_I64, head), saw);
    write_slot(p, ts_value(TY_I64, boxed ? op(p, OP_SUB, 0, where, constant(p, FLAG_NONNEG, PLACE_BOX)) : where), place);
    branch(p, OP_JMP, WIRE_NONE, hit);
    rare(p, other);
    if (!kept) p->seldom++;
    write_slot(p, ts_value(TY_I64, object.wire), base);
    branch(p, OP_BRNZ, op(p, OP_LSR, 0, where, constant(p, FLAG_NONNEG, 63)), outside);
    branch(p, OP_JMP, WIRE_NONE, have);
    rare(p, outside);
    write_slot(p, ts_value(TY_I64, header_field(p, object.wire, MEM_I64, offsetof(CfTsCollection, entries))), base);
    branch(p, OP_LABEL, WIRE_NONE, have);
    uint16_t offset = op(p, OP_AND, 0, where, constant(p, FLAG_NONNEG, INT64_MAX & ~3));
    write_slot(p, ts_value(TY_I64, op(p, OP_ADD, 0, read_slot(p, TY_I64, base), offset)), at);
    *box = op(p, OP_AND, 0, where, constant(p, FLAG_NONNEG, PLACE_BOX | PLACE_FIXED));
    p->place_at = at;
    return place;
}

/* Hand out the value of a property as `deliver` does for an entry. */
static void deliver_field(TsParser *p, TsValue object, uint16_t site, uint16_t key, uint16_t out,
                          uint16_t owner, uint16_t number, uint32_t clean, uint32_t slow, bool own) {
    bool boxed = clean == NO_LABEL;
    uint32_t hit = label(p), got = label(p);
    unsigned seldom = p->seldom;
    uint16_t kind, place = find_place(p, object, site, key, boxed, hit, slow, &kind);
    uint16_t address = read_slot(p, TY_I64, p->place_at);
    uint32_t other = label(p);
    uint16_t box = op(p, OP_AND, 0, kind, constant(p, FLAG_NONNEG, PLACE_BOX));
    if (boxed) branch(p, OP_BRZ, box, slow);
    else {
        branch(p, OP_BRNZ, box, other);
        write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, address, WIRE_NONE, 0)), number);
        branch(p, OP_JMP, WIRE_NONE, clean);
        rare(p, other);
    }
    write_slot(p, ts_value(TS_TYPE_ANY, emit(p, OP_MEM_LD, 0, MEM_I64, address, WIRE_NONE, 0)), out);
    branch(p, OP_JMP, WIRE_NONE, got);
    p->seldom = seldom;
    branch(p, OP_LABEL, WIRE_NONE, hit);
    uint16_t offset = read_slot(p, TY_I64, place);
    if (boxed) write_slot(p, ts_value(TS_TYPE_ANY, emit(p, OP_MEM_LD, 0, MEM_AUX(MEM_I64, 0), object.wire, offset, 0)), out);
    else {
        write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 0), object.wire, offset, 0)), number);
        branch(p, OP_JMP, WIRE_NONE, clean);
    }
    if (boxed) branch(p, OP_LABEL, WIRE_NONE, got);
    else rare(p, got);
    if (own) retain_inline(p, read_slot(p, TS_TYPE_ANY, out));
    else write_slot(p, ts_value(TS_TYPE_ANY, constant(p, FLAG_NONNEG, 0)), owner);
}

static void refresh_view(TsParser *p, const TsLocal *local) {
    uint32_t known = label(p), unknown = label(p);
    branch(p, OP_BRZ, read_slot(p, TY_I64, local->view_length), unknown);
    branch(p, OP_JMP, WIRE_NONE, known);
    rare(p, unknown);
    uint16_t box = read_slot(p, TS_TYPE_ANY, local->slot);
    check_array(p, box, known);
    branch(p, OP_BRNZ, header_field(p, box, MEM_U8, offsetof(CfTsCollection, dense_kind)), known);
    write_slot(p, ts_value(TY_I64, header_field(p, box, MEM_I64, offsetof(CfTsCollection, entries))), local->view_entries);
    write_slot(p, ts_value(TY_I64, header_field(p, box, MEM_I64, offsetof(CfTsCollection, length))), local->view_length);
    branch(p, OP_LABEL, WIRE_NONE, known);
}

static void refresh_views(TsParser *p, const TsLocal *except) {
    for (unsigned i = 0; i < p->local_count; i++)
        if (p->locals[i].view_length && &p->locals[i] != except) refresh_view(p, &p->locals[i]);
}

/* An argument that only a call uses is computed next to the call. */
static bool forget_argument(TsParser *p, uint16_t wire, uint8_t kind) {
    if (wire < p->core->start_node || g_cf.nodes[wire].op != kind) return false;
    for (uint32_t k = wire + 1u; k < g_cf.node_count; k++) {
        const Node *n = &g_cf.nodes[k];
        if (!(n->flags & FLAG_DEAD) && (n->in0 == wire || n->in1 == wire || n->in2 == wire)) return false;
    }
    kill_nodes(wire, 1);
    return true;
}

/* When the last thing computed is an array element or a property, look at it
 * where it is instead of taking a reference, and likewise at the elements and
 * properties it was reached through. The caller must finish with the value
 * before anything can change them, and then call release_element(). A number
 * in a packed array goes to the slot `number`, if given, and the value is zero. */
/* Whether an entry holds a number itself rather than a box. */
static uint16_t entry_numeric(TsParser *p, uint16_t entry) {
    return emit(p, OP_MEM_LD, 0, MEM_U16, entry, WIRE_NONE, (int32_t)offsetof(CfTsProperty, numeric));
}

/* Hand out the value of an entry. A number goes to `clean`, or to `slow` to
 * get a box when the caller did not ask for numbers. */
static void deliver(TsParser *p, uint16_t entry, uint16_t out, uint16_t owner, uint16_t number,
                    uint32_t clean, uint32_t slow, bool own) {
    uint16_t numeric = entry_numeric(p, entry);
    if (clean != NO_LABEL) {
        uint32_t other = label(p);
        branch(p, OP_BRZ, numeric, other);
        write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, entry, WIRE_NONE,
                                            (int32_t)offsetof(CfTsProperty, slot))), number);
        branch(p, OP_JMP, WIRE_NONE, clean);
        rare(p, other);
    } else branch(p, OP_BRNZ, numeric, slow);
    uint16_t item = emit(p, OP_MEM_LD, 0, MEM_I64, entry, WIRE_NONE, (int32_t)offsetof(CfTsProperty, slot));
    write_slot(p, ts_value(TS_TYPE_ANY, item), out);
    if (own) retain_inline(p, item);
    else write_slot(p, ts_value(TS_TYPE_ANY, constant(p, FLAG_NONNEG, 0)), owner);
}

/* With `clean`, a number that belongs to the array or object goes there, where
 * only the owners before the last can hold anything; the rest seldom runs.
 * With `own` the result has its own reference and the last owner is unset. */
static TsElement take_element_as(TsParser *p, TsValue *value, uint16_t number, uint32_t clean, bool own) {
    TsElement element = {0};
    uint32_t w = value->wire;
    /* Each inline read uses two slots; leave room in very large functions. */
    if (value->type != TS_TYPE_ANY || w == WIRE_NONE || w < p->core->start_node + 3 || w >= g_cf.node_count ||
        p->core->num_locals + 64 > MAX_LOCALS) return element;
    bool computed = is_extern_call(w, 3, CF_STR_LIT("__cf_ts_get_key_at"));
    bool named = computed || is_extern_call(w, 3, CF_STR_LIT("__cf_ts_get_name_at"));
    if (!named && !is_extern_call(w, 2, CF_STR_LIT("__cf_ts_get_index"))) return element;
    uint8_t count = named ? 3 : 2;
    TsValue args[3];
    for (uint8_t i = 0; i < count; i++) {
        if (g_cf.nodes[w - count + i].op != OP_ARG) return element;
        args[i] = ts_value(i == 0 ? TS_TYPE_ANY : !named ? TY_F64 : i == 1 ? TS_TYPE_STRING : TY_I64,
                           g_cf.nodes[w - count + i].in0);
    }
    /* The call may have made the views of the loop unknown. */
    uint32_t next = p->unknown.call == w ? p->unknown.end : w + 1, last = next - 1;
    bool held = p->held.wire == w && p->held.element.taken && p->held.end <= g_cf.node_count;
    if (held) {
        if (p->held.element.count == 4) return element;
        last = p->held.end - 1;
    } else if (next + 1 < g_cf.node_count && g_cf.nodes[next].op == OP_ARG && g_cf.nodes[next].in0 == args[0].wire &&
               is_extern_call(next + 1, 1, CF_STR_LIT("__cf_ts_any_release"))) last = next + 1;
    bool releases = !held && last > next;
    if (!quiet_since(last, w)) return element;
    kill_nodes(w - count, count + 1u);
    if (last != w) kill_nodes(w + 1, last - w);
    if (held) element = p->held.element;
    else if (releases) element.array[element.arrays++] = args[0].wire;
    p->held.wire = p->unknown.call = 0;
    element.taken = true;
    unsigned seldom = p->seldom;

    uint32_t slow = label(p), done = label(p);
    uint16_t source = g_cf.nodes[args[1].wire].in0;
    int32_t text = g_cf.nodes[args[1].wire].imm;
    bool integer = !named && forget_argument(p, args[1].wire, OP_ITOF);
    bool literal = named && forget_argument(p, args[1].wire, OP_STR_ADDR);
    uint16_t out = slot(p, TS_TYPE_ANY), owner = slot(p, TS_TYPE_ANY);
    element.owners[element.count++] = owner;
    uint16_t zero = constant(p, FLAG_NONNEG, 0), entry;
    if (named) {
        deliver_field(p, args[0], args[2].wire, computed ? args[1].wire : WIRE_NONE,
                      out, owner, number, clean, slow, own);
    } else {
        uint16_t i = integer ? source : array_index(p, args[1], slow);
        const TsLocal *view = viewed_local(p, args[0].wire);
        if (view) {
            uint32_t unknown = label(p);
            branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, read_slot(p, TY_I64, view->view_length), 0), unknown);
            entry = entry_address(p, read_slot(p, TY_I64, view->view_entries), i);
            deliver(p, entry, out, owner, number, clean, slow, own);
            branch(p, OP_JMP, WIRE_NONE, done);
            rare(p, unknown);
            p->seldom++;
        }
        check_array(p, args[0].wire, slow);
        uint16_t length = header_field(p, args[0].wire, MEM_I64, offsetof(CfTsCollection, length));
        branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, length, 0), slow);
        uint16_t dense = header_field(p, args[0].wire, MEM_U8, offsetof(CfTsCollection, dense_kind));
        if (number != WIRE_NONE) {
            uint32_t boxed = label(p);
            branch(p, OP_BRZ, dense, boxed);
            branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, dense, WIRE_NONE, CF_TS_DENSE_NUMBER), slow);
            uint16_t data = header_field(p, args[0].wire, MEM_I64, offsetof(CfTsCollection, dense_data));
            write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), data, i, 0)), number);
            if (clean != NO_LABEL) branch(p, OP_JMP, WIRE_NONE, clean);
            else {
                write_slot(p, ts_value(TS_TYPE_ANY, zero), out);
                write_slot(p, ts_value(TS_TYPE_ANY, zero), owner);
                branch(p, OP_JMP, WIRE_NONE, done);
            }
            branch(p, OP_LABEL, WIRE_NONE, boxed);
        } else branch(p, OP_BRNZ, dense, slow);
        entry = entry_address(p, header_field(p, args[0].wire, MEM_I64, offsetof(CfTsCollection, entries)), i);
        deliver(p, entry, out, owner, number, clean, slow, own);
    }
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, slow);
    p->seldom++;
    if (integer) args[1].wire = op(p, OP_ITOF, FLAG_FLOAT, source, WIRE_NONE);
    if (literal) args[1].wire = string_address(p, (uint32_t)text);
    CfStr helper = computed ? CF_STR_LIT("__cf_ts_get_key_at") :
                   named ? CF_STR_LIT("__cf_ts_get_name_at") : CF_STR_LIT("__cf_ts_get_index");
    if (named && clean != NO_LABEL) {
        /* Numeric misses, including objects without shapes, need no box either. */
        CfStr lookup = computed ? CF_STR_LIT("__cf_ts_key_field_at") : CF_STR_LIT("__cf_ts_field_at");
        uint16_t field = runtime_call(p, lookup, TY_I64, args, 3).wire;
        uint32_t generic = label(p);
        branch(p, OP_BRZ, field, generic);
        deliver(p, field, out, owner, number, clean, generic, own);
        branch(p, OP_JMP, WIRE_NONE, done);
        rare(p, generic);
        helper = CF_STR_LIT("__cf_ts_get_name");
        count = 2;
    }
    TsValue owned = runtime_call(p, helper, TS_TYPE_ANY, args, count);
    write_slot(p, owned, out);
    if (!own) write_slot(p, owned, owner);
    p->seldom = seldom;
    if (clean != NO_LABEL) rare(p, done);
    else branch(p, OP_LABEL, WIRE_NONE, done);
    value->wire = read_slot(p, TS_TYPE_ANY, out);
    return element;
}

static TsElement take_element_or_number(TsParser *p, TsValue *value, uint16_t number, uint32_t clean) {
    return take_element_as(p, value, number, clean, false);
}

static TsElement take_element(TsParser *p, TsValue *value) {
    return take_element_or_number(p, value, WIRE_NONE, NO_LABEL);
}

static void release_owner_at(TsParser *p, uint16_t slot) {
    uint32_t done = label(p), held = label(p);
    uint16_t owner = read_slot(p, TS_TYPE_ANY, slot);
    branch(p, OP_BRNZ, owner, held);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, held);
    release_value(p, ts_value(TS_TYPE_ANY, owner));
    branch(p, OP_LABEL, WIRE_NONE, done);
}

static void release_owner(TsParser *p, TsElement element) {
    release_owner_at(p, element.owners[element.count - 1]);
}

static void release_owners(TsParser *p, TsElement element, unsigned count) {
    while (count) release_owner_at(p, element.owners[--count]);
    while (element.arrays) release_value(p, ts_value(TS_TYPE_ANY, element.array[--element.arrays]));
}

static void release_element(TsParser *p, TsElement element) {
    release_owners(p, element, element.count);
}

static TsValue own_taken(TsParser *p, TsElement element, TsValue value) {
    uint32_t owned = label(p);
    branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, element.owners[element.count - 1]), owned);
    retain_inline(p, value.wire);
    branch(p, OP_LABEL, WIRE_NONE, owned);
    release_owners(p, element, element.count - 1u);
    return value;
}

/* A reference of its own to the last thing computed, without a call if it is
 * an element or a property. */
static TsValue own_element(TsParser *p, TsValue value) {
    if (value.type != TS_TYPE_ANY || !inline_counts(p)) return value;
    TsElement element = take_element_as(p, &value, WIRE_NONE, NO_LABEL, true);
    if (element.taken) release_owners(p, element, element.count - 1u);
    return value;
}

static TsValue box_unless(TsParser *p, uint16_t number, uint16_t box) {
    uint32_t have = label(p);
    branch(p, OP_BRNZ, read_slot(p, TS_TYPE_ANY, box), have);
    TsValue made = ts_value(TY_F64, read_slot(p, TY_F64, number));
    write_slot(p, runtime_call(p, CF_STR_LIT("__cf_ts_any_from_number"), TS_TYPE_ANY, &made, 1), box);
    branch(p, OP_LABEL, WIRE_NONE, have);
    return ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, box));
}

/* A value for the slots of a split one. */
static TsValue split_value(TsParser *p, uint16_t number, uint16_t box) {
    TsValue value = {0};
    value.split.first = g_cf.node_count;
    value.split.number = number;
    value.split.box = box;
    value.wire = box_unless(p, number, box).wire;
    value.type = TS_TYPE_ANY;
    value.split.read = value.wire;
    return value;
}

static bool split_usable(const TsValue *value) {
    uint16_t wire = value->wire;
    if (value->type != TS_TYPE_ANY || !value->split.read || wire != value->split.read) return false;
    for (uint32_t k = wire + 1u; k < g_cf.node_count; k++) {
        const Node *n = &g_cf.nodes[k];
        if (!(n->flags & FLAG_DEAD) && (n->in0 == wire || n->in1 == wire || n->in2 == wire)) return false;
    }
    return true;
}

/* Use the slots of a split value instead of its box, which is then not made.
 * They hold the reference. */
static bool split_taken(TsValue *value) {
    if (!split_usable(value)) return false;
    kill_nodes(value->split.first, value->split.read + 1u - value->split.first);
    return true;
}

/* Split a value: only `split` of the result is to be used. */
static TsValue split_number(TsParser *p, TsValue value) {
    if (split_taken(&value)) return value;
    uint16_t number = slot(p, TY_F64), box = slot(p, TS_TYPE_ANY);
    write_slot(p, ts_value(TS_TYPE_ANY, constant(p, FLAG_NONNEG, 0)), box);
    uint32_t other = label(p), done = label(p);
    TsElement element = take_element_as(p, &value, number, done, true);
    if (element.taken) p->seldom++;
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, value.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER), other);
    write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, value.wire, WIRE_NONE,
                                        (int32_t)offsetof(CfTsAny, as))), number);
    release_value(p, value);
    branch(p, OP_JMP, WIRE_NONE, done);
    rare(p, other);
    write_slot(p, value, box);
    if (element.taken) p->seldom--;
    branch(p, OP_LABEL, WIRE_NONE, done);
    if (element.taken) release_owners(p, element, element.count - 1u);
    value.split.number = number;
    value.split.box = box;
    return value;
}

/* Put the number in `value`, a taken element, into the slot `number`, where a
 * packed array already has it. Other values branch to `slow`. */
static void unbox_number(TsParser *p, TsValue value, uint16_t number, uint32_t slow) {
    uint32_t have = label(p);
    branch(p, OP_BRZ, value.wire, have);
    uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, value.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
    branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_NUMBER), slow);
    write_slot(p, ts_value(TY_F64, emit(p, OP_MEM_LD, FLAG_FLOAT, MEM_F64, value.wire, WIRE_NONE,
                                        (int32_t)offsetof(CfTsAny, as))), number);
    branch(p, OP_LABEL, WIRE_NONE, have);
}

static void release_locals(TsParser *p, unsigned first) {
    if (first < p->borrowed_params) first = p->borrowed_params;
    for (unsigned i = p->local_count; i > first; i--) {
        const TsLocal *local = &p->locals[i - 1];
        if (local->borrowed) continue;
        uint8_t type = local->cell ? TS_TYPE_ANY : local->type;
        if (local->optional) release_owner_at(p, local->slot);
        else if (managed_type(type)) release_counted(p, ts_value(type, read_slot(p, type, local->slot)));
    }
}

static uint16_t bool_box_pointer(TsParser *p, uint16_t bool_wire);

static const CfTsBigInt *bigint_constant(TsValue value);

static bool exact_int_const(TsValue value, int64_t *out) {
    if (value.type == TS_TYPE_INT && g_cf.nodes[value.wire].op == OP_CONST &&
        !(g_cf.nodes[value.wire].flags & FLAG_FLOAT)) {
        *out = g_cf.consts[g_cf.nodes[value.wire].imm];
        return true;
    }
    if (value.type == TY_F64 && g_cf.nodes[value.wire].op == OP_CONST &&
        (g_cf.nodes[value.wire].flags & FLAG_FLOAT)) {
        double d;
        memcpy(&d, &g_cf.consts[g_cf.nodes[value.wire].imm], sizeof(d));
        if (d >= -1073741824.0 && d <= 1073741824.0 && (double)(int64_t)d == d) {
            *out = (int64_t)d;
            return true;
        }
    }
    return false;
}

static TsValue coerce(TsParser *p, int line, uint8_t expected, TsValue value) {
    value = materialize(p, value);
    if (expected == value.type) return value;
    if (value.type == TS_TYPE_INT) {
        if (expected == TY_F64)
            return ts_value(TY_F64, op(p, OP_ITOF, FLAG_FLOAT, value.wire, WIRE_NONE));
        if (expected == TS_TYPE_ANY) {
            TsValue f = ts_value(TY_F64, op(p, OP_ITOF, FLAG_FLOAT, value.wire, WIRE_NONE));
            return runtime_call(p, CF_STR_LIT("__cf_ts_any_from_number"), TS_TYPE_ANY, &f, 1);
        }
    }
    if (expected == TS_TYPE_INT && value.type == TY_F64) {
        int64_t ci;
        if (exact_int_const(value, &ci))
            return ts_value(TS_TYPE_INT, constant(p, 0, ci));
        return ts_value(TS_TYPE_INT, op(p, OP_FTOI, 0, value.wire, WIRE_NONE));
    }
    if (value.type == TS_TYPE_BIGINT_U64 &&
        (expected == TS_TYPE_BIGINT || expected == TS_TYPE_ANY)) {
        TsValue arg = ts_value(TY_I64, value.wire);
        TsValue boxed = runtime_call(p, CF_STR_LIT("__cf_ts_bigint_from_u64"), TS_TYPE_ANY, &arg, 1);
        return ts_value(expected, boxed.wire);
    }
    if (expected == TS_TYPE_BIGINT_U64 && value.type == TS_TYPE_BIGINT) {
        const CfTsBigInt *bi = bigint_constant(value);
        if (bi && !bi->negative && bi->length <= 2) {
            uint64_t w = bi->length == 0 ? 0 : bi->length == 1 ? (uint64_t)bi->words[0] :
                         (((uint64_t)bi->words[1] << 32) | bi->words[0]);
            return ts_value(TS_TYPE_BIGINT_U64, constant(p, 0, (int64_t)w));
        }
    }
    if (expected == TS_TYPE_ANY && value.type == TS_TYPE_BIGINT)
        return ts_value(TS_TYPE_ANY, value.wire);
    if (expected == TS_TYPE_BIGINT && value.type == TS_TYPE_ANY) {
        runtime_call(p, CF_STR_LIT("__cf_ts_expect_bigint"), TY_VOID, &value, 1);
        return ts_value(TS_TYPE_BIGINT, value.wire);
    }
    CfStr helper = {0};
    if (expected == TS_TYPE_ANY) {
        switch (value.type) {
        case TY_F64: helper = CF_STR_LIT("__cf_ts_any_from_number"); break;
        case TY_BOOL:
            return ts_value(TS_TYPE_ANY, bool_box_pointer(p, value.wire));
        case TS_TYPE_STRING: helper = CF_STR_LIT("__cf_ts_any_from_string"); break;
        }
    } else if (value.type == TS_TYPE_ANY) {
        switch (expected) {
        case TY_F64: helper = CF_STR_LIT("__cf_ts_any_expect_number"); break;
        case TY_BOOL: helper = CF_STR_LIT("__cf_ts_any_expect_bool"); break;
        case TS_TYPE_STRING: helper = CF_STR_LIT("__cf_ts_any_expect_string"); break;
        }
    }
    if (!helper.ptr) {
        require_type(line, expected, value.type);
        return value;
    }
    if (expected == TY_F64 && split_taken(&value)) {
        uint32_t other = label(p), done = label(p);
        uint16_t out = slot(p, TY_F64);
        TsValue box = ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, value.split.box));
        branch(p, OP_BRNZ, box.wire, other);
        write_slot(p, ts_value(TY_F64, read_slot(p, TY_F64, value.split.number)), out);
        branch(p, OP_JMP, WIRE_NONE, done);
        rare(p, other);
        p->seldom++;
        write_slot(p, runtime_call(p, helper, expected, &box, 1), out);
        release_value(p, box);
        p->seldom--;
        branch(p, OP_LABEL, WIRE_NONE, done);
        return ts_value(TY_F64, read_slot(p, TY_F64, out));
    }
    if (value.type == TS_TYPE_ANY && expected == TY_F64) {
        uint16_t number = slot(p, TY_F64);
        uint32_t clean = label(p);
        TsElement element = take_element_or_number(p, &value, number, clean);
        if (!element.taken) {
            TsValue converted = runtime_call(p, helper, expected, &value, 1);
            release_value(p, value);
            return converted;
        }
        uint32_t slow = label(p), done = label(p);
        p->seldom++;
        unbox_number(p, value, number, slow);
        branch(p, OP_JMP, WIRE_NONE, done);
        rare(p, slow);
        write_slot(p, runtime_call(p, helper, expected, &value, 1), number);
        branch(p, OP_LABEL, WIRE_NONE, done);
        release_owner(p, element);
        p->seldom--;
        branch(p, OP_LABEL, WIRE_NONE, clean);
        release_owners(p, element, element.count - 1u);
        return ts_value(TY_F64, read_slot(p, TY_F64, number));
    }
    TsElement element = take_element(p, &value);
    if (element.taken && expected == TS_TYPE_STRING && inline_counts(p)) {
        uint32_t slow = label(p), done = label(p);
        uint16_t text = slot(p, TS_TYPE_STRING);
        uint16_t tag = emit(p, OP_MEM_LD, 0, MEM_U32, value.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, tag));
        branch(p, OP_BRZ, emit(p, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, tag, WIRE_NONE, CF_TS_STRING), slow);
        uint16_t string = emit(p, OP_MEM_LD, 0, MEM_I64, value.wire, WIRE_NONE, (int32_t)offsetof(CfTsAny, as));
        retain_inline(p, string);
        write_slot(p, ts_value(TS_TYPE_STRING, string), text);
        branch(p, OP_JMP, WIRE_NONE, done);
        rare(p, slow);
        write_slot(p, runtime_call(p, helper, expected, &value, 1), text);
        branch(p, OP_LABEL, WIRE_NONE, done);
        release_element(p, element);
        return ts_value(TS_TYPE_STRING, read_slot(p, TS_TYPE_STRING, text));
    }
    TsValue converted = runtime_call(p, helper, expected, &value, 1);
    if (element.taken) release_element(p, element);
    else release_value(p, value);
    return converted;
}

static const CfTsString *literal_string(uint32_t offset);

/* Consume a string and return the UTF-16 code unit count before releasing it. */
static uint16_t string_length(TsParser *p, TsValue value) {
    value = materialize(p, value);
    if (string_is_literal(value)) {
        const CfTsString *s = literal_string(g_cf.nodes[value.wire].imm);
        return constant(p, FLAG_NONNEG, (int64_t)s->length);
    }
    bool borrowed = borrow_local_read(p, &value);
    uint16_t length = emit(p, OP_MEM_LD, 0, MEM_I64, value.wire, WIRE_NONE, offsetof(CfTsString, length));
    if (!borrowed) release_value(p, value);
    return length;
}

static TsValue to_condition(TsParser *p, TsValue value, int line) {
    if (value.type == TY_BOOL) return value;
    if (value.type == TS_TYPE_STRING || value.type == TS_TYPE_CONCAT) {
        uint16_t length = string_length(p, value);
        uint16_t zero = constant(p, FLAG_NONNEG, 0);
        return ts_value(TY_BOOL, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, length, zero, 0));
    }
    if (value.type == TS_TYPE_INT) {
        uint16_t zero = constant(p, FLAG_NONNEG, 0);
        return ts_value(TY_BOOL, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, value.wire, zero, 0));
    }
    if (value.type == TY_F64) {
        /* Ordered |x| > 0 rejects both signed zeros and NaN. As in compare(),
         * keep the boolean result when branching on a false comparison. */
        uint16_t magnitude = op(p, OP_FABS, FLAG_FLOAT, value.wire, WIRE_NONE);
        uint16_t zero = constant(p, FLAG_FLOAT, 0);
        uint16_t test = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GT, magnitude, zero, 0);
        return ts_value(TY_BOOL, boolean_bit(p, test));
    }
    value = coerce(p, line, TS_TYPE_ANY, value);
    TsElement element = take_element(p, &value);
    TsValue result = runtime_call(p, CF_STR_LIT("__cf_ts_any_truthy"), TY_BOOL, &value, 1);
    if (element.taken) release_element(p, element);
    else release_value(p, value);
    return result;
}

static void restart_with(bool *finding) {
    *finding = true;
    longjmp(ts_restart, 1);
}

static uint16_t global_address(TsParser *p, uint32_t id) {
    if (lowering_functions) global_shared[id] = true;
    if (global_promoted[id]) restart_with(&global_captured[id]);
    return emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, g_cf.globals[id].data_off);
}

/* An unboxed module variable holds this until it is initialized. Arithmetic
 * never makes this NaN: it would have to read one first. */
#define TS_UNSET_NUMBER INT64_C(0x7ff4cfab5e7d1ead)
#define TS_UNSET_BOOLEAN 2

static bool unboxed_global(uint32_t id) {
    return global_types[id] == TY_F64 || global_types[id] == TY_BOOL;
}

static TsValue unboxed_global_value(TsParser *p, uint32_t id) {
    bool number = global_types[id] == TY_F64;
    uint16_t address = global_address(p, id);
    uint16_t wire = emit(p, OP_MEM_LD, number ? FLAG_FLOAT : 0, number ? MEM_F64 : MEM_I64, address, WIRE_NONE, 0);
    if (!global_ready[id] || p->core != &g_cf.cores[g_cf.main_core_id]) {
        uint32_t ready = label(p);
        uint16_t bits = number ? emit(p, OP_MEM_LD, 0, MEM_I64, address, WIRE_NONE, 0) : wire;
        uint16_t unset = constant(p, FLAG_NONNEG, number ? TS_UNSET_NUMBER : TS_UNSET_BOOLEAN);
        branch(p, OP_BRZ, emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, bits, unset, 0), ready);
        TsValue none = ts_value(TS_TYPE_ANY, constant(p, FLAG_NONNEG, 0));
        runtime_call(p, CF_STR_LIT("__cf_ts_any_retain"), TS_TYPE_ANY, &none, 1);
        branch(p, OP_LABEL, WIRE_NONE, ready);
    }
    return ts_value(global_types[id], number ? wire : boolean_bit(p, wire));
}

static TsValue global_value(TsParser *p, uint32_t id) {
    if (unboxed_global(id)) return unboxed_global_value(p, id);
    uint16_t wire = emit(p, OP_MEM_LD, 0, MEM_I64, global_address(p, id), WIRE_NONE, 0);
    return (TsValue){.type = TS_TYPE_ANY, .wire = wire, .class_id = global_classes[id]};
}

static TsValue function_value(TsParser *p, uint32_t fn);
static TsValue string_literal(TsParser *p, TsToken token);

static TsValue local_value(TsParser *p, TsToken name) {
    if (p->needs_super && name.kind == TS_THIS)
        ts_die(name.line, "cannot access this before super()");
    check_runtime_binding(p, name);
    TsLocal *local = find_local(p, name.text);
    if (local) {
        if (local->const_bi_off)
            return ts_value(TS_TYPE_BIGINT, string_address(p, local->const_bi_off - 1));
        if (local->cell) {
            TsValue args[] = {ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, local->slot)),
                              ts_value(TY_F64, constant(p, FLAG_FLOAT, 0))};
            TsValue item = runtime_call(p, CF_STR_LIT("__cf_ts_item"), TS_TYPE_ANY, args, 2);
            item.class_id = local->class_id;
            return coerce(p, name.line, local->type, item);
        }
        uint16_t wire = read_slot(p, local->type, local->slot);
        TsValue value = {.type = local->type, .elem_type = local->elem_type, .wire = wire,
                         .dense_local = local->dense_base_slot ? (uint16_t)((local - p->locals) + 1) : 0,
                         .class_id = local->class_id, .nonneg = local->nonneg};
        return retain_value(p, value);
    }
    const TsBinding *binding = find_binding(p->file, name.text);
    if (binding && binding->kind == TS_CLASS_DECL) return class_value(p, binding->id);
    if (binding && binding->kind == TS_FUNC) return function_value(p, binding->id);
    if (binding && binding->kind == TS_GLOBAL && global_const_str[binding->id].text.ptr)
        return string_literal(p, global_const_str[binding->id]);
    if (global_binding(binding))
        return retain_value(p, global_value(p, binding->id));
    ts_die(name.line, "unknown variable '%.*s'", CF_STR_FMT(name.text));
}

static TsValue empty_value(TsParser *p, bool is_null) {
    TsValue arg = ts_value(TY_BOOL, constant(p, FLAG_BOOL | FLAG_NONNEG, is_null));
    return runtime_call(p, CF_STR_LIT("__cf_ts_any_empty"), TS_TYPE_ANY, &arg, 1);
}

static TsValue call_builtin(TsParser *p, CfStr helper, uint8_t result_type, TsValue *args, uint8_t count) {
    TsValue result = runtime_call(p, helper, result_type, args, count);
    for (uint8_t i = count; i; i--) release_value(p, args[i - 1]);
    return result;
}

/* A read-only, non-cell local already owns its value for the whole scope.
 * Builtin helpers borrow their receiver, so the temporary retain around a
 * receiver expression can be dropped. */
static bool cancel_local_retain(TsParser *p, TsValue *value, bool require_read_only) {
    if (value->type != TS_TYPE_ANY && value->type != TS_TYPE_BIGINT && value->type != TS_TYPE_STRING)
        return false;
    uint32_t w = value->wire;
    if (w < p->core->start_node + 2 || w >= g_cf.node_count) return false;
    Node *call = &g_cf.nodes[w];
    if (call->op != OP_EXTERN_CALL || call->aux != 1 ||
        g_cf.nodes[w - 1].op != OP_ARG || g_cf.nodes[w - 2].op != OP_FFLOP_RD)
        return false;
    CfStr name = cf_str_cstr(g_cf.externs[call->imm].name);
    if (!cf_str_eq(name, CF_STR_LIT("__cf_ts_any_retain")) &&
        !cf_str_eq(name, CF_STR_LIT("__cf_ts_string_retain")))
        return false;
    for (uint32_t k = w + 1; k < g_cf.node_count; k++) {
        const Node *n = &g_cf.nodes[k];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->in0 == w || n->in1 == w || n->in2 == w) return false;
    }
    uint16_t slot_index = g_cf.nodes[w - 2].imm;
    TsLocal *local = NULL;
    for (unsigned i = 0; i < p->local_count; i++)
        if (p->locals[i].slot == slot_index) { local = &p->locals[i]; break; }
    if (!local || local->cell) return false;
    if (require_read_only) {
        if (!local->read_only) return false;
    } else if (!local->read_only) {
        for (uint32_t k = w + 1; k < g_cf.node_count; k++) {
            const Node *n = &g_cf.nodes[k];
            if (!(n->flags & FLAG_DEAD) && n->op == OP_FFLOP_WR && n->imm == (int32_t)slot_index)
                return false;
        }
    }
    value->wire = g_cf.nodes[w - 1].in0;
    g_cf.nodes[w - 1].op = OP_NOP;
    g_cf.nodes[w - 1].flags = FLAG_DEAD;
    call->op = OP_NOP;
    call->flags = FLAG_DEAD;
    return true;
}

static TsValue call_builtin_borrow0(TsParser *p, CfStr helper, uint8_t result_type,
                                    TsValue *args, uint8_t count) {
    bool borrowed = cancel_local_retain(p, &args[0], false);
    TsValue result = runtime_call(p, helper, result_type, args, count);
    for (uint8_t i = count; i; i--) {
        if (i == 1 && borrowed) continue;
        release_value(p, args[i - 1]);
    }
    return result;
}
