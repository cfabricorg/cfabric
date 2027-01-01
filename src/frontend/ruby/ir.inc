static CType abi(int type) {
    if (type >= STR)
        return (CType){.base = TY_I8, .ptr_depth = 1};
    return (CType){.base = type == FLOAT ? TY_F64 : TY_I64};
}
static int flags(int type) {
    return type == FLOAT ? FLAG_FLOAT : type == BOOL ? FLAG_BOOL : 0;
}
static uint16_t emit(Lower *l, int op, int fl, int aux, uint16_t a, uint16_t b, uint16_t c, int imm) {
    if (!l->core)
        return 0;
    if (g_cf.node_count >= MAX_NODES)
        fail("netlist limit exceeded");
    return cf_ir_append(op, fl, aux, a, b, c, imm);
}
static uint16_t node(Lower *l, int op, int fl, int aux, uint16_t a, uint16_t b, int imm) {
    return emit(l, op, fl, aux, a, b, WIRE_NONE, imm);
}
static Value constant(Lower *l, int type, int64_t bits) {
    return value(type, node(l, OP_CONST, FLAG_PURE | flags(type), 0, WIRE_NONE, WIRE_NONE,
                            l->core ? cf_add_const(bits) : 0));
}
static Value integer(Lower *l, int64_t n) {
    return constant(l, INT, n);
}
static Value nil(Lower *l) {
    return constant(l, NIL, 0);
}
static Value string(Lower *l, const char *s) {
    int off = l->core ? cf_store_literal(s, strlen(s) + 1) : 0;
    return value(STR, node(l, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, off));
}
static Value op(Lower *l, int type, int code, Value a, Value b) {
    return value(type, node(l, code, FLAG_PURE | flags(type), 0, a.w, b.w, 0));
}
static Value unary(Lower *l, int type, int code, Value a) {
    return op(l, type, code, a, value(NIL, WIRE_NONE));
}
static Value compare(Lower *l, int cc, Value a, Value b) {
    return value(BOOL, node(l, a.type == FLOAT ? OP_FCMP : OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a.w, b.w, 0));
}
static Value choose(Lower *l, Value test, Value yes, Value no) {
    return value(yes.type, emit(l, OP_MUX, FLAG_PURE | flags(yes.type), 0, yes.w, no.w, test.w, 0));
}
static Value truth(Lower *l, Value v) {
    return v.type == BOOL ? v : constant(l, BOOL, v.type != NIL);
}
static int label(Lower *l) {
    return l->core ? cf_new_label(l->at->line) : 0;
}
static void branch(Lower *l, int code, uint16_t w, int dest) {
    node(l, code, 0, 0, w, WIRE_NONE, dest);
}
static void mark(Lower *l, int dest) {
    branch(l, OP_LABEL, WIRE_NONE, dest);
}
static void jump(Lower *l, int dest) {
    branch(l, OP_JMP, WIRE_NONE, dest);
}
static Local slot(Lower *l, int type) {
    if (!l->core)
        return (Local){.type = type};
    if (l->core->num_locals >= MAX_LOCALS)
        fail("local slot limit exceeded");
    cf_flop_count(l->core, type == FLOAT);
    int id = cf_add_core_slot(l->core, (FlopSlot){.is_fp = type == FLOAT});
    return (Local){.type = type, .slot = id};
}
static Local *bind(Lower *l, CfStr name, int type) {
    if (l->count == MAX_LOCALS)
        fail("too many variables");
    Local *local = &l->locals[l->count++];
    *local = slot(l, type);
    local->name = name;
    return local;
}
static Local *lookup(Lower *l, CfStr name) {
    for (int i = l->count - 1; i >= 0; i--)
        if (cf_str_eq(name, l->locals[i].name))
            return &l->locals[i];
    return NULL;
}
static Value read_slot(Lower *l, Local v) {
    return value(v.type, node(l, OP_FFLOP_RD, FLAG_PURE | flags(v.type), 0, WIRE_NONE, WIRE_NONE, v.slot));
}
static void write_slot(Lower *l, Local v, Value a) {
    if (a.type != v.type)
        fail("assignment changes static type");
    node(l, OP_FFLOP_WR, flags(a.type), 0, a.w, WIRE_NONE, v.slot);
}
static Value load(Lower *l, int type, uint16_t base, uint16_t idx, int offset) {
    int mem = type == FLOAT ? MEM_F64 : MEM_I64;
    return value(type,
                 node(l, OP_MEM_LD, flags(type), MEM_AUX(mem, idx == WIRE_NONE ? 0 : 3), base, idx, offset));
}
static void store(Lower *l, uint16_t base, uint16_t idx, int offset, Value v) {
    int mem = v.type == FLOAT ? MEM_F64 : MEM_I64;
    emit(l, OP_MEM_ST, flags(v.type), MEM_AUX(mem, idx == WIRE_NONE ? 0 : 3), base, idx, v.w, offset);
}

static Value call(Lower *l, int code, int id, int result, Value *args, int count, int fixed) {
    if (!l->core)
        return value(result, 0);
    int gp = 0, fp = 0;
    for (int i = 0; i < count; i++) {
        int type = args[i].type;
        int w = node(l, OP_ARG, flags(type), type == FLOAT ? fp++ : gp++, args[i].w, WIRE_NONE, 8);
        g_cf.nodes[w].next = i < fixed ? UINT16_MAX : i - fixed;
    }
    int w = node(l, code, flags(result), count, WIRE_NONE, WIRE_NONE, id);
    if (count > fixed)
        g_cf.nodes[w].next = count - fixed;
    l->core->has_calls = true;
    return value(result, w);
}
static Value external(Lower *l, const char *name, int result, Value *args, int count) {
    if (!l->core)
        return value(result, 0);
    int fixed = !strcmp(name, "printf") ? 1 : !strcmp(name, "snprintf") ? 3 : count;
    bool narrow = result == INT && strcmp(name, "strlen");
    unsigned i = 0;
    while (i < g_cf.extern_count && strcmp(g_cf.externs[i].name, name))
        i++;
    if (i == g_cf.extern_count) {
        if (i == MAX_EXTERNS)
            fail("too many native symbols");
        ExternFn *e = &g_cf.externs[g_cf.extern_count++];
        *e = (ExternFn){.ret_type = abi(result),
                        .num_params = fixed,
                        .is_variadic = count != fixed,
                        .param_offset = cf_reserve_param_types(fixed)};
        if (narrow)
            e->ret_type.base = TY_I32;
        if (result == NIL)
            e->ret_type.base = TY_VOID;
        snprintf(e->name, sizeof e->name, "%s", name);
        for (int j = 0; j < fixed; j++)
            g_cf.param_types[e->param_offset + j] = abi(args[j].type);
    }
    Value v = call(l, OP_EXTERN_CALL, i, result, args, count, fixed);
    return narrow ? unary(l, INT, OP_SXTW, v) : v;
}

/* Scripts which allocate or can fail pass a hidden pointer to main's frame.
 * [0] heads an allocation list, [1] propagates failures through native calls.
 * No global state or pointers into a returning method's stack escape. */
static void check(Lower *l, Value ok, const char *message) {
    unit.context = true;
    if (!l->core)
        return;
    int pass = label(l);
    branch(l, OP_BRNZ, ok.w, pass);
    Value msg = string(l, message);
    external(l, "puts", INT, &msg, 1);
    store(l, l->context, WIRE_NONE, 8, integer(l, 1));
    jump(l, l->failed);
    mark(l, pass);
}

static Value allocate(Lower *l, Value size) {
    unit.context = unit.heap = true;
    if (!l->core)
        return value(STR, 0);
    /* AUDIT[GREEN] RUBY-15 (source): frame-local intrusive arena freed on normal and error exit */
    Value bytes = op(l, INT, OP_ADD, size, integer(l, 8));
    Value mem = external(l, "malloc", STR, &bytes, 1);
    check(l, mem, "Ruby: allocation failed");
    store(l, mem.w, WIRE_NONE, 0, load(l, STR, l->context, WIRE_NONE, 0));
    store(l, l->context, WIRE_NONE, 0, mem);
    return op(l, STR, OP_ADD, mem, integer(l, 8));
}
static void release_all(Lower *l) {
    int start = label(l), done = label(l);
    mark(l, start);
    Value mem = load(l, STR, l->context, WIRE_NONE, 0);
    branch(l, OP_BRZ, mem.w, done);
    store(l, l->context, WIRE_NONE, 0, load(l, STR, mem.w, WIRE_NONE, 0));
    external(l, "free", NIL, &mem, 1);
    jump(l, start);
    mark(l, done);
}
