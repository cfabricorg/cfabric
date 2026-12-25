/*
 * Direct-IR user codegen fast path for --lang=wren-native.
 *
 * Enabled by default; set CF_WREN_NATIVE_DIRECT_IR=0 to force the C-emission
 * path. Lowers closed-world numeric/boolean/control-flow programs (e.g.,
 * noop, fib, loops) directly from the Wren AST into CFabric IR via
 * cf_ir_append(), bypassing C99 emission, preprocessing, lexing, parsing,
 * c_synth, and all Wren runtime boilerplate.
 *
 * Programs outside this slice return false and fall back cleanly to the
 * standard C-emission pipeline in wren_native_codegen.inc.
 */

#ifndef CF_WREN_NATIVE_IR_INC
#define CF_WREN_NATIVE_IR_INC

typedef struct WIrLocal {
    int id;
    uint16_t slot;
    bool is_fp;
} WIrLocal;

typedef struct WIrType {
    int id;
    bool is_fp;
} WIrType;

typedef struct WIrCtx {
    WProgram *program;
    WrnInfo *info;
    WClass *cur_class;
    WMethod *cur_method;
    IPCore *core;
    int core_id;
    WIrLocal locals[MAX_LOCALS];
    int nlocals;
    WIrType types[MAX_LOCALS];
    int ntypes;
    uint32_t method_cores[256];
    WMethod *method_ptrs[256];
    bool method_ret_fp[256];
    int nmethods;
    uint32_t loop_break[64];
    uint32_t loop_cont[64];
    int loop_depth;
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

static uint16_t wir_f64(double val) {
    int64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    return wir_node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(bits));
}

static uint16_t wir_to_fp(uint16_t w, bool is_fp) {
    if (is_fp) return w;
    return wir_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, w, WIRE_NONE, WIRE_NONE, 0);
}

static bool wir_type_is_fp(const WIrCtx *ctx, int id) {
    for (int i = 0; i < ctx->ntypes; i++)
        if (ctx->types[i].id == id) return ctx->types[i].is_fp;
    return false;
}

static bool wir_type_mark_fp(WIrCtx *ctx, int id) {
    for (int i = 0; i < ctx->ntypes; i++) {
        if (ctx->types[i].id == id) {
            if (ctx->types[i].is_fp) return false;
            ctx->types[i].is_fp = true;
            return true;
        }
    }
    if (ctx->ntypes >= MAX_LOCALS) return false;
    ctx->types[ctx->ntypes].id = id;
    ctx->types[ctx->ntypes].is_fp = true;
    ctx->ntypes++;
    return true;
}

static int wir_find_method_idx(const WIrCtx *ctx, WMethod *m) {
    for (int i = 0; i < ctx->nmethods; i++) {
        if (ctx->method_ptrs[i] == m) return i;
    }
    return -1;
}

static bool wir_method_ret_is_fp(const WIrCtx *ctx, WMethod *m) {
    int idx = wir_find_method_idx(ctx, m);
    return idx >= 0 && ctx->method_ret_fp[idx];
}

static bool wir_is_system_print(WExpr *e);
static WMethod *wir_resolve_static_call(WProgram *program, WExpr *e);

static bool wir_expr_is_fp(const WIrCtx *ctx, WExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case WE_FLOAT:
            return true;
        case WE_INT:
        case WE_BOOL:
        case WE_STRING:
            return false;
        case WE_VAR:
            return e->local && wir_type_is_fp(ctx, e->local->id);
        case WE_UNARY:
            return e->as.unary.op == WU_NEG &&
                   wir_expr_is_fp(ctx, e->as.unary.operand);
        case WE_BINARY:
            switch (e->as.binary.op) {
                case WB_DIV:
                    return true;
                case WB_ADD: case WB_SUB: case WB_MUL:
                    return wir_expr_is_fp(ctx, e->as.binary.left) ||
                           wir_expr_is_fp(ctx, e->as.binary.right);
                default:
                    return false;
            }
        case WE_TERNARY:
            return wir_expr_is_fp(ctx, e->as.ternary.then_e) ||
                   wir_expr_is_fp(ctx, e->as.ternary.else_e);
        case WE_ASSIGN:
            return wir_expr_is_fp(ctx, e->as.assign.value);
        case WE_CALL:
            if (wir_is_system_print(e)) return false;
            return wir_method_ret_is_fp(ctx, wir_resolve_static_call(ctx->program, e));
        default:
            return false;
    }
}

static bool wir_infer_expr_fp(WIrCtx *ctx, WExpr *e) {
    if (!e) return false;
    bool changed = false;
    switch (e->kind) {
        case WE_UNARY:
            return wir_infer_expr_fp(ctx, e->as.unary.operand);
        case WE_BINARY:
            if (wir_infer_expr_fp(ctx, e->as.binary.left)) changed = true;
            if (wir_infer_expr_fp(ctx, e->as.binary.right)) changed = true;
            return changed;
        case WE_TERNARY:
            if (wir_infer_expr_fp(ctx, e->as.ternary.cond)) changed = true;
            if (wir_infer_expr_fp(ctx, e->as.ternary.then_e)) changed = true;
            if (wir_infer_expr_fp(ctx, e->as.ternary.else_e)) changed = true;
            return changed;
        case WE_ASSIGN:
            if (wir_infer_expr_fp(ctx, e->as.assign.value)) changed = true;
            if (e->as.assign.target && e->as.assign.target->local &&
                wir_expr_is_fp(ctx, e->as.assign.value)) {
                if (wir_type_mark_fp(ctx, e->as.assign.target->local->id))
                    changed = true;
            }
            return changed;
        case WE_CALL: {
            for (int i = 0; i < e->as.call.nargs; i++)
                if (wir_infer_expr_fp(ctx, e->as.call.args[i])) changed = true;
            if (!wir_is_system_print(e)) {
                WMethod *target = wir_resolve_static_call(ctx->program, e);
                if (target) {
                    for (int i = 0; i < e->as.call.nargs && i < target->nparams; i++) {
                        if (target->params[i].local &&
                            wir_expr_is_fp(ctx, e->as.call.args[i])) {
                            if (wir_type_mark_fp(ctx, target->params[i].local->id))
                                changed = true;
                        }
                    }
                }
            }
            return changed;
        }
        default:
            return false;
    }
}

static bool wir_infer_stmt_fp(WIrCtx *ctx, WStmt *st) {
    if (!st) return false;
    bool changed = false;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (wir_infer_stmt_fp(ctx, st->as.block.items[i])) changed = true;
            break;
        case WS_VAR:
            if (st->as.var.init && wir_infer_expr_fp(ctx, st->as.var.init)) changed = true;
            if (st->as.var.local && st->as.var.init &&
                wir_expr_is_fp(ctx, st->as.var.init)) {
                if (wir_type_mark_fp(ctx, st->as.var.local->id)) changed = true;
            }
            break;
        case WS_EXPR:
            if (wir_infer_expr_fp(ctx, st->as.expr.expr)) changed = true;
            break;
        case WS_RETURN:
            if (st->as.ret && wir_infer_expr_fp(ctx, st->as.ret)) changed = true;
            if (ctx->cur_method && st->as.ret && wir_expr_is_fp(ctx, st->as.ret)) {
                int mi = wir_find_method_idx(ctx, ctx->cur_method);
                if (mi >= 0 && !ctx->method_ret_fp[mi]) {
                    ctx->method_ret_fp[mi] = true;
                    changed = true;
                }
            }
            break;
        case WS_IF:
            if (wir_infer_expr_fp(ctx, st->as.ifs.cond)) changed = true;
            if (wir_infer_stmt_fp(ctx, st->as.ifs.then_s)) changed = true;
            if (st->as.ifs.else_s && wir_infer_stmt_fp(ctx, st->as.ifs.else_s)) changed = true;
            break;
        case WS_WHILE:
            if (wir_infer_expr_fp(ctx, st->as.whiles.cond)) changed = true;
            if (wir_infer_stmt_fp(ctx, st->as.whiles.body)) changed = true;
            break;
        case WS_FOR:
            if (wir_infer_expr_fp(ctx, st->as.fors.start)) changed = true;
            if (wir_infer_expr_fp(ctx, st->as.fors.end)) changed = true;
            if (st->as.fors.local &&
                (wir_expr_is_fp(ctx, st->as.fors.start) ||
                 wir_expr_is_fp(ctx, st->as.fors.end))) {
                if (wir_type_mark_fp(ctx, st->as.fors.local->id)) changed = true;
            }
            if (wir_infer_stmt_fp(ctx, st->as.fors.body)) changed = true;
            break;
        default:
            break;
    }
    return changed;
}

static uint16_t wir_slot_for(WIrCtx *ctx, int id) {
    bool is_fp = wir_type_is_fp(ctx, id);
    for (int i = 0; i < ctx->nlocals; i++) {
        if (ctx->locals[i].id == id) return ctx->locals[i].slot;
    }
    if (ctx->nlocals >= MAX_LOCALS)
        cf_die(0, "wren-native direct-ir: too many locals");
    cf_flop_count(ctx->core, 0);
    uint16_t slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){.is_fp = is_fp});
    ctx->locals[ctx->nlocals].id = id;
    ctx->locals[ctx->nlocals].slot = slot;
    ctx->locals[ctx->nlocals].is_fp = is_fp;
    ctx->nlocals++;
    return slot;
}

static uint16_t wir_temp_slot(WIrCtx *ctx) {
    cf_flop_count(ctx->core, 0);
    return (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){0});
}

static bool wir_is_system_print(WExpr *e) {
    if (!e || e->kind != WE_CALL || e->as.call.nargs > 1) return false;
    WExpr *callee = e->as.call.callee;
    return callee && callee->kind == WE_MEMBER &&
           callee->as.member.obj &&
           callee->as.member.obj->kind == WE_VAR &&
           callee->as.member.obj->as.name &&
           strcmp(callee->as.member.obj->as.name, "System") == 0 &&
           callee->as.member.name &&
           strcmp(callee->as.member.name, "print") == 0;
}

static bool wir_is_bool_expr(WExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case WE_BOOL:
            return true;
        case WE_UNARY:
            return e->as.unary.op == WU_NOT;
        case WE_BINARY:
            switch (e->as.binary.op) {
                case WB_LT: case WB_LE: case WB_GT: case WB_GE:
                case WB_EQ: case WB_NE:
                case WB_AND: case WB_OR:
                    return true;
                default:
                    return false;
            }
        case WE_TERNARY:
            return wir_is_bool_expr(e->as.ternary.then_e) &&
                   wir_is_bool_expr(e->as.ternary.else_e);
        default:
            return false;
    }
}

static bool wir_is_int_expr(WExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT:
        case WE_VAR:
            return true;
        case WE_UNARY:
            return e->as.unary.op == WU_NEG || e->as.unary.op == WU_BITNOT;
        case WE_BINARY:
            switch (e->as.binary.op) {
                case WB_ADD: case WB_SUB: case WB_MUL:
                case WB_DIV: case WB_MOD:
                case WB_BITAND: case WB_BITOR: case WB_BITXOR:
                case WB_SHL: case WB_SHR:
                    return true;
                default:
                    return false;
            }
        case WE_TERNARY:
            return wir_is_int_expr(e->as.ternary.then_e) &&
                   wir_is_int_expr(e->as.ternary.else_e);
        case WE_ASSIGN:
            return wir_is_int_expr(e->as.assign.value);
        case WE_CALL:
            return !wir_is_system_print(e);
        default:
            return false;
    }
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
        case WE_FLOAT:
        case WE_BOOL:
            return true;
        case WE_VAR:
            return e->local != NULL;
        case WE_UNARY:
            return (e->as.unary.op == WU_NEG || e->as.unary.op == WU_NOT ||
                    e->as.unary.op == WU_BITNOT) &&
                   wir_expr_ok(program, e->as.unary.operand);
        case WE_BINARY:
            switch (e->as.binary.op) {
                case WB_ADD: case WB_SUB: case WB_MUL:
                case WB_DIV: case WB_MOD:
                case WB_BITAND: case WB_BITOR: case WB_BITXOR:
                case WB_SHL: case WB_SHR:
                case WB_LT: case WB_LE: case WB_GT: case WB_GE:
                case WB_EQ: case WB_NE:
                case WB_AND: case WB_OR:
                    return wir_expr_ok(program, e->as.binary.left) &&
                           wir_expr_ok(program, e->as.binary.right);
                default:
                    return false;
            }
        case WE_TERNARY:
            return wir_expr_ok(program, e->as.ternary.cond) &&
                   wir_expr_ok(program, e->as.ternary.then_e) &&
                   wir_expr_ok(program, e->as.ternary.else_e);
        case WE_ASSIGN:
            return e->as.assign.target &&
                   e->as.assign.target->kind == WE_VAR &&
                   e->as.assign.target->local != NULL &&
                   wir_expr_ok(program, e->as.assign.value);
        case WE_CALL:
            if (wir_is_system_print(e)) {
                if (e->as.call.nargs == 0) return true;
                WExpr *arg = e->as.call.args[0];
                if (arg->kind == WE_STRING) return true;
                if (wir_is_bool_expr(arg)) return wir_expr_ok(program, arg);
                if (wir_is_int_expr(arg)) return wir_expr_ok(program, arg);
                return false;
            }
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

static bool wir_stmt_ok(WProgram *program, WStmt *st, int loop_depth, int *local_budget) {
    if (!st) return true;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (!wir_stmt_ok(program, st->as.block.items[i], loop_depth, local_budget)) return false;
            return true;
        case WS_VAR:
            if (--(*local_budget) < 0) return false;
            return st->as.var.local != NULL &&
                   (!st->as.var.init || wir_expr_ok(program, st->as.var.init));
        case WS_EXPR:
            return wir_expr_ok(program, st->as.expr.expr);
        case WS_RETURN:
            return !st->as.ret || wir_expr_ok(program, st->as.ret);
        case WS_IF:
            return wir_expr_ok(program, st->as.ifs.cond) &&
                   wir_stmt_ok(program, st->as.ifs.then_s, loop_depth, local_budget) &&
                   (!st->as.ifs.else_s || wir_stmt_ok(program, st->as.ifs.else_s, loop_depth, local_budget));
        case WS_WHILE:
            return loop_depth < 64 &&
                   wir_expr_ok(program, st->as.whiles.cond) &&
                   wir_stmt_ok(program, st->as.whiles.body, loop_depth + 1, local_budget);
        case WS_FOR:
            if (--(*local_budget) < 0) return false;
            return loop_depth < 64 &&
                   !st->as.fors.collection &&
                   st->as.fors.local != NULL &&
                   wir_expr_ok(program, st->as.fors.start) &&
                   wir_expr_ok(program, st->as.fors.end) &&
                   wir_stmt_ok(program, st->as.fors.body, loop_depth + 1, local_budget);
        case WS_BREAK:
        case WS_CONTINUE:
            return loop_depth > 0;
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
        if (c->native_kind != 0 || c->nfields > 0 || c->parent != NULL ||
            c->parent_name != NULL || c->is_foreign ||
            c->native_parent_nonclass || c->native_parent_builtin ||
            c->native_parent_sequence || c->native_parent_dynamic)
            return false;
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (!m->is_static || m->kind != WM_METHOD || m->is_foreign)
                return false;
            int budget = 256;
            if (!wir_stmt_ok(program, m->body, 0, &budget)) return false;
        }
    }
    WModule *mod = program->modules[0];
    int budget = 256;
    for (int i = 0; i < mod->ntop; i++) {
        if (!wir_stmt_ok(program, mod->top[i], 0, &budget)) return false;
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

static bool wir_types_ok_expr(const WIrCtx *ctx, WExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case WE_UNARY:
            if (e->as.unary.op == WU_BITNOT && wir_expr_is_fp(ctx, e->as.unary.operand))
                return false;
            return wir_types_ok_expr(ctx, e->as.unary.operand);
        case WE_BINARY: {
            bool lfp = wir_expr_is_fp(ctx, e->as.binary.left);
            bool rfp = wir_expr_is_fp(ctx, e->as.binary.right);
            switch (e->as.binary.op) {
                case WB_MOD:
                case WB_BITAND: case WB_BITOR: case WB_BITXOR:
                case WB_SHL: case WB_SHR:
                    if (lfp || rfp) return false;
                    break;
                default:
                    break;
            }
            return wir_types_ok_expr(ctx, e->as.binary.left) &&
                   wir_types_ok_expr(ctx, e->as.binary.right);
        }
        case WE_TERNARY:
            return wir_types_ok_expr(ctx, e->as.ternary.cond) &&
                   wir_types_ok_expr(ctx, e->as.ternary.then_e) &&
                   wir_types_ok_expr(ctx, e->as.ternary.else_e);
        case WE_ASSIGN:
            return wir_types_ok_expr(ctx, e->as.assign.value);
        case WE_CALL:
            if (wir_is_system_print(e))
                return e->as.call.nargs == 0 || wir_types_ok_expr(ctx, e->as.call.args[0]);
            for (int i = 0; i < e->as.call.nargs; i++) {
                if (!wir_types_ok_expr(ctx, e->as.call.args[i])) return false;
            }
            return true;
        default:
            return true;
    }
}

static bool wir_types_ok_stmt(const WIrCtx *ctx, WStmt *st, bool in_method) {
    if (!st) return true;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (!wir_types_ok_stmt(ctx, st->as.block.items[i], in_method)) return false;
            return true;
        case WS_VAR:
            return !st->as.var.init || wir_types_ok_expr(ctx, st->as.var.init);
        case WS_EXPR:
            return wir_types_ok_expr(ctx, st->as.expr.expr);
        case WS_RETURN:
            (void)in_method;
            return !st->as.ret || wir_types_ok_expr(ctx, st->as.ret);
        case WS_IF:
            return wir_types_ok_expr(ctx, st->as.ifs.cond) &&
                   wir_types_ok_stmt(ctx, st->as.ifs.then_s, in_method) &&
                   (!st->as.ifs.else_s || wir_types_ok_stmt(ctx, st->as.ifs.else_s, in_method));
        case WS_WHILE:
            return wir_types_ok_expr(ctx, st->as.whiles.cond) &&
                   wir_types_ok_stmt(ctx, st->as.whiles.body, in_method);
        case WS_FOR:
            return wir_types_ok_expr(ctx, st->as.fors.start) &&
                   wir_types_ok_expr(ctx, st->as.fors.end) &&
                   wir_types_ok_stmt(ctx, st->as.fors.body, in_method);
        default:
            return true;
    }
}

static uint16_t wir_emit_expr(WIrCtx *ctx, WExpr *e) {
    switch (e->kind) {
        case WE_INT:
            return wir_i64(e->as.ival);
        case WE_FLOAT:
            return wir_f64(e->as.fval);
        case WE_BOOL:
            return wir_i64(e->as.bval ? 1 : 0);
        case WE_VAR: {
            uint16_t slot = wir_slot_for(ctx, e->local->id);
            uint8_t fl = FLAG_PURE | (ctx->core->slots[slot].is_fp ? FLAG_FLOAT : 0);
            return wir_node(OP_FFLOP_RD, fl, 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
        }
        case WE_UNARY: {
            bool rfp = wir_expr_is_fp(ctx, e->as.unary.operand);
            uint16_t rhs = wir_emit_expr(ctx, e->as.unary.operand);
            if (e->as.unary.op == WU_NEG) {
                if (rfp) return wir_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, rhs, WIRE_NONE, WIRE_NONE, 0);
                return wir_node(OP_SUB, FLAG_PURE, 0, wir_i64(0), rhs, WIRE_NONE, 0);
            }
            if (e->as.unary.op == WU_NOT)
                return wir_node(OP_LNOT, FLAG_PURE, 0, rhs, WIRE_NONE, WIRE_NONE, 0);
            uint16_t inv = wir_node(OP_BITNOT, FLAG_PURE, 0, rhs, WIRE_NONE, WIRE_NONE, 0);
            return wir_node(OP_AND, FLAG_PURE, 0, inv, wir_i64(0xffffffffLL), WIRE_NONE, 0);
        }
        case WE_BINARY: {
            if (e->as.binary.op == WB_AND || e->as.binary.op == WB_OR) {
                uint16_t slot = wir_temp_slot(ctx);
                uint32_t l_rhs = cf_new_label(e->line);
                uint32_t l_end = cf_new_label(e->line);
                uint16_t lhs = wir_emit_expr(ctx, e->as.binary.left);
                wir_node(OP_FFLOP_WR, 0, 0, lhs, WIRE_NONE, WIRE_NONE, slot);
                if (e->as.binary.op == WB_AND) {
                    wir_node(OP_BRZ, 0, 0, lhs, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
                } else {
                    uint16_t neg = wir_node(OP_LNOT, FLAG_PURE, 0, lhs, WIRE_NONE, WIRE_NONE, 0);
                    wir_node(OP_BRZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
                }
                wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_rhs);
                uint16_t rhs = wir_emit_expr(ctx, e->as.binary.right);
                wir_node(OP_FFLOP_WR, 0, 0, rhs, WIRE_NONE, WIRE_NONE, slot);
                wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
                return wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
            }
            bool lfp = wir_expr_is_fp(ctx, e->as.binary.left);
            bool rfp = wir_expr_is_fp(ctx, e->as.binary.right);
            bool use_fp = lfp || rfp || e->as.binary.op == WB_DIV;
            uint16_t a = wir_emit_expr(ctx, e->as.binary.left);
            uint16_t b = wir_emit_expr(ctx, e->as.binary.right);
            if (use_fp) {
                a = wir_to_fp(a, lfp);
                b = wir_to_fp(b, rfp);
                switch (e->as.binary.op) {
                    case WB_ADD: return wir_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0, a, b, WIRE_NONE, 0);
                    case WB_SUB: return wir_node(OP_FSUB, FLAG_PURE | FLAG_FLOAT, 0, a, b, WIRE_NONE, 0);
                    case WB_MUL: return wir_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, a, b, WIRE_NONE, 0);
                    case WB_DIV: return wir_node(OP_FDIV, FLAG_PURE | FLAG_FLOAT, 0, a, b, WIRE_NONE, 0);
                    case WB_LT: return wir_node(OP_FCMP, FLAG_PURE, CC_LT, a, b, WIRE_NONE, 0);
                    case WB_LE: return wir_node(OP_FCMP, FLAG_PURE, CC_LE, a, b, WIRE_NONE, 0);
                    case WB_GT: return wir_node(OP_FCMP, FLAG_PURE, CC_GT, a, b, WIRE_NONE, 0);
                    case WB_GE: return wir_node(OP_FCMP, FLAG_PURE, CC_GE, a, b, WIRE_NONE, 0);
                    case WB_EQ: return wir_node(OP_FCMP, FLAG_PURE, CC_EQ, a, b, WIRE_NONE, 0);
                    case WB_NE: return wir_node(OP_FCMP, FLAG_PURE, CC_NE, a, b, WIRE_NONE, 0);
                    default: return wir_f64(0.0);
                }
            }
            uint16_t u32 = wir_i64(0xffffffffLL);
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
                case WB_BITAND: {
                    uint16_t ma = wir_node(OP_AND, FLAG_PURE, 0, a, u32, WIRE_NONE, 0);
                    uint16_t mb = wir_node(OP_AND, FLAG_PURE, 0, b, u32, WIRE_NONE, 0);
                    return wir_node(OP_AND, FLAG_PURE, 0, ma, mb, WIRE_NONE, 0);
                }
                case WB_BITOR: {
                    uint16_t ma = wir_node(OP_AND, FLAG_PURE, 0, a, u32, WIRE_NONE, 0);
                    uint16_t mb = wir_node(OP_AND, FLAG_PURE, 0, b, u32, WIRE_NONE, 0);
                    return wir_node(OP_OR, FLAG_PURE, 0, ma, mb, WIRE_NONE, 0);
                }
                case WB_BITXOR: {
                    uint16_t ma = wir_node(OP_AND, FLAG_PURE, 0, a, u32, WIRE_NONE, 0);
                    uint16_t mb = wir_node(OP_AND, FLAG_PURE, 0, b, u32, WIRE_NONE, 0);
                    return wir_node(OP_XOR, FLAG_PURE, 0, ma, mb, WIRE_NONE, 0);
                }
                case WB_SHL: {
                    uint16_t ma = wir_node(OP_AND, FLAG_PURE, 0, a, u32, WIRE_NONE, 0);
                    uint16_t sh = wir_node(OP_AND, FLAG_PURE, 0, b, wir_i64(31), WIRE_NONE, 0);
                    uint16_t r = wir_node(OP_SHL, FLAG_PURE, 0, ma, sh, WIRE_NONE, 0);
                    return wir_node(OP_AND, FLAG_PURE, 0, r, u32, WIRE_NONE, 0);
                }
                case WB_SHR: {
                    uint16_t ma = wir_node(OP_AND, FLAG_PURE, 0, a, u32, WIRE_NONE, 0);
                    uint16_t sh = wir_node(OP_AND, FLAG_PURE, 0, b, wir_i64(31), WIRE_NONE, 0);
                    return wir_node(OP_LSR, FLAG_PURE, 0, ma, sh, WIRE_NONE, 0);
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
        case WE_TERNARY: {
            bool tfp = wir_expr_is_fp(ctx, e->as.ternary.then_e);
            bool efp = wir_expr_is_fp(ctx, e->as.ternary.else_e);
            bool use_fp = tfp || efp;
            cf_flop_count(ctx->core, 0);
            uint16_t slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){.is_fp = use_fp});
            uint8_t fl = use_fp ? FLAG_FLOAT : 0;
            uint32_t l_else = cf_new_label(e->line);
            uint32_t l_end = cf_new_label(e->line);
            uint16_t cond = wir_emit_expr(ctx, e->as.ternary.cond);
            wir_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)l_else);
            uint16_t tv = wir_emit_expr(ctx, e->as.ternary.then_e);
            if (use_fp) tv = wir_to_fp(tv, tfp);
            wir_node(OP_FFLOP_WR, fl, 0, tv, WIRE_NONE, WIRE_NONE, slot);
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_else);
            uint16_t ev = wir_emit_expr(ctx, e->as.ternary.else_e);
            if (use_fp) ev = wir_to_fp(ev, efp);
            wir_node(OP_FFLOP_WR, fl, 0, ev, WIRE_NONE, WIRE_NONE, slot);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_end);
            return wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
        }
        case WE_ASSIGN: {
            bool vfp = wir_expr_is_fp(ctx, e->as.assign.value);
            uint16_t v = wir_emit_expr(ctx, e->as.assign.value);
            uint16_t slot = wir_slot_for(ctx, e->as.assign.target->local->id);
            bool sfp = ctx->core->slots[slot].is_fp;
            if (sfp) v = wir_to_fp(v, vfp);
            wir_node(OP_FFLOP_WR, sfp ? FLAG_FLOAT : 0, 0, v, WIRE_NONE, WIRE_NONE, slot);
            return v;
        }
        case WE_CALL: {
            if (wir_is_system_print(e)) {
                if (e->as.call.nargs == 0) {
                    uint32_t nl = cf_store_literal("\n", 2);
                    uint16_t faddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)nl);
                    uint16_t a0 = wir_node(OP_ARG, 0, 0, faddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a0].next = UINT16_MAX;
                    uint16_t call = wir_node(OP_EXTERN_CALL, 0, 1,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, ctx->printf_id);
                    g_cf.nodes[call].next = 1;
                    ctx->core->has_calls = true;
                    return wir_i64(0);
                }
                WExpr *arg = e->as.call.args[0];
                if (arg->kind == WE_STRING) {
                    uint32_t fmt = cf_store_literal("%s\n", 4);
                    uint32_t str = cf_store_literal(arg->as.sval ? arg->as.sval : "",
                                                    (arg->as.sval ? strlen(arg->as.sval) : 0) + 1);
                    uint16_t faddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fmt);
                    uint16_t saddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)str);
                    uint16_t a0 = wir_node(OP_ARG, 0, 0, faddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a0].next = UINT16_MAX;
                    uint16_t a1 = wir_node(OP_ARG, 0, 1, saddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a1].next = 0;
                    uint16_t call = wir_node(OP_EXTERN_CALL, 0, 2,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, ctx->printf_id);
                    g_cf.nodes[call].next = 1;
                    ctx->core->has_calls = true;
                    return wir_i64(0);
                }
                uint16_t val = wir_emit_expr(ctx, arg);
                if (wir_is_bool_expr(arg)) {
                    uint32_t fmt = cf_store_literal("%s\n", 4);
                    uint32_t ts = cf_store_literal("true", 5);
                    uint32_t fs = cf_store_literal("false", 6);
                    uint16_t faddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fmt);
                    uint16_t taddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ts);
                    uint16_t eaddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fs);
                    uint16_t slot = wir_temp_slot(ctx);
                    uint32_t l_f = cf_new_label(e->line);
                    uint32_t l_e = cf_new_label(e->line);
                    wir_node(OP_BRZ, 0, 0, val, WIRE_NONE, WIRE_NONE, (int32_t)l_f);
                    wir_node(OP_FFLOP_WR, 0, 0, taddr, WIRE_NONE, WIRE_NONE, slot);
                    wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_e);
                    wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_f);
                    wir_node(OP_FFLOP_WR, 0, 0, eaddr, WIRE_NONE, WIRE_NONE, slot);
                    wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_e);
                    uint16_t saddr = wir_node(OP_FFLOP_RD, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
                    uint16_t a0 = wir_node(OP_ARG, 0, 0, faddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a0].next = UINT16_MAX;
                    uint16_t a1 = wir_node(OP_ARG, 0, 1, saddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a1].next = 0;
                    uint16_t call = wir_node(OP_EXTERN_CALL, 0, 2,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, ctx->printf_id);
                    g_cf.nodes[call].next = 1;
                    ctx->core->has_calls = true;
                    return val;
                }
                if (wir_expr_is_fp(ctx, arg)) {
                    uint32_t fmt = cf_store_literal("%.14g\n", 7);
                    uint16_t faddr = wir_node(OP_STR_ADDR, FLAG_PURE, 0,
                                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)fmt);
                    uint16_t a0 = wir_node(OP_ARG, 0, 0, faddr, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a0].next = UINT16_MAX;
                    uint16_t a1 = wir_node(OP_ARG, FLAG_FLOAT, 1, val, WIRE_NONE, WIRE_NONE, 8);
                    g_cf.nodes[a1].next = 0;
                    uint16_t call = wir_node(OP_EXTERN_CALL, 0, 2,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, ctx->printf_id);
                    g_cf.nodes[call].next = 1;
                    ctx->core->has_calls = true;
                    return val;
                }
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
            int mi = target ? wir_find_method_idx(ctx, target) : -1;
            int cid = mi >= 0 ? (int)ctx->method_cores[mi] : -1;
            if (cid < 0) cf_die(0, "wren-native direct-ir: unresolved static call");
            int nargs = e->as.call.nargs;
            uint16_t args[16];
            bool arg_fp[16];
            for (int i = 0; i < nargs; i++) {
                arg_fp[i] = wir_expr_is_fp(ctx, e->as.call.args[i]);
                args[i] = wir_emit_expr(ctx, e->as.call.args[i]);
            }
            for (int i = 0; i < nargs; i++) {
                bool pfp = target->params[i].local &&
                           wir_type_is_fp(ctx, target->params[i].local->id);
                uint16_t av = pfp ? wir_to_fp(args[i], arg_fp[i]) : args[i];
                uint16_t a = wir_node(OP_ARG, pfp ? FLAG_FLOAT : 0, (uint8_t)i,
                                      av, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a].next = UINT16_MAX;
            }
            ctx->core->has_calls = true;
            return wir_node(OP_CORE_CALL, ctx->method_ret_fp[mi] ? FLAG_FLOAT : 0,
                            (uint8_t)nargs, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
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
            uint16_t slot = wir_slot_for(ctx, st->as.var.local->id);
            bool sfp = ctx->core->slots[slot].is_fp;
            bool vfp = st->as.var.init && wir_expr_is_fp(ctx, st->as.var.init);
            uint16_t v = st->as.var.init ? wir_emit_expr(ctx, st->as.var.init)
                                         : (sfp ? wir_f64(0.0) : wir_i64(0));
            if (sfp) v = wir_to_fp(v, vfp);
            wir_node(OP_FFLOP_WR, sfp ? FLAG_FLOAT : 0, 0, v, WIRE_NONE, WIRE_NONE, slot);
            break;
        }
        case WS_EXPR:
            (void)wir_emit_expr(ctx, st->as.expr.expr);
            break;
        case WS_RETURN: {
            bool rfp = ctx->cur_method && ctx->core->ret_type.base == TY_F64;
            bool vfp = st->as.ret && wir_expr_is_fp(ctx, st->as.ret);
            uint16_t v = st->as.ret ? wir_emit_expr(ctx, st->as.ret)
                                    : (rfp ? wir_f64(0.0) : wir_i64(0));
            if (rfp) v = wir_to_fp(v, vfp);
            wir_node(OP_RET, rfp ? FLAG_FLOAT : 0, 0, v, WIRE_NONE, WIRE_NONE, 0);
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
        case WS_WHILE: {
            uint32_t l_head = cf_new_label(st->line);
            uint32_t l_exit = cf_new_label(st->line);
            ctx->loop_break[ctx->loop_depth] = l_exit;
            ctx->loop_cont[ctx->loop_depth] = l_head;
            ctx->loop_depth++;
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            uint16_t cond = wir_emit_expr(ctx, st->as.whiles.cond);
            wir_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
            wir_emit_stmt(ctx, st->as.whiles.body);
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
            ctx->loop_depth--;
            break;
        }
        case WS_FOR: {
            uint16_t iv_slot = wir_slot_for(ctx, st->as.fors.local->id);
            bool ffp = ctx->core->slots[iv_slot].is_fp;
            bool sfp = wir_expr_is_fp(ctx, st->as.fors.start);
            bool efp = wir_expr_is_fp(ctx, st->as.fors.end);
            uint16_t start = wir_emit_expr(ctx, st->as.fors.start);
            uint16_t end = wir_emit_expr(ctx, st->as.fors.end);
            if (ffp) { start = wir_to_fp(start, sfp); end = wir_to_fp(end, efp); }
            cf_flop_count(ctx->core, 0);
            uint16_t end_slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){.is_fp = ffp});
            cf_flop_count(ctx->core, 0);
            uint16_t step_slot = (uint16_t)cf_add_core_slot(ctx->core, (FlopSlot){.is_fp = ffp});
            uint8_t fl = ffp ? FLAG_FLOAT : 0;
            wir_node(OP_FFLOP_WR, fl, 0, start, WIRE_NONE, WIRE_NONE, iv_slot);
            wir_node(OP_FFLOP_WR, fl, 0, end, WIRE_NONE, WIRE_NONE, end_slot);
            uint32_t l_desc_step = cf_new_label(st->line);
            uint32_t l_head = cf_new_label(st->line);
            uint32_t l_cont = cf_new_label(st->line);
            uint32_t l_exit = cf_new_label(st->line);
            wir_node(OP_FFLOP_WR, fl, 0, ffp ? wir_f64(1.0) : wir_i64(1), WIRE_NONE, WIRE_NONE, step_slot);
            if (ffp) {
                uint16_t asc = wir_node(OP_FCMP, FLAG_PURE, CC_LE, start, end, WIRE_NONE, 0);
                uint16_t not_asc = wir_node(OP_LNOT, FLAG_PURE, 0, asc, WIRE_NONE, WIRE_NONE, 0);
                wir_node(OP_BRZ, 0, 0, not_asc, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            } else {
                wir_node(OP_BR_CMP, 0, CC_LE, start, end, WIRE_NONE, (int32_t)l_head);
            }
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_desc_step);
            wir_node(OP_FFLOP_WR, fl, 0, ffp ? wir_f64(-1.0) : wir_i64(-1), WIRE_NONE, WIRE_NONE, step_slot);
            ctx->loop_break[ctx->loop_depth] = l_exit;
            ctx->loop_cont[ctx->loop_depth] = l_cont;
            ctx->loop_depth++;
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            uint16_t iv = wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
            uint16_t ev = wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
            uint16_t sv = wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, step_slot);
            uint32_t l_chk_desc = cf_new_label(st->line);
            uint32_t l_body = cf_new_label(st->line);
            if (ffp) {
                uint16_t neg_s = wir_node(OP_FCMP, FLAG_PURE, CC_LT, sv, wir_f64(0.0), WIRE_NONE, 0);
                uint16_t not_neg = wir_node(OP_LNOT, FLAG_PURE, 0, neg_s, WIRE_NONE, WIRE_NONE, 0);
                wir_node(OP_BRZ, 0, 0, not_neg, WIRE_NONE, WIRE_NONE, (int32_t)l_chk_desc);
                uint16_t done_a = wir_node(OP_FCMP, FLAG_PURE, st->as.fors.exclusive ? CC_GE : CC_GT,
                                           iv, ev, WIRE_NONE, 0);
                uint16_t keep_a = wir_node(OP_LNOT, FLAG_PURE, 0, done_a, WIRE_NONE, WIRE_NONE, 0);
                wir_node(OP_BRZ, 0, 0, keep_a, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
                wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_body);
                wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_chk_desc);
                uint16_t done_d = wir_node(OP_FCMP, FLAG_PURE, st->as.fors.exclusive ? CC_LE : CC_LT,
                                           iv, ev, WIRE_NONE, 0);
                uint16_t keep_d = wir_node(OP_LNOT, FLAG_PURE, 0, done_d, WIRE_NONE, WIRE_NONE, 0);
                wir_node(OP_BRZ, 0, 0, keep_d, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
            } else {
                wir_node(OP_BR_CMP, 0, CC_LT, sv, wir_i64(0), WIRE_NONE, (int32_t)l_chk_desc);
                wir_node(OP_BR_CMP, 0, st->as.fors.exclusive ? CC_GE : CC_GT,
                         iv, ev, WIRE_NONE, (int32_t)l_exit);
                wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_body);
                wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_chk_desc);
                wir_node(OP_BR_CMP, 0, st->as.fors.exclusive ? CC_LE : CC_LT,
                         iv, ev, WIRE_NONE, (int32_t)l_exit);
            }
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_body);
            wir_emit_stmt(ctx, st->as.fors.body);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_cont);
            uint16_t iv2 = wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
            uint16_t sv2 = wir_node(OP_FFLOP_RD, FLAG_PURE | fl, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, step_slot);
            uint16_t next = wir_node(ffp ? OP_FADD : OP_ADD, FLAG_PURE | fl, 0, iv2, sv2, WIRE_NONE, 0);
            wir_node(OP_FFLOP_WR, fl, 0, next, WIRE_NONE, WIRE_NONE, iv_slot);
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_head);
            wir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_exit);
            ctx->loop_depth--;
            break;
        }
        case WS_BREAK:
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)ctx->loop_break[ctx->loop_depth - 1]);
            break;
        case WS_CONTINUE:
            wir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)ctx->loop_cont[ctx->loop_depth - 1]);
            break;
        case WS_CLASS:
            break;
        default:
            break;
    }
}

static bool wrn_try_emit_direct_ir(WProgram *program, WrnInfo *info,
                                   const char *path, int64_t start_ns) {
    const char *en = cf_safe_getenv("CF_WREN_NATIVE_DIRECT_IR");
    if (en && strcmp(en, "0") == 0) return false;
    if (!wir_program_eligible(program)) return false;

    WIrCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.program = program;
    ctx.info = info;

    /* Populate method pointer table before fixed-point float inference so
     * inter-procedural call/return propagation can index method_ret_fp[]. */
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            if (ctx.nmethods >= 256)
                cf_die(0, "wren-native direct-ir: too many methods");
            ctx.method_ptrs[ctx.nmethods] = &c->methods[j];
            ctx.method_ret_fp[ctx.nmethods] = false;
            ctx.nmethods++;
        }
    }

    /* Fixed-point float-type propagation across locals, params, and returns. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < ctx.nmethods; i++) {
            ctx.cur_method = ctx.method_ptrs[i];
            if (wir_infer_stmt_fp(&ctx, ctx.cur_method->body)) changed = true;
        }
        ctx.cur_method = NULL;
        WModule *mod = program->modules[0];
        for (int i = 0; i < mod->ntop; i++)
            if (wir_infer_stmt_fp(&ctx, mod->top[i])) changed = true;
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++)
            if (!wir_types_ok_stmt(&ctx, c->methods[j].body, true)) return false;
    }
    for (int i = 0; i < program->modules[0]->ntop; i++)
        if (!wir_types_ok_stmt(&ctx, program->modules[0]->top[i], false)) return false;

    int64_t parsed_ns = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    ctx.printf_id = wir_ensure_printf();

    /* Register static method cores first so forward/recursive calls resolve. */
    int mi = 0;
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            unsigned cid = g_cf.core_count++;
            IPCore *core = &g_cf.cores[cid];
            cf_reset_core(core);
            snprintf(core->name, sizeof(core->name), "__cf_wrn_%d_%s", c->id, m->name);
            core->is_defined = true;
            core->is_static = true;
            core->ret_type = (CType){.base = ctx.method_ret_fp[mi] ? TY_F64 : TY_I64};
            core->num_params = (uint8_t)m->nparams;
            core->param_offset = cf_reserve_param_types((uint8_t)m->nparams);
            for (int k = 0; k < m->nparams; k++) {
                bool pfp = m->params[k].local && wir_type_is_fp(&ctx, m->params[k].local->id);
                g_cf.param_types[core->param_offset + k] = (CType){.base = pfp ? TY_F64 : TY_I64};
            }
            ctx.method_cores[mi] = cid;
            mi++;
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
        bool rfp = ctx.method_ret_fp[i];
        wir_node(OP_RET, rfp ? FLAG_FLOAT : 0, 0,
                 rfp ? wir_f64(0.0) : wir_i64(0), WIRE_NONE, WIRE_NONE, 0);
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
