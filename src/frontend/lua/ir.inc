static CType abi(Kind k) {
    if (k == ARRAY)
        return (CType){.base = TY_F64, .ptr_depth = 1};
    if (k == STR)
        return (CType){.base = TY_I8, .ptr_depth = 1};
    return (CType){.base = k == NUM ? TY_F64 : TY_I64};
}
static int flags(Kind k) { return k == NUM ? FLAG_FLOAT : k == BOOL ? FLAG_BOOL : 0; }
static uint16_t emit(Parser *p, int op, int fl, int aux, uint16_t a, uint16_t b, uint16_t c, int imm) {
    if (!p->core)
        return 0;
    if (g_cf.node_count >= MAX_NODES)
        fail("netlist limit exceeded");
    return cf_ir_append(op, fl, aux, a, b, c, imm);
}
static uint16_t node(Parser *p, int op, int fl, int aux, uint16_t a, uint16_t b, int imm) {
    return emit(p, op, fl, aux, a, b, WIRE_NONE, imm);
}
static Value op(Parser *p, Kind k, int code, uint16_t a, uint16_t b) {
    return val(k, node(p, code, FLAG_PURE | flags(k), 0, a, b, 0));
}
static Value constant(Parser *p, Kind k, int64_t bits) {
    return val(k, node(p, OP_CONST, FLAG_PURE | flags(k), 0, WIRE_NONE, WIRE_NONE,
                       p->core ? cf_add_const(bits) : 0));
}
static Value integer(Parser *p, int64_t n) { return constant(p, INT, n); }
static Value number(Parser *p, double n) {
    int64_t bits;
    memcpy(&bits, &n, sizeof bits);
    return constant(p, NUM, bits);
}
static bool known_number(Parser *p, Value v, double *out) {
    if (!p->core || v.k != NUM || g_cf.nodes[v.w].op != OP_CONST)
        return false;
    memcpy(out, &g_cf.consts[g_cf.nodes[v.w].imm], sizeof *out);
    return true;
}
static Value string(Parser *p, const char *s) {
    int off = p->core ? cf_store_literal(s, strlen(s) + 1) : 0;
    return val(STR, node(p, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, off));
}
static Value cmp(Parser *p, int cc, Value a, Value b) {
    return val(BOOL, node(p, a.k == NUM ? OP_FCMP : OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a.w, b.w, 0));
}
static Value truth(Parser *p, Value v) { return v.k == BOOL ? v : constant(p, BOOL, v.k != NIL); }
static int label(Parser *p) { return p->core ? cf_new_label(p->c.line) : 0; }
static void branch(Parser *p, int code, uint16_t w, int dest) { node(p, code, 0, 0, w, WIRE_NONE, dest); }
static void mark(Parser *p, int dest) { branch(p, OP_LABEL, WIRE_NONE, dest); }
static void jump(Parser *p, int dest) { branch(p, OP_JMP, WIRE_NONE, dest); }
static unsigned slot(Parser *p, Kind k) {
    if (!p->core)
        return 0;
    if (p->core->num_locals >= MAX_LOCALS)
        fail("local slot limit exceeded");
    cf_flop_count(p->core, k == NUM);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = k == NUM});
}
static Local *bind(Parser *p, CfStr s, Kind k, unsigned len) {
    if (p->count == VARIABLES)
        fail("too many locals");
    Local *l = &p->vars[p->count++];
    *l = (Local){.name = s, .k = k, .slot = k == BIT_MODULE ? 0 : slot(p, k), .len = len};
    return l;
}
static Local *chunk_binding(Parser *p, CfStr name, Value value, bool global) {
    Local *l = bind(p, name, value.k, value.len);
    l->global = global;
    if (!p->core) {
        if (unit.binding_count == VARIABLES)
            fail("too many chunk bindings");
        unit.bindings[unit.binding_count++] = *l;
    } else {
        for (int i = 0; i < unit.binding_count; i++)
            if (unit.bindings[i].name.ptr == name.ptr && unit.bindings[i].shared)
                *l = unit.bindings[i];
    }
    return l;
}

static void allocate_captures(Parser *p) {
    for (int i = 0; i < unit.binding_count; i++) {
        Local *l = &unit.bindings[i];
        if (!l->shared)
            continue;
        unsigned offset = (g_cf.data_used + 7u) & ~7u;
        if (g_cf.global_count >= MAX_GLOBALS || offset + 8 > DATA_ARENA_SIZE)
            fail("too many captured variables");
        unsigned id = g_cf.global_count++;
        GlobalVar *g = &g_cf.globals[id];
        *g = (GlobalVar){
            .type = abi(l->k), .data_off = offset, .byte_size = 8, .is_static = true, .alignment = 8};
        snprintf(g->name, sizeof g->name, ".Lcf_lua_capture_%u", id);
        memset(g_cf.data_arena + g_cf.data_used, 0, offset + 8 - g_cf.data_used);
        g_cf.data_used = offset + 8;
        l->slot = offset;
    }
}

/* AUDIT[ORANGE] LUA-04 (source): capture ordering compares raw source-buffer pointers */
static Local *lookup(Parser *p, CfStr s) {
    for (int i = p->count - 1; i >= 0; i--)
        if (cf_str_eq(p->vars[i].name, s))
            return &p->vars[i];
    if (p->fn->id) {
        for (int i = unit.binding_count - 1; i >= 0; i--) {
            Local *l = &unit.bindings[i];
            if (!l->global && l->name.ptr >= p->fn->def->name.ptr)
                continue;
            if (cf_str_eq(l->name, s)) {
                if (l->k == BIT_MODULE)
                    return l;
                if (p->core && !l->shared)
                    fail("inconsistent captured binding");
                p->fn->effects = true;
                l->shared = true;
                return l;
            }
        }
    }
    return NULL;
}
static Value read_local(Parser *p, Local *l) {
    if (l->k == BIT_MODULE)
        fail("bit module requires a named operation");
    if (l->shared) {
        uint16_t addr = node(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, l->slot);
        uint16_t w = node(p, OP_MEM_LD, flags(l->k), l->k == NUM ? MEM_F64 : MEM_I64, addr, WIRE_NONE, 0);
        return (Value){l->k, w, l->len};
    }
    return (Value){l->k, node(p, OP_FFLOP_RD, FLAG_PURE | flags(l->k), 0, WIRE_NONE, WIRE_NONE, l->slot),
                   l->len};
}
static void write_local(Parser *p, Local *l, Value a) {
    if (a.k != l->k || l->len != a.len)
        fail("assignment changes static type or table size");
    if (l->shared) {
        if (p->fn->id && a.k == ARRAY)
            fail("cannot rebind a captured table to function-local storage");
        uint16_t addr = node(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, l->slot);
        emit(p, OP_MEM_ST, flags(l->k), l->k == NUM ? MEM_F64 : MEM_I64, addr, WIRE_NONE, a.w, 0);
        return;
    }
    node(p, OP_FFLOP_WR, flags(a.k), 0, a.w, WIRE_NONE, l->slot);
}

static Value call(Parser *p, int code, int id, Kind result, Value *args, int n, bool variadic) {
    if (!p->core)
        return val(result, 0);
    int gp = 0, fp = 0;
    for (int i = 0; i < n; i++) {
        Kind k = args[i].k;
        int w = node(p, OP_ARG, flags(k), k == NUM ? fp++ : gp++, args[i].w, WIRE_NONE, cf_type_size(abi(k)));
        g_cf.nodes[w].next = variadic && i ? i - 1 : UINT16_MAX;
    }
    int w = node(p, code, flags(result), n, WIRE_NONE, WIRE_NONE, id);
    if (variadic)
        g_cf.nodes[w].next = n - 1;
    p->core->has_calls = true;
    return val(result, w);
}
static Value external(Parser *p, const char *s, Kind result, Value *args, int n) {
    p->fn->effects = true;
    if (!p->core)
        return val(result, 0);
    bool va = !strcmp(s, "printf");
    unsigned i = 0;
    while (i < g_cf.extern_count && strcmp(g_cf.externs[i].name, s))
        i++;
    if (i == g_cf.extern_count) {
        if (i == MAX_EXTERNS)
            fail("native symbol limit exceeded");
        ExternFn *e = &g_cf.externs[g_cf.extern_count++];
        int fixed = va ? 1 : n;
        *e = (ExternFn){.ret_type = abi(result),
                        .num_params = fixed,
                        .is_variadic = va,
                        .param_offset = cf_reserve_param_types(fixed)};
        if (result == INT && strcmp(s, "strlen"))
            e->ret_type.base = TY_I32;
        snprintf(e->name, sizeof e->name, "%s", s);
        for (int j = 0; j < fixed; j++)
            g_cf.param_types[e->param_offset + j] = abi(args[j].k);
    }
    Value v = call(p, OP_EXTERN_CALL, i, result, args, n, va);
    if (result == INT && strcmp(s, "strlen"))
        v = op(p, INT, OP_SXTW, v.w, WIRE_NONE);
    return v;
}

static void print_values(Parser *p, Value *a, int n, bool newline) {
    p->fn->effects = true;
    if (!p->core)
        return;
    if (newline && (!n || (n == 1 && a[0].k == STR))) {
        Value s = n ? a[0] : string(p, "");
        external(p, "puts", INT, &s, 1);
        return;
    }
    char fmt[ARGS * 8 + 2] = {0};
    Value args[ARGS + 1];
    for (int i = 0; i < n; i++) {
        if (newline && i)
            strcat(fmt, "\t");
        Value v = a[i];
        if (v.k == ARRAY)
            fail("cannot print a table");
        if (v.k == BOOL) {
            Value yes = string(p, "true"), no = string(p, "false");
            v = val(STR, emit(p, OP_MUX, FLAG_PURE, 0, yes.w, no.w, v.w, 0));
        } else if (v.k == NIL)
            v = string(p, "nil");
        strcat(fmt, v.k == NUM ? "%.14g" : "%s");
        args[i + 1] = v;
    }
    if (newline)
        strcat(fmt, "\n");
    args[0] = string(p, fmt);
    external(p, "printf", INT, args, n + 1);
}
