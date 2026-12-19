/*
 * Opt-in direct-IR user codegen spike for --lang=wren-native.
 *
 * Enabled with CF_WREN_NATIVE_DIRECT_IR=1. Lowers closed-world pure-integer
 * programs (e.g., noop, fib, loops) directly from the Wren AST into CFabric
 * IR via cf_ir_append(), bypassing C99 emission, preprocessing, lexing,
 * parsing, c_synth, and all Wren runtime boilerplate.
 *
 * Programs outside this spike slice return false and fall back cleanly to
 * the standard C-emission pipeline in wren_native_codegen.inc.
 */

#ifndef CF_WREN_NATIVE_IR_INC
#define CF_WREN_NATIVE_IR_INC

typedef struct WIrLocal {
    int id;
    uint16_t slot;
} WIrLocal;

typedef struct WIrCtx {
    WProgram *program;
    WrnInfo *info;
    WClass *cur_class;
    WMethod *cur_method;
    IPCore *core;
    int core_id;
    WIrLocal locals[256];
    int nlocals;
    uint32_t method_cores[256];
    WMethod *method_ptrs[256];
    int nmethods;
    int printf_id;
} WIrCtx;

static uint16_t wir_node(uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "wren-native direct-ir: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t wir_i64(int64_t val) {
    return wir_node(OP_CONST, FLAG_PURE | (val >= 0 ? FLAG_NONNEG : 0), 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(val));
}

static uint16_t wir_slot_for(WIrCtx *ctx, int id) {
    for (int i = 0; i < ctx->nlocals; i++) {
        if (ctx->locals[i].id == id) return ctx->locals[i].slot;
    }
    if (ctx->nlocals >= 256)
        cf_die(0, "wren-native direct-ir: too many locals");
    cf_flop_count(ctx->core, 0);
    uint16_t slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){0});
    ctx->locals[ctx->nlocals].id = id;
    ctx->locals[ctx->nlocals].slot = slot;
    ctx->nlocals++;
    return slot;
}

static bool wir_is_system_print(WExpr *e) {
    if (!e || e->kind != WE_CALL || e->as.call.nargs != 1) return false;
    WExpr *callee = e->as.call.callee;
    return callee && callee->kind == WE_MEMBER &&
           callee->as.member.obj &&
           callee->as.member.obj->kind == WE_VAR &&
           callee->as.member.obj->as.name &&
           strcmp(callee->as.member.obj->as.name, "System") == 0 &&
           callee->as.member.name &&
           strcmp(callee->as.member.name, "print") == 0;
}

static WMethod *wir_resolve_static_call(WProgram *program, WExpr *e) {
    if (e->method && e->method->is_static && !e->method->is_foreign)
        return e->method;
    if (!e->as.call.callee || e->as.call.callee->kind != WE_MEMBER)
        return NULL;
    WExpr *obj = e->as.call.callee->as.member.obj;
    const char *mname = e->as.call.callee->as.member.name;
    if (!obj || obj->kind != WE_VAR || !obj->as.name || !mname)
        return NULL;
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (!c->name || strcmp(c->name, obj->as.name) != 0) continue;
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->is_static && m->kind == WM_METHOD && !m->is_foreign &&
                m->nparams == e->as.call.nargs && m->name &&
                strcmp(m->name, mname) == 0)
                return m;
        }
    }
    return NULL;
}

static bool wir_expr_ok(WProgram *program, WExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case WE_INT:
            return true;
        case WE_VAR:
            return e->local != NULL;
        case WE_UNARY:
            return e->as.unary.op == WU_NEG && wir_expr_ok(program, e->as.unary.operand);
        case WE_BINARY:
            switch (e->as.binary.op) {
                case WB_ADD: case WB_SUB: case WB_MUL:
                case WB_DIV: case WB_MOD:
                case WB_LT: case WB_LE: case WB_GT: case WB_GE:
                case WB_EQ: case WB_NE:
                    return wir_expr_ok(program, e->as.binary.left) &&
                           wir_expr_ok(program, e->as.binary.right);
                default:
                    return false;
            }
        case WE_ASSIGN:
            return e->as.assign.target &&
                   e->as.assign.target->kind == WE_VAR &&
                   e->as.assign.target->local != NULL &&
                   wir_expr_ok(program, e->as.assign.value);
        case WE_CALL:
            if (wir_is_system_print(e))
                return wir_expr_ok(program, e->as.call.args[0]);
            if (!wir_resolve_static_call(program, e))
                return false;
            for (int i = 0; i < e->as.call.nargs; i++) {
                if (!wir_expr_ok(program, e->as.call.args[i])) return false;
            }
            return true;
        default:
            return false;
    }
}

static bool wir_stmt_ok(WProgram *program, WStmt *st) {
    if (!st) return true;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (!wir_stmt_ok(program, st->as.block.items[i])) return false;
            return true;
        case WS_VAR:
            return st->as.var.local != NULL &&
                   (!st->as.var.init || wir_expr_ok(program, st->as.var.init));
        case WS_EXPR:
            return wir_expr_ok(program, st->as.expr.expr);
        case WS_RETURN:
            return !st->as.ret || wir_expr_ok(program, st->as.ret);
        case WS_IF:
            return wir_expr_ok(program, st->as.ifs.cond) &&
                   wir_stmt_ok(program, st->as.ifs.then_s) &&
                   (!st->as.ifs.else_s || wir_stmt_ok(program, st->as.ifs.else_s));
        case WS_FOR:
            return !st->as.fors.collection &&
                   st->as.fors.local != NULL &&
                   wir_expr_ok(program, st->as.fors.start) &&
                   wir_expr_ok(program, st->as.fors.end) &&
                   wir_stmt_ok(program, st->as.fors.body);
        case WS_CLASS:
            return true;
        default:
            return false;
    }
}

static bool wir_program_eligible(WProgram *program) {
    if (!program || program->nmodules != 1 || program->nclosures > 0)
        return false;
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (c->native_kind != 0 || c->nfields > 0 || c->parent != NULL)
            return false;
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (!m->is_static || m->kind != WM_METHOD || m->is_foreign)
                return false;
            if (!wir_stmt_ok(program, m->body)) return false;
        }
    }
    WModule *mod = program->modules[0];
    for (int i = 0; i < mod->ntop; i++) {
        if (!wir_stmt_ok(program, mod->top[i])) return false;
    }
    return true;
}

static int wir_ensure_printf(void) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (strcmp(g_cf.externs[i].name, "printf") == 0) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_die(0, "wren-native direct-ir: too many externs");
    unsigned id = g_cf.extern_count++;
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I64}};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 2,
                    .is_variadic = 1,
                    .param_offset = cf_reserve_param_types(2)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    memcpy(g_cf.param_types + e->param_offset, params, sizeof(params));
    return (int)id;
}

static int wir_find_method_core(WIrCtx *ctx, WMethod *m) {
    for (int i = 0; i < ctx->nmethods; i++) {
        if (ctx->method_ptrs[i] == m) return (int)ctx->method_cores[i];
    }
    return -1;
}

static uint16_t wir_emit_expr(WIrCtx *ctx, WExpr *e) {
    switch (e->kind) {
        case WE_INT:
            return wir_i64(e->as.ival);
        case WE_VAR: {
            uint16_t slot = wir_slot_for(ctx, e->local->id);
            return wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
        }
        case WE_UNARY: {
            uint16_t rhs = wir_emit_expr(ctx, e->as.unary.operand);
            return wir_node(OP_SUB, FLAG_PURE, 0, wir_i64(0), rhs, WIRE_NONE, 0);
        }
        case WE_BINARY: {
            uint16_t a = wir_emit_expr(ctx, e->as.binary.left);
            uint16_t b = wir_emit_expr(ctx, e->as.binary.right);
            switch (e->as.binary.op) {
                case WB_ADD: return wir_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                case WB_SUB: return wir_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                case WB_MUL: return wir_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                case WB_DIV: return wir_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                case WB_MOD: {
                    uint16_t q = wir_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
                    uint16_t p = wir_node(OP_MUL, FLAG_PURE, 0, q, b, WIRE_NONE, 0);
                    return wir_node(OP_SUB, FLAG_PURE, 0, a, p, WIRE_NONE, 0);
                }
                case WB_LT: return wir_node(OP_CMP, FLAG_PURE, CC_LT, a, b, WIRE_NONE, 0);
                case WB_LE: return wir_node(OP_CMP, FLAG_PURE, CC_LE, a, b, WIRE_NONE, 0);
                case WB_GT: return wir_node(OP_CMP, FLAG_PURE, CC_GT, a, b, WIRE_NONE, 0);
                case WB_GE: return wir_node(OP_CMP, FLAG_PURE, CC_GE, a, b, WIRE_NONE, 0);
                case WB_EQ: return wir_node(OP_CMP, FLAG_PURE, CC_EQ, a, b, WIRE_NONE, 0);
                case WB_NE: return wir_node(OP_CMP, FLAG_PURE, CC_NE, a, b, WIRE_NONE, 0);
                default: return wir_i64(0);
            }
        }
        case WE_ASSIGN: {
            uint16_t v = wir_emit_expr(ctx, e->as.assign.value);
            uint16_t slot = wir_slot_for(ctx, e->as.assign.target->local->id);
            wir_node(OP_FFLOP_WR, 0, 0, v, WIRE_NONE, WIRE_NONE, slot);
            return v;
        }
        case WE_CALL: {
            if (wir_is_system_print(e)) {
                uint16_t val = wir_emit_expr(ctx, e->as.call.args[0]);
                uint32_t fmt = cf_store_literal("%lld\n", 6);
                uint16_t faddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fmt);
                uint16_t a0 = wir_node(OP_ARG, 0, 0, faddr, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a0].next = UINT16_MAX;
                uint16_t a1 = wir_node(OP_ARG, 0, 1, val, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a1].next = 0;
                uint16_t call = wir_node(OP_EXTERN_CALL, 0, 2,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, ctx->printf_id);
                g_cf.nodes[call].next = 1;
                ctx->core->has_calls = true;
                return val;
            }
            WMethod *target = wir_resolve_static_call(ctx->program, e);
            int cid = target ? wir_find_method_core(ctx, target) : -1;
            if (cid < 0) cf_die(0, "wren-native direct-ir: unresolved static call");
            int nargs = e->as.call.nargs;
            uint16_t args[16];
            for (int i = 0; i < nargs; i++)
                args[i] = wir_emit_expr(ctx, e->as.call.args[i]);
            for (int i = 0; i < nargs; i++) {
                uint16_t a = wir_node(OP_ARG, 0, (uint8_t)i, args[i], WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a].next = UINT16_MAX;
            }
            ctx->core->has_calls = true;
            return wir_node(OP_CORE_CALL, 0, (uint8_t)nargs,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
        }
        default:
            return wir_i64(0);
    }
}

static void wir_emit_stmt(WIrCtx *ctx, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wir_emit_stmt(ctx, st->as.block.items[i]);
            break;
        case WS_VAR: {
            uint16_t v = st->as.var.init ? wir_emit_expr(ctx, st->as.var.init) : wir_i64(0);
            uint16_t slot = wir_slot_for(ctx, st->as.var.local->id);
            wir_node(OP_FFLOP_WR, 0, 0, v, WIRE_NONE, WIRE_NONE, slot);
            break;
        }
        case WS_EXPR:
            (void)wir_emit_expr(ctx, st->as.expr.expr);
            break;
        case WS_RETURN: {
            uint16_t v = st->as.ret ? wir_emit_expr(ctx, st->as.ret) : wir_i64(0);
            wir_node(OP_RET, 0, 0, v, WIRE_NONE, WIRE_NONE, 0);
            break;
        }
        case WS_IF: {
            uint16_t cond = wir_emit_expr(ctx, st->as.ifs.cond);
            uint32_t l_else = cf_new_label(st->line);
            uint32_t l_end = st->as.ifs.else_s ? cf_new_label(st->line) : l_else;
            wir_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)l_else);
            wir_emit_stmt(ctx, st->as.ifs.then_s);
            if (st->as.ifs.else_s) {
                wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
                wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_else);
                wir_emit_stmt(ctx, st->as.ifs.else_s);
            }
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
            break;
        }
        case WS_FOR: {
            uint16_t start = wir_emit_expr(ctx, st->as.fors.start);
            uint16_t end = wir_emit_expr(ctx, st->as.fors.end);
            uint16_t iv_slot = wir_slot_for(ctx, st->as.fors.local->id);
            cf_flop_count(ctx->core, 0);
            uint16_t end_slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){0});
            wir_node(OP_FFLOP_WR, 0, 0, start, WIRE_NONE, WIRE_NONE, iv_slot);
            wir_node(OP_FFLOP_WR, 0, 0, end, WIRE_NONE, WIRE_NONE, end_slot);
            uint32_t l_head = cf_new_label(st->line);
            uint32_t l_exit = cf_new_label(st->line);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            uint16_t iv = wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
            uint16_t ev = wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
            wir_node(OP_BR_CMP, 0, st->as.fors.exclusive ? CC_GE : CC_GT,
                     iv, ev, WIRE_NONE, (int32_t)l_exit);
            wir_emit_stmt(ctx, st->as.fors.body);
            uint16_t iv2 = wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
            uint16_t next = wir_node(OP_ADD, FLAG_PURE, 0, iv2, wir_i64(1), WIRE_NONE, 0);
            wir_node(OP_FFLOP_WR, 0, 0, next, WIRE_NONE, WIRE_NONE, iv_slot);
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
            break;
        }
        case WS_CLASS:
            break;
        default:
            break;
    }
}

static bool wrn_try_emit_direct_ir(WProgram *program, WrnInfo *info,
                                   const char *path, int64_t start_ns) {
    const char *en = getenv("CF_WREN_NATIVE_DIRECT_IR");
    if (!en || !en[0] || strcmp(en, "0") == 0) return false;
    if (!wir_program_eligible(program)) return false;

    int64_t parsed_ns = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    WIrCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.program = program;
    ctx.info = info;
    ctx.printf_id = wir_ensure_printf();

    /* Register static method cores first so forward/recursive calls resolve. */
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (ctx.nmethods >= 256)
                cf_die(0, "wren-native direct-ir: too many methods");
            unsigned cid = g_cf.core_count++;
            IPCore *core = &g_cf.cores[cid];
            cf_reset_core(core);
            snprintf(core->name, sizeof(core->name), "__cf_wrn_%d_%s", c->id, m->name);
            core->is_defined = true;
            core->is_static = true;
            core->ret_type = (CType){.base = TY_I64};
            core->num_params = (uint8_t)m->nparams;
            core->param_offset = cf_reserve_param_types((uint8_t)m->nparams);
            for (int k = 0; k < m->nparams; k++)
                g_cf.param_types[core->param_offset + k] = (CType){.base = TY_I64};
            ctx.method_cores[ctx.nmethods] = cid;
            ctx.method_ptrs[ctx.nmethods] = m;
            ctx.nmethods++;
        }
    }

    unsigned main_cid = g_cf.core_count++;
    IPCore *main_core = &g_cf.cores[main_cid];
    cf_reset_core(main_core);
    snprintf(main_core->name, sizeof(main_core->name), "main");
    main_core->is_defined = true;
    main_core->is_static = false;
    main_core->ret_type = (CType){.base = TY_I32};
    g_cf.main_core_id = (int32_t)main_cid;

    /* Emit method bodies. Parameter slots are the first arity slots. */
    for (int i = 0; i < ctx.nmethods; i++) {
        WMethod *m = ctx.method_ptrs[i];
        ctx.core_id = (int)ctx.method_cores[i];
        ctx.core = &g_cf.cores[ctx.core_id];
        ctx.cur_method = m;
        ctx.nlocals = 0;
        ctx.core->start_node = g_cf.node_count;
        for (int k = 0; k < m->nparams; k++)
            (void)wir_slot_for(&ctx, m->params[k].local->id);
        wir_emit_stmt(&ctx, m->body);
        wir_node(OP_RET, 0, 0, wir_i64(0), WIRE_NONE, WIRE_NONE, 0);
        ctx.core->end_node = g_cf.node_count;
    }

    /* Emit main(). */
    ctx.core_id = (int)main_cid;
    ctx.core = main_core;
    ctx.cur_method = NULL;
    ctx.nlocals = 0;
    main_core->start_node = g_cf.node_count;
    WModule *mod = program->modules[0];
    for (int i = 0; i < mod->ntop; i++)
        wir_emit_stmt(&ctx, mod->top[i]);
    wir_node(OP_RET, 0, 0, wir_i64(0), WIRE_NONE, WIRE_NONE, 0);
    main_core->end_node = g_cf.node_count;

    cf_codegen(start_ns, parsed_ns, cf_now_ns());
    return true;
}

#endif
