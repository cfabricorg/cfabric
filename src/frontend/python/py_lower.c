#include "py_internal.h"
#include "cfabric_ir.h"
#include "cf_str.h"
#include "frontend/diag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Direct AST -> CFabric flat 16-byte netlist IR lowering for Python.
 * Zero C transpilation: emits IPCore definitions, wires, flop slots, labels,
 * branches, calls, and RET directly into g_cf. */

typedef enum {
    PYV_INT = 0,
    PYV_BOOL,
    PYV_NONE,
    PYV_STR,
    PYV_LIST
} PyValKind;

typedef struct {
    uint16_t wire;
    PyValKind kind;
} PyVal;

typedef struct {
    char *name;
    char *symbol;     /* mangled core symbol name */
    PyModule *mod;
    PyStmt *def;      /* PY_STMT_DEF */
    unsigned core_id;
    size_t arity;
} PyFnEntry;

typedef struct {
    char *name;
    unsigned slot;
    PyValKind kind;
} PyLocal;

typedef struct {
    uint32_t break_label;
    uint32_t cont_label;
} PyLoopCtx;

typedef struct {
    PyProgram *prog;
    PyModule *mod;
    IPCore *core;
    PyFnEntry *fns;
    size_t fn_count;
    PyLocal locals[256];
    size_t local_count;
    PyLoopCtx loops[32];
    int loop_depth;
    int ext_printf;
    int ext_exit;
    bool has_ret;
} Lower;

static uint16_t emit_node(uint8_t op, uint8_t flags, uint8_t aux,
                          uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_micro_diag_error_at(0, 0, "python: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t emit_i64(int64_t val) {
    uint32_t idx = cf_add_const(val);
    return emit_node(OP_CONST, FLAG_PURE | (val >= 0 ? FLAG_NONNEG : 0), 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx);
}

static uint16_t emit_str_addr(const char *s, size_t len) {
    uint32_t off = cf_store_literal(s, len + 1);
    return emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
}

static unsigned new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(0, 0, "python: too many local slots in function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static int ensure_printf(Lower *l) {
    if (l->ext_printf >= 0) return l->ext_printf;
    for (unsigned i = 0; i < g_cf.extern_count; i++) {
        if (!strcmp(g_cf.externs[i].name, "printf"))
            return (l->ext_printf = (int)i);
    }
    if (g_cf.extern_count >= MAX_EXTERNS)
        cf_micro_diag_error_at(0, 0, "python: too many extern symbols");
    unsigned id = g_cf.extern_count++;
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I64}};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 2,
                    .is_variadic = 1, .param_offset = cf_reserve_param_types(2)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    memcpy(g_cf.param_types + e->param_offset, params, sizeof(params));
    return (l->ext_printf = (int)id);
}

static int ensure_exit(Lower *l) {
    if (l->ext_exit >= 0) return l->ext_exit;
    for (unsigned i = 0; i < g_cf.extern_count; i++) {
        if (!strcmp(g_cf.externs[i].name, "exit"))
            return (l->ext_exit = (int)i);
    }
    if (g_cf.extern_count >= MAX_EXTERNS)
        cf_micro_diag_error_at(0, 0, "python: too many extern symbols");
    unsigned id = g_cf.extern_count++;
    CType param = {.base = TY_I32};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_VOID}, .num_params = 1,
                    .param_offset = cf_reserve_param_types(1)};
    cf_str_terminate(e->name, CF_STR_LIT("exit"));
    g_cf.param_types[e->param_offset] = param;
    return (l->ext_exit = (int)id);
}

static void emit_printf_str(Lower *l, const char *s, size_t len) {
    int id = ensure_printf(l);
    uint16_t addr = emit_str_addr(s, len);
    uint16_t a0 = emit_node(OP_ARG, 0, 0, addr, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
}

static void emit_printf_i64(Lower *l, const char *fmt, uint16_t val) {
    int id = ensure_printf(l);
    uint16_t addr = emit_str_addr(fmt, strlen(fmt));
    uint16_t a0 = emit_node(OP_ARG, 0, 0, addr, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t a1 = emit_node(OP_ARG, 0, 1, val, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a1].next = 0;
    uint16_t call = emit_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[call].next = 1;
    l->core->has_calls = true;
}

static void emit_exit(Lower *l, int code) {
    int id = ensure_exit(l);
    uint16_t arg = emit_node(OP_ARG, 0, 0, emit_i64(code), WIRE_NONE, WIRE_NONE, 4);
    g_cf.nodes[arg].next = UINT16_MAX;
    emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
}

static PyLocal *find_local(Lower *l, const char *name) {
    for (size_t i = 0; i < l->local_count; i++) {
        if (!strcmp(l->locals[i].name, name)) return &l->locals[i];
    }
    return NULL;
}

static PyLocal *get_or_add_local(Lower *l, const char *name, PyValKind kind) {
    PyLocal *loc = find_local(l, name);
    if (loc) { loc->kind = kind; return loc; }
    if (l->local_count >= 256)
        cf_micro_diag_error_at(0, 0, "python: too many local variables");
    loc = &l->locals[l->local_count++];
    loc->name = (char *)name;
    loc->slot = new_slot(l->core);
    loc->kind = kind;
    return loc;
}

static PyFnEntry *find_fn(Lower *l, PyModule *mod, const char *name) {
    for (size_t i = 0; i < l->fn_count; i++) {
        if (l->fns[i].mod == mod && !strcmp(l->fns[i].name, name))
            return &l->fns[i];
    }
    return NULL;
}

static PyModule *find_mod(PyProgram *prog, const char *name) {
    for (size_t i = 0; i < prog->mod_count; i++) {
        if (!strcmp(prog->mods[i]->mod_name, name)) return prog->mods[i];
    }
    return NULL;
}

static PyFnEntry *resolve_call_target(Lower *l, const PyExpr *callee) {
    if (callee->kind == PY_EXPR_IDENT) {
        PyFnEntry *f = find_fn(l, l->mod, callee->name);
        if (f) return f;
        for (size_t i = 0; i < l->mod->sym_import_count; i++) {
            if (!strcmp(l->mod->sym_imports[i].local_name, callee->name)) {
                PyModule *tm = find_mod(l->prog, l->mod->sym_imports[i].target_mod);
                if (tm) return find_fn(l, tm, l->mod->sym_imports[i].target_sym);
            }
        }
    } else if (callee->kind == PY_EXPR_ATTR && callee->a && callee->a->kind == PY_EXPR_IDENT) {
        const char *alias = callee->a->name;
        const char *real = alias;
        for (size_t i = 0; i < l->mod->mod_alias_count; i++) {
            if (!strcmp(l->mod->mod_aliases[i].alias, alias)) {
                real = l->mod->mod_aliases[i].name;
                break;
            }
        }
        PyModule *tm = find_mod(l->prog, real);
        if (tm) return find_fn(l, tm, callee->name);
    }
    return NULL;
}

static PyVal lower_expr(Lower *l, const PyExpr *e);
static void lower_stmt(Lower *l, const PyStmt *s);

static uint16_t lower_bool_expr(Lower *l, const PyExpr *e) {
    PyVal v = lower_expr(l, e);
    if (v.kind == PYV_NONE) return emit_i64(0);
    if (v.kind == PYV_STR) return emit_i64(1);
    return v.wire;
}

static uint16_t emit_cmp_op(int op, uint16_t a, uint16_t b) {
    uint8_t cc = CC_EQ;
    switch (op) {
    case PY_TOK_EQEQ: cc = CC_EQ; break;
    case PY_TOK_NEQ:  cc = CC_NE; break;
    case PY_TOK_LT:   cc = CC_LT; break;
    case PY_TOK_LE:   cc = CC_LE; break;
    case PY_TOK_GT:   cc = CC_GT; break;
    case PY_TOK_GE:   cc = CC_GE; break;
    default: break;
    }
    return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a, b, WIRE_NONE, 0);
}

static PyVal lower_print_call(Lower *l, const PyExpr *call) {
    if (call->arg_count == 0) {
        emit_printf_str(l, "\n", 1);
        return (PyVal){emit_i64(0), PYV_NONE};
    }
    for (size_t i = 0; i < call->arg_count; i++) {
        const PyExpr *arg = call->args[i];
        const char *sep = (i + 1 < call->arg_count) ? " " : "\n";
        if (arg->kind == PY_EXPR_STR) {
            emit_printf_str(l, arg->str_val, arg->str_len);
            emit_printf_str(l, sep, 1);
        } else {
            PyVal v = lower_expr(l, arg);
            if (v.kind == PYV_BOOL) {
                uint32_t lbl_f = cf_new_label(0);
                uint32_t lbl_done = cf_new_label(0);
                emit_node(OP_BRZ, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)lbl_f);
                emit_printf_str(l, "True", 4);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_done);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_f);
                emit_printf_str(l, "False", 5);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_done);
                emit_printf_str(l, sep, 1);
            } else if (v.kind == PYV_NONE) {
                emit_printf_str(l, "None", 4);
                emit_printf_str(l, sep, 1);
            } else {
                emit_printf_i64(l, i + 1 < call->arg_count ? "%lld " : "%lld\n", v.wire);
            }
        }
    }
    return (PyVal){emit_i64(0), PYV_NONE};
}

static uint16_t emit_bin_op(int op, uint16_t a, uint16_t b) {
    switch (op) {
    case PY_TOK_PLUS:     return emit_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_MINUS:    return emit_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_STAR:     return emit_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_DBLSLASH:
    case PY_TOK_SLASH:    return emit_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_PERCENT:  return emit_node(OP_SMOD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_AMP:      return emit_node(OP_AND, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_PIPE:     return emit_node(OP_OR, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_CARET:    return emit_node(OP_XOR, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_LSHIFT:   return emit_node(OP_SHL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    case PY_TOK_RSHIFT:   return emit_node(OP_ASR, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    default:              return emit_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    }
}

static PyVal lower_expr(Lower *l, const PyExpr *e) {
    if (!e) return (PyVal){emit_i64(0), PYV_NONE};
    switch (e->kind) {
    case PY_EXPR_INT:
        return (PyVal){emit_i64(e->int_val), PYV_INT};
    case PY_EXPR_BOOL:
        return (PyVal){emit_i64(e->int_val), PYV_BOOL};
    case PY_EXPR_NONE:
        return (PyVal){emit_i64(0), PYV_NONE};
    case PY_EXPR_STR:
        return (PyVal){emit_str_addr(e->str_val, e->str_len), PYV_STR};
    case PY_EXPR_IDENT: {
        if (!strcmp(e->name, "__name__")) {
            const char *nm = l->mod->is_root ? "__main__" : l->mod->mod_name;
            return (PyVal){emit_str_addr(nm, strlen(nm)), PYV_STR};
        }
        PyLocal *loc = find_local(l, e->name);
        if (!loc)
            cf_micro_diag_error_at(e->line, e->col, "python: undefined variable '%s'", e->name);
        uint16_t w = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        return (PyVal){w, loc->kind};
    }
    case PY_EXPR_UNARY: {
        PyVal v = lower_expr(l, e->a);
        if (e->op == PY_TOK_MINUS)
            return (PyVal){emit_node(OP_SUB, FLAG_PURE, 0, emit_i64(0), v.wire, WIRE_NONE, 0), PYV_INT};
        if (e->op == PY_TOK_PLUS)
            return v;
        if (e->op == PY_TOK_TILDE)
            return (PyVal){emit_node(OP_XOR, FLAG_PURE, 0, v.wire, emit_i64(-1), WIRE_NONE, 0), PYV_INT};
        if (e->op == PY_TOK_KW_NOT)
            return (PyVal){emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v.wire, emit_i64(0), WIRE_NONE, 0), PYV_BOOL};
        return v;
    }
    case PY_EXPR_BIN: {
        PyVal a = lower_expr(l, e->a);
        PyVal b = lower_expr(l, e->b);
        return (PyVal){emit_bin_op(e->op, a.wire, b.wire), PYV_INT};
    }
    case PY_EXPR_CMP: {
        /* Special-case static __name__ == "__main__" / != "__main__" */
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "__name__") &&
            e->b->kind == PY_EXPR_STR && !strcmp(e->b->str_val, "__main__")) {
            int eq = l->mod->is_root ? 1 : 0;
            if (e->op == PY_TOK_NEQ) eq = !eq;
            return (PyVal){emit_i64(eq), PYV_BOOL};
        }
        PyVal a = lower_expr(l, e->a);
        PyVal b = lower_expr(l, e->b);
        return (PyVal){emit_cmp_op(e->op, a.wire, b.wire), PYV_BOOL};
    }
    case PY_EXPR_BOOLOP: {
        unsigned slot = new_slot(l->core);
        uint32_t lbl_end = cf_new_label(0);
        uint16_t a = lower_bool_expr(l, e->a);
        emit_node(OP_FFLOP_WR, 0, 0, a, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        if (e->op == PY_TOK_KW_AND)
            emit_node(OP_BRZ, 0, 0, a, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        else
            emit_node(OP_BRNZ, 0, 0, a, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        uint16_t b = lower_bool_expr(l, e->b);
        emit_node(OP_FFLOP_WR, 0, 0, b, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot), PYV_BOOL};
    }
    case PY_EXPR_TERNARY: {
        unsigned slot = new_slot(l->core);
        uint32_t lbl_else = cf_new_label(0);
        uint32_t lbl_end = cf_new_label(0);
        uint16_t cond = lower_bool_expr(l, e->a);
        emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
        PyVal bv = lower_expr(l, e->b);
        emit_node(OP_FFLOP_WR, 0, 0, bv.wire, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
        PyVal cv = lower_expr(l, e->c);
        emit_node(OP_FFLOP_WR, 0, 0, cv.wire, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot), bv.kind};
    }
    case PY_EXPR_CALL: {
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "print"))
            return lower_print_call(l, e);
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "abs") && e->arg_count == 1) {
            PyVal v = lower_expr(l, e->args[0]);
            uint16_t neg = emit_node(OP_SUB, FLAG_PURE, 0, emit_i64(0), v.wire, WIRE_NONE, 0);
            uint16_t is_neg = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, v.wire, emit_i64(0), WIRE_NONE, 0);
            return (PyVal){emit_node(OP_MUX, FLAG_PURE, 0, neg, v.wire, is_neg, 0), PYV_INT};
        }
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "int") && e->arg_count == 1) {
            PyVal v = lower_expr(l, e->args[0]);
            return (PyVal){v.wire, PYV_INT};
        }
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "bool") && e->arg_count == 1) {
            uint16_t w = lower_bool_expr(l, e->args[0]);
            return (PyVal){emit_cmp_op(PY_TOK_NEQ, w, emit_i64(0)), PYV_BOOL};
        }
        PyFnEntry *target = resolve_call_target(l, e->a);
        if (!target)
            cf_micro_diag_error_at(e->line, e->col, "python: unknown function call");
        if (e->arg_count != target->arity)
            cf_micro_diag_error_at(e->line, e->col, "python: '%s' expects %zu args, got %zu",
                                   target->name, target->arity, e->arg_count);
        for (size_t i = 0; i < e->arg_count; i++) {
            PyVal av = lower_expr(l, e->args[i]);
            uint16_t arg = emit_node(OP_ARG, 0, (uint8_t)i, av.wire, WIRE_NONE, WIRE_NONE, 8);
            g_cf.nodes[arg].next = UINT16_MAX;
        }
        uint16_t res = emit_node(OP_CORE_CALL, 0, (uint8_t)e->arg_count, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                 (int32_t)target->core_id);
        l->core->has_calls = true;
        return (PyVal){res, PYV_INT};
    }
    default:
        cf_micro_diag_error_at(e->line, e->col, "python: expression kind %d not yet lowered in direct IR", (int)e->kind);
        return (PyVal){emit_i64(0), PYV_NONE};
    }
}

static int aug_to_bin(int op) {
    switch (op) {
    case PY_TOK_PLUSEQ:      return PY_TOK_PLUS;
    case PY_TOK_MINUSEQ:     return PY_TOK_MINUS;
    case PY_TOK_STAREQ:      return PY_TOK_STAR;
    case PY_TOK_SLASHEQ:     return PY_TOK_SLASH;
    case PY_TOK_DBLSLASHEQ:  return PY_TOK_DBLSLASH;
    case PY_TOK_PERCENTEQ:   return PY_TOK_PERCENT;
    case PY_TOK_AMPEQ:       return PY_TOK_AMP;
    case PY_TOK_PIPEEQ:      return PY_TOK_PIPE;
    case PY_TOK_CARETEQ:     return PY_TOK_CARET;
    case PY_TOK_LSHIFTEQ:    return PY_TOK_LSHIFT;
    case PY_TOK_RSHIFTEQ:    return PY_TOK_RSHIFT;
    default:                 return PY_TOK_PLUS;
    }
}

static void lower_stmts(Lower *l, PyStmt **stmts, size_t count) {
    for (size_t i = 0; i < count; i++) lower_stmt(l, stmts[i]);
}

static void lower_stmt(Lower *l, const PyStmt *s) {
    if (!s) return;
    if (CF_DEBUG) cf_debug_mark(g_cf.node_count, 1, s->line);
    switch (s->kind) {
    case PY_STMT_PASS:
    case PY_STMT_DEF:
    case PY_STMT_IMPORT:
    case PY_STMT_FROM_IMPORT:
        return;
    case PY_STMT_EXPR:
        (void)lower_expr(l, s->expr);
        return;
    case PY_STMT_ASSIGN: {
        PyVal v = lower_expr(l, s->expr);
        PyLocal *loc = get_or_add_local(l, s->name, v.kind);
        emit_node(OP_FFLOP_WR, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        return;
    }
    case PY_STMT_AUG_ASSIGN: {
        PyLocal *loc = find_local(l, s->name);
        if (!loc)
            cf_micro_diag_error_at(s->line, s->col, "python: undefined variable '%s'", s->name);
        uint16_t cur = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        PyVal rhs = lower_expr(l, s->expr);
        uint16_t res = emit_bin_op(aug_to_bin(s->op), cur, rhs.wire);
        emit_node(OP_FFLOP_WR, 0, 0, res, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        return;
    }
    case PY_STMT_RETURN: {
        uint16_t w = s->expr ? lower_expr(l, s->expr).wire : emit_i64(0);
        emit_node(OP_RET, 0, 0, w, WIRE_NONE, WIRE_NONE, 0);
        l->has_ret = true;
        return;
    }
    case PY_STMT_ASSERT: {
        uint16_t cond = lower_bool_expr(l, s->expr);
        uint32_t ok_lbl = cf_new_label(0);
        emit_node(OP_BRNZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)ok_lbl);
        char msg[160];
        if (s->expr2 && s->expr2->kind == PY_EXPR_STR)
            snprintf(msg, sizeof(msg), "AssertionError: %s\n", s->expr2->str_val);
        else
            snprintf(msg, sizeof(msg), "AssertionError at line %d\n", s->line);
        emit_printf_str(l, msg, strlen(msg));
        emit_exit(l, 1);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ok_lbl);
        return;
    }
    case PY_STMT_IF: {
        uint32_t end_lbl = cf_new_label(0);
        for (size_t i = 0; i < s->branch_count; i++) {
            uint32_t next_lbl = cf_new_label(0);
            uint16_t cond = lower_bool_expr(l, s->branches[i].cond);
            emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)next_lbl);
            lower_stmts(l, s->branches[i].body, s->branches[i].body_count);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_lbl);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_lbl);
        }
        if (s->else_count > 0)
            lower_stmts(l, s->else_body, s->else_count);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_lbl);
        return;
    }
    case PY_STMT_WHILE: {
        uint32_t head = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        uint16_t cond = lower_bool_expr(l, s->expr);
        emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)end);
        l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = head};
        lower_stmts(l, s->else_body, s->else_count);
        l->loop_depth--;
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    case PY_STMT_FOR_RANGE: {
        uint16_t start = lower_expr(l, s->expr).wire;
        uint16_t stop = lower_expr(l, s->expr2).wire;
        uint16_t step = s->expr3 ? lower_expr(l, s->expr3).wire : emit_i64(1);
        PyLocal *idx = get_or_add_local(l, s->name, PYV_INT);
        unsigned stop_slot = new_slot(l->core);
        unsigned step_slot = new_slot(l->core);
        emit_node(OP_FFLOP_WR, 0, 0, start, WIRE_NONE, WIRE_NONE, (int32_t)idx->slot);
        emit_node(OP_FFLOP_WR, 0, 0, stop, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
        emit_node(OP_FFLOP_WR, 0, 0, step, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);

        uint32_t head = cf_new_label(0);
        uint32_t cont = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        uint16_t cur = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx->slot);
        uint16_t stp = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
        uint16_t cond = emit_cmp_op(PY_TOK_LT, cur, stp);
        emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)end);

        l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = cont};
        lower_stmts(l, s->else_body, s->else_count);
        l->loop_depth--;

        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
        uint16_t cur2 = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx->slot);
        uint16_t inc = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur2, inc, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, nxt, WIRE_NONE, WIRE_NONE, (int32_t)idx->slot);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    case PY_STMT_BREAK:
        if (l->loop_depth <= 0)
            cf_micro_diag_error_at(s->line, s->col, "python: 'break' outside loop");
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->loops[l->loop_depth - 1].break_label);
        return;
    case PY_STMT_CONTINUE:
        if (l->loop_depth <= 0)
            cf_micro_diag_error_at(s->line, s->col, "python: 'continue' outside loop");
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->loops[l->loop_depth - 1].cont_label);
        return;
    default:
        cf_micro_diag_error_at(s->line, s->col, "python: statement kind %d not yet lowered in direct IR", (int)s->kind);
    }
}

static void setup_core(unsigned core_id, const char *name, size_t arity, bool is_main) {
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "%s", name);
    core->is_defined = true;
    core->is_static = !is_main;
    core->ret_type = (CType){.base = is_main ? TY_I32 : TY_I64};
    core->num_params = (uint8_t)arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (size_t i = 0; i < arity; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
        (void)new_slot(core);
    }
    if (is_main) g_cf.main_core_id = (int32_t)core_id;
}

void py_lower_program(PyProgram *prog, const char *path, int64_t start_ns) {
    int64_t parsed = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    Lower l;
    memset(&l, 0, sizeof(l));
    l.prog = prog;
    l.ext_printf = -1;
    l.ext_exit = -1;

    /* Pass 1: collect and allocate IPCore for every def across all loaded modules */
    size_t cap = 0;
    for (size_t mi = 0; mi < prog->mod_count; mi++) {
        PyModule *m = prog->mods[mi];
        for (size_t si = 0; si < m->stmt_count; si++) {
            PyStmt *s = m->stmts[si];
            if (s->kind != PY_STMT_DEF) continue;
            if (l.fn_count == cap) {
                cap = cap ? cap * 2 : 16;
                l.fns = (PyFnEntry *)realloc(l.fns, cap * sizeof(*l.fns));
            }
            char sym[128];
            if (m->is_root)
                snprintf(sym, sizeof(sym), "__cf_py_%s", s->name);
            else
                snprintf(sym, sizeof(sym), "__cf_py_%s__%s", m->mod_name, s->name);
            unsigned cid = g_cf.core_count++;
            setup_core(cid, sym, s->param_count, false);
            l.fns[l.fn_count++] = (PyFnEntry){
                .name = s->name,
                .symbol = NULL,
                .mod = m,
                .def = s,
                .core_id = cid,
                .arity = s->param_count
            };
        }
    }

    unsigned main_cid = g_cf.core_count++;
    setup_core(main_cid, "main", 0, true);

    /* Pass 2: emit bodies of all functions directly to IR */
    for (size_t fi = 0; fi < l.fn_count; fi++) {
        PyFnEntry *f = &l.fns[fi];
        l.mod = f->mod;
        l.core = &g_cf.cores[f->core_id];
        l.core->start_node = g_cf.node_count;
        l.local_count = 0;
        l.loop_depth = 0;
        l.has_ret = false;
        for (size_t pi = 0; pi < f->arity; pi++) {
            l.locals[l.local_count++] = (PyLocal){
                .name = f->def->params[pi],
                .slot = (unsigned)pi,
                .kind = PYV_INT
            };
        }
        lower_stmts(&l, f->def->else_body, f->def->else_count);
        if (!l.has_ret)
            emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
        l.core->end_node = g_cf.node_count;
    }

    /* Pass 3: emit main core (either --py-test runner or root module top-level) */
    PyModule *root = NULL;
    for (size_t mi = 0; mi < prog->mod_count; mi++) {
        if (prog->mods[mi]->is_root) { root = prog->mods[mi]; break; }
    }
    l.mod = root;
    l.core = &g_cf.cores[main_cid];
    l.core->start_node = g_cf.node_count;
    l.local_count = 0;
    l.loop_depth = 0;
    l.has_ret = false;

    if (prog->test_mode && root) {
        for (size_t fi = 0; fi < l.fn_count; fi++) {
            PyFnEntry *f = &l.fns[fi];
            if (f->mod != root) continue;
            if (strncmp(f->name, "test_", 5) != 0 || f->arity != 0) continue;
            emit_node(OP_CORE_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)f->core_id);
            l.core->has_calls = true;
            char line[160];
            snprintf(line, sizeof(line), "%s\n", f->name);
            emit_printf_str(&l, line, strlen(line));
        }
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else if (root) {
        bool has_exec = false;
        for (size_t si = 0; si < root->stmt_count; si++) {
            PyStmtKind k = root->stmts[si]->kind;
            if (k != PY_STMT_DEF && k != PY_STMT_IMPORT && k != PY_STMT_FROM_IMPORT && k != PY_STMT_PASS)
                has_exec = true;
        }
        lower_stmts(&l, root->stmts, root->stmt_count);
        if (!has_exec) {
            PyFnEntry *main_fn = find_fn(&l, root, "main");
            if (main_fn && main_fn->arity == 0) {
                emit_node(OP_CORE_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)main_fn->core_id);
                l.core->has_calls = true;
            }
        }
        if (!l.has_ret)
            emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else {
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    }
    l.core->end_node = g_cf.node_count;

    free(l.fns);
    cf_codegen(start_ns, parsed, cf_now_ns());
}
