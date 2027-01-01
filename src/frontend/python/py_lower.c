#include "py_internal.h"
#include "cfabric_ir.h"
#include "cf_str.h"
#include "frontend/diag.h"
#include "frontend/re_dfa_pack.h"
#include "ir/rt_caps.h"
#include <math.h>

uint32_t g_cf_py_core_groups = 0;

static void py_note_rt_symbol(const char *name) {
    if (!name || !CF_CSTR_PREFIX(name, "cfrt_")) return;
    if (CF_CSTR_PREFIX(name, "cfrt_bigint_"))
        g_cf_py_core_groups |= 1u << CF_RT_GROUP_BIGINT;
    else if (CF_CSTR_PREFIX(name, "cfrt_obj_") || CF_CSTR_PREFIX(name, "cfrt_cell_") ||
        CF_CSTR_PREFIX(name, "cfrt_closure_") || CF_CSTR_PREFIX(name, "cfrt_class_") ||
        CF_CSTR_PREFIX(name, "cfrt_dict_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_OBJ);
    else if (CF_CSTR_PREFIX(name, "cfrt_vec_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_VEC);
    else if (CF_CSTR_PREFIX(name, "cfrt_fiber_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_FIBER);
    else if (CF_CSTR_PREFIX(name, "cfrt_exc_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_EXC);
    else if (CF_CSTR_PREFIX(name, "cfrt_so_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_STROPS);
    else if (CF_CSTR_PREFIX(name, "cfrt_rng_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_RNG);
    else if (CF_CSTR_PREFIX(name, "cfrt_sha256_") || CF_CSTR_PREFIX(name, "cfrt_hex_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_HASH);
    else if (CF_CSTR_PREFIX(name, "cfrt_re_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_RE);
    else if (CF_CSTR_PREFIX(name, "cfrt_json_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_JSON);
    else if (CF_CSTR_PREFIX(name, "cfrt_async_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_ASYNC) | (1u << CF_RT_GROUP_FIBER);
#if CF_RT_HTTP
    else if (CF_CSTR_PREFIX(name, "cfrt_http_"))
        g_cf_py_core_groups |= (1u << CF_RT_GROUP_HTTP);
#endif
}

static uint32_t py_scan_expr_groups(const PyExpr *e) {
    if (!e) return 0;
    uint32_t g = 0;
    switch (e->kind) {
    case PY_EXPR_LIST:
    case PY_EXPR_INDEX:
    case PY_EXPR_SLICE:
        g |= (1u << CF_RT_GROUP_VEC);
        break;
    case PY_EXPR_LISTCOMP:
        g |= (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_OBJ);
        break;
    case PY_EXPR_DICT:
    case PY_EXPR_SET:
        g |= (1u << CF_RT_GROUP_OBJ) | (1u << CF_RT_GROUP_VEC);
        break;
    case PY_EXPR_LAMBDA:
        g |= (1u << CF_RT_GROUP_OBJ);
        break;
    case PY_EXPR_YIELD:
        g |= (1u << CF_RT_GROUP_FIBER) | (1u << CF_RT_GROUP_OBJ);
        break;
    case PY_EXPR_STR:
        if (e->int_val == 1) g |= (1u << CF_RT_GROUP_STROPS);
        break;
    case PY_EXPR_ATTR:
        if (e->a && e->a->kind == PY_EXPR_IDENT) {
            if (!strcmp(e->a->name, "math") || !strcmp(e->a->name, "sys") ||
                !strcmp(e->a->name, "time") || !strcmp(e->a->name, "os") ||
                !strcmp(e->a->name, "string")) {
                break;
            }
            if (!strcmp(e->a->name, "random")) { g |= (1u << CF_RT_GROUP_RNG); break; }
            if (!strcmp(e->a->name, "hashlib") || !strcmp(e->a->name, "binascii")) {
                g |= (1u << CF_RT_GROUP_HASH); break;
            }
            if (!strcmp(e->a->name, "re")) { g |= (1u << CF_RT_GROUP_RE); break; }
            if (!strcmp(e->a->name, "json")) { g |= (1u << CF_RT_GROUP_JSON); break; }
        }
        g |= (1u << CF_RT_GROUP_OBJ);
        break;
    case PY_EXPR_CALL:
        if (e->a && e->a->kind == PY_EXPR_IDENT) {
            const char *n = e->a->name;
            if (!strcmp(n, "pow") || !strcmp(n, "sum") || !strcmp(n, "int"))
                g |= 1u << CF_RT_GROUP_BIGINT;
            if (!strcmp(n, "str") || !strcmp(n, "chr") || !strcmp(n, "ord") || !strcmp(n, "repr"))
                g |= (1u << CF_RT_GROUP_STROPS);
            else if (!strcmp(n, "len") || !strcmp(n, "list") || !strcmp(n, "sum"))
                g |= (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_STROPS);
            else if (!strcmp(n, "dict") || !strcmp(n, "set") || !strcmp(n, "isinstance"))
                g |= (1u << CF_RT_GROUP_OBJ);
            else if (!strcmp(n, "input"))
                g |= (1u << CF_RT_GROUP_EXC);
            else if (!strcmp(n, "next"))
                g |= (1u << CF_RT_GROUP_FIBER) | (1u << CF_RT_GROUP_OBJ);
            else if (!strcmp(n, "super"))
                g |= (1u << CF_RT_GROUP_OBJ);
        } else if (e->a && e->a->kind == PY_EXPR_ATTR) {
            const char *m = e->a->name;
            if (m && (!strcmp(m, "append") || !strcmp(m, "pop") || !strcmp(m, "reverse") ||
                      !strcmp(m, "clear") || !strcmp(m, "extend")))
                g |= (1u << CF_RT_GROUP_VEC);
            else if (m && (!strcmp(m, "upper") || !strcmp(m, "lower") || !strcmp(m, "strip") ||
                           !strcmp(m, "lstrip") || !strcmp(m, "rstrip") || !strcmp(m, "replace") ||
                           !strcmp(m, "find") || !strcmp(m, "startswith") || !strcmp(m, "endswith") ||
                           !strcmp(m, "split") || !strcmp(m, "join") || !strcmp(m, "isdigit") ||
                           !strcmp(m, "isalpha")))
                g |= (1u << CF_RT_GROUP_STROPS);
            else if (e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
                     (!strcmp(e->a->a->name, "math") || !strcmp(e->a->a->name, "sys") ||
                      !strcmp(e->a->a->name, "time") || !strcmp(e->a->a->name, "os")))
                ;
            else
                g |= (1u << CF_RT_GROUP_OBJ) | (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_STROPS);
        }
        break;
    case PY_EXPR_CMP:
        if (e->op != PY_TOK_KW_IN && e->a->kind != PY_EXPR_STR && e->b->kind != PY_EXPR_STR)
            g |= 1u << CF_RT_GROUP_BIGINT;
        if (e->op == PY_TOK_KW_IN)
            g |= (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_OBJ) | (1u << CF_RT_GROUP_STROPS);
        break;
    case PY_EXPR_INT:
        if (e->str_val) g |= 1u << CF_RT_GROUP_BIGINT;
        break;
    case PY_EXPR_UNARY:
        if (e->op == PY_TOK_MINUS || e->op == PY_TOK_TILDE)
            g |= 1u << CF_RT_GROUP_BIGINT;
        break;
    case PY_EXPR_BIN:
        if (e->a->kind != PY_EXPR_FLOAT &&
            e->b->kind != PY_EXPR_FLOAT && e->a->kind != PY_EXPR_STR &&
            e->b->kind != PY_EXPR_STR)
            g |= 1u << CF_RT_GROUP_BIGINT;
        if (e->op == PY_TOK_PLUS || e->op == PY_TOK_STAR) {
            if ((e->a && e->a->kind == PY_EXPR_STR) || (e->b && e->b->kind == PY_EXPR_STR))
                g |= (1u << CF_RT_GROUP_STROPS);
        }
        break;
    default:
        break;
    }
    g |= py_scan_expr_groups(e->a);
    g |= py_scan_expr_groups(e->b);
    g |= py_scan_expr_groups(e->c);
    if (e->args) {
        for (size_t i = 0; i < e->arg_count; i++)
            g |= py_scan_expr_groups(e->args[i]);
    }
    return g;
}

static uint32_t py_scan_stmts_groups(PyStmt **stmts, size_t count, int fn_depth) {
    if (!stmts) return 0;
    uint32_t g = 0;
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        switch (s->kind) {
        case PY_STMT_AUG_ASSIGN:
            g |= 1u << CF_RT_GROUP_BIGINT;
            break;
        case PY_STMT_RAISE:
        case PY_STMT_TRY:
            g |= (1u << CF_RT_GROUP_EXC);
            break;
        case PY_STMT_CLASS:
            g |= (1u << CF_RT_GROUP_OBJ);
            break;
        case PY_STMT_DEF:
            if (fn_depth > 0) g |= (1u << CF_RT_GROUP_OBJ);
            if (s->is_generator) g |= (1u << CF_RT_GROUP_FIBER) | (1u << CF_RT_GROUP_OBJ);
            for (size_t d = 0; d < s->param_count; d++)
                if (s->defaults && s->defaults[d]) g |= py_scan_expr_groups(s->defaults[d]);
            break;
        case PY_STMT_YIELD:
            g |= (1u << CF_RT_GROUP_FIBER) | (1u << CF_RT_GROUP_OBJ);
            break;
        case PY_STMT_INDEX_ASSIGN:
            g |= (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_OBJ);
            break;
        case PY_STMT_ATTR_ASSIGN:
        case PY_STMT_WITH:
            g |= (1u << CF_RT_GROUP_OBJ);
            break;
        case PY_STMT_FOR_ITER:
            g |= (1u << CF_RT_GROUP_VEC) | (1u << CF_RT_GROUP_OBJ) | (1u << CF_RT_GROUP_FIBER);
            break;
        case PY_STMT_IMPORT:
        case PY_STMT_FROM_IMPORT:
            if (s->name) {
                if (!strcmp(s->name, "random")) g |= (1u << CF_RT_GROUP_RNG);
                else if (!strcmp(s->name, "hashlib") || !strcmp(s->name, "binascii"))
                    g |= (1u << CF_RT_GROUP_HASH);
                else if (!strcmp(s->name, "re")) g |= (1u << CF_RT_GROUP_RE);
                else if (!strcmp(s->name, "json")) g |= (1u << CF_RT_GROUP_JSON);
                else if (!strcmp(s->name, "asyncio"))
                    g |= (1u << CF_RT_GROUP_ASYNC) | (1u << CF_RT_GROUP_FIBER);
                else if (!strcmp(s->name, "typing"))
                    g |= (1u << CF_RT_GROUP_OBJ);
#if CF_RT_HTTP
                else if (!strcmp(s->name, "cf_http"))
                    g |= (1u << CF_RT_GROUP_HTTP);
#endif
            }
            for (size_t ii = 0; ii < s->import_count; ii++) {
                const char *in = s->imports[ii].name;
                if (!in) continue;
                if (!strcmp(in, "random")) g |= (1u << CF_RT_GROUP_RNG);
                else if (!strcmp(in, "hashlib") || !strcmp(in, "binascii"))
                    g |= (1u << CF_RT_GROUP_HASH);
                else if (!strcmp(in, "re")) g |= (1u << CF_RT_GROUP_RE);
                else if (!strcmp(in, "json")) g |= (1u << CF_RT_GROUP_JSON);
            }
            break;
        default:
            break;
        }
        g |= py_scan_expr_groups(s->expr);
        g |= py_scan_expr_groups(s->expr2);
        g |= py_scan_expr_groups(s->expr3);
        if (s->branches) {
            for (size_t bi = 0; bi < s->branch_count; bi++) {
                g |= py_scan_expr_groups(s->branches[bi].cond);
                g |= py_scan_stmts_groups(s->branches[bi].body, s->branches[bi].body_count, fn_depth);
            }
        }
        int next_depth = (s->kind == PY_STMT_DEF) ? fn_depth + 1 : fn_depth;
        if (s->else_body)
            g |= py_scan_stmts_groups(s->else_body, s->else_count, next_depth);
    }
    return g;
}

uint32_t py_scan_core_groups(PyProgram *prog) {
    uint32_t g = 0;
    for (size_t mi = 0; mi < prog->mod_count; mi++) {
        g |= py_scan_stmts_groups(prog->mods[mi]->stmts, prog->mods[mi]->stmt_count, 0);
    }
    /* The tagged bigint runtime needs a native link and 64-bit handles.
     * Keep standalone Wasm modules on the fixed-width numeric ABI. */
    if (g_cf.lib_mode || (g_cf.cli_flags & CLI_VERILOG) ||
        g_cf.target_arch == ARCH_WASM || g_cf.target_arch == ARCH_RV32)
        g &= ~(1u << CF_RT_GROUP_BIGINT);
    return g;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Direct AST -> CFabric flat 16-byte netlist IR lowering for Python.
 * Zero C transpilation: emits IPCore definitions, wires, flop slots, labels,
 * branches, calls, OP_CORE_ADDR / OP_CALL_IND, and direct calls to reusable
 * CORE runtime groups (obj_core, fiber_core, exc_core, vec_core). */

typedef enum {
    PYV_INT = 0,
    PYV_FLOAT,
    PYV_BOOL,
    PYV_NONE,
    PYV_STR,
    PYV_LIST,
    PYV_DICT,
    PYV_CLOSURE,
    PYV_OBJ,
    PYV_CLASS,
    PYV_GEN,
    PYV_FILE
} PyValKind;

typedef struct {
    uint16_t wire;
    PyValKind kind;
} PyVal;

typedef struct {
    char *name;
    PyModule *mod;
    PyStmt *def;
    unsigned core_id;
    size_t arity;
    bool is_generator;
    bool is_method;
    bool is_closure;
    int class_idx;
    /* Captured cell names (in order of closure cell slots) */
    char *captures[32];
    size_t capture_count;
} PyFnEntry;

typedef struct {
    char *name;
    char *base_name;
    char *base_names[8];
    size_t base_count;
    PyModule *mod;
    PyStmt *stmt;
    uint32_t global_off; /* data arena offset storing CfObjClass* */
} PyClassEntry;

typedef struct PyRegex {
    struct PyRegex *next;
    const PyExpr *literal;
    uint32_t source, table;
    bool match;
} PyRegex;

typedef struct {
    PyModule *mod;
    char *name;
    uint32_t global_off;
    PyValKind kind;
    PyRegex *regex;
} PyGlobalEntry;

typedef struct {
    char *name;
    unsigned slot;
    PyValKind kind;
    bool is_cell;          /* local slot holds CfObjCell* */
    int env_capture_idx;   /* >= 0 if loaded from closure __env slot */
    PyRegex *regex;
} PyLocal;

typedef struct {
    uint32_t break_label;
    uint32_t cont_label;
} PyLoopCtx;

typedef struct {
    char *name;
    int ext_id;
} ExtCache;

typedef struct {
    PyProgram *prog;
    PyModule *mod;
    IPCore *core;
    PyFnEntry *fns;
    size_t fn_count;
    size_t fn_cap;
    PyClassEntry *classes;
    size_t class_count;
    size_t class_cap;
    PyGlobalEntry globals[128];
    size_t global_count;
    PyRegex *regexes;
    PyLocal locals[256];
    size_t local_count;
    PyLoopCtx loops[32];
    int loop_depth;
    ExtCache exts[48];
    size_t ext_count;
    bool has_ret;
    /* Current compilation context */
    bool in_generator;
    unsigned gen_fiber_slot;
    unsigned gen_state_slot;
    int cur_class_idx;
    unsigned cur_self_slot;
    unsigned cur_env_slot;
    bool has_env;
    /* Deferred nested/lambda bodies emitted after current function */
    PyFnEntry *cur_fn;
    /* Portable exception state (global flag, tag, msg ptr) + handler stack */
    bool bigint;
    bool collect_numbers;
    bool uses_exceptions;
    uint32_t exc_flag_off;
    uint32_t exc_tag_off;
    uint32_t exc_msg_off;
    uint32_t exc_handlers[16];
    int exc_depth;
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

static uint16_t emit_str_addr(const char *s, size_t len);
static int ensure_ext(Lower *l, const char *name, uint8_t nparams, bool variadic,
                      CType ret, const CType *params);
static PyVal lower_expr(Lower *l, const PyExpr *e);

static uint16_t emit_f64(double val) {
    int64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    uint32_t idx = cf_add_const(bits);
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx);
}

static void python_error(Lower *l, const char *name, const char *message);

static uint16_t integer_from_float(Lower *l, uint16_t wire) {
    if (l->bigint) {
        uint32_t ordered = cf_new_label(0), finite = cf_new_label(0);
        uint16_t equal = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, wire, wire, WIRE_NONE, 0);
        emit_node(OP_BRNZ, 0, 0, equal, WIRE_NONE, WIRE_NONE, ordered);
        python_error(l, "ValueError", "cannot convert float NaN to integer");
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ordered);
        uint16_t mag = emit_node(OP_FABS, FLAG_PURE | FLAG_FLOAT, 0, wire, WIRE_NONE, WIRE_NONE, 0);
        uint16_t inf = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, mag, emit_f64(INFINITY), WIRE_NONE, 0);
        emit_node(OP_BRZ, 0, 0, inf, WIRE_NONE, WIRE_NONE, finite);
        python_error(l, "OverflowError", "cannot convert float infinity to integer");
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, finite);
    }
    if (!l->bigint) return emit_node(OP_FTOI, FLAG_PURE, 0, wire, WIRE_NONE, WIRE_NONE, 0);
    CType param = {.base = TY_F64};
    int id = ensure_ext(l, "cfrt_bigint_from_float", 1, false, (CType){.base = TY_I64}, &param);
    uint16_t arg = emit_node(OP_ARG, FLAG_FLOAT, 0, wire, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[arg].next = UINT16_MAX;
    l->core->has_calls = true;
    return emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
}

static uint16_t box_float(Lower *l, uint16_t wire) {
    CType param = {.base = TY_F64};
    int id = ensure_ext(l, "cfrt_bigint_box_float", 1, false, (CType){.base = TY_I64}, &param);
    uint16_t arg = emit_node(OP_ARG, FLAG_FLOAT, 0, wire, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[arg].next = UINT16_MAX;
    l->core->has_calls = true;
    return emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
}

static uint16_t ensure_f64(Lower *l, PyVal v) {
    if (v.kind == PYV_FLOAT) return v.wire;
    if (l->bigint && v.kind == PYV_INT) {
        CType param = {.base = TY_I64};
        int id = ensure_ext(l, "cfrt_bigint_float", 1, false, (CType){.base = TY_F64}, &param);
        uint16_t arg = emit_node(OP_ARG, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
        l->core->has_calls = true;
        return emit_node(OP_EXTERN_CALL, FLAG_FLOAT, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    }
    return emit_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t compare_integer_float(Lower *l, PyVal a, PyVal b, int op) {
    bool reverse = a.kind == PYV_FLOAT;
    int code;
    switch (op) {
    case PY_TOK_LT: code = reverse ? '>' : '<'; break;
    case PY_TOK_GT: code = reverse ? '<' : '>'; break;
    case PY_TOK_LE: code = reverse ? 'g' : 'l'; break;
    case PY_TOK_GE: code = reverse ? 'l' : 'g'; break;
    case PY_TOK_NEQ: code = '!'; break;
    default: code = '='; break;
    }
    CType params[] = {{.base = TY_I64}, {.base = TY_F64}, {.base = TY_I64}};
    int id = ensure_ext(l, "cfrt_bigint_compare_float", 3, false, (CType){.base = TY_I64}, params);
    uint16_t args[] = {reverse ? b.wire : a.wire, reverse ? a.wire : b.wire, emit_i64(code)};
    for (int i = 0; i < 3; i++) {
        uint16_t arg = emit_node(OP_ARG, i == 1 ? FLAG_FLOAT : 0, i == 2 ? 1 : 0, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    l->core->has_calls = true;
    return emit_node(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
}

static uint16_t call_libm_1(Lower *l, const char *name, uint16_t farg) {
    CType p[1] = {{.base = TY_F64}};
    int id = ensure_ext(l, name, 1, false, (CType){.base = TY_F64}, p);
    uint16_t a0 = emit_node(OP_ARG, FLAG_FLOAT, 0, farg, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t res = emit_node(OP_EXTERN_CALL, FLAG_FLOAT, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
    return res;
}

static uint16_t call_libm_2(Lower *l, const char *name, uint16_t fa, uint16_t fb) {
    CType p[2] = {{.base = TY_F64}, {.base = TY_F64}};
    int id = ensure_ext(l, name, 2, false, (CType){.base = TY_F64}, p);
    uint16_t a0 = emit_node(OP_ARG, FLAG_FLOAT, 0, fa, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t a1 = emit_node(OP_ARG, FLAG_FLOAT, 1, fb, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a1].next = UINT16_MAX;
    uint16_t res = emit_node(OP_EXTERN_CALL, FLAG_FLOAT, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
    return res;
}

static void emit_printf_f64(Lower *l, const char *fmt, uint16_t val) {
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_F64}};
    int id = ensure_ext(l, "printf", 2, true, (CType){.base = TY_I32}, params);
    uint16_t addr = emit_str_addr(fmt, strlen(fmt));
    uint16_t a0 = emit_node(OP_ARG, 0, 0, addr, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    uint16_t a1 = emit_node(OP_ARG, FLAG_FLOAT, 1, val, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a1].next = 0;
    uint16_t call = emit_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[call].next = 1;
    l->core->has_calls = true;
}

static bool lookup_math_const(const char *name, double *out) {
    if (!strcmp(name, "pi"))  { *out = 3.14159265358979323846; return true; }
    if (!strcmp(name, "e"))   { *out = 2.71828182845904523536; return true; }
    if (!strcmp(name, "tau")) { *out = 6.28318530717958647692; return true; }
    if (!strcmp(name, "inf")) { *out = INFINITY; return true; }
    if (!strcmp(name, "nan")) { *out = NAN; return true; }
    return false;
}

static bool is_mod_alias_for(const PyModule *mod, const char *alias, const char *target) {
    if (!strcmp(alias, target)) return true;
    for (size_t i = 0; i < mod->mod_alias_count; i++) {
        if (!strcmp(mod->mod_aliases[i].alias, alias) && !strcmp(mod->mod_aliases[i].name, target))
            return true;
    }
    return false;
}

static bool is_imported_from(const PyModule *mod, const char *local_name, const char *target_mod,
                             const char **out_sym) {
    for (size_t i = 0; i < mod->sym_import_count; i++) {
        if (!strcmp(mod->sym_imports[i].local_name, local_name) &&
            !strcmp(mod->sym_imports[i].target_mod, target_mod)) {
            if (out_sym) *out_sym = mod->sym_imports[i].target_sym;
            return true;
        }
    }
    return false;
}

static bool lower_math_fn(Lower *l, const char *fn, const PyExpr *call, PyVal *out) {
    if (call->arg_count == 1) {
        if (!strcmp(fn, "sqrt")) {
            uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
            *out = (PyVal){emit_node(OP_FSQRT, FLAG_PURE | FLAG_FLOAT, 0, a, WIRE_NONE, WIRE_NONE, 0), PYV_FLOAT};
            return true;
        }
        if (!strcmp(fn, "fabs")) {
            uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
            *out = (PyVal){emit_node(OP_FABS, FLAG_PURE | FLAG_FLOAT, 0, a, WIRE_NONE, WIRE_NONE, 0), PYV_FLOAT};
            return true;
        }
        if (!strcmp(fn, "floor")) {
            uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
            uint16_t f = emit_node(OP_FFLOOR, FLAG_PURE | FLAG_FLOAT, 0, a, WIRE_NONE, WIRE_NONE, 0);
            *out = (PyVal){integer_from_float(l, f), PYV_INT};
            return true;
        }
        if (!strcmp(fn, "ceil") || !strcmp(fn, "trunc")) {
            uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
            uint16_t f = call_libm_1(l, fn, a);
            *out = (PyVal){integer_from_float(l, f), PYV_INT};
            return true;
        }
        static const char *const libm1[] = {
            "sin", "cos", "tan", "asin", "acos", "atan",
            "sinh", "cosh", "tanh", "exp", "log", "log10", "log2", NULL
        };
        for (size_t i = 0; libm1[i]; i++) {
            if (!strcmp(fn, libm1[i])) {
                uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
                *out = (PyVal){call_libm_1(l, fn, a), PYV_FLOAT};
                return true;
            }
        }
    } else if (call->arg_count == 2) {
        if (!strcmp(fn, "pow") || !strcmp(fn, "atan2") || !strcmp(fn, "hypot") || !strcmp(fn, "fmod")) {
            uint16_t a = ensure_f64(l, lower_expr(l, call->args[0]));
            uint16_t b = ensure_f64(l, lower_expr(l, call->args[1]));
            *out = (PyVal){call_libm_2(l, fn, a, b), PYV_FLOAT};
            return true;
        }
    }
    return false;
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

static uint32_t reserve_global_ptr(const char *name) {
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    if (g_cf.global_count >= MAX_GLOBALS || 8u > DATA_ARENA_SIZE - g_cf.data_used)
        cf_micro_diag_error_at(0, 0, "python: global storage limit exceeded");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_U64}, .data_off = off,
                     .byte_size = 8u, .is_static = true, .alignment = 8u,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "%s", name);
    g_cf.data_used += 8u;
    return off;
}

static uint16_t load_global_ptr(uint32_t off) {
    uint16_t addr = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    return emit_node(OP_MEM_LD, 0, MEM_I64, addr, WIRE_NONE, WIRE_NONE, 0);
}

static void store_global_ptr(uint32_t off, uint16_t val) {
    uint16_t addr = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    emit_node(OP_MEM_ST, 0, MEM_I64, addr, WIRE_NONE, val, 0);
}

static uint16_t load_slot_i64(uint16_t base_ptr, int64_t byte_off) {
    uint16_t addr = emit_node(OP_ADD, FLAG_PURE, 0, base_ptr, emit_i64(byte_off), WIRE_NONE, 0);
    return emit_node(OP_MEM_LD, 0, MEM_I64, addr, WIRE_NONE, WIRE_NONE, 0);
}

static void store_slot_i64(uint16_t base_ptr, int64_t byte_off, uint16_t val) {
    uint16_t addr = emit_node(OP_ADD, FLAG_PURE, 0, base_ptr, emit_i64(byte_off), WIRE_NONE, 0);
    emit_node(OP_MEM_ST, 0, MEM_I64, addr, WIRE_NONE, val, 0);
}

static int ensure_ext(Lower *l, const char *name, uint8_t nparams, bool variadic,
                      CType ret, const CType *params) {
    py_note_rt_symbol(name);
    for (size_t i = 0; i < l->ext_count; i++) {
        if (!strcmp(l->exts[i].name, name)) return l->exts[i].ext_id;
    }
    for (unsigned i = 0; i < g_cf.extern_count; i++) {
        if (!strcmp(g_cf.externs[i].name, name)) {
            if (l->ext_count < 48)
                l->exts[l->ext_count++] = (ExtCache){.name = (char *)name, .ext_id = (int)i};
            return (int)i;
        }
    }
    if (g_cf.extern_count >= MAX_EXTERNS)
        cf_micro_diag_error_at(0, 0, "python: too many extern symbols");
    unsigned id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = ret, .num_params = nparams, .is_variadic = variadic ? 1 : 0,
                    .param_offset = cf_reserve_param_types(nparams)};
    cf_str_terminate(e->name, (CfStr){name, strlen(name)});
    if (nparams > 0 && params)
        memcpy(g_cf.param_types + e->param_offset, params, nparams * sizeof(CType));
    if (l->ext_count < 48)
        l->exts[l->ext_count++] = (ExtCache){.name = (char *)name, .ext_id = (int)id};
    return (int)id;
}

static uint16_t call_ext_n(Lower *l, const char *name, uint8_t nargs, const uint16_t *args) {
    CType params[4] = {0};
    for (uint8_t i = 0; i < nargs && i < 4; i++) params[i] = (CType){.base = TY_U64};
    int id = ensure_ext(l, name, nargs, false, (CType){.base = TY_U64}, params);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t a = emit_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a].next = UINT16_MAX;
    }
    uint16_t res = emit_node(OP_EXTERN_CALL, 0, nargs, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
    if (l->collect_numbers) {
        int kind = 0;
        if (!strcmp(name, "cfrt_vec_create") || !strcmp(name, "cfrt_vec_slice") ||
            !strcmp(name, "cfrt_vec_new")) kind = 'v';
        else if (!strcmp(name, "cfrt_dict_new")) kind = 'd';
        else if (!strcmp(name, "cfrt_cell_new")) kind = 'c';
        else if (!strcmp(name, "cfrt_closure_new")) kind = 'f';
        else if (!strcmp(name, "cfrt_obj_new")) kind = 'o';
        if (kind) {
            uint16_t track[] = {res, emit_i64(kind)};
            return call_ext_n(l, "cfrt_bigint_track", 2, track);
        }
    }
    return res;
}

static uint16_t call_ext_1(Lower *l, const char *name, uint16_t a0) {
    uint16_t args[1] = {a0};
    return call_ext_n(l, name, 1, args);
}
static uint16_t call_ext_2(Lower *l, const char *name, uint16_t a0, uint16_t a1) {
    uint16_t args[2] = {a0, a1};
    return call_ext_n(l, name, 2, args);
}
static uint16_t call_ext_3(Lower *l, const char *name, uint16_t a0, uint16_t a1, uint16_t a2) {
    uint16_t args[3] = {a0, a1, a2};
    return call_ext_n(l, name, 3, args);
}

/* Take the snapshot after computing loop bounds. Earlier allocations may
 * belong to callers or hidden iterator slots and must survive this loop. */
static unsigned numeric_epoch(Lower *l) {
    if (!l->collect_numbers) return 0;
    unsigned slot = new_slot(l->core);
    uint16_t epoch = call_ext_n(l, "cfrt_bigint_epoch", 0, NULL);
    emit_node(OP_FFLOP_WR, 0, 0, epoch, WIRE_NONE, WIRE_NONE, slot);
    return slot;
}

static void collect_numbers(Lower *l, unsigned epoch_slot, int extra_root) {
    if (!l->collect_numbers) return;
    uint32_t done = cf_new_label(0);
    uint16_t epoch = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, epoch_slot);
    uint16_t due = call_ext_1(l, "cfrt_bigint_due", epoch);
    emit_node(OP_BRZ, 0, 0, due, WIRE_NONE, WIRE_NONE, done);
    for (size_t i = 0; i < l->local_count; i++) {
        PyLocal *loc = &l->locals[i];
        if (!loc->is_cell && loc->kind == PYV_FLOAT) continue;
        uint16_t value = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loc->slot);
        call_ext_1(l, "cfrt_bigint_mark", value);
    }
    for (size_t i = 0; i < l->global_count; i++)
        call_ext_1(l, "cfrt_bigint_mark", load_global_ptr(l->globals[i].global_off));
    if (extra_root >= 0) {
        uint16_t value = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, extra_root);
        call_ext_1(l, "cfrt_bigint_mark", value);
    }
    call_ext_1(l, "cfrt_bigint_sweep", epoch);
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

static uint16_t call_ind(Lower *l, uint16_t fn_ptr, uint8_t nargs, const uint16_t *args) {
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t a = emit_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a].next = UINT16_MAX;
    }
    uint16_t res = emit_node(OP_CALL_IND, 0, nargs, fn_ptr, WIRE_NONE, WIRE_NONE, 0);
    g_cf.nodes[res].next = 0;
    l->core->has_calls = true;
    return res;
}

static void emit_printf_str(Lower *l, const char *s, size_t len) {
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I64}};
    int id = ensure_ext(l, "printf", 2, true, (CType){.base = TY_I32}, params);
    uint16_t addr = emit_str_addr(s, len);
    uint16_t a0 = emit_node(OP_ARG, 0, 0, addr, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[a0].next = UINT16_MAX;
    emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
}

static void emit_printf_i64(Lower *l, const char *fmt, uint16_t val) {
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I64}};
    int id = ensure_ext(l, "printf", 2, true, (CType){.base = TY_I32}, params);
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
    CType p = {.base = TY_I32};
    int id = ensure_ext(l, "exit", 1, false, (CType){.base = TY_VOID}, &p);
    uint16_t arg = emit_node(OP_ARG, 0, 0, emit_i64(code), WIRE_NONE, WIRE_NONE, 4);
    g_cf.nodes[arg].next = UINT16_MAX;
    emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    l->core->has_calls = true;
}

static void setup_core(unsigned core_id, const char *name, size_t arity, bool is_main) {
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    const char *emit_name = name;
    if ((g_cf.cli_flags & CLI_VERILOG) && name && CF_CSTR_PREFIX(name, "__cf_py_") && name[8])
        emit_name = name + 8;
    snprintf(core->name, sizeof(core->name), "%s", emit_name);
    core->is_defined = true;
    core->is_static = !is_main && !g_cf.lib_mode;
    core->ret_type = (CType){.base = is_main ? TY_I32 : TY_I64};
    core->num_params = (uint8_t)arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (size_t i = 0; i < arity; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
        (void)new_slot(core);
    }
    if (is_main) g_cf.main_core_id = (int32_t)core_id;
}

/* --- AST analysis helpers (yield / capture scan) ------------------------- */

static bool expr_has_yield(const PyExpr *e) {
    if (!e) return false;
    if (e->kind == PY_EXPR_YIELD) return true;
    if (expr_has_yield(e->a) || expr_has_yield(e->b) || expr_has_yield(e->c)) return true;
    for (size_t i = 0; i < e->arg_count; i++)
        if (expr_has_yield(e->args[i])) return true;
    return false;
}

static bool stmts_have_yield(PyStmt **stmts, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        if (s->kind == PY_STMT_DEF || s->kind == PY_STMT_CLASS) continue;
        if (s->kind == PY_STMT_YIELD) return true;
        if (expr_has_yield(s->expr) || expr_has_yield(s->expr2) || expr_has_yield(s->expr3))
            return true;
        for (size_t bi = 0; bi < s->branch_count; bi++) {
            if (expr_has_yield(s->branches[bi].cond) ||
                stmts_have_yield(s->branches[bi].body, s->branches[bi].body_count))
                return true;
        }
        if (stmts_have_yield(s->else_body, s->else_count)) return true;
    }
    return false;
}

static void add_unique_name(char **list, size_t *count, size_t max, const char *name) {
    for (size_t i = 0; i < *count; i++)
        if (!strcmp(list[i], name)) return;
    if (*count < max) list[(*count)++] = (char *)name;
}

static bool name_in_list(char *const *list, size_t count, const char *name) {
    for (size_t i = 0; i < count; i++)
        if (!strcmp(list[i], name)) return true;
    return false;
}

static void scan_expr_refs(const PyExpr *e, char **refs, size_t *rcount) {
    if (!e) return;
    if (e->kind == PY_EXPR_IDENT) {
        add_unique_name(refs, rcount, 64, e->name);
        return;
    }
    if (e->kind == PY_EXPR_LAMBDA) {
        char *inner_refs[64];
        size_t ic = 0;
        scan_expr_refs(e->a, inner_refs, &ic);
        for (size_t i = 0; i < ic; i++) {
            if (!name_in_list(e->params, e->param_count, inner_refs[i]))
                add_unique_name(refs, rcount, 64, inner_refs[i]);
        }
        return;
    }
    scan_expr_refs(e->a, refs, rcount);
    scan_expr_refs(e->b, refs, rcount);
    scan_expr_refs(e->c, refs, rcount);
    for (size_t i = 0; i < e->arg_count; i++)
        scan_expr_refs(e->args[i], refs, rcount);
}

static void scan_stmt_refs_and_defs(PyStmt **stmts, size_t count,
                                    char **refs, size_t *rcount,
                                    char **defs, size_t *dcount) {
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        if (s->kind == PY_STMT_NONLOCAL) {
            for (size_t j = 0; j < s->import_count; j++)
                add_unique_name(refs, rcount, 64, s->imports[j].name);
            continue;
        }
        if (s->kind == PY_STMT_ASSIGN) {
            scan_expr_refs(s->expr, refs, rcount);
            add_unique_name(defs, dcount, 64, s->name);
            continue;
        }
        if (s->kind == PY_STMT_AUG_ASSIGN) {
            add_unique_name(refs, rcount, 64, s->name);
            scan_expr_refs(s->expr, refs, rcount);
            continue;
        }
        if (s->kind == PY_STMT_FOR_RANGE || s->kind == PY_STMT_FOR_ITER) {
            add_unique_name(defs, dcount, 64, s->name);
        }
        if (s->kind == PY_STMT_DEF) {
            add_unique_name(defs, dcount, 64, s->name);
            char *irefs[64], *idefs[64];
            size_t irc = 0, idc = 0;
            for (size_t pi = 0; pi < s->param_count; pi++)
                add_unique_name(idefs, &idc, 64, s->params[pi]);
            scan_stmt_refs_and_defs(s->else_body, s->else_count, irefs, &irc, idefs, &idc);
            for (size_t k = 0; k < irc; k++) {
                if (!name_in_list(idefs, idc, irefs[k]))
                    add_unique_name(refs, rcount, 64, irefs[k]);
            }
            continue;
        }
        scan_expr_refs(s->expr, refs, rcount);
        scan_expr_refs(s->expr2, refs, rcount);
        scan_expr_refs(s->expr3, refs, rcount);
        for (size_t bi = 0; bi < s->branch_count; bi++) {
            scan_expr_refs(s->branches[bi].cond, refs, rcount);
            scan_stmt_refs_and_defs(s->branches[bi].body, s->branches[bi].body_count,
                                    refs, rcount, defs, dcount);
        }
        scan_stmt_refs_and_defs(s->else_body, s->else_count, refs, rcount, defs, dcount);
    }
}

/* Collect names referenced by any nested def/lambda inside stmts */
static void collect_captured_vars(PyStmt **stmts, size_t count, char **caps, size_t *ccount) {
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        if (s->kind == PY_STMT_DEF) {
            char *refs[64], *defs[64];
            size_t rc = 0, dc = 0;
            for (size_t pi = 0; pi < s->param_count; pi++)
                add_unique_name(defs, &dc, 64, s->params[pi]);
            scan_stmt_refs_and_defs(s->else_body, s->else_count, refs, &rc, defs, &dc);
            for (size_t k = 0; k < rc; k++)
                add_unique_name(caps, ccount, 32, refs[k]);
            continue;
        }
        if (s->kind == PY_STMT_IF) {
            for (size_t bi = 0; bi < s->branch_count; bi++)
                collect_captured_vars(s->branches[bi].body, s->branches[bi].body_count, caps, ccount);
            collect_captured_vars(s->else_body, s->else_count, caps, ccount);
        } else if (s->kind == PY_STMT_WHILE || s->kind == PY_STMT_FOR_RANGE || s->kind == PY_STMT_FOR_ITER) {
            collect_captured_vars(s->else_body, s->else_count, caps, ccount);
        }
    }
}

/* --- Lookup helpers ------------------------------------------------------ */

static PyGlobalEntry *find_global(Lower *l, PyModule *mod, const char *name) {
    for (size_t i = 0; i < l->global_count; i++) {
        if (l->globals[i].mod == mod && !strcmp(l->globals[i].name, name))
            return &l->globals[i];
    }
    return NULL;
}

static PyGlobalEntry *get_or_add_global(Lower *l, PyModule *mod, const char *name, PyValKind kind) {
    PyGlobalEntry *g = find_global(l, mod, name);
    if (g) {
        g->kind = kind;
        return g;
    }
    if (l->global_count >= 128) return NULL;
    char sym[160];
    snprintf(sym, sizeof(sym), "__cf_py_g_%u", (unsigned)l->global_count);
    g = &l->globals[l->global_count++];
    g->mod = mod;
    g->name = (char *)name;
    g->global_off = reserve_global_ptr(sym);
    g->kind = kind;
    return g;
}

static PyLocal *find_local(Lower *l, const char *name) {
    for (size_t i = l->local_count; i-- > 0;) {
        if (!strcmp(l->locals[i].name, name)) return &l->locals[i];
    }
    return NULL;
}

static PyLocal *get_or_add_local(Lower *l, const char *name, PyValKind kind) {
    PyLocal *loc = find_local(l, name);
    if (loc) {
        if (!loc->is_cell) loc->kind = kind;
        return loc;
    }
    if (l->local_count >= 256)
        cf_micro_diag_error_at(0, 0, "python: too many local variables");
    loc = &l->locals[l->local_count++];
    loc->name = (char *)name;
    loc->slot = new_slot(l->core);
    loc->kind = kind;
    loc->is_cell = false;
    loc->env_capture_idx = -1;
    loc->regex = NULL;
    return loc;
}

static uint16_t read_local_val(Lower *l, PyLocal *loc) {
    if (loc->is_cell) {
        uint16_t cell = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        return call_ext_1(l, "cfrt_cell_get", cell);
    }
    uint8_t fl = (loc->kind == PYV_FLOAT) ? (FLAG_PURE | FLAG_FLOAT) : 0;
    uint16_t w = emit_node(OP_FFLOP_RD, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
    if (loc->kind == PYV_FLOAT) cf_ir_set_node_bits(w, 64, false);
    return w;
}

static void write_local_val(Lower *l, PyLocal *loc, uint16_t val) {
    loc->regex = NULL;
    if (loc->is_cell) {
        uint16_t cell = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        (void)call_ext_2(l, "cfrt_cell_set", cell, val);
    } else {
        uint8_t fl = (loc->kind == PYV_FLOAT) ? FLAG_FLOAT : 0;
        if (loc->kind == PYV_FLOAT) l->core->slots[loc->slot].is_fp = 1;
        uint16_t w = emit_node(OP_FFLOP_WR, fl, 0, val, WIRE_NONE, WIRE_NONE, (int32_t)loc->slot);
        if (loc->kind == PYV_FLOAT) cf_ir_set_node_bits(w, 64, false);
    }
}

/* CORE has a smaller grammar than the byte DFA. In particular it only
 * splits alternatives inside groups, treats backslashes literally inside
 * classes, and copies a group's continuation into a 256-byte buffer. */
static bool core_regex_subset(const char *p, size_t n) {
    if (n > 253 || memchr(p, 0, n)) return false;
    unsigned depth = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\\') {
            if (++i == n || strchr("DSWnrt", p[i])) return false;
        } else if (p[i] == '[') {
            if (++i < n && p[i] == '^') i++;
            if (i == n || p[i] == ']') return false;
            while (i < n && p[i] != ']') {
                if (p[i++] == '\\') return false;
            }
        } else if (p[i] == '(') {
            if (p[i+1] == '?') return false;
            depth++;
        } else if (p[i] == ')') {
            if (!depth || (i+1 < n && strchr("*+?", p[i+1]))) return false;
            depth--;
        } else if (p[i] == '|' && !depth) return false;
    }
    return true; /* cf_re_compile validates the remaining syntax. */
}

static PyRegex *regex_plan(Lower *l, const PyExpr *literal, bool match) {
    if (literal->kind != PY_EXPR_STR || literal->int_val) return NULL;
    const char *p = literal->str_val;
    size_t n = literal->str_len;
    if (!core_regex_subset(p, n)) return NULL;
    for (PyRegex *r = l->regexes; r; r = r->next)
        if (r->match == match && !strcmp(r->literal->str_val, p)) return r;
    char anchored[256];
    if (match && *p != '^') {
        anchored[0] = '^';
        memcpy(anchored + 1, p, n);
        n++;
        p = anchored;
    }
    CfReDfa d;
    if (cf_re_compile(&d, p, n, false)) return NULL;
    PyRegex *r = malloc(sizeof(*r));
    if (!r) cf_micro_diag_error_at(literal->line, literal->col, "python: out of memory");
    uint32_t off = cf_reserve_literal(cf_re_packed_size(&d));
    cf_re_pack((uint8_t *)g_cf.str_pool + off, &d);
    *r = (PyRegex){l->regexes, literal, cf_store_literal(literal->str_val, literal->str_len + 1), off, match};
    l->regexes = r;
    return r;
}

static PyRegex *compiled_regex(Lower *l, const PyModule *m, const PyExpr *call) {
    if (!call || call->kind != PY_EXPR_CALL || call->arg_count != 1 ||
        call->a->kind != PY_EXPR_ATTR || strcmp(call->a->name, "compile") ||
        call->a->a->kind != PY_EXPR_IDENT || !is_mod_alias_for(m, call->a->a->name, "re"))
        return NULL;
    return regex_plan(l, call->args[0], false);
}

static uint16_t regex_address(uint32_t offset) {
    return emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static PyVal regex_test(Lower *l, PyRegex *r, uint16_t pattern, uint16_t subject) {
    uint16_t expected = regex_address(r->source);
    uint16_t args[] = {regex_address(r->table), subject, expected, r->match ? expected : pattern};
    return (PyVal){call_ext_n(l, "cfrt_re_test", 4, args), PYV_BOOL};
}

static PyFnEntry *find_method_entry(const Lower *l, int class_idx, const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < l->fn_count; i++) {
        PyFnEntry *fe = &l->fns[i];
        if (!fe->is_method || !fe->def) continue;
        if (fe->def->dec_flags & PY_DEC_SETTER) continue;
        if (class_idx >= 0 && fe->class_idx != class_idx) continue;
        if (!strcmp(fe->name, name)) return fe;
    }
    return NULL;
}

static bool has_setter_method(const Lower *l, const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < l->fn_count; i++) {
        const PyFnEntry *fe = &l->fns[i];
        if (!fe->is_method || !fe->def) continue;
        if ((fe->def->dec_flags & PY_DEC_SETTER) && !strcmp(fe->name, name))
            return true;
    }
    return false;
}

static uint8_t method_dec_flags(const Lower *l, int class_idx, const char *name) {
    PyFnEntry *fe = find_method_entry(l, class_idx, name);
    return (fe && fe->def) ? fe->def->dec_flags : 0;
}

static PyFnEntry *find_fn(Lower *l, PyModule *mod, const char *name) {
    for (size_t i = 0; i < l->fn_count; i++) {
        if (l->fns[i].mod == mod && !l->fns[i].is_method && !strcmp(l->fns[i].name, name))
            return &l->fns[i];
    }
    return NULL;
}

static int find_class_idx(Lower *l, PyModule *mod, const char *name) {
    for (size_t i = 0; i < l->class_count; i++) {
        if (l->classes[i].mod == mod && !strcmp(l->classes[i].name, name))
            return (int)i;
    }
    return -1;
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

static PyFnEntry *alloc_fn(Lower *l, const char *sym, const char *name, PyModule *mod,
                           PyStmt *def, size_t core_arity, bool is_method, int class_idx) {
    if (l->fn_count == l->fn_cap) {
        l->fn_cap = l->fn_cap ? l->fn_cap * 2 : 32;
        l->fns = (PyFnEntry *)realloc(l->fns, l->fn_cap * sizeof(*l->fns));
    }
    unsigned cid = g_cf.core_count++;
    setup_core(cid, sym, core_arity, false);
    PyFnEntry *fe = &l->fns[l->fn_count++];
    memset(fe, 0, sizeof(*fe));
    fe->name = (char *)name;
    fe->mod = mod;
    fe->def = def;
    fe->core_id = cid;
    fe->arity = def ? def->param_count : core_arity;
    fe->is_method = is_method;
    fe->class_idx = class_idx;
    if (def) fe->is_generator = stmts_have_yield(def->else_body, def->else_count);
    return fe;
}

static int64_t exc_tag_for_name(const char *name) {
    if (!name) return 1;
    if (!strcmp(name, "Exception"))         return 1;
    if (!strcmp(name, "BaseException"))     return 1;
    if (!strcmp(name, "AssertionError"))    return 2;
    if (!strcmp(name, "ValueError"))        return 3;
    if (!strcmp(name, "TypeError"))         return 4;
    if (!strcmp(name, "KeyError"))          return 5;
    if (!strcmp(name, "IndexError"))        return 6;
    if (!strcmp(name, "AttributeError"))    return 7;
    if (!strcmp(name, "ZeroDivisionError")) return 8;
    if (!strcmp(name, "RuntimeError"))      return 9;
    if (!strcmp(name, "StopIteration"))     return 10;
    if (!strcmp(name, "ImportError"))       return 11;
    if (!strcmp(name, "EOFError"))          return 12;
    if (!strcmp(name, "OverflowError"))     return 13;
    return 1;
}

static void emit_raise(Lower *l, int64_t tag, uint16_t msg_w) {
    store_global_ptr(l->exc_flag_off, emit_i64(1));
    store_global_ptr(l->exc_tag_off, emit_i64(tag));
    store_global_ptr(l->exc_msg_off, msg_w);
    if (l->exc_depth > 0) {
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                  (int32_t)l->exc_handlers[l->exc_depth - 1]);
    } else if (l->cur_fn) {
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else {
        emit_printf_str(l, "Exception\n", 10);
        emit_exit(l, 1);
    }
}

static void emit_check_exc(Lower *l) {
    if (!l->uses_exceptions) return;
    uint16_t flag = load_global_ptr(l->exc_flag_off);
    uint32_t ok_lbl = cf_new_label(0);
    emit_node(OP_BRZ, 0, 0, flag, WIRE_NONE, WIRE_NONE, (int32_t)ok_lbl);
    if (l->exc_depth > 0) {
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                  (int32_t)l->exc_handlers[l->exc_depth - 1]);
    } else if (l->cur_fn) {
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else {
        emit_printf_str(l, "Exception\n", 10);
        emit_exit(l, 1);
    }
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ok_lbl);
}

static PyVal lower_expr(Lower *l, const PyExpr *e);
static void lower_stmt(Lower *l, const PyStmt *s);
static void lower_stmts(Lower *l, PyStmt **stmts, size_t count);

/* The bounded Python string representation used by this frontend is NUL
 * terminated. Read exactly one line, without consuming the next line, and
 * distinguish an empty line from EOF. No external Python runtime is needed. */
static void python_error(Lower *l, const char *name, const char *message) {
    if (l->uses_exceptions && (l->exc_depth || l->cur_fn)) {
        emit_raise(l, exc_tag_for_name(name), emit_str_addr(message, strlen(message)));
    } else {
        char text[96];
        snprintf(text, sizeof(text), "%s: %s\n", name, message);
        (void)call_ext_3(l, "write", emit_i64(2), emit_str_addr(text, strlen(text)), emit_i64(strlen(text)));
        emit_exit(l, 1);
    }
}

static PyVal lower_input(Lower *l, const PyExpr *e) {
    if (e->arg_count > 1)
        cf_micro_diag_error_at(e->line, e->col, "python: input expects zero or one argument");
    if (e->arg_count) {
        PyVal prompt = lower_expr(l, e->args[0]);
        if (prompt.kind != PYV_STR)
            cf_micro_diag_error_at(e->line, e->col, "python: input prompt must be a string");
        emit_printf_i64(l, "%s", prompt.wire);
    }
    (void)call_ext_1(l, "fflush", emit_i64(0));
    const int limit = 4095;
    unsigned buf = new_slot(l->core), pos = new_slot(l->core);
    uint16_t ptr = call_ext_2(l, "calloc", emit_i64(limit + 1), emit_i64(1));
    uint32_t allocated = cf_new_label(0), top = cf_new_label(0), eof = cf_new_label(0),
             done = cf_new_label(0), room = cf_new_label(0), valid = cf_new_label(0);
    emit_node(OP_BRNZ, 0, 0, ptr, WIRE_NONE, WIRE_NONE, (int32_t)allocated);
    python_error(l, "RuntimeError", "input allocation failed");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)allocated);
    emit_node(OP_FFLOP_WR, 0, 0, ptr, WIRE_NONE, WIRE_NONE, (int32_t)buf);
    emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)pos);
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    uint16_t ch = call_ext_n(l, "getchar", 0, NULL);
    unsigned cs = new_slot(l->core);
    emit_node(OP_FFLOP_WR, 0, 0, ch, WIRE_NONE, WIRE_NONE, (int32_t)cs);
    uint16_t beyond = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, ch, emit_i64(255), WIRE_NONE, 0);
    emit_node(OP_BRNZ, 0, 0, beyond, WIRE_NONE, WIRE_NONE, (int32_t)eof);
    emit_node(OP_BRNZ, 0, 0, emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, emit_i64('\n'), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)done);
    emit_node(OP_BRNZ, 0, 0, ch, WIRE_NONE, WIRE_NONE, (int32_t)valid);
    python_error(l, "ValueError", "NUL in input is not supported");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)valid);
    uint16_t index = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    emit_node(OP_BRNZ, 0, 0, emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, index, emit_i64(limit), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)room);
    python_error(l, "ValueError", "input line exceeds 4095 bytes");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)room);
    index = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    ptr = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)buf);
    uint16_t byte = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cs);
    emit_node(OP_MEM_ST, 0, MEM_U8, ptr, index, byte, 0);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, index, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)pos);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)eof);
    index = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    emit_node(OP_BRNZ, 0, 0, index, WIRE_NONE, WIRE_NONE, (int32_t)done);
    python_error(l, "EOFError", "EOF when reading a line");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)buf), PYV_STR};
}

/* Explicit CFabric scalar native declarations. Unlike ordinary Python
 * functions, these are linked symbols, with a checked signed int32_t ABI.
 * Do not infer native names or silently treat arbitrary annotations as ABI. */
static void require_native_signature(const PyStmt *s) {
    if ((s->dec_flags & (PY_DEC_CF_EXTERN | PY_DEC_CF_EXPORT)) == (PY_DEC_CF_EXTERN | PY_DEC_CF_EXPORT) ||
        s->op || s->param_count > 4 || s->ret_width != 32 || s->ret_is_float ||
        s->param_float_mask)
        cf_micro_diag_error_at(s->line, s->col, "python: native ABI requires up to four i32 parameters and i32 return");
    for (size_t i = 0; i < s->param_count; i++)
        if (s->param_widths[i] != 32 || s->defaults[i])
            cf_micro_diag_error_at(s->line, s->col, "python: native ABI requires explicit i32 parameters without defaults");
    if (s->dec_flags & PY_DEC_CF_EXTERN) {
        if (s->else_count != 1 || s->else_body[0]->kind != PY_STMT_PASS)
            cf_micro_diag_error_at(s->line, s->col, "python: cfabric_extern declaration requires a pass body");
    }
}
static const PyStmt *find_native_decl(const PyModule *m, const char *name) {
    if (m) for (size_t i=0; i<m->stmt_count; i++) {
        const PyStmt *s = m->stmts[i];
        if (s->kind == PY_STMT_DEF && (s->dec_flags & PY_DEC_CF_EXTERN) && !strcmp(s->name, name))
            return s;
    }
    return NULL;
}
static PyVal lower_native_decl(Lower *l, const PyStmt *decl, const PyExpr *e) {
    if (e->arg_count != decl->param_count)
        cf_micro_diag_error_at(e->line, e->col, "python: incorrect argument count for native function '%s'", decl->name);
    CType params[4] = {0};
    uint16_t args[4];
    for (size_t i=0; i<decl->param_count; i++) {
        if (e->arg_names && e->arg_names[i])
            cf_micro_diag_error_at(e->line,e->col,"python: native ABI calls require positional arguments");
        PyVal v=lower_expr(l,e->args[i]);
        if (v.kind != PYV_INT)
            cf_micro_diag_error_at(e->line,e->col,"python: native ABI requires integer arguments");
        params[i]=(CType){.base=TY_I32};args[i]=v.wire;
    }
    int id=ensure_ext(l,decl->name,(uint8_t)decl->param_count,false,(CType){.base=TY_I32},params);
    for (size_t i=0; i<decl->param_count; i++) {
        uint16_t a=emit_node(OP_ARG,0,(uint8_t)i,args[i],WIRE_NONE,WIRE_NONE,4);
        g_cf.nodes[a].next=UINT16_MAX;
    }
    uint16_t res=emit_node(OP_EXTERN_CALL,0,(uint8_t)decl->param_count,WIRE_NONE,WIRE_NONE,WIRE_NONE,id);
    cf_ir_set_node_bits(res,32,false);
    l->core->has_calls=true;
    // Explicit sign extension: Python arithmetic uses signed i64 slots.
    uint16_t shifted=emit_node(OP_SHL,FLAG_PURE,0,res,emit_i64(32),WIRE_NONE,0);
    uint16_t rv=emit_node(OP_ASR,FLAG_PURE,0,shifted,emit_i64(32),WIRE_NONE,0);
    return (PyVal){rv,PYV_INT};
}

static uint16_t numeric_truth(Lower *l, PyVal v) {
    if (v.kind == PYV_FLOAT)
        return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_NE, v.wire, emit_f64(0.0), WIRE_NONE, 0);
    if (l->bigint && v.kind == PYV_INT)
        return call_ext_3(l, "cfrt_bigint_op", emit_i64('B'), v.wire, emit_i64(0));
    return v.wire;
}

static uint16_t lower_bool_expr(Lower *l, const PyExpr *e) {
    PyVal v = lower_expr(l, e);
    if (v.kind == PYV_NONE) return emit_i64(0);
    /* AUDIT[BLACK] PY-01 (verified): makes ""/[]/{} truthy (returns const 1 for all PYV_STR) */
    if (v.kind == PYV_STR) return emit_i64(1);
    return numeric_truth(l, v);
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

static int64_t pow2_shift(int64_t val) {
    if (val <= 0 || (val & (val - 1)) != 0) return -1;
    int64_t s = 0;
    while ((val >> s) > 1) s++;
    return s;
}

static uint16_t emit_bin_op_rhs(int op, uint16_t a, uint16_t b, const PyExpr *rhs) {
    if (rhs && rhs->kind == PY_EXPR_INT) {
        int64_t k = rhs->int_val;
        int64_t sh = pow2_shift(k);
        if (sh >= 0) {
            if (op == PY_TOK_PERCENT) {
                /* Two's complement floor-mod: x % 2^k == x & (2^k - 1) for all signed ints. */
                return emit_node(OP_AND, FLAG_PURE, 0, a, emit_i64(k - 1), WIRE_NONE, 0);
            }
            if (op == PY_TOK_DBLSLASH && sh > 0) {
                /* Two's complement floor-div: x // 2^k == x >> k (ASR) for all signed ints. */
                return emit_node(OP_ASR, FLAG_PURE, 0, a, emit_i64(sh), WIRE_NONE, 0);
            }
            if (op == PY_TOK_STAR && sh > 0) {
                return emit_node(OP_SHL, FLAG_PURE, 0, a, emit_i64(sh), WIRE_NONE, 0);
            }
        }
    }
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

static uint16_t integer_ratio(Lower *l, uint16_t a, uint16_t b) {
    uint32_t valid = cf_new_label(0);
    emit_node(OP_BRNZ, 0, 0, numeric_truth(l, (PyVal){b, PYV_INT}), WIRE_NONE, WIRE_NONE, valid);
    python_error(l, "ZeroDivisionError", "division by zero");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
    CType params[] = {{.base = TY_I64}, {.base = TY_I64}};
    int id = ensure_ext(l, "cfrt_bigint_ratio", 2, false, (CType){.base = TY_F64}, params);
    uint16_t left = emit_node(OP_ARG, 0, 0, a, WIRE_NONE, WIRE_NONE, 8);
    uint16_t right = emit_node(OP_ARG, 0, 1, b, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[left].next = g_cf.nodes[right].next = UINT16_MAX;
    l->core->has_calls = true;
    uint16_t value = emit_node(OP_EXTERN_CALL, FLAG_FLOAT, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    uint32_t finite = cf_new_label(0);
    uint16_t absval = emit_node(OP_FABS, FLAG_PURE | FLAG_FLOAT, 0, value, WIRE_NONE, WIRE_NONE, 0);
    uint16_t inf = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, absval, emit_f64(INFINITY), WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, inf, WIRE_NONE, WIRE_NONE, finite);
    python_error(l, "OverflowError", "integer division result too large for a float");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, finite);
    return value;
}

static void require_bitwise_integers(Lower *l, uint16_t a, uint16_t b) {
    uint16_t fa = call_ext_3(l, "cfrt_bigint_op", emit_i64('T'), a, emit_i64(0));
    uint16_t fb = call_ext_3(l, "cfrt_bigint_op", emit_i64('T'), b, emit_i64(0));
    uint32_t ok = cf_new_label(0);
    uint16_t invalid = emit_node(OP_OR, FLAG_PURE, 0, fa, fb, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, invalid, WIRE_NONE, WIRE_NONE, ok);
    python_error(l, "TypeError", "bitwise operations require integer operands");
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

static uint16_t integer_fallback(Lower *l, uint16_t slow, int code, uint16_t a, uint16_t b,
                                 uint16_t result, int comparison) {
    unsigned slot = new_slot(l->core);
    uint32_t done = cf_new_label(0);
    emit_node(OP_FFLOP_WR, 0, 0, result, WIRE_NONE, WIRE_NONE, slot);
    emit_node(OP_BRZ, 0, 0, slow, WIRE_NONE, WIRE_NONE, done);
    if (code == '&' || code == '|' || code == '^') require_bitwise_integers(l, a, b);
    uint16_t wide = call_ext_3(l, "cfrt_bigint_op", emit_i64(code), a, b);
    if (comparison) wide = emit_cmp_op(comparison, wide, emit_i64(0));
    emit_node(OP_FFLOP_WR, 0, 0, wide, WIRE_NONE, WIRE_NONE, slot);
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

/* Raw i64 arithmetic stays inline. Both operands and the result must be
 * outside the handle range, even when the arithmetic itself did not wrap. */
static uint16_t integer_op(Lower *l, int op, uint16_t a, uint16_t b, const PyExpr *rhs) {
    if (!l->bigint) return emit_bin_op_rhs(op, a, b, rhs);
    int code;
    uint8_t native = 0;
    switch (op) {
    case PY_TOK_PLUS: code = '+'; native = OP_ADD; break;
    case PY_TOK_MINUS: code = '-'; native = OP_SUB; break;
    case PY_TOK_STAR: code = '*'; native = OP_MUL; break;
    case PY_TOK_DBLSLASH: code = '/'; break;
    case PY_TOK_PERCENT: code = '%'; break;
    case PY_TOK_DBLSTAR: code = 'P'; break;
    case PY_TOK_LSHIFT: code = 'L'; break;
    case PY_TOK_RSHIFT: code = 'R'; break;
    case PY_TOK_AMP: code = '&'; native = OP_AND; break;
    case PY_TOK_PIPE: code = '|'; native = OP_OR; break;
    case PY_TOK_CARET: code = '^'; native = OP_XOR; break;
    default: return emit_bin_op_rhs(op, a, b, rhs);
    }
    if (code == 'L' || code == 'R') require_bitwise_integers(l, a, b);
    if (!native && !(rhs && rhs->kind == PY_EXPR_INT && rhs->int_val > 0)) {
        bool division = code == '/' || code == '%';
        uint16_t valid = division ? numeric_truth(l, (PyVal){b, PYV_INT}) : b;
        if (!division) {
            uint16_t sign = call_ext_3(l, "cfrt_bigint_op", emit_i64('C'), b, emit_i64(0));
            valid = emit_cmp_op(PY_TOK_GE, sign, emit_i64(0));
            if (code == 'P') {
                uint16_t nonzero = numeric_truth(l, (PyVal){a, PYV_INT});
                valid = emit_node(OP_OR, FLAG_PURE, 0, valid, nonzero, WIRE_NONE, 0);
            }
        }
        uint32_t ok = cf_new_label(0);
        emit_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
        if (division) python_error(l, "ZeroDivisionError", "integer division or modulo by zero");
        else if (code == 'P') python_error(l, "ZeroDivisionError", "zero cannot be raised to a negative power");
        else python_error(l, "ValueError", "negative shift count");
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    }
    if (!native) return call_ext_3(l, "cfrt_bigint_op", emit_i64(code), a, b);
    uint16_t result = emit_node(native, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    uint16_t limit = emit_i64(INT64_MIN + (1LL << 32));
    uint16_t slow = emit_cmp_op(PY_TOK_LT, a, limit);
    slow = emit_node(OP_OR, FLAG_PURE, 0, slow, emit_cmp_op(PY_TOK_LT, b, limit), WIRE_NONE, 0);
    slow = emit_node(OP_OR, FLAG_PURE, 0, slow, emit_cmp_op(PY_TOK_LT, result, limit), WIRE_NONE, 0);
    if (native == OP_ADD || native == OP_SUB || native == OP_MUL)
        slow = emit_node(OP_OR, FLAG_PURE, 0, slow, cf_ir_i64_overflow(native, a, b, result), WIRE_NONE, 0);
    return integer_fallback(l, slow, code, a, b, result, 0);
}

static uint16_t integer_cmp(Lower *l, int op, uint16_t a, uint16_t b) {
    if (!l->bigint) return emit_cmp_op(op, a, b);
    uint16_t limit = emit_i64(INT64_MIN + (1LL << 32));
    uint16_t slow = emit_node(OP_OR, FLAG_PURE, 0, emit_cmp_op(PY_TOK_LT, a, limit),
                              emit_cmp_op(PY_TOK_LT, b, limit), WIRE_NONE, 0);
    return integer_fallback(l, slow, 'C', a, b, emit_cmp_op(op, a, b), op);
}

static void emit_cond_branch(Lower *l, const PyExpr *cond,
                             uint32_t true_lbl, uint32_t false_lbl,
                             bool fallthrough_is_true) {
    if (cond->kind == PY_EXPR_BOOLOP && cond->op == PY_TOK_KW_AND) {
        if (fallthrough_is_true) {
            emit_cond_branch(l, cond->a, 0, false_lbl, true);
            emit_cond_branch(l, cond->b, true_lbl, false_lbl, true);
        } else {
            uint32_t skip_lbl = cf_new_label(0);
            emit_cond_branch(l, cond->a, 0, skip_lbl, true);
            emit_cond_branch(l, cond->b, true_lbl, false_lbl, false);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip_lbl);
        }
        return;
    }
    if (cond->kind == PY_EXPR_BOOLOP && cond->op == PY_TOK_KW_OR) {
        if (!fallthrough_is_true) {
            emit_cond_branch(l, cond->a, true_lbl, 0, false);
            emit_cond_branch(l, cond->b, true_lbl, false_lbl, false);
        } else {
            uint32_t ok_lbl = cf_new_label(0);
            emit_cond_branch(l, cond->a, ok_lbl, 0, false);
            emit_cond_branch(l, cond->b, true_lbl, false_lbl, true);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ok_lbl);
        }
        return;
    }
    if (cond->kind == PY_EXPR_UNARY && cond->op == PY_TOK_KW_NOT && cond->a) {
        emit_cond_branch(l, cond->a, false_lbl, true_lbl, !fallthrough_is_true);
        return;
    }
    uint16_t w = lower_bool_expr(l, cond);
    if (fallthrough_is_true)
        emit_node(OP_BRZ, 0, 0, w, WIRE_NONE, WIRE_NONE, (int32_t)false_lbl);
    else
        emit_node(OP_BRNZ, 0, 0, w, WIRE_NONE, WIRE_NONE, (int32_t)true_lbl);
}

static PyVal lower_print_call(Lower *l, const PyExpr *call) {
    if (call->arg_count == 0) {
        emit_printf_str(l, "\n", 1);
        return (PyVal){emit_i64(0), PYV_NONE};
    }
    for (size_t i = 0; i < call->arg_count; i++) {
        const PyExpr *arg = call->args[i];
        const char *sep = (i + 1 < call->arg_count) ? " " : "\n";
        if (arg->kind == PY_EXPR_STR && arg->int_val != 1) {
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
            } else if (v.kind == PYV_FLOAT) {
                emit_printf_f64(l, i + 1 < call->arg_count ? "%.15g " : "%.15g\n", v.wire);
            } else if (v.kind == PYV_STR) {
                emit_printf_str(l, "", 0);
                CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I8, .ptr_depth = 1}};
                int id = ensure_ext(l, "printf", 2, true, (CType){.base = TY_I32}, params);
                const char *fmt = (i + 1 < call->arg_count) ? "%s " : "%s\n";
                uint16_t a0 = emit_node(OP_ARG, 0, 0, emit_str_addr(fmt, strlen(fmt)), WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a0].next = UINT16_MAX;
                uint16_t a1 = emit_node(OP_ARG, 0, 1, v.wire, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[a1].next = 0;
                uint16_t c = emit_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
                g_cf.nodes[c].next = 1;
                l->core->has_calls = true;
            } else if (l->bigint && v.kind == PYV_INT) {
                uint16_t text = call_ext_1(l, "cfrt_bigint_text", v.wire);
                emit_printf_i64(l, i + 1 < call->arg_count ? "%s " : "%s\n", text);
                call_ext_1(l, "free", text);
            } else {
                emit_printf_i64(l, i + 1 < call->arg_count ? "%lld " : "%lld\n", v.wire);
            }
        }
    }
    return (PyVal){emit_i64(0), PYV_NONE};
}

static PyVal create_closure_for_fn(Lower *l, PyStmt *def, const char *label_name, PyExpr *lambda_expr) {
    char sym[128];
    snprintf(sym, sizeof(sym), "__cf_py_cl_%u", g_cf.core_count);

    /* Find captured variables referenced by this nested def/lambda that exist in enclosing locals */
    char *refs[64], *defs[64];
    size_t rc = 0, dc = 0;
    if (def) {
        for (size_t pi = 0; pi < def->param_count; pi++)
            add_unique_name(defs, &dc, 64, def->params[pi]);
        scan_stmt_refs_and_defs(def->else_body, def->else_count, refs, &rc, defs, &dc);
    } else if (lambda_expr) {
        for (size_t pi = 0; pi < lambda_expr->param_count; pi++)
            add_unique_name(defs, &dc, 64, lambda_expr->params[pi]);
        scan_expr_refs(lambda_expr->a, refs, &rc);
    }

    char *caps[32];
    size_t cap_count = 0;
    PyLocal *parent_cells[32];
    for (size_t i = 0; i < rc; i++) {
        if (name_in_list(defs, dc, refs[i])) continue;
        PyLocal *pl = find_local(l, refs[i]);
        if (pl && cap_count < 32) {
            caps[cap_count] = (char *)refs[i];
            parent_cells[cap_count] = pl;
            cap_count++;
        }
    }

    size_t nparams = def ? def->param_count : lambda_expr->param_count;
    unsigned cid = g_cf.core_count++;
    setup_core(cid, sym, nparams + 1, false); /* arg 0 = __env (closure ptr) */

    /* Build closure object in current core */
    uint16_t fn_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cid);
    uint16_t cl = call_ext_2(l, "cfrt_closure_new", fn_ptr, emit_i64((int64_t)cap_count));
    for (size_t i = 0; i < cap_count; i++) {
        uint16_t cell_ptr = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                      (int32_t)parent_cells[i]->slot);
        if (!parent_cells[i]->is_cell) {
            cell_ptr = call_ext_1(l, "cfrt_cell_new", cell_ptr);
            parent_cells[i]->is_cell = true;
            emit_node(OP_FFLOP_WR, 0, 0, cell_ptr, WIRE_NONE, WIRE_NONE,
                      (int32_t)parent_cells[i]->slot);
        }
        (void)call_ext_3(l, "cfrt_closure_set_cell", cl, emit_i64((int64_t)i), cell_ptr);
    }

    /* Emit nested function core immediately by saving/restoring Lower state */
    IPCore *saved_core = l->core;
    PyLocal saved_locals[256];
    memcpy(saved_locals, l->locals, l->local_count * sizeof(PyLocal));
    size_t saved_lcount = l->local_count;
    PyLoopCtx saved_loops[32];
    memcpy(saved_loops, l->loops, (size_t)l->loop_depth * sizeof(PyLoopCtx));
    int saved_ldepth = l->loop_depth;
    bool saved_ret = l->has_ret;
    unsigned saved_env = l->cur_env_slot;
    bool saved_has_env = l->has_env;

    /* Note: emit closure core AFTER current function ends cleanly? No, CFabric supports
     * nested start_node/end_node ranges cleanly ONLY if sequential! To keep node ranges
     * strictly disjoint, we stash it? Actually, cf_ir_append writes sequentially, so we
     * save current core's end_node... wait: easier to emit into a tiny pre-allocated slot
     * OR emit the closure body using a fresh saved node cursor? Better: just store the
     * closure definition on l->fns and emit it right after! Wait: we want the core_id NOW.
     * So we just push onto a pending list and emit in Pass 2b! */
    (void)label_name;
    (void)saved_core; (void)saved_locals; (void)saved_lcount;
    (void)saved_loops; (void)saved_ldepth; (void)saved_ret;
    (void)saved_env; (void)saved_has_env;

    if (l->fn_count == l->fn_cap) {
        l->fn_cap = l->fn_cap ? l->fn_cap * 2 : 32;
        l->fns = (PyFnEntry *)realloc(l->fns, l->fn_cap * sizeof(*l->fns));
    }
    PyFnEntry *fe = &l->fns[l->fn_count++];
    memset(fe, 0, sizeof(*fe));
    fe->name = def ? def->name : NULL;
    fe->mod = l->mod;
    fe->def = def ? def : (PyStmt *)lambda_expr;
    fe->core_id = cid;
    fe->arity = nparams;
    fe->is_closure = true;
    fe->class_idx = def ? -1 : -2; /* -2 marks lambda (PyExpr*) */
    fe->capture_count = cap_count;
    for (size_t i = 0; i < cap_count; i++) fe->captures[i] = caps[i];

    return (PyVal){cl, PYV_CLOSURE};
}

static bool expr_uses_param_as_str(const PyExpr *e, const char *pname) {
    if (!e || !pname) return false;
    if (e->kind == PY_EXPR_CMP && (e->op == PY_TOK_EQEQ || e->op == PY_TOK_NEQ)) {
        if (e->a && e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, pname) &&
            e->b && e->b->kind == PY_EXPR_STR) return true;
        if (e->b && e->b->kind == PY_EXPR_IDENT && !strcmp(e->b->name, pname) &&
            e->a && e->a->kind == PY_EXPR_STR) return true;
        if (e->b && e->b->kind == PY_EXPR_IDENT && !strcmp(e->b->name, pname) &&
            e->a && e->a->kind == PY_EXPR_SLICE) return true;
        if (e->a && e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, pname) &&
            e->b && e->b->kind == PY_EXPR_SLICE) return true;
    }
    if (e->kind == PY_EXPR_BIN && e->op == PY_TOK_PLUS) {
        if (e->a && e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, pname) &&
            e->b && e->b->kind == PY_EXPR_STR) return true;
        if (e->b && e->b->kind == PY_EXPR_IDENT && !strcmp(e->b->name, pname) &&
            e->a && e->a->kind == PY_EXPR_STR) return true;
    }
    if (e->kind == PY_EXPR_CALL && e->a && e->a->kind == PY_EXPR_IDENT &&
        !strcmp(e->a->name, "int") && e->arg_count == 1 && e->args &&
        e->args[0]->kind == PY_EXPR_IDENT && !strcmp(e->args[0]->name, pname))
        return true;
    if (e->kind == PY_EXPR_CALL && e->a && e->a->kind == PY_EXPR_ATTR && e->a->name) {
        const char *m = e->a->name;
        if (e->a->a && e->a->a->kind == PY_EXPR_IDENT && !strcmp(e->a->a->name, pname) &&
            (!strcmp(m, "upper") || !strcmp(m, "lower") || !strcmp(m, "strip") ||
             !strcmp(m, "startswith") || !strcmp(m, "endswith") || !strcmp(m, "find") ||
             !strcmp(m, "replace"))) return true;
        if ((!strcmp(m, "search") || !strcmp(m, "match")) && e->arg_count >= 1 &&
            e->args && e->args[0]->kind == PY_EXPR_IDENT && !strcmp(e->args[0]->name, pname))
            return true;
    }
    if (expr_uses_param_as_str(e->a, pname) || expr_uses_param_as_str(e->b, pname) ||
        expr_uses_param_as_str(e->c, pname)) return true;
    if (e->args) {
        for (size_t i = 0; i < e->arg_count; i++)
            if (expr_uses_param_as_str(e->args[i], pname)) return true;
    }
    return false;
}

static bool stmts_use_param_as_str(PyStmt **stmts, size_t count, const char *pname) {
    if (!stmts || !pname) return false;
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        if (expr_uses_param_as_str(s->expr, pname) ||
            expr_uses_param_as_str(s->expr2, pname) ||
            expr_uses_param_as_str(s->expr3, pname)) return true;
        if (s->branches) {
            for (size_t bi = 0; bi < s->branch_count; bi++) {
                if (expr_uses_param_as_str(s->branches[bi].cond, pname) ||
                    stmts_use_param_as_str(s->branches[bi].body, s->branches[bi].body_count, pname))
                    return true;
            }
        }
        if (s->else_body && stmts_use_param_as_str(s->else_body, s->else_count, pname))
            return true;
    }
    return false;
}

static bool stmts_return_str(PyStmt **stmts, size_t count) {
    if (!stmts) return false;
    for (size_t i = 0; i < count; i++) {
        const PyStmt *s = stmts[i];
        if (!s) continue;
        if (s->kind == PY_STMT_RETURN && s->expr &&
            (s->expr->kind == PY_EXPR_STR ||
             (s->expr->kind == PY_EXPR_ATTR && s->expr->name && !strcmp(s->expr->name, "__name__"))))
            return true;
        if (s->branches) {
            for (size_t bi = 0; bi < s->branch_count; bi++)
                if (stmts_return_str(s->branches[bi].body, s->branches[bi].body_count))
                    return true;
        }
        if (s->else_body && stmts_return_str(s->else_body, s->else_count))
            return true;
    }
    return false;
}

static bool stmt_returns_str(const PyStmt *def) {
    if (!def || def->kind != PY_STMT_DEF) return false;
    return stmts_return_str(def->else_body, def->else_count);
}

/* AUDIT[RED] PY-12 (source): brittle AST shape heuristic misclassifies return type as closure */
static bool stmt_returns_closure(const PyStmt *s) {
    if (!s || !s->else_body) return false;
    bool has_nested_def = false;
    for (size_t i = 0; i < s->else_count; i++) {
        const PyStmt *st = s->else_body[i];
        if (!st) continue;
        if (st->kind == PY_STMT_DEF) has_nested_def = true;
        if (st->kind == PY_STMT_RETURN && st->expr) {
            if (st->expr->kind == PY_EXPR_LAMBDA) return true;
            if (has_nested_def && st->expr->kind == PY_EXPR_IDENT) return true;
        }
    }
    return false;
}

/* AUDIT[RED] PY-13 (source): closure call ignores defaults/kwargs and truncates >7 args */
static uint16_t call_closure(Lower *l, uint16_t cl, const PyExpr *call) {
    uint16_t fn_ptr = call_ext_1(l, "cfrt_closure_fn", cl);
    uint16_t args[8];
    args[0] = cl;
    size_t n = call->arg_count;
    if (n > 7) n = 7;
    for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, call->args[i]).wire;
    return call_ind(l, fn_ptr, (uint8_t)(n + 1), args);
}

static PyVal lower_expr(Lower *l, const PyExpr *e) {
    if (!e) return (PyVal){emit_i64(0), PYV_NONE};
    switch (e->kind) {
    case PY_EXPR_INT:
        if (e->str_val) {
            if (!l->bigint) cf_micro_diag_error_at(e->line, e->col, "integer exceeds native ABI");
            return (PyVal){call_ext_1(l, "cfrt_bigint_parse", emit_str_addr(e->str_val, e->str_len)), PYV_INT};
        }
        return (PyVal){emit_i64(e->int_val), PYV_INT};
    case PY_EXPR_FLOAT:
        return (PyVal){emit_f64(e->float_val), PYV_FLOAT};
    case PY_EXPR_BOOL:
        return (PyVal){emit_i64(e->int_val), PYV_BOOL};
    case PY_EXPR_NONE:
        return (PyVal){emit_i64(0), PYV_NONE};
    case PY_EXPR_STR: {
        if (e->int_val == 1) {
            /* f-string: split on {expr} and concatenate via cfrt_so_concat */
            uint16_t acc = emit_str_addr("", 0);
            const char *s = e->str_val ? e->str_val : "";
            size_t i = 0, n = e->str_len;
            while (i < n) {
                size_t start = i;
                while (i < n && s[i] != '{') i++;
                if (i > start) {
                    size_t sl = i - start;
                    char *seg_buf = (char *)malloc(sl + 1);
                    memcpy(seg_buf, s + start, sl);
                    seg_buf[sl] = '\0';
                    uint16_t seg = emit_str_addr(seg_buf, sl);
                    free(seg_buf);
                    acc = call_ext_2(l, "cfrt_so_concat", acc, seg);
                }
                if (i < n && s[i] == '{') {
                    i++;
                    size_t es = i;
                    while (i < n && s[i] != '}') i++;
                    if (i > es) {
                        char name_buf[128];
                        size_t el = i - es;
                        if (el >= sizeof(name_buf)) el = sizeof(name_buf) - 1;
                        memcpy(name_buf, s + es, el);
                        name_buf[el] = '\0';
                        /* AUDIT[RED] PY-09 (source): f-string only looks up locals; drops exprs/globals/floats */
                        PyLocal *loc = find_local(l, name_buf);
                        if (loc) {
                            uint16_t w = read_local_val(l, loc);
                            uint16_t part = (loc->kind == PYV_STR) ? w : call_ext_1(l, l->bigint ? "cfrt_bigint_text" : "cfrt_so_from_i64", w);
                            acc = call_ext_2(l, "cfrt_so_concat", acc, part);
                        }
                    }
                    if (i < n && s[i] == '}') i++;
                }
            }
            return (PyVal){acc, PYV_STR};
        }
        return (PyVal){emit_str_addr(e->str_val, e->str_len), PYV_STR};
    }
    case PY_EXPR_LIST: {
        uint16_t v = call_ext_1(l, "cfrt_vec_create", emit_i64((int64_t)e->arg_count));
        for (size_t i = 0; i < e->arg_count; i++) {
            PyVal item = lower_expr(l, e->args[i]);
            (void)call_ext_2(l, "cfrt_vec_push", v, item.wire);
        }
        return (PyVal){v, PYV_LIST};
    }
    case PY_EXPR_DICT: {
        uint16_t d = call_ext_n(l, "cfrt_dict_new", 0, NULL);
        for (size_t i = 0; i + 1 < e->arg_count; i += 2) {
            PyVal k = lower_expr(l, e->args[i]);
            PyVal v = lower_expr(l, e->args[i + 1]);
            uint16_t args[4] = {d, k.wire, v.wire, emit_i64(k.kind == PYV_STR ? 1 : 0)};
            (void)call_ext_n(l, "cfrt_dict_set", 4, args);
        }
        return (PyVal){d, PYV_DICT};
    }
    case PY_EXPR_SET: {
        uint16_t d = call_ext_n(l, "cfrt_dict_new", 0, NULL);
        for (size_t i = 0; i < e->arg_count; i++) {
            PyVal k = lower_expr(l, e->args[i]);
            uint16_t args[4] = {d, k.wire, emit_i64(1), emit_i64(k.kind == PYV_STR ? 1 : 0)};
            (void)call_ext_n(l, "cfrt_dict_set", 4, args);
        }
        return (PyVal){d, PYV_DICT};
    }
    case PY_EXPR_LISTCOMP: {
        uint16_t out = call_ext_1(l, "cfrt_vec_create", emit_i64(0));
        unsigned out_slot = new_slot(l->core);
        emit_node(OP_FFLOP_WR, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)out_slot);
        PyLocal *var = get_or_add_local(l, e->name, PYV_INT);
        uint32_t head = cf_new_label(0);
        uint32_t cont = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        if (e->b->kind == PY_EXPR_CALL && e->b->a && e->b->a->kind == PY_EXPR_IDENT &&
            !strcmp(e->b->a->name, "range") && e->b->arg_count >= 1) {
            uint16_t start = e->b->arg_count == 1 ? emit_i64(0) : lower_expr(l, e->b->args[0]).wire;
            uint16_t stop = e->b->arg_count == 1 ? lower_expr(l, e->b->args[0]).wire : lower_expr(l, e->b->args[1]).wire;
            uint16_t step = e->b->arg_count == 3 ? lower_expr(l, e->b->args[2]).wire : emit_i64(1);
            unsigned stop_slot = new_slot(l->core);
            unsigned step_slot = new_slot(l->core);
            write_local_val(l, var, start);
            emit_node(OP_FFLOP_WR, 0, 0, stop, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
            emit_node(OP_FFLOP_WR, 0, 0, step, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);
            unsigned epoch = numeric_epoch(l);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            uint16_t cur = read_local_val(l, var);
            uint16_t stp = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
            emit_node(OP_BRZ, 0, 0, integer_cmp(l, PY_TOK_LT, cur, stp), WIRE_NONE, WIRE_NONE, (int32_t)end);
            if (e->c) {
                emit_node(OP_BRZ, 0, 0, lower_bool_expr(l, e->c), WIRE_NONE, WIRE_NONE, (int32_t)cont);
            }
            uint16_t elem = lower_expr(l, e->a).wire;
            uint16_t ow = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)out_slot);
            (void)call_ext_2(l, "cfrt_vec_push", ow, elem);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
            uint16_t c2 = read_local_val(l, var);
            uint16_t inc = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);
            write_local_val(l, var, integer_op(l, PY_TOK_PLUS, c2, inc, NULL));
            collect_numbers(l, epoch, -1);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        } else {
            PyVal seq = lower_expr(l, e->b);
            unsigned seq_slot = new_slot(l->core);
            unsigned idx_slot = new_slot(l->core);
            unsigned len_slot = new_slot(l->core);
            emit_node(OP_FFLOP_WR, 0, 0, seq.wire, WIRE_NONE, WIRE_NONE, (int32_t)seq_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            emit_node(OP_FFLOP_WR, 0, 0, call_ext_1(l, "cfrt_vec_len", seq.wire), WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            unsigned epoch = numeric_epoch(l);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            uint16_t cl = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cl), WIRE_NONE, WIRE_NONE, (int32_t)end);
            uint16_t sq = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)seq_slot);
            write_local_val(l, var, call_ext_2(l, "cfrt_vec_get", sq, ci));
            if (e->c) {
                emit_node(OP_BRZ, 0, 0, lower_bool_expr(l, e->c), WIRE_NONE, WIRE_NONE, (int32_t)cont);
            }
            uint16_t elem = lower_expr(l, e->a).wire;
            uint16_t ow = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)out_slot);
            (void)call_ext_2(l, "cfrt_vec_push", ow, elem);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
            uint16_t ci2 = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci2, emit_i64(1), WIRE_NONE, 0),
                      WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            collect_numbers(l, epoch, -1);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        }
        return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)out_slot), PYV_LIST};
    }
    /* AUDIT[BLACK] PY-02 (verified): untagged 64-bit slots erase container/attr/param types to PYV_INT */
    case PY_EXPR_INDEX: {
        PyVal base = lower_expr(l, e->a);
        PyVal idx = lower_expr(l, e->b);
        if (base.kind == PYV_DICT) {
            uint16_t args[4] = {base.wire, idx.wire, emit_i64(idx.kind == PYV_STR ? 1 : 0), emit_i64(0)};
            return (PyVal){call_ext_n(l, "cfrt_dict_get", 4, args), PYV_INT};
        }
        uint16_t len = call_ext_1(l, "cfrt_vec_len", base.wire);
        uint16_t is_neg = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx.wire, emit_i64(0), WIRE_NONE, 0);
        uint16_t adj = emit_node(OP_ADD, FLAG_PURE, 0, idx.wire, len, WIRE_NONE, 0);
        uint16_t norm = emit_node(OP_MUX, FLAG_PURE, 0, adj, idx.wire, is_neg, 0);
        return (PyVal){call_ext_2(l, "cfrt_vec_get", base.wire, norm), PYV_INT};
    }
    case PY_EXPR_SLICE: {
        PyVal base = lower_expr(l, e->a);
        if (base.kind == PYV_STR) {
            uint16_t len = call_ext_1(l, "cfrt_so_len", base.wire);
            uint16_t start = e->b ? lower_expr(l, e->b).wire : emit_i64(0);
            uint16_t stop = e->c ? lower_expr(l, e->c).wire : len;
            return (PyVal){call_ext_3(l, "cfrt_so_slice", base.wire, start, stop), PYV_STR};
        }
        uint16_t len = call_ext_1(l, "cfrt_vec_len", base.wire);
        uint16_t step = (e->arg_count > 0 && e->args[0]) ? lower_expr(l, e->args[0]).wire : emit_i64(1);
        uint16_t start = e->b ? lower_expr(l, e->b).wire : emit_i64(0);
        uint16_t stop = e->c ? lower_expr(l, e->c).wire : len;
        uint16_t args[4] = {base.wire, start, stop, step};
        return (PyVal){call_ext_n(l, "cfrt_vec_slice", 4, args), PYV_LIST};
    }
    case PY_EXPR_LAMBDA:
        return create_closure_for_fn(l, NULL, "lambda", (PyExpr *)e);
    case PY_EXPR_YIELD: {
        uint16_t val = e->a ? lower_expr(l, e->a).wire : emit_i64(0);
        if (l->in_generator) {
            uint16_t st = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->gen_state_slot);
            uint16_t fb = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->gen_fiber_slot);
            store_slot_i64(st, 8, val);
            (void)call_ext_1(l, "cfrt_fiber_yield", fb);
        }
        return (PyVal){val, PYV_INT};
    }
    case PY_EXPR_IDENT: {
        if (!strcmp(e->name, "__name__")) {
            const char *nm = l->mod->is_root ? "__main__" : l->mod->mod_name;
            return (PyVal){emit_str_addr(nm, strlen(nm)), PYV_STR};
        }
        const char *msym = NULL;
        if (is_imported_from(l->mod, e->name, "math", &msym)) {
            double cval = 0.0;
            if (lookup_math_const(msym, &cval))
                return (PyVal){emit_f64(cval), PYV_FLOAT};
        }
        PyLocal *loc = find_local(l, e->name);
        if (loc) return (PyVal){read_local_val(l, loc), loc->kind};
        PyGlobalEntry *gl = find_global(l, l->mod, e->name);
        if (gl) return (PyVal){load_global_ptr(gl->global_off), gl->kind};
        int cidx = find_class_idx(l, l->mod, e->name);
        if (cidx >= 0) return (PyVal){load_global_ptr(l->classes[cidx].global_off), PYV_CLASS};
        cf_micro_diag_error_at(e->line, e->col, "python: undefined variable '%s'", e->name);
        return (PyVal){emit_i64(0), PYV_NONE};
    }
    case PY_EXPR_ATTR: {
        if (e->a && e->a->kind == PY_EXPR_IDENT && is_mod_alias_for(l->mod, e->a->name, "math")) {
            double cval = 0.0;
            if (lookup_math_const(e->name, &cval))
                return (PyVal){emit_f64(cval), PYV_FLOAT};
        }
        if (e->a && e->a->kind == PY_EXPR_IDENT && is_mod_alias_for(l->mod, e->a->name, "sys")) {
            if (!strcmp(e->name, "platform"))
#if defined(__APPLE__)
                return (PyVal){emit_str_addr("darwin", 6), PYV_STR};
#elif defined(_WIN32)
                return (PyVal){emit_str_addr("win32", 5), PYV_STR};
#else
                return (PyVal){emit_str_addr("linux", 5), PYV_STR};
#endif
            if (!strcmp(e->name, "version"))
                return (PyVal){emit_str_addr("3.12 (cfabric direct-ir)", 24), PYV_STR};
            if (!strcmp(e->name, "maxsize"))
                return (PyVal){emit_i64(9223372036854775807LL), PYV_INT};
        }
        if (e->a && e->a->kind == PY_EXPR_IDENT && is_mod_alias_for(l->mod, e->a->name, "string")) {
            if (!strcmp(e->name, "digits"))
                return (PyVal){emit_str_addr("0123456789", 10), PYV_STR};
            if (!strcmp(e->name, "hexdigits"))
                return (PyVal){emit_str_addr("0123456789abcdefABCDEF", 22), PYV_STR};
            if (!strcmp(e->name, "ascii_lowercase"))
                return (PyVal){emit_str_addr("abcdefghijklmnopqrstuvwxyz", 26), PYV_STR};
            if (!strcmp(e->name, "ascii_uppercase"))
                return (PyVal){emit_str_addr("ABCDEFGHIJKLMNOPQRSTUVWXYZ", 26), PYV_STR};
            if (!strcmp(e->name, "ascii_letters"))
                return (PyVal){emit_str_addr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ", 52), PYV_STR};
        }
        PyVal obj = lower_expr(l, e->a);
        if (!strcmp(e->name, "__name__") && obj.kind == PYV_CLASS)
            return (PyVal){call_ext_1(l, "cfrt_class_name", obj.wire), PYV_STR};
        if (!strcmp(e->name, "__class__") && obj.kind == PYV_OBJ)
            return (PyVal){call_ext_1(l, "cfrt_obj_class", obj.wire), PYV_CLASS};
        /* AUDIT[BLACK] PY-04 (source): global name-only @property lookup causes cross-class SIGSEGV */
        if (obj.kind == PYV_OBJ && (method_dec_flags(l, -1, e->name) & PY_DEC_PROPERTY)) {
            PyFnEntry *fe = find_method_entry(l, -1, e->name);
            uint16_t fn = call_ext_2(l, "cfrt_obj_get_attr", obj.wire, emit_str_addr(e->name, strlen(e->name)));
            uint16_t args[1] = {obj.wire};
            PyValKind rk = (fe && stmt_returns_str(fe->def)) ? PYV_STR : PYV_INT;
            return (PyVal){call_ind(l, fn, 1, args), rk};
        }
        uint16_t key = emit_str_addr(e->name, strlen(e->name));
        return (PyVal){call_ext_2(l, "cfrt_obj_get_attr", obj.wire, key), PYV_INT};
    }
    case PY_EXPR_UNARY: {
        PyVal v = lower_expr(l, e->a);
        if (e->op == PY_TOK_MINUS) {
            if (v.kind == PYV_FLOAT)
                return (PyVal){emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, v.wire, WIRE_NONE, WIRE_NONE, 0), PYV_FLOAT};
            return (PyVal){integer_op(l, PY_TOK_MINUS, emit_i64(0), v.wire, NULL), PYV_INT};
        }
        if (e->op == PY_TOK_PLUS)
            return v;
        if (e->op == PY_TOK_TILDE)
            return (PyVal){integer_op(l, PY_TOK_CARET, v.wire, emit_i64(-1), NULL), PYV_INT};
        if (e->op == PY_TOK_KW_NOT)
            return (PyVal){emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, numeric_truth(l, v), emit_i64(0), WIRE_NONE, 0), PYV_BOOL};
        return v;
    }
    case PY_EXPR_BIN: {
        PyVal a = lower_expr(l, e->a);
        PyVal b = lower_expr(l, e->b);
        if (a.kind == PYV_OBJ) {
            const char *dunder = NULL;
            if (e->op == PY_TOK_PLUS)  dunder = "__add__";
            if (e->op == PY_TOK_MINUS) dunder = "__sub__";
            if (e->op == PY_TOK_STAR)  dunder = "__mul__";
            if (dunder) {
                uint16_t fn = call_ext_2(l, "cfrt_obj_get_attr", a.wire, emit_str_addr(dunder, strlen(dunder)));
                uint16_t args[2] = {a.wire, b.wire};
                return (PyVal){call_ind(l, fn, 2, args), PYV_INT};
            }
        }
        if (a.kind == PYV_STR && b.kind == PYV_STR && e->op == PY_TOK_PLUS)
            return (PyVal){call_ext_2(l, "cfrt_so_concat", a.wire, b.wire), PYV_STR};
        if (a.kind == PYV_STR && b.kind == PYV_INT && e->op == PY_TOK_STAR)
            return (PyVal){call_ext_2(l, "cfrt_so_repeat", a.wire, b.wire), PYV_STR};
        if (l->bigint && e->op == PY_TOK_SLASH && a.kind == PYV_INT && b.kind == PYV_INT)
            return (PyVal){integer_ratio(l, a.wire, b.wire), PYV_FLOAT};
        if (e->op == PY_TOK_SLASH || a.kind == PYV_FLOAT || b.kind == PYV_FLOAT) {
            uint16_t fa = ensure_f64(l, a);
            uint16_t fb = ensure_f64(l, b);
            if (e->op == PY_TOK_STAR) {
                if (e->a->kind == PY_EXPR_FLOAT && e->a->float_val == 2.0)
                    return (PyVal){emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0, fb, fb, WIRE_NONE, 0), PYV_FLOAT};
                if (e->b->kind == PY_EXPR_FLOAT && e->b->float_val == 2.0)
                    return (PyVal){emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0, fa, fa, WIRE_NONE, 0), PYV_FLOAT};
                if (e->a->kind == PY_EXPR_FLOAT && e->a->float_val == 1.0)
                    return (PyVal){fb, PYV_FLOAT};
                if (e->b->kind == PY_EXPR_FLOAT && e->b->float_val == 1.0)
                    return (PyVal){fa, PYV_FLOAT};
            }
            if ((e->op == PY_TOK_SLASH || e->op == PY_TOK_DBLSLASH) &&
                e->b->kind == PY_EXPR_FLOAT && e->b->float_val == 2.0) {
                return (PyVal){emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, fa, emit_f64(0.5), WIRE_NONE, 0), PYV_FLOAT};
            }
            uint8_t fop = OP_FADD;
            switch (e->op) {
            case PY_TOK_PLUS:  fop = OP_FADD; break;
            case PY_TOK_MINUS: fop = OP_FSUB; break;
            case PY_TOK_STAR:  fop = OP_FMUL; break;
            case PY_TOK_SLASH:
            /* AUDIT[RED] PY-11 (verified): float // emits OP_FDIV (7.0//2.0==3.5); % uses C fmod */
            case PY_TOK_DBLSLASH: fop = OP_FDIV; break;
            case PY_TOK_DBLSTAR: return (PyVal){call_libm_2(l, "pow", fa, fb), PYV_FLOAT};
            case PY_TOK_PERCENT: return (PyVal){call_libm_2(l, "fmod", fa, fb), PYV_FLOAT};
            default: fop = OP_FADD; break;
            }
            return (PyVal){emit_node(fop, FLAG_PURE | FLAG_FLOAT, 0, fa, fb, WIRE_NONE, 0), PYV_FLOAT};
        }
        return (PyVal){integer_op(l, e->op, a.wire, b.wire, e->b), PYV_INT};
    }
    case PY_EXPR_CMP: {
        if (e->a->kind == PY_EXPR_IDENT && !strcmp(e->a->name, "__name__") &&
            e->b->kind == PY_EXPR_STR && !strcmp(e->b->str_val, "__main__")) {
            int eq = l->mod->is_root ? 1 : 0;
            if (e->op == PY_TOK_NEQ) eq = !eq;
            return (PyVal){emit_i64(eq), PYV_BOOL};
        }
        PyVal a = lower_expr(l, e->a);
        PyVal b = lower_expr(l, e->b);
        if (e->op == PY_TOK_KW_IN) {
            if (b.kind == PYV_STR && a.kind == PYV_STR) {
                uint16_t pos = call_ext_2(l, "cfrt_so_find", b.wire, a.wire);
                return (PyVal){emit_cmp_op(PY_TOK_GE, pos, emit_i64(0)), PYV_BOOL};
            }
            if (b.kind == PYV_DICT) {
                uint16_t args[3] = {b.wire, a.wire, emit_i64(a.kind == PYV_STR ? 1 : 0)};
                return (PyVal){call_ext_n(l, "cfrt_dict_has", 3, args), PYV_BOOL};
            }
            /* Linear membership scan over list (cfrt_vec_*) */
            unsigned res_slot = new_slot(l->core);
            unsigned idx_slot = new_slot(l->core);
            unsigned len_slot = new_slot(l->core);
            unsigned vec_slot = new_slot(l->core);
            unsigned key_slot = new_slot(l->core);
            emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)res_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            emit_node(OP_FFLOP_WR, 0, 0, call_ext_1(l, "cfrt_vec_len", b.wire), WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            emit_node(OP_FFLOP_WR, 0, 0, b.wire, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot);
            emit_node(OP_FFLOP_WR, 0, 0, a.wire, WIRE_NONE, WIRE_NONE, (int32_t)key_slot);
            uint32_t head = cf_new_label(0);
            uint32_t next = cf_new_label(0);
            uint32_t end = cf_new_label(0);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            uint16_t cl = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cl), WIRE_NONE, WIRE_NONE, (int32_t)end);
            uint16_t elem = call_ext_2(l, "cfrt_vec_get",
                                       emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot), ci);
            uint16_t kv = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)key_slot);
            emit_node(OP_BRZ, 0, 0, integer_cmp(l, PY_TOK_EQEQ, elem, kv), WIRE_NONE, WIRE_NONE, (int32_t)next);
            emit_node(OP_FFLOP_WR, 0, 0, emit_i64(1), WIRE_NONE, WIRE_NONE, (int32_t)res_slot);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0),
                      WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
            return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)res_slot), PYV_BOOL};
        }
        if (a.kind == PYV_OBJ) {
            const char *dunder = NULL;
            if (e->op == PY_TOK_EQEQ) dunder = "__eq__";
            if (e->op == PY_TOK_LT)   dunder = "__lt__";
            if (dunder) {
                uint16_t fn = call_ext_2(l, "cfrt_obj_get_attr", a.wire, emit_str_addr(dunder, strlen(dunder)));
                uint16_t args[2] = {a.wire, b.wire};
                return (PyVal){call_ind(l, fn, 2, args), PYV_BOOL};
            }
        }
        if ((a.kind == PYV_STR || b.kind == PYV_STR) && (e->op == PY_TOK_EQEQ || e->op == PY_TOK_NEQ)) {
            uint16_t eq = call_ext_2(l, "cfrt_so_eq", a.wire, b.wire);
            if (e->op == PY_TOK_NEQ)
                eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, eq, emit_i64(0), WIRE_NONE, 0);
            return (PyVal){eq, PYV_BOOL};
        }
        if (l->bigint && ((a.kind == PYV_INT && b.kind == PYV_FLOAT) ||
                          (b.kind == PYV_INT && a.kind == PYV_FLOAT)))
            return (PyVal){compare_integer_float(l, a, b, e->op), PYV_BOOL};
        if (a.kind == PYV_FLOAT || b.kind == PYV_FLOAT) {
            uint8_t cc = CC_EQ;
            switch (e->op) {
            case PY_TOK_EQEQ: cc = CC_EQ; break;
            case PY_TOK_NEQ:  cc = CC_NE; break;
            case PY_TOK_LT:   cc = CC_LT; break;
            case PY_TOK_LE:   cc = CC_LE; break;
            case PY_TOK_GT:   cc = CC_GT; break;
            case PY_TOK_GE:   cc = CC_GE; break;
            default: break;
            }
            return (PyVal){emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, cc,
                                     ensure_f64(l, a), ensure_f64(l, b), WIRE_NONE, 0), PYV_BOOL};
        }
        return (PyVal){integer_cmp(l, e->op, a.wire, b.wire), PYV_BOOL};
    }
    case PY_EXPR_BOOLOP: {
        unsigned slot = new_slot(l->core);
        uint32_t lbl_end = cf_new_label(0);
        PyVal av = lower_expr(l, e->a);
        emit_node(OP_FFLOP_WR, (av.kind == PYV_FLOAT) ? FLAG_FLOAT : 0, 0,
                  av.wire, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        uint16_t truth = (av.kind == PYV_STR) ? call_ext_1(l, "cfrt_so_len", av.wire)
                       : (av.kind == PYV_LIST) ? call_ext_1(l, "cfrt_vec_len", av.wire)
                       : (av.kind == PYV_DICT) ? call_ext_1(l, "cfrt_dict_len", av.wire)
                       : numeric_truth(l, av);
        if (e->op == PY_TOK_KW_AND)
            emit_node(OP_BRZ, 0, 0, truth, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        else
            emit_node(OP_BRNZ, 0, 0, truth, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        PyVal bv = lower_expr(l, e->b);
        emit_node(OP_FFLOP_WR, (bv.kind == PYV_FLOAT) ? FLAG_FLOAT : 0, 0,
                  bv.wire, WIRE_NONE, WIRE_NONE, (int32_t)slot);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        PyValKind rk = (av.kind == bv.kind) ? av.kind : PYV_INT;
        return (PyVal){emit_node(OP_FFLOP_RD, (rk == PYV_FLOAT) ? FLAG_FLOAT : 0, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot), rk};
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
        /* Builtins */
        if (e->a->kind == PY_EXPR_IDENT) {
            const char *name = e->a->name;
            const PyStmt *native_decl = find_native_decl(l->mod, name);
            if (native_decl) return lower_native_decl(l, native_decl, e);
            if (!strcmp(name, "print")) return lower_print_call(l, e);
            if (!strcmp(name, "input")) return lower_input(l, e);
            if (!strcmp(name, "min") && e->arg_count == 2) {
                uint16_t a = lower_expr(l, e->args[0]).wire;
                uint16_t b = lower_expr(l, e->args[1]).wire;
                return (PyVal){emit_node(OP_MUX, FLAG_PURE, 0, a, b, integer_cmp(l, PY_TOK_LT, a, b), 0), PYV_INT};
            }
            if (!strcmp(name, "max") && e->arg_count == 2) {
                uint16_t a = lower_expr(l, e->args[0]).wire;
                uint16_t b = lower_expr(l, e->args[1]).wire;
                return (PyVal){emit_node(OP_MUX, FLAG_PURE, 0, a, b, integer_cmp(l, PY_TOK_GT, a, b), 0), PYV_INT};
            }
            if (!strcmp(name, "sum") && e->arg_count == 1) {
                uint16_t vec = lower_expr(l, e->args[0]).wire;
                unsigned vs = new_slot(l->core), is = new_slot(l->core), ls = new_slot(l->core), accs = new_slot(l->core);
                emit_node(OP_FFLOP_WR, 0, 0, vec, WIRE_NONE, WIRE_NONE, (int32_t)vs);
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_FFLOP_WR, 0, 0, call_ext_1(l, "cfrt_vec_len", vec), WIRE_NONE, WIRE_NONE, (int32_t)ls);
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)accs);
                unsigned epoch = numeric_epoch(l);
                uint32_t head = cf_new_label(0), end = cf_new_label(0);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint16_t cl = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ls);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cl), WIRE_NONE, WIRE_NONE, (int32_t)end);
                uint16_t el = call_ext_2(l, "cfrt_vec_get",
                                         emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vs), ci);
                uint16_t cur = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)accs);
                emit_node(OP_FFLOP_WR, 0, 0, integer_op(l, PY_TOK_PLUS, cur, el, NULL),
                          WIRE_NONE, WIRE_NONE, (int32_t)accs);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0),
                          WIRE_NONE, WIRE_NONE, (int32_t)is);
                collect_numbers(l, epoch, accs);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
                return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)accs), PYV_INT};
            }
            if (!strcmp(name, "list") && e->arg_count == 0) {
                return (PyVal){call_ext_n(l, "cfrt_vec_new", 0, NULL), PYV_LIST};
            }
            if (!strcmp(name, "dict") && e->arg_count == 0) {
                return (PyVal){call_ext_n(l, "cfrt_dict_new", 0, NULL), PYV_DICT};
            }
            if (!strcmp(name, "set") && e->arg_count == 0) {
                return (PyVal){call_ext_n(l, "cfrt_dict_new", 0, NULL), PYV_DICT};
            }
            if (!strcmp(name, "pow") && e->arg_count == 2) {
                PyVal a = lower_expr(l, e->args[0]);
                PyVal b = lower_expr(l, e->args[1]);
                if (l->bigint && a.kind == PYV_INT && b.kind == PYV_INT)
                    return (PyVal){integer_op(l, PY_TOK_DBLSTAR, a.wire, b.wire, NULL), PYV_INT};
                uint16_t res = call_libm_2(l, "pow", ensure_f64(l, a), ensure_f64(l, b));
                if (a.kind == PYV_FLOAT || b.kind == PYV_FLOAT)
                    return (PyVal){res, PYV_FLOAT};
                return (PyVal){emit_node(OP_FTOI, FLAG_PURE, 0, res, WIRE_NONE, WIRE_NONE, 0), PYV_INT};
            }
            if (!strcmp(name, "repr") && e->arg_count == 1) {
                PyVal a = lower_expr(l, e->args[0]);
                if (a.kind == PYV_STR) return (PyVal){call_ext_1(l, "cfrt_json_quote", a.wire), PYV_STR};
                if (a.kind == PYV_BOOL) {
                    unsigned slot = new_slot(l->core);
                    uint32_t lf = cf_new_label(0), le = cf_new_label(0);
                    emit_node(OP_BRZ, 0, 0, a.wire, WIRE_NONE, WIRE_NONE, (int32_t)lf);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_str_addr("True", 4), WIRE_NONE, WIRE_NONE, (int32_t)slot);
                    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)le);
                    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lf);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_str_addr("False", 5), WIRE_NONE, WIRE_NONE, (int32_t)slot);
                    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)le);
                    return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot), PYV_STR};
                }
                if (a.kind == PYV_FLOAT) return (PyVal){call_ext_1(l, l->bigint ? "cfrt_bigint_text" : "cfrt_so_from_i64", integer_from_float(l, a.wire)), PYV_STR};
                return (PyVal){call_ext_1(l, l->bigint ? "cfrt_bigint_text" : "cfrt_so_from_i64", a.wire), PYV_STR};
            }
            if (!strcmp(name, "abs") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                if (v.kind == PYV_FLOAT)
                    return (PyVal){emit_node(OP_FABS, FLAG_PURE | FLAG_FLOAT, 0, v.wire, WIRE_NONE, WIRE_NONE, 0), PYV_FLOAT};
                if (l->bigint)
                    return (PyVal){call_ext_3(l, "cfrt_bigint_op", emit_i64('A'), v.wire, emit_i64(0)), PYV_INT};
                uint16_t neg = emit_node(OP_SUB, FLAG_PURE, 0, emit_i64(0), v.wire, WIRE_NONE, 0);
                uint16_t is_neg = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, v.wire, emit_i64(0), WIRE_NONE, 0);
                return (PyVal){emit_node(OP_MUX, FLAG_PURE, 0, neg, v.wire, is_neg, 0), PYV_INT};
            }
            if (!strcmp(name, "float") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                return (PyVal){ensure_f64(l, v), PYV_FLOAT};
            }
            if (!strcmp(name, "int") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                if (v.kind == PYV_FLOAT)
                    return (PyVal){integer_from_float(l, v.wire), PYV_INT};
                if (v.kind == PYV_STR)
                    return (PyVal){call_ext_1(l, l->bigint ? "cfrt_bigint_parse" : "atoll", v.wire), PYV_INT};
                if (l->bigint && v.kind == PYV_INT)
                    return (PyVal){call_ext_3(l, "cfrt_bigint_op", emit_i64('I'), v.wire, emit_i64(0)), PYV_INT};
                return (PyVal){v.wire, PYV_INT};
            }
            {
                const char *msym = NULL;
                PyVal mout;
                if (is_imported_from(l->mod, name, "math", &msym) && lower_math_fn(l, msym, e, &mout))
                    return mout;
            }
            if (!strcmp(name, "bool") && e->arg_count == 1) {
                uint16_t w = lower_bool_expr(l, e->args[0]);
                return (PyVal){emit_cmp_op(PY_TOK_NEQ, w, emit_i64(0)), PYV_BOOL};
            }
            if (!strcmp(name, "getattr") && (e->arg_count == 2 || e->arg_count == 3)) {
                uint16_t obj = lower_expr(l, e->args[0]).wire;
                uint16_t key = lower_expr(l, e->args[1]).wire;
                uint16_t val = call_ext_2(l, "cfrt_obj_get_attr", obj, key);
                if (e->arg_count == 3) {
                    uint16_t has = call_ext_2(l, "cfrt_obj_has_attr", obj, key);
                    uint16_t def = lower_expr(l, e->args[2]).wire;
                    val = emit_node(OP_MUX, FLAG_PURE, 0, val, def, has, 0);
                }
                return (PyVal){val, PYV_INT};
            }
            if (!strcmp(name, "setattr") && e->arg_count == 3) {
                uint16_t obj = lower_expr(l, e->args[0]).wire;
                uint16_t key = lower_expr(l, e->args[1]).wire;
                uint16_t val = lower_expr(l, e->args[2]).wire;
                (void)call_ext_3(l, "cfrt_obj_set_attr", obj, key, val);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
            if (!strcmp(name, "hasattr") && e->arg_count == 2) {
                uint16_t obj = lower_expr(l, e->args[0]).wire;
                uint16_t key = lower_expr(l, e->args[1]).wire;
                return (PyVal){call_ext_2(l, "cfrt_obj_has_attr", obj, key), PYV_BOOL};
            }
            if (!strcmp(name, "delattr") && e->arg_count == 2) {
                uint16_t obj = lower_expr(l, e->args[0]).wire;
                uint16_t key = lower_expr(l, e->args[1]).wire;
                (void)call_ext_2(l, "cfrt_obj_del_attr", obj, key);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
            if (!strcmp(name, "issubclass") && e->arg_count == 2) {
                uint16_t cls = lower_expr(l, e->args[0]).wire;
                uint16_t base = lower_expr(l, e->args[1]).wire;
                return (PyVal){call_ext_2(l, "cfrt_class_issubclass", cls, base), PYV_BOOL};
            }
            if (!strcmp(name, "isinstance") && e->arg_count == 2) {
                PyVal ov = lower_expr(l, e->args[0]);
                if (e->args[1]->kind == PY_EXPR_IDENT) {
                    const char *tn = e->args[1]->name;
                    if (l->bigint && ov.kind == PYV_INT && (!strcmp(tn, "int") || !strcmp(tn, "float"))) {
                        uint16_t fp = call_ext_3(l, "cfrt_bigint_op", emit_i64('T'), ov.wire, emit_i64(0));
                        return (PyVal){emit_cmp_op(PY_TOK_EQEQ, fp, emit_i64(!strcmp(tn, "float"))), PYV_BOOL};
                    }
                    if (!strcmp(tn, "int"))
                        return (PyVal){emit_i64(ov.kind == PYV_INT || ov.kind == PYV_BOOL ? 1 : 0), PYV_BOOL};
                    if (!strcmp(tn, "float"))
                        return (PyVal){emit_i64(ov.kind == PYV_FLOAT ? 1 : 0), PYV_BOOL};
                    if (!strcmp(tn, "str"))
                        return (PyVal){emit_i64(ov.kind == PYV_STR ? 1 : 0), PYV_BOOL};
                    if (!strcmp(tn, "bool"))
                        return (PyVal){emit_i64(ov.kind == PYV_BOOL ? 1 : 0), PYV_BOOL};
                    if (!strcmp(tn, "list") || !strcmp(tn, "tuple"))
                        return (PyVal){emit_i64(ov.kind == PYV_LIST ? 1 : 0), PYV_BOOL};
                    if (!strcmp(tn, "dict"))
                        return (PyVal){emit_i64(ov.kind == PYV_DICT ? 1 : 0), PYV_BOOL};
                }
                uint16_t cls = lower_expr(l, e->args[1]).wire;
                return (PyVal){call_ext_2(l, "cfrt_obj_isinstance", ov.wire, cls), PYV_BOOL};
            }
            if (!strcmp(name, "str") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                if (v.kind == PYV_STR) return v;
                return (PyVal){call_ext_1(l, l->bigint ? "cfrt_bigint_text" : "cfrt_so_from_i64", v.wire), PYV_STR};
            }
            if (!strcmp(name, "open") && (e->arg_count == 1 || e->arg_count == 2)) {
                uint16_t path_w = lower_expr(l, e->args[0]).wire;
                uint16_t mode_w = e->arg_count == 2 ? lower_expr(l, e->args[1]).wire : emit_str_addr("r", 1);
                return (PyVal){call_ext_2(l, "fopen", path_w, mode_w), PYV_FILE};
            }
            if (!strcmp(name, "chr") && e->arg_count == 1)
                return (PyVal){call_ext_1(l, "cfrt_so_chr", lower_expr(l, e->args[0]).wire), PYV_STR};
            if (!strcmp(name, "ord") && e->arg_count == 1)
                return (PyVal){call_ext_1(l, "cfrt_so_ord", lower_expr(l, e->args[0]).wire), PYV_INT};
            if (!strcmp(name, "enumerate") && (e->arg_count == 1 || e->arg_count == 2)) {
                uint16_t seq = lower_expr(l, e->args[0]).wire;
                uint16_t start = e->arg_count == 2 ? lower_expr(l, e->args[1]).wire : emit_i64(0);
                uint16_t n = call_ext_1(l, "cfrt_vec_len", seq);
                uint16_t out = call_ext_1(l, "cfrt_vec_create", n);
                unsigned ss = new_slot(l->core), os = new_slot(l->core), ns = new_slot(l->core), is = new_slot(l->core), bs = new_slot(l->core);
                emit_node(OP_FFLOP_WR, 0, 0, seq, WIRE_NONE, WIRE_NONE, (int32_t)ss);
                emit_node(OP_FFLOP_WR, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)os);
                emit_node(OP_FFLOP_WR, 0, 0, n, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_FFLOP_WR, 0, 0, start, WIRE_NONE, WIRE_NONE, (int32_t)bs);
                uint32_t head = cf_new_label(0), end = cf_new_label(0);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint16_t cn = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cn), WIRE_NONE, WIRE_NONE, (int32_t)end);
                uint16_t pair = call_ext_1(l, "cfrt_vec_create", emit_i64(2));
                uint16_t base = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)bs);
                uint16_t idx_val = emit_node(OP_ADD, FLAG_PURE, 0, base, ci, WIRE_NONE, 0);
                (void)call_ext_2(l, "cfrt_vec_push", pair, idx_val);
                uint16_t item = call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ss), ci);
                (void)call_ext_2(l, "cfrt_vec_push", pair, item);
                (void)call_ext_2(l, "cfrt_vec_push", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), pair);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
                return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), PYV_LIST};
            }
            if (!strcmp(name, "zip") && e->arg_count == 2) {
                uint16_t a = lower_expr(l, e->args[0]).wire;
                uint16_t b = lower_expr(l, e->args[1]).wire;
                uint16_t la = call_ext_1(l, "cfrt_vec_len", a);
                uint16_t lb = call_ext_1(l, "cfrt_vec_len", b);
                uint16_t n = emit_node(OP_MUX, FLAG_PURE, 0, la, lb, emit_cmp_op(PY_TOK_LT, la, lb), 0);
                uint16_t out = call_ext_1(l, "cfrt_vec_create", n);
                unsigned as = new_slot(l->core), bs = new_slot(l->core), os = new_slot(l->core), ns = new_slot(l->core), is = new_slot(l->core);
                emit_node(OP_FFLOP_WR, 0, 0, a, WIRE_NONE, WIRE_NONE, (int32_t)as);
                emit_node(OP_FFLOP_WR, 0, 0, b, WIRE_NONE, WIRE_NONE, (int32_t)bs);
                emit_node(OP_FFLOP_WR, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)os);
                emit_node(OP_FFLOP_WR, 0, 0, n, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint32_t head = cf_new_label(0), end = cf_new_label(0);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint16_t cn = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cn), WIRE_NONE, WIRE_NONE, (int32_t)end);
                uint16_t pair = call_ext_1(l, "cfrt_vec_create", emit_i64(2));
                (void)call_ext_2(l, "cfrt_vec_push", pair,
                                 call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)as), ci));
                (void)call_ext_2(l, "cfrt_vec_push", pair,
                                 call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)bs), ci));
                (void)call_ext_2(l, "cfrt_vec_push", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), pair);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
                return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), PYV_LIST};
            }
            if (!strcmp(name, "sorted") && (e->arg_count == 1 || e->arg_count == 2)) {
                uint16_t src = lower_expr(l, e->args[0]).wire;
                bool rev = false;
                if (e->arg_count == 2 && e->arg_names && e->arg_names[1] && !strcmp(e->arg_names[1], "reverse")) {
                    if (e->args[1]->kind == PY_EXPR_BOOL && e->args[1]->int_val) rev = true;
                }
                uint16_t n = call_ext_1(l, "cfrt_vec_len", src);
                uint16_t out = call_ext_1(l, "cfrt_vec_create", n);
                unsigned ss = new_slot(l->core), os = new_slot(l->core), ns = new_slot(l->core), is = new_slot(l->core), js = new_slot(l->core), ks = new_slot(l->core);
                emit_node(OP_FFLOP_WR, 0, 0, src, WIRE_NONE, WIRE_NONE, (int32_t)ss);
                emit_node(OP_FFLOP_WR, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)os);
                emit_node(OP_FFLOP_WR, 0, 0, n, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                /* Copy src -> out */
                uint32_t c_head = cf_new_label(0), c_end = cf_new_label(0);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)c_head);
                uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint16_t cn = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cn), WIRE_NONE, WIRE_NONE, (int32_t)c_end);
                uint16_t cv = call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ss), ci);
                (void)call_ext_2(l, "cfrt_vec_push", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), cv);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)c_head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)c_end);
                /* In-place insertion sort on out */
                emit_node(OP_FFLOP_WR, 0, 0, emit_i64(1), WIRE_NONE, WIRE_NONE, (int32_t)is);
                uint32_t o_head = cf_new_label(0), o_end = cf_new_label(0), i_head = cf_new_label(0), i_end = cf_new_label(0);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)o_head);
                ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                cn = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cn), WIRE_NONE, WIRE_NONE, (int32_t)o_end);
                uint16_t key = call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), ci);
                emit_node(OP_FFLOP_WR, 0, 0, key, WIRE_NONE, WIRE_NONE, (int32_t)ks);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)js);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)i_head);
                uint16_t cj = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)js);
                emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_GE, cj, emit_i64(0)), WIRE_NONE, WIRE_NONE, (int32_t)i_end);
                uint16_t pv = call_ext_2(l, "cfrt_vec_get", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), cj);
                uint16_t kv = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ks);
                uint16_t cond = integer_cmp(l, rev ? PY_TOK_LT : PY_TOK_GT, pv, kv);
                emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)i_end);
                (void)call_ext_3(l, "cfrt_vec_set", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os),
                                 emit_node(OP_ADD, FLAG_PURE, 0, cj, emit_i64(1), WIRE_NONE, 0), pv);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, cj, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)js);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)i_head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)i_end);
                cj = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)js);
                (void)call_ext_3(l, "cfrt_vec_set", emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os),
                                 emit_node(OP_ADD, FLAG_PURE, 0, cj, emit_i64(1), WIRE_NONE, 0),
                                 emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ks));
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)o_head);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)o_end);
                return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)os), PYV_LIST};
            }
            if (!strcmp(name, "len") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                if (v.kind == PYV_STR)
                    return (PyVal){call_ext_1(l, "cfrt_so_len", v.wire), PYV_INT};
                if (v.kind == PYV_DICT)
                    return (PyVal){call_ext_1(l, "cfrt_dict_len", v.wire), PYV_INT};
                if (v.kind == PYV_OBJ) {
                    uint16_t fn = call_ext_2(l, "cfrt_obj_get_attr", v.wire, emit_str_addr("__len__", 7));
                    uint16_t a0[1] = {v.wire};
                    return (PyVal){call_ind(l, fn, 1, a0), PYV_INT};
                }
                return (PyVal){call_ext_1(l, "cfrt_vec_len", v.wire), PYV_INT};
            }
            if (!strcmp(name, "next") && e->arg_count == 1) {
                uint16_t st = lower_expr(l, e->args[0]).wire;
                uint16_t fb = load_slot_i64(st, 0);
                (void)call_ext_2(l, "cfrt_fiber_resume", fb, st);
                return (PyVal){load_slot_i64(st, 8), PYV_INT};
            }
            /* Local closure call */
            PyLocal *loc = find_local(l, name);
            if (loc && loc->kind == PYV_CLOSURE) {
                uint16_t cl = read_local_val(l, loc);
                return (PyVal){call_closure(l, cl, e), PYV_INT};
            }
            /* Class constructor call: Cls(args...) */
            int cidx = find_class_idx(l, l->mod, name);
            if (cidx >= 0) {
                uint16_t cls = load_global_ptr(l->classes[cidx].global_off);
                uint16_t obj = call_ext_1(l, "cfrt_obj_new", cls);
                uint16_t init_fn = call_ext_2(l, "cfrt_class_get_attr", cls, emit_str_addr("__init__", 8));
                uint32_t lbl_skip = cf_new_label(0);
                emit_node(OP_BRZ, 0, 0, init_fn, WIRE_NONE, WIRE_NONE, (int32_t)lbl_skip);
                uint16_t args[8];
                args[0] = obj;
                size_t n = e->arg_count < 7 ? e->arg_count : 7;
                for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, e->args[i]).wire;
                (void)call_ind(l, init_fn, (uint8_t)(n + 1), args);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_skip);
                return (PyVal){obj, PYV_OBJ};
            }
        }
        /* super().method(args...) */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_CALL &&
            e->a->a->a && e->a->a->a->kind == PY_EXPR_IDENT &&
            !strcmp(e->a->a->a->name, "super") && l->cur_class_idx >= 0) {
            uint16_t cls = load_global_ptr(l->classes[l->cur_class_idx].global_off);
            uint16_t base = call_ext_1(l, "cfrt_class_base", cls);
            uint16_t fn = call_ext_2(l, "cfrt_class_get_attr", base, emit_str_addr(e->a->name, strlen(e->a->name)));
            uint16_t self_w = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->cur_self_slot);
            uint16_t args[8];
            args[0] = self_w;
            size_t n = e->arg_count < 7 ? e->arg_count : 7;
            for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, e->args[i]).wire;
            return (PyVal){call_ind(l, fn, (uint8_t)(n + 1), args), PYV_INT};
        }
        /* Direct function / module.fn call (check before obj.method!) */
        PyFnEntry *target = resolve_call_target(l, e->a);
        if (target) {
            if (target->is_generator) {
                uint16_t st = call_ext_2(l, "calloc", emit_i64(8), emit_i64(8));
                for (size_t i = 0; i < target->arity && i < 6; i++) {
                    uint16_t av;
                    if (i < e->arg_count)
                        av = lower_expr(l, e->args[i]).wire;
                    else if (target->def->defaults && target->def->defaults[i])
                        av = lower_expr(l, target->def->defaults[i]).wire;
                    else
                        av = emit_i64(0);
                    store_slot_i64(st, (int64_t)((i + 2) * 8), av);
                }
                uint16_t entry_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                               (int32_t)target->core_id);
                uint16_t fb = call_ext_3(l, "cfrt_fiber_create", entry_ptr, st, emit_i64(65536));
                store_slot_i64(st, 0, fb);
                return (PyVal){st, PYV_GEN};
            }
            for (size_t i = 0; i < target->arity; i++) {
                PyVal avv = {WIRE_NONE, PYV_INT};
                bool found_kw = false;
                if (e->arg_names && target->def && target->def->params) {
                    const char *pname = target->def->params[i];
                    for (size_t ai = 0; ai < e->arg_count; ai++) {
                        if (e->arg_names[ai] && !strcmp(e->arg_names[ai], pname)) {
                            avv = lower_expr(l, e->args[ai]);
                            found_kw = true;
                            break;
                        }
                    }
                }
                if (!found_kw) {
                    if (i < e->arg_count && (!e->arg_names || !e->arg_names[i]))
                        avv = lower_expr(l, e->args[i]);
                    else if (target->def && target->def->defaults && target->def->defaults[i])
                        avv = lower_expr(l, target->def->defaults[i]);
                    else
                        cf_micro_diag_error_at(e->line, e->col, "python: '%s' expects %zu args, got %zu",
                                               target->name, target->arity, e->arg_count);
                }
                bool arg_fp = (target->def && i < 32 && (target->def->param_float_mask & (1u << i)));
                uint16_t av = arg_fp ? ensure_f64(l, avv) : avv.wire;
                uint16_t arg = emit_node(OP_ARG, arg_fp ? FLAG_FLOAT : 0, (uint8_t)i, av, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[arg].next = UINT16_MAX;
            }
            bool ret_fp = (target->def && target->def->ret_is_float) ||
                          (g_cf.cores[target->core_id].ret_type.base == TY_F64);
            uint16_t res = emit_node(OP_CORE_CALL, ret_fp ? FLAG_FLOAT : 0, (uint8_t)target->arity,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)target->core_id);
            if (ret_fp) cf_ir_set_node_bits(res, 64, false);
            l->core->has_calls = true;
            emit_check_exc(l);
            PyValKind rk = ret_fp ? PYV_FLOAT
                         : stmt_returns_closure(target->def) ? PYV_CLOSURE
                         : stmt_returns_str(target->def) ? PYV_STR : PYV_INT;
            return (PyVal){res, rk};
        }
        /* math.fn(...) */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "math")) {
            PyVal mout;
            if (lower_math_fn(l, e->a->name, e, &mout)) return mout;
        }
        /* re.match / re.search */
#if CF_RT_HTTP
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "cf_http")) {
            if (!strcmp(e->a->name, "app") && e->arg_count == 0) {
                int id = ensure_ext(l, "cfrt_http_app_new", 0, false, (CType){.base = TY_VOID, .ptr_depth = 1}, NULL);
                uint16_t res = emit_node(OP_EXTERN_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
                l->core->has_calls = true;
                return (PyVal){res, PYV_OBJ};
            }
            if (!strcmp(e->a->name, "route") && e->arg_count == 4) {
                uint16_t app = lower_expr(l, e->args[0]).wire;
                uint16_t method = lower_expr(l, e->args[1]).wire;
                uint16_t path = lower_expr(l, e->args[2]).wire;
                PyFnEntry *hf = resolve_call_target(l, e->args[3]);
                uint16_t fn_ptr = hf
                    ? emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hf->core_id)
                    : lower_expr(l, e->args[3]).wire;
                uint16_t args[4] = {app, method, path, fn_ptr};
                (void)call_ext_n(l, "cfrt_http_route", 4, args);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
            if (!strcmp(e->a->name, "route_match") && e->arg_count == 2) {
                uint16_t pat = lower_expr(l, e->args[0]).wire;
                uint16_t req = lower_expr(l, e->args[1]).wire;
                return (PyVal){call_ext_2(l, "cfrt_http_route_match", pat, req), PYV_INT};
            }
            if (!strcmp(e->a->name, "query_get") && e->arg_count == 2) {
                uint16_t path = lower_expr(l, e->args[0]).wire;
                uint16_t key = lower_expr(l, e->args[1]).wire;
                return (PyVal){call_ext_2(l, "cfrt_http_query_get", path, key), PYV_STR};
            }
            if (!strcmp(e->a->name, "dispatch") && e->arg_count == 4) {
                uint16_t args[4] = {
                    lower_expr(l, e->args[0]).wire,
                    lower_expr(l, e->args[1]).wire,
                    lower_expr(l, e->args[2]).wire,
                    lower_expr(l, e->args[3]).wire,
                };
                return (PyVal){call_ext_n(l, "cfrt_http_dispatch", 4, args), PYV_STR};
            }
            if (!strcmp(e->a->name, "serve") && (e->arg_count == 2 || e->arg_count == 3)) {
                uint16_t app = lower_expr(l, e->args[0]).wire;
                uint16_t port = lower_expr(l, e->args[1]).wire;
                uint16_t maxr = e->arg_count == 3 ? lower_expr(l, e->args[2]).wire : emit_i64(0);
                return (PyVal){call_ext_3(l, "cfrt_http_serve", app, port, maxr), PYV_INT};
            }
        }
#endif
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "asyncio")) {
            if (!strcmp(e->a->name, "run") && e->arg_count >= 1)
                return lower_expr(l, e->args[0]);
            if (!strcmp(e->a->name, "sleep"))
                return (PyVal){emit_i64(0), PYV_NONE};
        }
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "argparse")) {
            return (PyVal){emit_i64(0), PYV_OBJ};
        }
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "re")) {
            if (!strcmp(e->a->name, "compile") && e->arg_count >= 1) {
                PyRegex *r = compiled_regex(l, l->mod, e);
                if (r) return (PyVal){regex_address(r->source), PYV_STR};
                return lower_expr(l, e->args[0]);
            }
            if (e->arg_count == 2) {
                if (!strcmp(e->a->name, "match")) {
                    PyRegex *r = regex_plan(l, e->args[0], true);
                    if (r) return regex_test(l, r, WIRE_NONE, lower_expr(l, e->args[1]).wire);
                    return (PyVal){call_ext_2(l, "cfrt_re_match",
                                              lower_expr(l, e->args[0]).wire,
                                              lower_expr(l, e->args[1]).wire), PYV_BOOL};
                }
                if (!strcmp(e->a->name, "search"))
                    return (PyVal){call_ext_2(l, "cfrt_re_search",
                                              lower_expr(l, e->args[0]).wire,
                                              lower_expr(l, e->args[1]).wire), PYV_INT};
            }
        }
        /* json.dumps / json.get_str / json.get_i64 */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "json")) {
            if (!strcmp(e->a->name, "dumps") && e->arg_count == 1) {
                PyVal v = lower_expr(l, e->args[0]);
                if (v.kind == PYV_STR) return (PyVal){call_ext_1(l, "cfrt_json_quote", v.wire), PYV_STR};
                return (PyVal){call_ext_1(l, l->bigint ? "cfrt_bigint_text" : "cfrt_so_from_i64", v.wire), PYV_STR};
            }
            if (!strcmp(e->a->name, "get_str") && e->arg_count == 2)
                return (PyVal){call_ext_2(l, "cfrt_json_get_str",
                                          lower_expr(l, e->args[0]).wire,
                                          lower_expr(l, e->args[1]).wire), PYV_STR};
            if (!strcmp(e->a->name, "get_i64") && e->arg_count == 2)
                return (PyVal){call_ext_2(l, "cfrt_json_get_i64",
                                          lower_expr(l, e->args[0]).wire,
                                          lower_expr(l, e->args[1]).wire), PYV_INT};
        }
        /* hashlib.sha256_hex(s) / binascii.hexlify(s) */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "hashlib") &&
            (!strcmp(e->a->name, "sha256_hex") || !strcmp(e->a->name, "sha256")) &&
            e->arg_count == 1) {
            return (PyVal){call_ext_1(l, "cfrt_sha256_hex", lower_expr(l, e->args[0]).wire), PYV_STR};
        }
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "binascii") &&
            !strcmp(e->a->name, "hexlify") && e->arg_count == 1) {
            return (PyVal){call_ext_1(l, "cfrt_hex_encode", lower_expr(l, e->args[0]).wire), PYV_STR};
        }
        /* random.* */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "random")) {
            if (!strcmp(e->a->name, "seed") && e->arg_count == 1) {
                (void)call_ext_1(l, "cfrt_rng_seed", lower_expr(l, e->args[0]).wire);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
            if (!strcmp(e->a->name, "randint") && e->arg_count == 2) {
                return (PyVal){call_ext_2(l, "cfrt_rng_randint",
                                          lower_expr(l, e->args[0]).wire,
                                          lower_expr(l, e->args[1]).wire), PYV_INT};
            }
            if (!strcmp(e->a->name, "random") && e->arg_count == 0) {
                uint16_t raw = call_ext_2(l, "cfrt_rng_randint", emit_i64(0), emit_i64(999999999));
                uint16_t flt = emit_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, raw, WIRE_NONE, WIRE_NONE, 0);
                uint16_t scale = emit_f64(1000000000.0);
                return (PyVal){emit_node(OP_FDIV, FLAG_PURE | FLAG_FLOAT, 0, flt, scale, WIRE_NONE, 0), PYV_FLOAT};
            }
        }
        /* sys.exit(code) */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "sys") && !strcmp(e->a->name, "exit")) {
            CType p = {.base = TY_I32};
            int id = ensure_ext(l, "exit", 1, false, (CType){.base = TY_VOID}, &p);
            uint16_t code = e->arg_count > 0 ? lower_expr(l, e->args[0]).wire : emit_i64(0);
            uint16_t a0 = emit_node(OP_ARG, 0, 0, code, WIRE_NONE, WIRE_NONE, 4);
            g_cf.nodes[a0].next = UINT16_MAX;
            emit_node(OP_EXTERN_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
            l->core->has_calls = true;
            return (PyVal){emit_i64(0), PYV_NONE};
        }
        /* time.time() */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "time") && !strcmp(e->a->name, "time")) {
            uint16_t sec = call_ext_1(l, "time", emit_i64(0));
            return (PyVal){emit_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, sec, WIRE_NONE, WIRE_NONE, 0), PYV_FLOAT};
        }
        /* os.getenv(name[, default]) / os.remove(path) / os.rename(a, b) */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT &&
            is_mod_alias_for(l->mod, e->a->a->name, "os")) {
            if (!strcmp(e->a->name, "getenv") && e->arg_count >= 1) {
                uint16_t val = call_ext_1(l, "getenv", lower_expr(l, e->args[0]).wire);
                if (e->arg_count >= 2) {
                    uint16_t def = lower_expr(l, e->args[1]).wire;
                    uint16_t is_null = emit_cmp_op(PY_TOK_EQEQ, val, emit_i64(0));
                    val = emit_node(OP_MUX, FLAG_PURE, 0, def, val, is_null, 0);
                }
                return (PyVal){val, PYV_STR};
            }
            if (!strcmp(e->a->name, "remove") && e->arg_count == 1) {
                (void)call_ext_1(l, "remove", lower_expr(l, e->args[0]).wire);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
            if (!strcmp(e->a->name, "rename") && e->arg_count == 2) {
                (void)call_ext_2(l, "rename", lower_expr(l, e->args[0]).wire, lower_expr(l, e->args[1]).wire);
                return (PyVal){emit_i64(0), PYV_NONE};
            }
        }
        /* list methods: .append / .pop / .reverse / .clear / .extend */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a) {
            PyVal recv = lower_expr(l, e->a->a);
            if (recv.kind == PYV_LIST) {
                if (!strcmp(e->a->name, "append") && e->arg_count == 1) {
                    (void)call_ext_2(l, "cfrt_vec_push", recv.wire, lower_expr(l, e->args[0]).wire);
                    return (PyVal){emit_i64(0), PYV_NONE};
                }
                if (!strcmp(e->a->name, "pop") && e->arg_count == 0)
                    return (PyVal){call_ext_1(l, "cfrt_vec_pop", recv.wire), PYV_INT};
                if (!strcmp(e->a->name, "reverse") && e->arg_count == 0) {
                    (void)call_ext_1(l, "cfrt_vec_reverse", recv.wire);
                    return (PyVal){emit_i64(0), PYV_NONE};
                }
                if (!strcmp(e->a->name, "clear") && e->arg_count == 0) {
                    (void)call_ext_1(l, "cfrt_vec_clear", recv.wire);
                    return (PyVal){emit_i64(0), PYV_NONE};
                }
                if (!strcmp(e->a->name, "extend") && e->arg_count == 1) {
                    (void)call_ext_2(l, "cfrt_vec_extend", recv.wire, lower_expr(l, e->args[0]).wire);
                    return (PyVal){emit_i64(0), PYV_NONE};
                }
            }
            if (recv.kind == PYV_FILE) {
                if (!strcmp(e->a->name, "write") && e->arg_count == 1) {
                    uint16_t s = lower_expr(l, e->args[0]).wire;
                    uint16_t n = call_ext_1(l, "cfrt_so_len", s);
                    uint16_t args[4] = {s, emit_i64(1), n, recv.wire};
                    return (PyVal){call_ext_n(l, "fwrite", 4, args), PYV_INT};
                }
                if (!strcmp(e->a->name, "read") && e->arg_count == 0) {
                    uint16_t buf = call_ext_2(l, "calloc", emit_i64(4096), emit_i64(1));
                    uint16_t args[4] = {buf, emit_i64(1), emit_i64(4095), recv.wire};
                    (void)call_ext_n(l, "fread", 4, args);
                    return (PyVal){buf, PYV_STR};
                }
                if (!strcmp(e->a->name, "close") && e->arg_count == 0)
                    return (PyVal){call_ext_1(l, "fclose", recv.wire), PYV_INT};
            }
            if (recv.kind == PYV_STR) {
                const char *mn = e->a->name;
                if (!strcmp(mn, "upper") && e->arg_count == 0)
                    return (PyVal){call_ext_1(l, "cfrt_so_upper", recv.wire), PYV_STR};
                if (!strcmp(mn, "lower") && e->arg_count == 0)
                    return (PyVal){call_ext_1(l, "cfrt_so_lower", recv.wire), PYV_STR};
                if (!strcmp(mn, "strip") && e->arg_count == 0)
                    return (PyVal){call_ext_1(l, "cfrt_so_strip", recv.wire), PYV_STR};
                if (!strcmp(mn, "startswith") && e->arg_count == 1)
                    return (PyVal){call_ext_2(l, "cfrt_so_startswith", recv.wire, lower_expr(l, e->args[0]).wire), PYV_BOOL};
                if (!strcmp(mn, "endswith") && e->arg_count == 1)
                    return (PyVal){call_ext_2(l, "cfrt_so_endswith", recv.wire, lower_expr(l, e->args[0]).wire), PYV_BOOL};
                if (!strcmp(mn, "find") && e->arg_count == 1)
                    return (PyVal){call_ext_2(l, "cfrt_so_find", recv.wire, lower_expr(l, e->args[0]).wire), PYV_INT};
                if (!strcmp(mn, "replace") && e->arg_count == 2)
                    return (PyVal){call_ext_3(l, "cfrt_so_replace", recv.wire,
                                              lower_expr(l, e->args[0]).wire,
                                              lower_expr(l, e->args[1]).wire), PYV_STR};
                if (!strcmp(mn, "search") && e->arg_count == 1) {
                    const PyExpr *base = e->a->a;
                    PyRegex *r = compiled_regex(l, l->mod, base);
                    if (base->kind == PY_EXPR_IDENT) {
                        PyLocal *loc = find_local(l, base->name);
                        PyGlobalEntry *gl = find_global(l, l->mod, base->name);
                        r = loc ? loc->regex : gl ? gl->regex : NULL;
                    }
                    uint16_t subject = lower_expr(l, e->args[0]).wire;
                    if (r) return regex_test(l, r, recv.wire, subject);
                    uint16_t idx = call_ext_2(l, "cfrt_re_search", recv.wire, subject);
                    return (PyVal){emit_cmp_op(PY_TOK_GE, idx, emit_i64(0)), PYV_BOOL};
                }
            }
            if (recv.kind == PYV_DICT) {
                const char *dn = e->a->name;
                if (!strcmp(dn, "get") && (e->arg_count == 1 || e->arg_count == 2)) {
                    PyVal k = lower_expr(l, e->args[0]);
                    uint16_t def = e->arg_count == 2 ? lower_expr(l, e->args[1]).wire : emit_i64(0);
                    uint16_t args[4] = {recv.wire, k.wire, emit_i64(k.kind == PYV_STR ? 1 : 0), def};
                    return (PyVal){call_ext_n(l, "cfrt_dict_get", 4, args), PYV_INT};
                }
                if (!strcmp(dn, "pop") && (e->arg_count == 1 || e->arg_count == 2)) {
                    PyVal k = lower_expr(l, e->args[0]);
                    uint16_t def = e->arg_count == 2 ? lower_expr(l, e->args[1]).wire : emit_i64(0);
                    uint16_t args[4] = {recv.wire, k.wire, emit_i64(k.kind == PYV_STR ? 1 : 0), def};
                    return (PyVal){call_ext_n(l, "cfrt_dict_pop", 4, args), PYV_INT};
                }
                if (!strcmp(dn, "setdefault") && (e->arg_count == 1 || e->arg_count == 2)) {
                    PyVal k = lower_expr(l, e->args[0]);
                    uint16_t def = e->arg_count == 2 ? lower_expr(l, e->args[1]).wire : emit_i64(0);
                    uint16_t args[4] = {recv.wire, k.wire, emit_i64(k.kind == PYV_STR ? 1 : 0), def};
                    return (PyVal){call_ext_n(l, "cfrt_dict_setdefault", 4, args), PYV_INT};
                }
                if (!strcmp(dn, "update") && e->arg_count == 1) {
                    PyVal src = lower_expr(l, e->args[0]);
                    (void)call_ext_2(l, "cfrt_dict_update", recv.wire, src.wire);
                    return (PyVal){emit_i64(0), PYV_NONE};
                }
                if ((!strcmp(dn, "keys") || !strcmp(dn, "values")) && e->arg_count == 0) {
                    const char *getter = !strcmp(dn, "keys") ? "cfrt_dict_key_at" : "cfrt_dict_val_at";
                    uint16_t vec = call_ext_1(l, "cfrt_vec_create", emit_i64(8));
                    uint16_t n = call_ext_1(l, "cfrt_dict_len", recv.wire);
                    unsigned vs = new_slot(l->core), ns = new_slot(l->core), is = new_slot(l->core);
                    emit_node(OP_FFLOP_WR, 0, 0, vec, WIRE_NONE, WIRE_NONE, (int32_t)vs);
                    emit_node(OP_FFLOP_WR, 0, 0, n, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)is);
                    uint32_t head = cf_new_label(0), end = cf_new_label(0);
                    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                    uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)is);
                    uint16_t cn = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ns);
                    emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cn), WIRE_NONE, WIRE_NONE, (int32_t)end);
                    uint16_t item = call_ext_2(l, getter, recv.wire, ci);
                    (void)call_ext_2(l, "cfrt_vec_push",
                                     emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vs), item);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci, emit_i64(1), WIRE_NONE, 0),
                              WIRE_NONE, WIRE_NONE, (int32_t)is);
                    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
                    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
                    return (PyVal){emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vs), PYV_LIST};
                }
            }
        }
        /* Cls.method(args...) for @staticmethod and @classmethod */
        if (e->a->kind == PY_EXPR_ATTR && e->a->a && e->a->a->kind == PY_EXPR_IDENT) {
            int cidx = find_class_idx(l, l->mod, e->a->a->name);
            if (cidx >= 0) {
                PyFnEntry *fe = find_method_entry(l, cidx, e->a->name);
                uint8_t df = (fe && fe->def) ? fe->def->dec_flags : 0;
                PyValKind rk = (fe && stmt_returns_str(fe->def)) ? PYV_STR : PYV_INT;
                uint16_t cls = load_global_ptr(l->classes[cidx].global_off);
                uint16_t fn = call_ext_2(l, "cfrt_class_get_attr", cls, emit_str_addr(e->a->name, strlen(e->a->name)));
                uint16_t args[8];
                if (df & PY_DEC_STATICMETHOD) {
                    size_t n = e->arg_count < 8 ? e->arg_count : 8;
                    for (size_t i = 0; i < n; i++) args[i] = lower_expr(l, e->args[i]).wire;
                    return (PyVal){call_ind(l, fn, (uint8_t)n, args), rk};
                }
                if (df & PY_DEC_CLASSMETHOD) {
                    args[0] = cls;
                    size_t n = e->arg_count < 7 ? e->arg_count : 7;
                    for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, e->args[i]).wire;
                    return (PyVal){call_ind(l, fn, (uint8_t)(n + 1), args), rk};
                }
            }
        }
        /* obj.method(args...) */
        if (e->a->kind == PY_EXPR_ATTR) {
            uint16_t obj = lower_expr(l, e->a->a).wire;
            uint16_t fn = call_ext_2(l, "cfrt_obj_get_attr", obj, emit_str_addr(e->a->name, strlen(e->a->name)));
            PyFnEntry *fe = find_method_entry(l, -1, e->a->name);
            uint8_t df = (fe && fe->def) ? fe->def->dec_flags : 0;
            PyValKind rk = (fe && stmt_returns_str(fe->def)) ? PYV_STR : PYV_INT;
            uint16_t args[8];
            if (df & PY_DEC_STATICMETHOD) {
                size_t n = e->arg_count < 8 ? e->arg_count : 8;
                for (size_t i = 0; i < n; i++) args[i] = lower_expr(l, e->args[i]).wire;
                return (PyVal){call_ind(l, fn, (uint8_t)n, args), rk};
            }
            if (df & PY_DEC_CLASSMETHOD) {
                args[0] = call_ext_1(l, "cfrt_obj_class", obj);
                size_t n = e->arg_count < 7 ? e->arg_count : 7;
                for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, e->args[i]).wire;
                return (PyVal){call_ind(l, fn, (uint8_t)(n + 1), args), rk};
            }
            args[0] = obj;
            size_t n = e->arg_count < 7 ? e->arg_count : 7;
            for (size_t i = 0; i < n; i++) args[i + 1] = lower_expr(l, e->args[i]).wire;
            return (PyVal){call_ind(l, fn, (uint8_t)(n + 1), args), rk};
        }
        /* Generic closure call expression, e.g. make_adder(5)(3) */
        PyVal callee_v = lower_expr(l, e->a);
        if (callee_v.kind == PYV_CLOSURE)
            return (PyVal){call_closure(l, callee_v.wire, e), PYV_INT};
        cf_micro_diag_error_at(e->line, e->col, "python: unknown function call");
        return (PyVal){emit_i64(0), PYV_NONE};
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
    case PY_TOK_DBLSTAREQ:   return PY_TOK_DBLSTAR;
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
    if (CF_DEBUG && s && s->line > 0)
        cf_debug_location(g_cf.diagnostic_file ? g_cf.diagnostic_file : "<python>", (uint32_t)s->line);
    if (!s) return;
    if (CF_DEBUG) cf_debug_mark(g_cf.node_count, 1, s->line);
    switch (s->kind) {
    case PY_STMT_PASS:
    case PY_STMT_CLASS:
    /* AUDIT[RED] PY-10 (verified): global/nonlocal statements are no-ops; global write creates local */
    case PY_STMT_NONLOCAL:
    case PY_STMT_GLOBAL:
    case PY_STMT_IMPORT:
    case PY_STMT_FROM_IMPORT:
        return;
    case PY_STMT_DEF: {
        /* Nested def inside a function becomes a closure local */
        if (l->cur_fn) {
            if (s->dec_flags & (PY_DEC_CF_EXTERN | PY_DEC_CF_EXPORT))
                cf_micro_diag_error_at(s->line,s->col,"python: native declarations must be top-level");
            PyVal cl = create_closure_for_fn(l, (PyStmt *)s, s->name, NULL);
            PyLocal *loc = get_or_add_local(l, s->name, PYV_CLOSURE);
            write_local_val(l, loc, cl.wire);
        }
        return;
    }
    case PY_STMT_EXPR:
        (void)lower_expr(l, s->expr);
        return;
    case PY_STMT_ASSIGN: {
        PyVal v = lower_expr(l, s->expr);
        if (v.kind == PYV_INT && s->expr && s->expr->kind == PY_EXPR_INDEX &&
            s->expr->a && s->expr->a->kind == PY_EXPR_IDENT &&
            !strcmp(s->expr->a->name, "__cf_unpack_tmp") &&
            s->expr->b && s->expr->b->kind == PY_EXPR_INT && s->expr->b->int_val == 0 &&
            l->cur_fn && l->cur_fn->def &&
            stmts_use_param_as_str(l->cur_fn->def->else_body, l->cur_fn->def->else_count, s->name)) {
            v.kind = PYV_STR;
        }
        PyLocal *loc = get_or_add_local(l, s->name, v.kind);
        write_local_val(l, loc, v.wire);
        loc->regex = compiled_regex(l, l->mod, s->expr);
        if (!l->cur_fn && l->mod && v.kind != PYV_FLOAT) {
            PyGlobalEntry *gl = find_global(l, l->mod, s->name);
            if (gl) {
                gl->kind = v.kind;
                store_global_ptr(gl->global_off, v.wire);
            }
        }
        return;
    }
    /* AUDIT[RED] PY-15 (source): single-RHS sequence unpack sets a=pair, b=0; excess RHS dropped */
    case PY_STMT_TUPLE_ASSIGN: {
        /* Evaluate all RHS expressions first so swaps (a, b = b, a) work */
        unsigned tmps[16];
        PyValKind kinds[16];
        size_t n = s->param_count < 16 ? s->param_count : 16;
        for (size_t i = 0; i < n; i++) {
            PyVal v = (i < s->else_count) ? lower_expr(l, s->defaults[i]) : (PyVal){emit_i64(0), PYV_NONE};
            tmps[i] = new_slot(l->core);
            kinds[i] = v.kind;
            emit_node(OP_FFLOP_WR, v.kind == PYV_FLOAT ? FLAG_FLOAT : 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)tmps[i]);
        }
        for (size_t i = 0; i < n; i++) {
            PyLocal *loc = get_or_add_local(l, s->params[i], kinds[i]);
            uint16_t tw = emit_node(OP_FFLOP_RD, kinds[i] == PYV_FLOAT ? FLAG_FLOAT : 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)tmps[i]);
            write_local_val(l, loc, tw);
        }
        return;
    }
    case PY_STMT_INDEX_ASSIGN: {
        PyVal base = lower_expr(l, s->expr);
        PyVal idx = lower_expr(l, s->expr2);
        PyVal val = lower_expr(l, s->expr3);
        if (base.kind == PYV_DICT) {
            uint16_t args[4] = {base.wire, idx.wire, val.wire, emit_i64(idx.kind == PYV_STR ? 1 : 0)};
            (void)call_ext_n(l, "cfrt_dict_set", 4, args);
            return;
        }
        uint16_t len = call_ext_1(l, "cfrt_vec_len", base.wire);
        uint16_t is_neg = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx.wire, emit_i64(0), WIRE_NONE, 0);
        uint16_t adj = emit_node(OP_ADD, FLAG_PURE, 0, idx.wire, len, WIRE_NONE, 0);
        uint16_t norm = emit_node(OP_MUX, FLAG_PURE, 0, adj, idx.wire, is_neg, 0);
        (void)call_ext_3(l, "cfrt_vec_set", base.wire, norm, val.wire);
        return;
    }
    case PY_STMT_ATTR_ASSIGN: {
        uint16_t obj = lower_expr(l, s->expr).wire;
        uint16_t val = lower_expr(l, s->expr2).wire;
        if (has_setter_method(l, s->name)) {
            char sname[140];
            snprintf(sname, sizeof(sname), "__set_%s", s->name);
            uint16_t sfn = call_ext_2(l, "cfrt_obj_get_attr", obj, emit_str_addr(sname, strlen(sname)));
            uint32_t has_s = cf_new_label(0), done = cf_new_label(0);
            emit_node(OP_BRNZ, 0, 0, sfn, WIRE_NONE, WIRE_NONE, (int32_t)has_s);
            (void)call_ext_3(l, "cfrt_obj_set_attr", obj, emit_str_addr(s->name, strlen(s->name)), val);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)has_s);
            uint16_t args[2] = {obj, val};
            (void)call_ind(l, sfn, 2, args);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
            return;
        }
        uint16_t key = emit_str_addr(s->name, strlen(s->name));
        (void)call_ext_3(l, "cfrt_obj_set_attr", obj, key, val);
        return;
    }
    case PY_STMT_AUG_ASSIGN: {
        PyLocal *loc = find_local(l, s->name);
        if (!loc)
            cf_micro_diag_error_at(s->line, s->col, "python: undefined variable '%s'", s->name);
        uint16_t cur = read_local_val(l, loc);
        PyVal rhs = lower_expr(l, s->expr);
        if (loc->kind == PYV_STR && s->op == PY_TOK_PLUSEQ) {
            write_local_val(l, loc, call_ext_2(l, "cfrt_so_concat", cur, rhs.wire));
            return;
        }
        /* Preserve the one-word slot across loop backedges even if true
         * division changes its Python type on the first iteration. */
        uint16_t res;
        if (l->bigint && s->op == PY_TOK_SLASHEQ) {
            uint16_t value;
            if (loc->kind != PYV_FLOAT && rhs.kind != PYV_FLOAT)
                value = integer_ratio(l, cur, rhs.wire);
            else {
                uint16_t a = ensure_f64(l, (PyVal){cur, loc->kind});
                uint16_t b = ensure_f64(l, rhs);
                uint32_t ok = cf_new_label(0);
                emit_node(OP_BRNZ, 0, 0, numeric_truth(l, (PyVal){b, PYV_FLOAT}), WIRE_NONE, WIRE_NONE, ok);
                python_error(l, "ZeroDivisionError", "float division by zero");
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
                value = emit_node(OP_FDIV, FLAG_PURE | FLAG_FLOAT, 0, a, b, WIRE_NONE, 0);
            }
            res = loc->kind == PYV_FLOAT ? value : box_float(l, value);
        } else {
            if (l->bigint && loc->kind == PYV_FLOAT) cur = box_float(l, cur);
            if (l->bigint && rhs.kind == PYV_FLOAT) rhs.wire = box_float(l, rhs.wire);
            res = integer_op(l, aug_to_bin(s->op), cur, rhs.wire, s->expr);
            if (l->bigint && loc->kind == PYV_FLOAT) res = ensure_f64(l, (PyVal){res, PYV_INT});
        }
        write_local_val(l, loc, res);
        return;
    }
    case PY_STMT_RETURN: {
        uint16_t w;
        uint8_t rfl = 0;
        bool native_export=l->cur_fn && l->cur_fn->def && (l->cur_fn->def->dec_flags & PY_DEC_CF_EXPORT);
        if(native_export&&!s->expr)
            cf_micro_diag_error_at(s->line,s->col,"python: native export must return an integer");
        if (s->expr) {
            PyVal rv = lower_expr(l, s->expr);
            if(native_export&&rv.kind!=PYV_INT)
                cf_micro_diag_error_at(s->line,s->col,"python: native export must return an integer");
            w = rv.wire;
            if (rv.kind == PYV_FLOAT) {
                rfl = FLAG_FLOAT;
                if (l->cur_fn && !l->cur_fn->is_generator &&
                    l->core && l->core->ret_type.base != TY_I32) {
                    l->core->ret_type = (CType){.base = TY_F64};
                }
            }
        } else {
            w = emit_i64(0);
        }
        emit_node(OP_RET, rfl, 0, w, WIRE_NONE, WIRE_NONE, 0);
        l->has_ret = true;
        return;
    }
    case PY_STMT_YIELD: {
        uint16_t val = s->expr ? lower_expr(l, s->expr).wire : emit_i64(0);
        if (l->in_generator) {
            uint16_t st = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->gen_state_slot);
            uint16_t fb = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l->gen_fiber_slot);
            store_slot_i64(st, 8, val);
            (void)call_ext_1(l, "cfrt_fiber_yield", fb);
        }
        return;
    }
    /* AUDIT[RED] PY-17 (source): calls __exit__(self) 1-arg and skips cleanup on exceptions */
    case PY_STMT_WITH: {
        PyVal ctx = lower_expr(l, s->expr);
        unsigned cs = new_slot(l->core);
        emit_node(OP_FFLOP_WR, 0, 0, ctx.wire, WIRE_NONE, WIRE_NONE, (int32_t)cs);
        if (s->name) {
            PyLocal *loc = get_or_add_local(l, s->name, ctx.kind);
            if (ctx.kind == PYV_OBJ) {
                uint16_t enter_fn = call_ext_2(l, "cfrt_obj_get_attr", ctx.wire, emit_str_addr("__enter__", 9));
                uint16_t a0[1] = {ctx.wire};
                uint16_t ev = call_ind(l, enter_fn, 1, a0);
                write_local_val(l, loc, ev);
            } else {
                write_local_val(l, loc, ctx.wire);
            }
        } else if (ctx.kind == PYV_OBJ) {
            uint16_t enter_fn = call_ext_2(l, "cfrt_obj_get_attr", ctx.wire, emit_str_addr("__enter__", 9));
            uint16_t a0[1] = {ctx.wire};
            (void)call_ind(l, enter_fn, 1, a0);
        }
        lower_stmts(l, s->else_body, s->else_count);
        uint16_t cw = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cs);
        if (ctx.kind == PYV_FILE) {
            (void)call_ext_1(l, "fclose", cw);
        } else if (ctx.kind == PYV_OBJ) {
            uint16_t exit_fn = call_ext_2(l, "cfrt_obj_get_attr", cw, emit_str_addr("__exit__", 8));
            uint16_t a0[1] = {cw};
            (void)call_ind(l, exit_fn, 1, a0);
        }
        return;
    }
    case PY_STMT_RAISE: {
        int64_t tag = 1;
        uint16_t msg = emit_str_addr("error", 5);
        if (s->expr) {
            if (s->expr->kind == PY_EXPR_CALL && s->expr->a && s->expr->a->kind == PY_EXPR_IDENT) {
                tag = exc_tag_for_name(s->expr->a->name);
                if (s->expr->arg_count > 0)
                    msg = lower_expr(l, s->expr->args[0]).wire;
            } else if (s->expr->kind == PY_EXPR_IDENT) {
                tag = exc_tag_for_name(s->expr->name);
            } else {
                msg = lower_expr(l, s->expr).wire;
            }
        }
        emit_raise(l, tag, msg);
        return;
    }
    case PY_STMT_TRY: {
        uint32_t catch_lbl = cf_new_label(0);
        uint32_t finally_lbl = cf_new_label(0);
        uint32_t end_lbl = cf_new_label(0);
        /* AUDIT[BLACK] PY-03 (source): unchecked stack overflow on exc_handlers[16]/loops[32]/locals[256] */
        l->exc_handlers[l->exc_depth++] = catch_lbl;
        lower_stmts(l, s->branches[0].body, s->branches[0].body_count);
        l->exc_depth--;
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)finally_lbl);

        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)catch_lbl);
        uint16_t tag = load_global_ptr(l->exc_tag_off);
        /* AUDIT[BLACK] PY-05 (verified): unmatched try/except exceptions are silently swallowed */
        for (size_t i = 1; i < s->branch_count; i++) {
            uint32_t next_h = cf_new_label(0);
            if (s->branches[i].cond && s->branches[i].cond->kind == PY_EXPR_IDENT) {
                int64_t want = exc_tag_for_name(s->branches[i].cond->name);
                if (want != 1) {
                    emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_EQEQ, tag, emit_i64(want)),
                              WIRE_NONE, WIRE_NONE, (int32_t)next_h);
                }
            }
            store_global_ptr(l->exc_flag_off, emit_i64(0));
            lower_stmts(l, s->branches[i].body, s->branches[i].body_count);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)finally_lbl);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_h);
        }
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)finally_lbl);
        if (s->else_count > 0)
            lower_stmts(l, s->else_body, s->else_count);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_lbl);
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
            emit_cond_branch(l, s->branches[i].cond, 0, next_lbl, true);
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
        uint32_t cont = cf_new_label(0);
        unsigned epoch = numeric_epoch(l);
        uint32_t head = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        emit_cond_branch(l, s->expr, 0, end, true);
        l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = cont};
        lower_stmts(l, s->else_body, s->else_count);
        l->loop_depth--;
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cont);
        collect_numbers(l, epoch, -1);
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
        write_local_val(l, idx, start);
        emit_node(OP_FFLOP_WR, 0, 0, stop, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
        emit_node(OP_FFLOP_WR, 0, 0, step, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);

        unsigned epoch = numeric_epoch(l);
        uint32_t head = cf_new_label(0);
        uint32_t cont = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        uint16_t cur = read_local_val(l, idx);
        uint16_t stp = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stop_slot);
        /* AUDIT[RED] PY-06 (verified): range() hardcodes LT; negative step never runs, step=0 loops */
        uint16_t cond = integer_cmp(l, PY_TOK_LT, cur, stp);
        emit_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)end);

        l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = cont};
        lower_stmts(l, s->else_body, s->else_count);
        l->loop_depth--;

        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
        uint16_t cur2 = read_local_val(l, idx);
        uint16_t inc = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)step_slot);
        uint16_t nxt = integer_op(l, PY_TOK_PLUS, cur2, inc, NULL);
        write_local_val(l, idx, nxt);
        collect_numbers(l, epoch, -1);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        return;
    }
    case PY_STMT_FOR_ITER: {
        PyVal it = lower_expr(l, s->expr);
        unsigned st_slot = new_slot(l->core);
        emit_node(OP_FFLOP_WR, 0, 0, it.wire, WIRE_NONE, WIRE_NONE, (int32_t)st_slot);
        PyLocal *var = get_or_add_local(l, s->name, PYV_INT);

        unsigned epoch = numeric_epoch(l);
        uint32_t head = cf_new_label(0);
        uint32_t cont = cf_new_label(0);
        uint32_t end = cf_new_label(0);
        if (it.kind == PYV_LIST || it.kind == PYV_DICT) {
            unsigned idx_slot = new_slot(l->core);
            unsigned len_slot = new_slot(l->core);
            emit_node(OP_FFLOP_WR, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            uint16_t ln = call_ext_1(l, it.kind == PYV_DICT ? "cfrt_dict_len" : "cfrt_vec_len", it.wire);
            emit_node(OP_FFLOP_WR, 0, 0, ln, WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            uint16_t ci = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            uint16_t cl = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)len_slot);
            emit_node(OP_BRZ, 0, 0, emit_cmp_op(PY_TOK_LT, ci, cl), WIRE_NONE, WIRE_NONE, (int32_t)end);
            uint16_t sq = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)st_slot);
            uint16_t elem = call_ext_2(l, it.kind == PYV_DICT ? "cfrt_dict_key_at" : "cfrt_vec_get", sq, ci);
            write_local_val(l, var, elem);
            l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = cont};
            lower_stmts(l, s->else_body, s->else_count);
            l->loop_depth--;
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
            uint16_t ci2 = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ci2, emit_i64(1), WIRE_NONE, 0),
                      WIRE_NONE, WIRE_NONE, (int32_t)idx_slot);
            collect_numbers(l, epoch, -1);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
            return;
        }
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        uint16_t st2 = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)st_slot);
        uint16_t fb = load_slot_i64(st2, 0);
        (void)call_ext_2(l, "cfrt_fiber_resume", fb, st2);
        uint16_t done = call_ext_1(l, "cfrt_fiber_done", fb);
        emit_node(OP_BRNZ, 0, 0, done, WIRE_NONE, WIRE_NONE, (int32_t)end);
        uint16_t val = load_slot_i64(st2, 8);
        write_local_val(l, var, val);
        l->loops[l->loop_depth++] = (PyLoopCtx){.break_label = end, .cont_label = cont};
        lower_stmts(l, s->else_body, s->else_count);
        l->loop_depth--;
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cont);
        collect_numbers(l, epoch, -1);
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)head);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        uint16_t fb_end = load_slot_i64(emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)st_slot), 0);
        (void)call_ext_1(l, "cfrt_fiber_free", fb_end);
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

static bool is_root_test(const PyFnEntry *f, const PyModule *root) {
    return f->mod == root && !f->is_method && !f->is_closure &&
           f->arity == 0 && CF_CSTR_PREFIX(f->name, "test_");
}

static uint16_t test_arg_differs(Lower *l, const char *name) {
    uint16_t argv = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 1);
    return call_ext_2(l, "strcmp", load_slot_i64(argv, 8), emit_str_addr(name, strlen(name)));
}

static uint16_t test_run_all(void) {
    uint16_t argc = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    return emit_cmp_op(PY_TOK_LT, argc, emit_i64(2));
}

/* Handle discovery before any module initialization can print to stdout. */
static void emit_test_listing(Lower *l, PyModule *root) {
    uint32_t run = cf_new_label(0);
    emit_node(OP_BRNZ, 0, 0, test_run_all(), WIRE_NONE, WIRE_NONE, run);
    emit_node(OP_BRNZ, 0, 0, test_arg_differs(l, "--list"), WIRE_NONE, WIRE_NONE, run);
    for (size_t i = 0; i < l->fn_count; i++) {
        const PyFnEntry *f = &l->fns[i];
        if (is_root_test(f, root))
            call_ext_1(l, "puts", emit_str_addr(f->name, strlen(f->name)));
    }
    emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, run);
}

void py_lower_program(PyProgram *prog, const char *path, int64_t start_ns) {
    int64_t parsed = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;

    Lower l;
    memset(&l, 0, sizeof(l));
    l.prog = prog;
    l.cur_class_idx = -1;
    uint32_t scan_groups = py_scan_core_groups(prog);
    g_cf_py_core_groups = scan_groups;
    l.uses_exceptions = (scan_groups & (1u << CF_RT_GROUP_EXC)) != 0;
    if (l.uses_exceptions) {
        l.exc_flag_off = reserve_global_ptr("__cf_py_exc_flag");
        l.exc_tag_off = reserve_global_ptr("__cf_py_exc_tag");
        l.exc_msg_off = reserve_global_ptr("__cf_py_exc_msg");
    }

    bool native_library=false;
    for (size_t mi=0; mi<prog->mod_count; mi++) {
        PyModule *m=prog->mods[mi];
        for (size_t si=0; si<m->stmt_count; si++) {
            PyStmt *s=m->stmts[si];
            if (s->kind==PY_STMT_DEF && (s->dec_flags & (PY_DEC_CF_EXPORT|PY_DEC_CF_EXTERN))) {
                require_native_signature(s);
                for (size_t sj=0; sj<m->stmt_count; sj++)
                    if (sj!=si && m->stmts[sj]->kind==PY_STMT_DEF &&
                        !strcmp(s->name,m->stmts[sj]->name))
                        cf_micro_diag_error_at(s->line,s->col,"python: duplicate native symbol '%s'",s->name);
                if (s->dec_flags & PY_DEC_CF_EXPORT) {
                    if (!m->is_root || !strcmp(s->name,"main") || stmts_have_yield(s->else_body,s->else_count))
                        cf_micro_diag_error_at(s->line,s->col,"python: native export must be a root, non-generator function other than main");
                    native_library=true;
                }
            }
        }
    }
    l.bigint = !native_library && (scan_groups & (1u << CF_RT_GROUP_BIGINT));
    /* A suspended fiber can have live handles outside the current stack. */
    l.collect_numbers = l.bigint && !(scan_groups & (1u << CF_RT_GROUP_ASYNC));
    if (native_library) {
        /* No module initializer can be silently skipped by the native linker. */
        for (size_t mi=0; mi<prog->mod_count; mi++) {
            PyModule *m=prog->mods[mi];
            for (size_t si=0; si<m->stmt_count; si++) {
                PyStmt *s=m->stmts[si];
                if (s->kind!=PY_STMT_DEF && s->kind!=PY_STMT_PASS)
                    cf_micro_diag_error_at(s->line,s->col,"python: native library may contain only function definitions");
            }
        }
    }
    /* Pass 1: register top-level defs and classes across all loaded modules */
    for (size_t mi = 0; mi < prog->mod_count; mi++) {
        PyModule *m = prog->mods[mi];
        for (size_t si = 0; si < m->stmt_count; si++) {
            PyStmt *s = m->stmts[si];
            if (s->kind == PY_STMT_DEF) {
                if (s->dec_flags & PY_DEC_CF_EXTERN) continue;
                char sym[128];
                if (s->dec_flags & PY_DEC_CF_EXPORT) snprintf(sym,sizeof(sym),"%s",s->name);
                else if (m->is_root) snprintf(sym, sizeof(sym), "__cf_py_%s", s->name);
                else snprintf(sym, sizeof(sym), "__cf_py_%s__%s", m->mod_name, s->name);
                bool is_gen = stmts_have_yield(s->else_body, s->else_count);
                PyFnEntry *f=alloc_fn(&l, sym, s->name, m, s, is_gen ? 1 : s->param_count, false, -1);
                if (s->dec_flags & PY_DEC_CF_EXPORT) g_cf.cores[f->core_id].is_static=false;
            } else if (s->kind == PY_STMT_ASSIGN && s->name) {
                PyValKind gk = PYV_INT;
                if (s->expr) {
                    if (s->expr->kind == PY_EXPR_LIST || s->expr->kind == PY_EXPR_LISTCOMP) gk = PYV_LIST;
                    else if (s->expr->kind == PY_EXPR_DICT || s->expr->kind == PY_EXPR_SET) gk = PYV_DICT;
                    else if (s->expr->kind == PY_EXPR_STR) gk = PYV_STR;
                    else if (s->expr->kind == PY_EXPR_FLOAT) gk = PYV_FLOAT;
                    else if (s->expr->kind == PY_EXPR_CALL &&
                             s->expr->a && s->expr->a->kind == PY_EXPR_ATTR &&
                             s->expr->a->a && s->expr->a->a->kind == PY_EXPR_IDENT &&
                             !strcmp(s->expr->a->a->name, "re") &&
                             !strcmp(s->expr->a->name, "compile")) gk = PYV_STR;
                }
                PyGlobalEntry *gl = get_or_add_global(&l, m, s->name, gk);
                if (gl) gl->regex = compiled_regex(&l, m, s->expr);
            } else if (s->kind == PY_STMT_CLASS) {
                if (l.class_count == l.class_cap) {
                    l.class_cap = l.class_cap ? l.class_cap * 2 : 16;
                    l.classes = (PyClassEntry *)realloc(l.classes, l.class_cap * sizeof(*l.classes));
                }
                int cidx = (int)l.class_count++;
                char gname[128];
                snprintf(gname, sizeof(gname), "__cf_py_cls_%u", (unsigned)cidx);
                l.classes[cidx] = (PyClassEntry){
                    .name = s->name,
                    .base_name = (s->expr && s->expr->kind == PY_EXPR_IDENT) ? s->expr->name : NULL,
                    .base_count = 0,
                    .mod = m,
                    .stmt = s,
                    .global_off = reserve_global_ptr(gname)
                };
                for (size_t bi = 0; bi < s->param_count && bi < 8; bi++) {
                    l.classes[cidx].base_names[l.classes[cidx].base_count++] = s->params[bi];
                }
                for (size_t bi = 0; bi < s->else_count; bi++) {
                    PyStmt *ms = s->else_body[bi];
                    if (ms->kind != PY_STMT_DEF) continue;
                    if (ms->dec_flags & (PY_DEC_CF_EXTERN|PY_DEC_CF_EXPORT))
                        cf_micro_diag_error_at(ms->line,ms->col,"python: native declarations must be top-level");
                    char sym[128];
                    snprintf(sym, sizeof(sym), "__cf_py_m_%d_%s", cidx, ms->name);
                    alloc_fn(&l, sym, ms->name, m, ms, ms->param_count, true, cidx);
                }
            }
        }
    }

    for (size_t i = 0; i < l.fn_count; i++)
        if (l.fns[i].is_generator) l.collect_numbers = false;

    unsigned main_cid = g_cf.core_count++;
    setup_core(main_cid, native_library ? "__cf_py_library_init" : "main", prog->test_mode ? 2 : 0, !native_library);
    if (prog->test_mode) {
        unsigned offset = g_cf.cores[main_cid].param_offset;
        g_cf.param_types[offset] = (CType){.base = TY_I32};
        g_cf.param_types[offset + 1] = (CType){.base = TY_I8, .ptr_depth = 2};
    }
    if (native_library) g_cf.cores[main_cid].is_static=true;

    /* Pass 2: emit all registered functions (and append any discovered closures/lambdas) */
    size_t emitted = 0;
    while (emitted < l.fn_count) {
        size_t fi = emitted++;
        PyFnEntry *f = &l.fns[fi];
        l.mod = f->mod;
        l.core = &g_cf.cores[f->core_id];
        l.core->start_node = g_cf.node_count;
        l.local_count = 0;
        l.loop_depth = 0;
        l.has_ret = false;
        l.in_generator = f->is_generator;
        l.cur_class_idx = f->is_method ? f->class_idx : -1;
        l.cur_fn = f;

        if (f->is_closure) {
            bool is_lambda = (f->class_idx == -2);
            unsigned env_slot = 0;
            l.cur_env_slot = env_slot;
            l.has_env = true;
            /* Load captured cells from closure __env */
            for (size_t ci = 0; ci < f->capture_count; ci++) {
                uint16_t env_w = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)env_slot);
                uint16_t cell = call_ext_2(&l, "cfrt_closure_get_cell", env_w, emit_i64((int64_t)ci));
                unsigned cs = new_slot(l.core);
                emit_node(OP_FFLOP_WR, 0, 0, cell, WIRE_NONE, WIRE_NONE, (int32_t)cs);
                l.locals[l.local_count++] = (PyLocal){
                    .name = f->captures[ci], .slot = cs, .kind = PYV_INT, .is_cell = true, .env_capture_idx = (int)ci
                };
            }
            if (is_lambda) {
                PyExpr *le = (PyExpr *)f->def;
                for (size_t pi = 0; pi < le->param_count; pi++) {
                    l.locals[l.local_count++] = (PyLocal){
                        .name = le->params[pi], .slot = (unsigned)(pi + 1), .kind = PYV_INT
                    };
                }
                PyVal rv = lower_expr(&l, le->a);
                emit_node(OP_RET, 0, 0, rv.wire, WIRE_NONE, WIRE_NONE, 0);
            } else {
                for (size_t pi = 0; pi < f->arity; pi++) {
                    l.locals[l.local_count++] = (PyLocal){
                        .name = f->def->params[pi], .slot = (unsigned)(pi + 1), .kind = PYV_INT
                    };
                }
                lower_stmts(&l, f->def->else_body, f->def->else_count);
                if (!l.has_ret) emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
            }
        } else if (f->is_generator) {
            /* cfrt_fiber_create calls entry(void *arg) where arg == state ptr */
            uint16_t st = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            l.gen_state_slot = new_slot(l.core);
            emit_node(OP_FFLOP_WR, 0, 0, st, WIRE_NONE, WIRE_NONE, (int32_t)l.gen_state_slot);
            l.gen_fiber_slot = new_slot(l.core);
            emit_node(OP_FFLOP_WR, 0, 0, load_slot_i64(st, 0), WIRE_NONE, WIRE_NONE, (int32_t)l.gen_fiber_slot);
            for (size_t pi = 0; pi < f->arity && pi < 6; pi++) {
                uint16_t val = load_slot_i64(st, (int64_t)((pi + 2) * 8));
                unsigned ps = new_slot(l.core);
                emit_node(OP_FFLOP_WR, 0, 0, val, WIRE_NONE, WIRE_NONE, (int32_t)ps);
                l.locals[l.local_count++] = (PyLocal){
                    .name = f->def->params[pi], .slot = ps, .kind = PYV_INT
                };
            }
            lower_stmts(&l, f->def->else_body, f->def->else_count);
            emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
        } else {
            l.has_env = false;
            char *caps[32];
            size_t cc = 0;
            collect_captured_vars(f->def->else_body, f->def->else_count, caps, &cc);
            for (size_t pi = 0; pi < f->arity; pi++) {
                const char *pname = f->def->params[pi];
                if (name_in_list(caps, cc, pname)) {
                    uint16_t pv = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pi);
                    uint16_t cell = call_ext_1(&l, "cfrt_cell_new", pv);
                    unsigned cs = new_slot(l.core);
                    emit_node(OP_FFLOP_WR, 0, 0, cell, WIRE_NONE, WIRE_NONE, (int32_t)cs);
                    l.locals[l.local_count++] = (PyLocal){
                        .name = (char *)pname, .slot = cs, .kind = PYV_INT, .is_cell = true, .env_capture_idx = -1
                    };
                } else {
                    PyValKind pk = (f->is_method && pi == 0 && !(f->def->dec_flags & PY_DEC_STATICMETHOD))
                                 ? (((f->def->dec_flags & PY_DEC_CLASSMETHOD) || !strcmp(f->name, "__init_subclass__")) ? PYV_CLASS : PYV_OBJ)
                                 : (pi < 32 && (f->def->param_float_mask & (1u << pi))) ? PYV_FLOAT
                                 : stmts_use_param_as_str(f->def->else_body, f->def->else_count, pname) ? PYV_STR
                                 : PYV_INT;
                    if (pk == PYV_FLOAT) {
                        l.core->slots[pi].is_fp = 1;
                        g_cf.param_types[l.core->param_offset + pi] = (CType){.base = TY_F64};
                    }
                    l.locals[l.local_count++] = (PyLocal){
                        .name = (char *)pname, .slot = (unsigned)pi,
                        .kind = pk,
                        .is_cell = false, .env_capture_idx = -1
                    };
                }
            }
            if (f->def->ret_is_float) l.core->ret_type = (CType){.base = TY_F64};
            else if (f->def->ret_width == 8) l.core->ret_type = (CType){.base = TY_I8};
            else if (f->def->ret_width == 16) l.core->ret_type = (CType){.base = TY_I16};
            else if (f->def->ret_width == 32) l.core->ret_type = (CType){.base = TY_I32};
            else if (f->def->ret_width == 64) l.core->ret_type = (CType){.base = TY_I64};
            for (size_t pi = 0; pi < f->arity && pi < 32; pi++) {
                uint8_t pw = f->def->param_widths[pi];
                if (pw == 8) g_cf.param_types[l.core->param_offset + pi] = (CType){.base = TY_I8};
                else if (pw == 16) g_cf.param_types[l.core->param_offset + pi] = (CType){.base = TY_I16};
                else if (pw == 32) g_cf.param_types[l.core->param_offset + pi] = (CType){.base = TY_I32};
                else if (pw == 64) g_cf.param_types[l.core->param_offset + pi] = (CType){.base = TY_I64};
            }
            if (f->is_method && f->arity > 0) l.cur_self_slot = 0;
            lower_stmts(&l, f->def->else_body, f->def->else_count);
            if (!l.has_ret && (f->def->dec_flags & PY_DEC_CF_EXPORT))
                cf_micro_diag_error_at(f->def->line,f->def->col,"python: native export must return an integer");
            if (!l.has_ret) emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
        }
        l.core->end_node = g_cf.node_count;
    }

    /* Pass 3: emit main core (initialize classes, then run --py-test or root module) */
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
    l.in_generator = false;
    l.cur_class_idx = -1;
    l.cur_fn = NULL;

    if (prog->test_mode && root) emit_test_listing(&l, root);

    /* Initialize all class descriptors & bind methods */
    for (size_t ci = 0; ci < l.class_count; ci++) {
        PyClassEntry *ce = &l.classes[ci];
        uint16_t cls;
        if (ce->base_count > 1) {
            CType mp[2] = {{.base = TY_U64}, {.base = TY_U64}};
            int mid = ensure_ext(&l, "calloc", 2, false, (CType){.base = TY_VOID, .ptr_depth = 1}, mp);
            uint16_t a0 = emit_node(OP_ARG, 0, 0, emit_i64((int64_t)ce->base_count), WIRE_NONE, WIRE_NONE, 8);
            g_cf.nodes[a0].next = UINT16_MAX;
            uint16_t a1 = emit_node(OP_ARG, 0, 1, emit_i64(8), WIRE_NONE, WIRE_NONE, 8);
            g_cf.nodes[a1].next = UINT16_MAX;
            uint16_t barr = emit_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, mid);
            l.core->has_calls = true;
            for (size_t bi = 0; bi < ce->base_count; bi++) {
                int bidx = find_class_idx(&l, ce->mod, ce->base_names[bi]);
                uint16_t bptr = (bidx >= 0) ? load_global_ptr(l.classes[bidx].global_off) : emit_i64(0);
                store_slot_i64(barr, (int64_t)(bi * 8), bptr);
            }
            cls = call_ext_3(&l, "cfrt_class_new_multi", emit_str_addr(ce->name, strlen(ce->name)),
                             barr, emit_i64((int64_t)ce->base_count));
        } else {
            uint16_t base = emit_i64(0);
            if (ce->base_name) {
                int bidx = find_class_idx(&l, ce->mod, ce->base_name);
                if (bidx >= 0) base = load_global_ptr(l.classes[bidx].global_off);
            }
            cls = call_ext_2(&l, "cfrt_class_new", emit_str_addr(ce->name, strlen(ce->name)), base);
        }
        store_global_ptr(ce->global_off, cls);
        for (size_t fi = 0; fi < l.fn_count; fi++) {
            PyFnEntry *fe = &l.fns[fi];
            if (!fe->is_method || fe->class_idx != (int)ci) continue;
            uint16_t fn_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                        (int32_t)fe->core_id);
            char mname[140];
            if (fe->def && (fe->def->dec_flags & PY_DEC_SETTER))
                snprintf(mname, sizeof(mname), "__set_%s", fe->name);
            else
                snprintf(mname, sizeof(mname), "%s", fe->name);
            (void)call_ext_3(&l, "cfrt_class_set_attr", cls, emit_str_addr(mname, strlen(mname)), fn_ptr);
        }
        /* Invoke base.__init_subclass__(cls) hook when defined on a parent class */
        if (ce->base_name) {
            int bidx = find_class_idx(&l, ce->mod, ce->base_name);
            if (bidx >= 0) {
                uint16_t bcls = load_global_ptr(l.classes[bidx].global_off);
                uint16_t hook = call_ext_2(&l, "cfrt_class_get_attr", bcls, emit_str_addr("__init_subclass__", 17));
                uint32_t skip_hook = cf_new_label(0);
                emit_node(OP_BRZ, 0, 0, hook, WIRE_NONE, WIRE_NONE, (int32_t)skip_hook);
                uint16_t hargs[1] = {cls};
                (void)call_ind(&l, hook, 1, hargs);
                emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)skip_hook);
            }
        }
    }

    /* Initialize non-root module top-level assignments before root/test execution */
    for (size_t mi = 0; mi < prog->mod_count; mi++) {
        PyModule *m = prog->mods[mi];
        if (m->is_root) continue;
        l.mod = m;
        for (size_t si = 0; si < m->stmt_count; si++) {
            PyStmt *st = m->stmts[si];
            if (st->kind == PY_STMT_ASSIGN && st->name) {
                /* Skip module-level re.compile(...) stubs when regex is called via pattern.search() */
                if (st->expr && st->expr->kind == PY_EXPR_CALL &&
                    st->expr->a && st->expr->a->kind == PY_EXPR_ATTR &&
                    st->expr->a->a && st->expr->a->a->kind == PY_EXPR_IDENT &&
                    !strcmp(st->expr->a->a->name, "re") &&
                    !strcmp(st->expr->a->name, "compile") &&
                    st->expr->arg_count >= 1) {
                    PyVal pat;
                    if (st->expr->args[0]->kind == PY_EXPR_STR && st->expr->arg_count >= 2 &&
                        st->expr->args[1]->kind == PY_EXPR_ATTR &&
                        !strcmp(st->expr->args[1]->name, "VERBOSE")) {
                        const char *raw = st->expr->args[0]->str_val;
                        size_t rlen = st->expr->args[0]->str_len;
                        char *clean = (char *)malloc(rlen + 1);
                        size_t clen = 0;
                        bool in_cls = false, in_cmt = false;
                        for (size_t ri = 0; ri < rlen; ri++) {
                            char ch = raw[ri];
                            if (in_cmt) {
                                if (ch == '\n') in_cmt = false;
                                continue;
                            }
                            if (!in_cls && ch == '#') { in_cmt = true; continue; }
                            if (!in_cls && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) continue;
                            if (ch == '[') in_cls = true;
                            else if (ch == ']') in_cls = false;
                            clean[clen++] = ch;
                        }
                        clean[clen] = '\0';
                        pat = (PyVal){emit_str_addr(clean, clen), PYV_STR};
                        free(clean);
                    } else {
                        pat = lower_expr(&l, st->expr);
                    }
                    PyGlobalEntry *gl = find_global(&l, m, st->name);
                    if (gl) {
                        gl->kind = PYV_STR;
                        store_global_ptr(gl->global_off, pat.wire);
                    }
                    continue;
                }
                lower_stmt(&l, st);
            }
        }
    }
    l.mod = root;

    if (prog->test_mode && root) {
        uint32_t done = cf_new_label(0);
        for (size_t fi = 0; fi < l.fn_count; fi++) {
            const PyFnEntry *f = &l.fns[fi];
            if (!is_root_test(f, root)) continue;
            uint32_t run = cf_new_label(0), next = cf_new_label(0);
            emit_node(OP_BRNZ, 0, 0, test_run_all(), WIRE_NONE, WIRE_NONE, run);
            emit_node(OP_BRNZ, 0, 0, test_arg_differs(&l, f->name), WIRE_NONE, WIRE_NONE, next);
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, run);
            emit_node(OP_CORE_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)f->core_id);
            l.core->has_calls = true;
            emit_node(OP_BRZ, 0, 0, test_run_all(), WIRE_NONE, WIRE_NONE, done);
            call_ext_1(&l, "puts", emit_str_addr(f->name, strlen(f->name)));
            emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        }
        emit_node(OP_BRNZ, 0, 0, test_run_all(), WIRE_NONE, WIRE_NONE, done);
        emit_node(OP_RET, 0, 0, emit_i64(2), WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (l.bigint) call_ext_n(&l, "cfrt_bigint_clear", 0, NULL);
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else if (root) {
        bool has_exec = false;
        for (size_t si = 0; si < root->stmt_count; si++) {
            PyStmtKind k = root->stmts[si]->kind;
            if (k != PY_STMT_DEF && k != PY_STMT_CLASS && k != PY_STMT_IMPORT &&
                k != PY_STMT_FROM_IMPORT && k != PY_STMT_PASS)
                has_exec = true;
        }
        lower_stmts(&l, root->stmts, root->stmt_count);
        if (!has_exec && !native_library) {
            PyFnEntry *main_fn = find_fn(&l, root, "main");
            if (main_fn && main_fn->arity == 0) {
                emit_node(OP_CORE_CALL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)main_fn->core_id);
                l.core->has_calls = true;
            }
        }
        if (l.bigint && !l.has_ret) call_ext_n(&l, "cfrt_bigint_clear", 0, NULL);
        if (!l.has_ret) emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    } else {
        emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
    }
    l.core->end_node = g_cf.node_count;

    /* Pass 4: emit any lambdas/closures discovered while emitting main */
    while (emitted < l.fn_count) {
        size_t fi = emitted++;
        PyFnEntry *f = &l.fns[fi];
        l.mod = f->mod;
        l.core = &g_cf.cores[f->core_id];
        l.core->start_node = g_cf.node_count;
        l.local_count = 0;
        l.loop_depth = 0;
        l.has_ret = false;
        l.in_generator = false;
        l.cur_class_idx = -1;
        l.cur_fn = f;
        unsigned env_slot = 0;
        l.cur_env_slot = env_slot;
        l.has_env = true;
        for (size_t ci = 0; ci < f->capture_count; ci++) {
            uint16_t env_w = emit_node(OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)env_slot);
            uint16_t cell = call_ext_2(&l, "cfrt_closure_get_cell", env_w, emit_i64((int64_t)ci));
            unsigned cs = new_slot(l.core);
            emit_node(OP_FFLOP_WR, 0, 0, cell, WIRE_NONE, WIRE_NONE, (int32_t)cs);
            l.locals[l.local_count++] = (PyLocal){
                .name = f->captures[ci], .slot = cs, .kind = PYV_INT, .is_cell = true, .env_capture_idx = (int)ci
            };
        }
        if (f->class_idx == -2) {
            PyExpr *le = (PyExpr *)f->def;
            for (size_t pi = 0; pi < le->param_count; pi++) {
                l.locals[l.local_count++] = (PyLocal){
                    .name = le->params[pi], .slot = (unsigned)(pi + 1), .kind = PYV_INT
                };
            }
            PyVal rv = lower_expr(&l, le->a);
            emit_node(OP_RET, 0, 0, rv.wire, WIRE_NONE, WIRE_NONE, 0);
        } else {
            for (size_t pi = 0; pi < f->arity; pi++) {
                l.locals[l.local_count++] = (PyLocal){
                    .name = f->def->params[pi], .slot = (unsigned)(pi + 1), .kind = PYV_INT
                };
            }
            lower_stmts(&l, f->def->else_body, f->def->else_count);
            if (!l.has_ret) emit_node(OP_RET, 0, 0, emit_i64(0), WIRE_NONE, WIRE_NONE, 0);
        }
        l.core->end_node = g_cf.node_count;
    }

    free(l.fns);
    free(l.classes);
    while (l.regexes) {
        PyRegex *next = l.regexes->next;
        free(l.regexes);
        l.regexes = next;
    }
    cf_codegen(start_ns, parsed, cf_now_ns());
}
