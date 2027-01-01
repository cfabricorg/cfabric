/* Lower aholyc's typed AST directly into CFabric cores. The parser already
 * expands defaults, chained comparisons, switches, ++ and compound stores. */
#include "holyc.h"

static uint16_t value(HcLower *p, HcNode *n);
static void statement(HcLower *p, HcNode *n);

uint16_t hc_emit(HcLower *p, uint8_t op, uint8_t flags, uint8_t aux,
                 uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) cf_die(p->line, "holyc: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t leaf(HcLower *p, uint8_t op, uint8_t flags, int32_t imm) {
    return hc_emit(p, op, FLAG_PURE | flags, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, imm);
}

static uint16_t integer(HcLower *p, int64_t v) {
    return leaf(p, OP_CONST, v >= 0 ? FLAG_NONNEG : 0, cf_add_const(v));
}

static uint16_t real(HcLower *p, double v) {
    int64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    return leaf(p, OP_CONST, FLAG_FLOAT, cf_add_const(bits));
}

static uint16_t op(HcLower *p, uint8_t code, uint16_t a, uint16_t b) {
    return hc_emit(p, code, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}

static void branch(HcLower *p, uint8_t code, uint16_t test, uint32_t label) {
    hc_emit(p, code, 0, 0, test, WIRE_NONE, WIRE_NONE, label);
}

static void mark(HcLower *p, uint32_t label) {
    branch(p, OP_LABEL, WIRE_NONE, label);
}

static uint32_t label_id(HcLower *p, HcLabel *label) {
    if (label->id == UINT32_MAX) label->id = cf_new_label(p->line);
    return label->id;
}

static uint8_t fp(HcType *t) {
    if (t->kind != HC_FLOAT) return 0;
    return t->size == 4 ? FLAG_FLOAT | FLAG_F32 : FLAG_FLOAT;
}

static uint16_t zero_value(HcLower *p, HcType *t) {
    return fp(t) ? leaf(p, OP_CONST, fp(t), cf_add_const(0)) : integer(p, 0);
}

static bool aggregate(HcType *t) { return t->kind == HC_ARRAY || t->kind == HC_CLASS; }

static uint8_t memory(HcType *t) {
    if (fp(t)) return t->size == 4 ? MEM_F32 : MEM_F64;
    if (t->kind != HC_INT) return g_cf.target_arch == ARCH_RV32 ? MEM_U32 : MEM_I64;
    if (t->size == 1) return t->is_unsigned ? MEM_U8 : MEM_I8;
    if (t->size == 2) return t->is_unsigned ? MEM_U16 : MEM_I16;
    if (t->size == 4) return t->is_unsigned ? MEM_U32 : MEM_I32;
    if (g_cf.target_arch == ARCH_RV32)
        cf_die(0, "holyc: RV32 requires word-sized integer storage (I32 or U32)");
    return MEM_I64;
}

static CType abi(HcType *t) {
    if (t->kind == HC_VOID) return (CType){.base = TY_VOID};
    if (fp(t)) return (CType){.base = t->size == 4 ? TY_F32 : TY_F64};
    if (t->kind != HC_INT) return (CType){.base = TY_U8, .ptr_depth = 1};
    if (g_cf.target_arch == ARCH_RV32 && t->size <= 4)
        return (CType){.base = t->is_unsigned ? TY_U32 : TY_I32};
    return (CType){.base = t->is_unsigned ? TY_U64 : TY_I64};
}

/* Stores truncate, but the result of the assignment is the original value. */
static uint16_t narrow(HcLower *p, HcType *t, uint16_t v) {
    if (t->kind != HC_INT) return v;
    int bits = t->bits ? t->bits : t->size * 8;
    if (bits >= 64) return v;
    if (bits == 8) return op(p, t->is_unsigned ? OP_UXTB : OP_SXTB, v, WIRE_NONE);
    if (bits == 16) return op(p, t->is_unsigned ? OP_UXTH : OP_SXTH, v, WIRE_NONE);
    if (bits == 32) return op(p, t->is_unsigned ? OP_UXTW : OP_SXTW, v, WIRE_NONE);
    v = hc_emit(p, OP_SHL_IMM, FLAG_PURE, 64 - bits, v, WIRE_NONE, WIRE_NONE, 0);
    return hc_emit(p, t->is_unsigned ? OP_LSR_IMM : OP_ASR_IMM, FLAG_PURE, 64 - bits,
                   v, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t slot(HcLower *p, uint8_t flags) {
    if (p->core->num_locals >= MAX_LOCALS) cf_die(p->line, "holyc: too many local variables");
    cf_flop_count(p->core, flags != 0);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = flags != 0, .is_f32 = !!(flags & FLAG_F32)});
}

/* FLAG_F32 alone describes the input of a float-to-int conversion. */
static uint8_t result_fp(uint16_t v) {
    uint8_t flags = g_cf.nodes[v].flags;
    return flags & FLAG_FLOAT ? flags & (FLAG_FLOAT | FLAG_F32) : 0;
}

static void write_slot(HcLower *p, unsigned id, uint16_t v) {
    hc_emit(p, OP_FFLOP_WR, result_fp(v), 0, v, WIRE_NONE, WIRE_NONE, id);
}

static uint32_t stack_space(HcLower *p, uint32_t size, uint32_t align) {
    if (!align || align > 16) cf_die(p->line, "holyc: unsupported local alignment %u", align);
    uint32_t off = (p->core->local_mem_bytes + align - 1) & -align;
    if ((uint64_t)off + size > INT32_MAX - 16u) cf_die(p->line, "holyc: stack frame too large");
    p->core->local_mem_bytes = off + size;
    cf_record_local_object(p->core, off, size);
    return off;
}

static void symbol_name(HcLower *p, char *out, const char *name) {
    if (strlen(name) >= CF_IDENT_SIZE) cf_die(p->line, "holyc: symbol name too long");
    strcpy(out, name);
}

static void global(HcLower *p, HcObj *v) {
    v->allocated = true;
    if (v->is_extern) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die(p->line, "holyc: too many imports");
        v->id = g_cf.extern_count++;
        ExternFn *e = &g_cf.externs[v->id];
        *e = (ExternFn){.is_var = true, .ret_type = abi(v->ty)};
        symbol_name(p, e->name, v->name);
        return;
    }
    uint32_t size = v->ty->size ? v->ty->size : 1;
    uint32_t align = v->ty->align;
    if (align > 16) cf_die(p->line, "holyc: unsupported global alignment %u", align);
    uint32_t off = (g_cf.data_used + align - 1) & -align;
    if (g_cf.global_count >= MAX_GLOBALS || (uint64_t)off + size + g_cf.data_base > DATA_ARENA_SIZE)
        cf_die(p->line, "holyc: global storage limit exceeded");
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = abi(v->ty), .data_off = off, .byte_size = size, .alignment = align,
                     .is_static = !v->is_public, .addr_taken = v->address_taken, .has_init = true};
    symbol_name(p, g->name, v->name);
    g_cf.data_used = off + size;
    v->id = off;
}

static bool in_slot(HcObj *v) {
    return !v->is_global && !v->address_taken && !aggregate(v->ty);
}

uint16_t hc_address(HcLower *p, HcObj *v) {
    /* A class parameter is the address of the caller's private copy. */
    if (v->is_param && v->ty->kind == HC_CLASS) return leaf(p, OP_FFLOP_RD, 0, v->id);
    if (v->is_global && !v->allocated) global(p, v);
    if (v->is_extern)
        return hc_emit(p, OP_EXTERN_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v->id);
    if (in_slot(v)) cf_die(p->line, "holyc: no storage for '%s'", v->name);
    return leaf(p, v->is_global ? OP_GLOB_ADDR : OP_STACK_ADDR, 0, v->id);
}

static uint16_t address(HcLower *p, HcNode *n) {
    if (n->kind == ND_VAR) return hc_address(p, n->as.var);
    if (n->kind == ND_DEREF) return value(p, n->lhs);
    if (n->kind == ND_MEMBER) {
        uint16_t base = address(p, n->lhs);
        return op(p, OP_ADD, base, integer(p, n->as.member->offset));
    }
    hc_error_tok(p->cc, n->tok, "expected an addressable object");
}

static void store(HcLower *p, HcType *t, uint16_t addr, uint16_t v, int off) {
    hc_emit(p, OP_MEM_ST, fp(t), memory(t), addr, WIRE_NONE, v, off);
}

static uint16_t load(HcLower *p, HcType *t, uint16_t addr) {
    if (aggregate(t)) return addr;
    uint16_t v = hc_emit(p, OP_MEM_LD, FLAG_PURE | fp(t), memory(t), addr, WIRE_NONE, WIRE_NONE, 0);
    return t->bits ? narrow(p, t, v) : v;
}

static uint16_t external(HcLower *p, const char *name, CType ret, int count,
                         const CType *types, bool variadic) {
    for (uint32_t i = 0; i < g_cf.extern_count; i++) {
        ExternFn *e = &g_cf.externs[i];
        if (strcmp(e->name, name)) continue;
        if (e->is_var || e->num_params != count || e->is_variadic != variadic ||
            ty_is_float(e->ret_type) != ty_is_float(ret) || ty_is_f32(e->ret_type) != ty_is_f32(ret))
            cf_die(p->line, "holyc: conflicting imports for '%s'", name);
        return i;
    }
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(p->line, "holyc: too many imports");
    uint16_t id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = ret, .num_params = count, .is_variadic = variadic,
                    .param_offset = cf_reserve_param_types(count)};
    symbol_name(p, e->name, name);
    if (count) memcpy(g_cf.param_types + e->param_offset, types, count * sizeof(*types));
    if (p->exe) e->resolved_addr = hc_exe_callback(name);
    return id;
}

/* Queue definitions on first use. Emitting a callee immediately would split
 * the caller's node range and pull the full prelude into every program. */
static int declare(HcLower *p, HcObj *fn) {
    if (fn->allocated) return fn->id;
    fn->allocated = true;
    bool main = fn == p->program->startup;
    CType params[MAX_CALL_ARGS];
    int count = 0;
    for (HcObj *a = fn->ty->params; a; a = a->next) {
        if (count == MAX_CALL_ARGS) cf_die(p->line, "holyc: too many parameters");
        params[count++] = abi(a->ty);
    }
    CType ret = abi(fn->ty->base);
    if (fn->is_extern) {
        fn->id = external(p, fn->link_name ? fn->link_name : fn->name, ret, count, params, fn->ty->is_variadic);
        return fn->id;
    }
    if (!fn->body) cf_die(p->line, "holyc: no definition for '%s'", fn->name);
    if (g_cf.core_count >= MAX_CORES) cf_die(p->line, "holyc: too many functions");
    fn->id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[fn->id];
    cf_reset_core(core);
    symbol_name(p, core->name, main ? "main" : fn->name);
    /* Keep ordinary functions available to cf_get_fn and HLS callers. */
    core->is_static = fn->from_prelude || (!main && !fn->is_public &&
        (p->exe || cf_link_active() || (g_cf.cli_flags & CLI_HOSTED_OBJ)));
    core->py_export = fn->is_public;
    core->is_defined = true;
    core->no_inline = !!(fn->hints & HINT_NOINLINE);
    core->inline_hint = !!(fn->hints & HINT_INLINE);
    if (fn->body->kind == ND_ASM) {
        core->is_asm = true;
        core->no_inline = true;
        core->is_static = !fn->is_public;
        core->private_abi = !fn->link_name;
        if (fn->link_name) symbol_name(p, core->name, fn->link_name);
    }
    if (main) {
        g_cf.main_core_id = fn->id;
        ret = (CType){.base = TY_I32};
        params[0] = ret;
        params[1] = (CType){.base = TY_I8, .ptr_depth = 2};
        if (g_cf.target_arch == ARCH_WASM) count = 0;
    }
    core->ret_type = ret;
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    if (count) memcpy(g_cf.param_types + core->param_offset, params, count * sizeof(*params));
    if (p->last) p->last->pending = fn;
    else p->first = fn;
    p->last = fn;
    return fn->id;
}

static uint16_t call(HcLower *p, uint8_t code, int id, uint8_t flags, uint16_t target,
                     uint16_t *args, int count, int fixed) {
    uint8_t gp = 0, floats = 0;
    for (int i = 0; i < count; i++) {
        uint8_t f = result_fp(args[i]);
        uint16_t arg = hc_emit(p, OP_ARG, f, f ? floats++ : gp++, args[i], WIRE_NONE, WIRE_NONE,
                               (f & FLAG_F32) || (!f && g_cf.target_arch == ARCH_RV32) ? 4 : 8);
        g_cf.nodes[arg].next = i < fixed ? UINT16_MAX : i - fixed;
    }
    uint16_t result = hc_emit(p, code, flags, count, target, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[result].next = count - fixed;
    p->core->has_calls = true;
    return result;
}

/* An ordinary call gives register-using assembly the target's clobber set.
 * Pass addresses explicitly so a local never depends on a frame layout. */
void hc_asm_call(HcLower *p, AholyAsm *block, HcObj **locals, int count) {
    static HcType ptr = {.kind = HC_PTR, .size = 8};
    static HcType nothing = {.kind = HC_VOID};
    HcObj *fn = hc_xcalloc(p->cc, 1, sizeof(*fn));
    fn->name = hc_xasprintf(p->cc, "__hc_asm_%d", block->id);
    fn->ty = hc_xcalloc(p->cc, 1, sizeof(*fn->ty));
    fn->ty->kind = HC_FUNC;
    fn->ty->base = &nothing;
    fn->ty->nparams = count;
    fn->body = hc_xcalloc(p->cc, 1, sizeof(*fn->body));
    *fn->body = (HcNode){.kind = ND_ASM, .tok = block->tok, .as.asm_block = block};
    uint16_t args[8];
    HcObj **param = &fn->ty->params;
    for (int i = 0; i < count; i++) {
        *param = hc_xcalloc(p->cc, 1, sizeof(**param));
        (*param)->ty = &ptr;
        param = &(*param)->next;
        args[i] = locals[i] ? hc_address(p, locals[i]) : integer(p, 0);
    }
    call(p, OP_CORE_CALL, declare(p, fn), 0, WIRE_NONE, args, count, count);
}

/* Adapt aholyc's exception effect analysis to ordinary CFabric calls.
 * Find a fixed point across mutually recursive functions. Only indirect
 * calls whose possible targets include a throwing function need a check. */
static bool can_throw(HcLower *p, HcNode *n) {
    for (; n; n = n->next) {
        switch (n->kind) {
        case ND_CALL:
            if (n->as.call.func ? n->as.call.func->can_throw : p->indirect_throws) return true;
            if (can_throw(p, n->as.call.args)) return true;
            break;
        case ND_BLOCK:
            if (can_throw(p, n->as.body)) return true;
            break;
        case ND_IF: case ND_TRY: case ND_WHILE: case ND_DOWHILE: case ND_FOR: {
            HcFlow *f = &n->as.flow;
            if (can_throw(p, f->cond) || can_throw(p, f->then) || can_throw(p, f->els) ||
                can_throw(p, f->init) || can_throw(p, f->inc)) return true;
            break;
        }
        default: break;
        }
        if (can_throw(p, n->lhs) || can_throw(p, n->rhs)) return true;
    }
    return false;
}

static void exceptions(HcLower *p) {
    for (HcObj *fn = p->program->funcs; fn; fn = fn->next) {
        if (!fn->from_prelude) continue;
        if (!strcmp(fn->name, "throw")) fn->can_throw = true;
        if (!strcmp(fn->name, "__hc_rethrow")) p->rethrow = fn;
        if (!strcmp(fn->name, "__hc_uncaught")) p->uncaught = fn;
    }
    bool changed;
    do {
        changed = false;
        for (HcObj *fn = p->program->funcs; fn; fn = fn->next) {
            if (!fn->from_prelude && !fn->can_throw && can_throw(p, fn->body))
                fn->can_throw = changed = true;
            if (fn->can_throw && fn->address_taken && !p->indirect_throws)
                p->indirect_throws = changed = true;
        }
    } while (changed);
}

static void propagate(HcLower *p, uint16_t pending) {
    if (p->handler == UINT32_MAX) p->handler = cf_new_label(p->line);
    branch(p, OP_BRNZ, pending, p->handler);
}

/* Literal decimal Print calls need only printf. Keep HolyC-specific
 * formatting on the prelude path, including any dynamic format. */
/* AUDIT[ORANGE] HOLYC-16 (source): WASM/RV32 decimal_print passes I64 to %d varargs */
static bool decimal_print(HcObj *fn, HcNode *fmt) {
    if (g_cf.target_arch != ARCH_WASM && g_cf.target_arch != ARCH_RV32) return false;
    if (!fn || !fn->from_prelude || strcmp(fn->name, "Print") || !fmt || fmt->kind != ND_STR) return false;
    HcNode *arg = fmt->next;
    for (int i = 0; i < fmt->as.str.len; i++) {
        if (fmt->as.str.data[i] != '%') continue;
        if (++i == fmt->as.str.len) return false;
        if (fmt->as.str.data[i] == '%') continue;
        if (fmt->as.str.data[i] != 'd' || !arg || arg->ty->kind != HC_INT) return false;
        arg = arg->next;
    }
    return !arg;
}

static uint16_t invoke(HcLower *p, HcNode *n) {
    HcObj *fn = n->as.call.func;
    HcType *sig = fn ? fn->ty : n->lhs->ty->base;
    uint16_t target = fn ? WIRE_NONE : value(p, n->lhs);
    bool pack = sig && sig->kind == HC_FUNC && sig->is_holyc_variadic;
    int fixed = n->as.call.nfixed, count = 0;
    uint16_t args[MAX_CALL_ARGS];
    HcNode *a = n->as.call.args;
    bool decimal = decimal_print(fn, a);
    if (decimal) pack = false;
    for (; a && (!pack || count < fixed); a = a->next) {
        if (count == MAX_CALL_ARGS) hc_error_tok(p->cc, n->tok, "too many arguments");
        args[count++] = value(p, a);
    }
    if (decimal) {
        CType format = {.base = TY_U8, .ptr_depth = 1};
        int id = external(p, "printf", (CType){.base = TY_I32}, 1, &format, true);
        call(p, OP_EXTERN_CALL, id, 0, WIRE_NONE, args, count, 1);
        return integer(p, 0);
    }
    if (pack) {
        if (count > MAX_CALL_ARGS - 2) hc_error_tok(p->cc, n->tok, "too many variadic parameters");
        int extras = n->as.call.argc - count;
        uint16_t addr = extras ? leaf(p, OP_STACK_ADDR, 0, stack_space(p, extras * 8, 8)) : integer(p, 0);
        for (int i = 0; a; a = a->next, i++) {
            uint16_t v = value(p, a);
            hc_emit(p, OP_MEM_ST, fp(a->ty), fp(a->ty) ? MEM_F64 : MEM_I64, addr, WIRE_NONE, v, i * 8);
        }
        args[count++] = integer(p, extras);
        args[count++] = addr;
        fixed = count;
    }
    if (fn && fn->is_extern && fn->from_prelude) {
        if (!strcmp(fn->name, "__hc_rip")) {
            if (!cf_computed_goto_ok()) hc_error_tok(p->cc, n->tok, "$$ requires code label addresses");
            p->core->label_addresses = true;
            uint32_t here = cf_new_label(p->line);
            mark(p, here);
            return leaf(p, OP_LABEL_ADDR, 0, here);
        }
        int rmw = !strcmp(fn->name, "__hc_atomic_or") ? ATOMIC_RMW_OR :
                  !strcmp(fn->name, "__hc_atomic_and") ? ATOMIC_RMW_AND :
                  !strcmp(fn->name, "__hc_atomic_xor") ? ATOMIC_RMW_XOR : -1;
        if (rmw >= 0) {
            if ((g_cf.cli_flags & CLI_VERILOG) ||
                (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
                 g_cf.target_arch != ARCH_LLVM))
                hc_error_tok(p->cc, n->tok, "locked bit operations require ARM64, x86-64 or LLVM");
            return hc_emit(p, OP_ATOMIC_RMW, 0, MEM_U8, args[0], args[1], WIRE_NONE,
                           ATOMIC_SEQ_CST | (rmw << ATOMIC_ORDER_BITS));
        }
    }
    uint8_t code = !fn ? OP_CALL_IND : fn->is_extern ? OP_EXTERN_CALL : OP_CORE_CALL;
    int id = fn ? declare(p, fn) : n->ty->kind == HC_VOID ? 0 :
             (fp(n->ty) & FLAG_F32) ? 3 : fp(n->ty) ? 2 : 1;
    uint16_t v = call(p, code, id, fp(n->ty), target, args, count, fixed);
    if (fn ? fn->can_throw : p->indirect_throws)
        propagate(p, load(p, p->pending->ty, hc_address(p, p->pending)));
    if (n->ty->kind == HC_VOID) return integer(p, 0);
    return sig && sig->kind == HC_FUNC ? narrow(p, sig->base, v) : v;
}

static uint16_t short_circuit(HcLower *p, HcNode *n) {
    uint16_t id = slot(p, false);
    uint32_t done = cf_new_label(p->line);
    bool either = n->kind == ND_LOGOR;
    uint16_t lhs = value(p, n->lhs);
    write_slot(p, id, integer(p, either));
    branch(p, either ? OP_BRNZ : OP_BRZ, lhs, done);
    uint16_t rhs = value(p, n->rhs);
    write_slot(p, id, op(p, OP_LNOT, op(p, OP_LNOT, rhs, WIRE_NONE), WIRE_NONE));
    mark(p, done);
    return leaf(p, OP_FFLOP_RD, FLAG_BOOL, id);
}

static uint16_t binary(HcLower *p, HcNode *n) {
    HcType *lt = n->lhs->ty, *rt = n->rhs->ty;
    uint16_t a = value(p, n->lhs);
    uint16_t b = value(p, n->rhs);
    bool u = n->ty->is_unsigned;
    if (n->kind == ND_POW) {
        CType d = {.base = TY_F64};
        int id = external(p, "pow", d, 2, (CType[]){d, d}, false);
        return call(p, OP_EXTERN_CALL, id, FLAG_FLOAT, WIRE_NONE, (uint16_t[]){a, b}, 2, 2);
    }
    if (n->kind >= ND_EQ && n->kind <= ND_LE) {
        bool unsig = lt->is_unsigned || rt->is_unsigned || lt->kind == HC_PTR || rt->kind == HC_PTR;
        int cc = n->kind == ND_EQ ? CC_EQ : n->kind == ND_NE ? CC_NE :
                 n->kind == ND_LT ? (unsig ? CC_LO : CC_LT) : (unsig ? CC_LS : CC_LE);
        return hc_emit(p, fp(lt) ? OP_FCMP : OP_CMP, FLAG_PURE | FLAG_BOOL | (fp(lt) & FLAG_F32),
                       cc, a, b, WIRE_NONE, 0);
    }
    if (n->kind == ND_LOGXOR) {
        a = op(p, OP_LNOT, a, WIRE_NONE);
        b = op(p, OP_LNOT, b, WIRE_NONE);
        return op(p, OP_XOR, a, b);
    }
    if (n->kind == ND_COMMA) return b;
    if ((n->kind == ND_ADD || n->kind == ND_SUB) && lt->kind == HC_PTR) {
        int scale = lt->base->size;
        if (scale > 1) {
            if (rt->kind == HC_PTR && n->kind == ND_SUB) {
                uint16_t diff = op(p, OP_SUB, a, b);
                return op(p, OP_SDIV, diff, integer(p, scale));
            }
            b = op(p, OP_MUL, b, integer(p, scale));
        }
    }
    static const uint8_t ops[] = {
        [ND_ADD] = OP_ADD, [ND_SUB] = OP_SUB, [ND_MUL] = OP_MUL, [ND_DIV] = OP_SDIV,
        [ND_MOD] = OP_SMOD, [ND_SHL] = OP_SHL, [ND_SHR] = OP_ASR, [ND_AND] = OP_AND,
        [ND_OR] = OP_OR, [ND_XOR] = OP_XOR,
    };
    static const uint8_t fops[] = {
        [ND_ADD] = OP_FADD, [ND_SUB] = OP_FSUB, [ND_MUL] = OP_FMUL, [ND_DIV] = OP_FDIV,
    };
    if (fp(n->ty)) return hc_emit(p, fops[n->kind], FLAG_PURE | fp(n->ty), 0, a, b, WIRE_NONE, 0);
    uint8_t code = ops[n->kind];
    if (u && code == OP_SDIV) code = OP_UDIV;
    if (u && code == OP_SMOD) code = OP_UMOD;
    if (u && code == OP_ASR) code = OP_LSR;
    return op(p, code, a, b);
}

static uint16_t cast(HcLower *p, HcNode *n) {
    HcType *from = n->lhs->ty, *to = n->ty;
    uint16_t v = value(p, n->lhs);
    if (n->as.bit_cast) {
        /* Reinterpret a single 8-byte slot. A numeric conversion here would
         * lose the payload of HolyC's variadic F64 arguments. */
        uint16_t addr = leaf(p, OP_STACK_ADDR, 0, stack_space(p, 8, 8));
        hc_emit(p, OP_MEM_ST, fp(from), fp(from) ? MEM_F64 : MEM_I64, addr, WIRE_NONE, v, 0);
        v = hc_emit(p, OP_MEM_LD, FLAG_PURE | fp(to), fp(to) ? MEM_F64 : MEM_I64,
                    addr, WIRE_NONE, WIRE_NONE, 0);
    } else if (fp(to) && fp(from)) {
        if (to->size == from->size) return v;
        return hc_emit(p, to->size == 4 ? OP_F64_TO_F32 : OP_F32_TO_F64, FLAG_PURE | fp(to),
                       0, v, WIRE_NONE, WIRE_NONE, 0);
    } else if (fp(to)) {
        return hc_emit(p, from->is_unsigned ? OP_UTOF : OP_ITOF, FLAG_PURE | fp(to),
                       0, v, WIRE_NONE, WIRE_NONE, 0);
    } else if (fp(from)) {
        v = hc_emit(p, to->is_unsigned ? OP_FTOU : OP_FTOI, FLAG_PURE | (fp(from) & FLAG_F32),
                    0, v, WIRE_NONE, WIRE_NONE, 0);
    }
    return narrow(p, to, v);
}

static uint16_t value(HcLower *p, HcNode *n) {
    switch (n->kind) {
    case ND_NUM: return integer(p, n->as.ival);
    case ND_FNUM: return real(p, n->as.fval);
    case ND_STR: return leaf(p, OP_STR_ADDR, 0, cf_store_literal(n->as.str.data, n->as.str.len + 1));
    case ND_VAR:
        if (in_slot(n->as.var)) return leaf(p, OP_FFLOP_RD, fp(n->ty), n->as.var->id);
        /* fall through */
    case ND_DEREF: case ND_MEMBER:
        return load(p, n->ty, address(p, n));
    case ND_ADDR: return address(p, n->lhs);
    case ND_FUNCNAME:
        return hc_emit(p, OP_CORE_ADDR, FLAG_PURE, n->as.func->is_extern,
                       WIRE_NONE, WIRE_NONE, WIRE_NONE, declare(p, n->as.func));
    case ND_ASSIGN: {
        HcNode *lhs = n->lhs;
        bool local = lhs->kind == ND_VAR && in_slot(lhs->as.var);
        uint16_t addr = local ? WIRE_NONE : address(p, lhs);
        uint16_t v = value(p, n->rhs);
        if (lhs->ty->kind == HC_CLASS) {
            if (n->rhs->ty != lhs->ty) hc_error_tok(p->cc, n->tok, "incompatible class assignment");
            CType ptr = {.base = TY_U8, .ptr_depth = 1};
            int id = external(p, "memcpy", ptr, 3, (CType[]){ptr, ptr, {.base = TY_I64}}, false);
            uint16_t args[] = {addr, v, integer(p, lhs->ty->size)};
            return call(p, OP_EXTERN_CALL, id, 0, WIRE_NONE, args, 3, 3);
        }
        if (lhs->ty->bits) v = narrow(p, lhs->ty, v);
        if (local) write_slot(p, lhs->as.var->id, narrow(p, lhs->ty, v));
        else store(p, lhs->ty, addr, v, 0);
        return v;
    }
    case ND_CALL: return invoke(p, n);
    case ND_CAST: return cast(p, n);
    case ND_NEG: case ND_NOT: case ND_BITNOT: {
        int code = n->kind == ND_NOT ? OP_LNOT : n->kind == ND_BITNOT ? OP_BITNOT :
                   fp(n->ty) ? OP_FNEG : OP_NEG;
        return hc_emit(p, code, FLAG_PURE | fp(n->ty), 0, value(p, n->lhs), WIRE_NONE, WIRE_NONE, 0);
    }
    case ND_LOGAND: case ND_LOGOR: return short_circuit(p, n);
    case ND_ADD: case ND_SUB: case ND_MUL: case ND_DIV: case ND_MOD:
    case ND_AND: case ND_OR: case ND_XOR: case ND_SHL: case ND_SHR: case ND_POW:
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE: case ND_LOGXOR: case ND_COMMA:
        return binary(p, n);
    default: hc_error_tok(p->cc, n->tok, "unsupported expression");
    }
}

/* AUDIT[BLACK] HOLYC-03 (source): class-returning falloff/bare return emits NULL -> SIGSEGV */
static void emit_return(HcLower *p, HcNode *n) {
    HcType *ret = p->function->ty->base;
    uint16_t v = n ? value(p, n) : ret->kind == HC_VOID ? WIRE_NONE : zero_value(p, ret);
    if (v != WIRE_NONE) v = narrow(p, ret, v);
    hc_emit(p, OP_RET, fp(ret), 0, v, WIRE_NONE, WIRE_NONE, 0);
}

static void statement(HcLower *p, HcNode *n) {
    if (!n) return;
    if (n->tok) {
        p->line = n->tok->line;
        if (CF_DEBUG) cf_debug_location(n->tok->file, p->line);
    }
    HcFlow *flow = &n->as.flow;
    switch (n->kind) {
    case ND_NOP: break;
    case ND_BLOCK:
        for (HcNode *s = n->as.body; s; s = s->next) statement(p, s);
        break;
    case ND_EXPR_STMT: value(p, n->lhs); break;
    case ND_RETURN: emit_return(p, n->lhs); break;
    case ND_LABEL: mark(p, label_id(p, n->as.label)); break;
    case ND_GOTO: branch(p, OP_JMP, WIRE_NONE, label_id(p, n->as.label)); break;
    case ND_IF: {
        uint32_t other = cf_new_label(p->line);
        branch(p, OP_BRZ, value(p, flow->cond), other);
        statement(p, flow->then);
        if (flow->els) {
            uint32_t done = cf_new_label(p->line);
            branch(p, OP_JMP, WIRE_NONE, done);
            mark(p, other);
            statement(p, flow->els);
            mark(p, done);
        } else mark(p, other);
        break;
    }
    case ND_WHILE: case ND_DOWHILE: case ND_FOR: {
        uint32_t loop = cf_new_label(p->line), done = cf_new_label(p->line);
        statement(p, flow->init);
        mark(p, loop);
        if (n->kind != ND_DOWHILE && flow->cond) branch(p, OP_BRZ, value(p, flow->cond), done);
        statement(p, flow->then);
        if (flow->label) mark(p, label_id(p, flow->label));
        statement(p, flow->inc);
        if (n->kind == ND_DOWHILE) branch(p, OP_BRNZ, value(p, flow->cond), loop);
        else branch(p, OP_JMP, WIRE_NONE, loop);
        mark(p, done);
        break;
    }
    case ND_ASM: hc_asm_emit(p, n->as.asm_block); break;
    case ND_TRY: {
        if (!can_throw(p, flow->then)) {
            statement(p, flow->then);
            break;
        }
        uint32_t outer = p->handler, done = cf_new_label(p->line);
        p->handler = cf_new_label(p->line);
        statement(p, flow->then);
        branch(p, OP_JMP, WIRE_NONE, done);
        mark(p, p->handler);
        p->handler = outer;
        store(p, p->pending->ty, hc_address(p, p->pending), integer(p, 0), 0);
        statement(p, flow->els);
        propagate(p, call(p, OP_CORE_CALL, declare(p, p->rethrow), 0, WIRE_NONE, NULL, 0, 0));
        mark(p, done);
        break;
    }
    default: hc_error_tok(p->cc, n->tok, "unsupported statement");
    }
}

static void local_storage(HcLower *p, HcObj *v) {
    int align = v->align ? v->align : v->ty->align;
    v->id = stack_space(p, v->ty->size ? v->ty->size : 1, align);
}

static void function(HcLower *p, HcObj *fn) {
    p->function = fn;
    p->core = &g_cf.cores[fn->id];
    p->handler = UINT32_MAX;
    p->core->start_node = g_cf.node_count;
    HcToken *t = fn->body->tok;
    if (t) {
        p->line = t->line;
        cf_core_origin(p->core, t->file, t->line, "HolyC %s", fn->name);
        if (CF_DEBUG) cf_debug_location(t->file, t->line);
    }
    for (HcObj *a = fn->ty->params; a; a = a->next) a->id = slot(p, fp(a->ty));
    if (p->core->is_asm) {
        hc_asm_body(p, fn->body->as.asm_block);
        p->core->end_node = g_cf.node_count;
        p->core->state = CF_CORE_SYNTHESIZED;
        return;
    }
    for (HcObj *a = fn->ty->params; a; a = a->next) {
        if (a->ty->kind == HC_CLASS) continue;
        bool startup = fn == p->program->startup;
        bool wasm = startup && g_cf.target_arch == ARCH_WASM;
        uint16_t v = wasm ? integer(p, 0) : leaf(p, OP_FFLOP_RD, fp(a->ty), a->id);
        if (startup && !wasm) {
            /* The hosted main includes argv[0]. HolyC receives only user arguments. */
            if (a == fn->ty->params) v = op(p, OP_SUB, op(p, OP_SXTW, v, WIRE_NONE), integer(p, 1));
            else v = op(p, OP_ADD, v, integer(p, cf_ptr_size()));
        }
        v = narrow(p, a->ty, v);
        if (in_slot(a)) write_slot(p, a->id, v);
        else {
            local_storage(p, a);
            store(p, a->ty, hc_address(p, a), v, 0);
        }
    }
    for (HcObj *v = fn->locals; v; v = v->next) {
        if (in_slot(v)) {
            v->id = slot(p, fp(v->ty));
            write_slot(p, v->id, zero_value(p, v->ty));
        } else {
            local_storage(p, v);
            uint16_t addr = hc_address(p, v);
            int size = v->ty->size;
            if (size > 64 && cf_bulk_mem_ok()) {
                hc_emit(p, OP_MEM_BLOCK, 0, 0, addr, WIRE_NONE, WIRE_NONE, size);
            } else {
                uint16_t zero = integer(p, 0);
                for (int i = 0; i < size;) {
                    uint8_t kind = size - i >= 8 ? MEM_I64 : MEM_U8;
                    hc_emit(p, OP_MEM_ST, 0, kind, addr, WIRE_NONE, zero, i);
                    i += cf_mem_width(kind);
                }
            }
        }
    }
    statement(p, fn->body);
    emit_return(p, NULL);
    if (p->handler != UINT32_MAX) {
        mark(p, p->handler);
        if (fn == p->program->startup) {
            uint16_t status = call(p, OP_CORE_CALL, declare(p, p->uncaught), 0, WIRE_NONE, NULL, 0, 0);
            hc_emit(p, OP_RET, 0, 0, status, WIRE_NONE, WIRE_NONE, 0);
        } else emit_return(p, NULL);
    }
    p->core->end_node = g_cf.node_count;
    p->core->state = CF_CORE_SYNTHESIZED;
}

void hc_lower(Aholyc *cc, HcProgram *program, bool exe, int64_t start) {
    int64_t parsed = cf_now_ns();
    HcLower p = {.cc = cc, .program = program, .exe = exe};
    cf_reset_ir();
    g_cf.str_used = 0;
    hc_asm_bind(cc, program);
    for (HcObj *v = program->globals; v; v = v->next) {
        if (!v->from_prelude) global(&p, v);
        else if (!strcmp(v->name, "__hc_pending")) p.pending = v;
    }
    exceptions(&p);
    if (exe || program->startup->body->as.body || (!(g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_link_active()))
        declare(&p, program->startup);
    if (!exe) {
        for (HcObj *fn = program->funcs; fn; fn = fn->next)
            if (fn->body && !fn->from_prelude) declare(&p, fn);
    }
    for (HcObj *fn = p.first; fn; fn = fn->pending) function(&p, fn);
    cf_codegen(start, parsed, cf_now_ns());
}
