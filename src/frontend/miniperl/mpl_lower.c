/* miniperl: direct IR lowering for the bootstrap subset.
 *
 * Every Perl scalar is an i64 flop slot. Arrays are a length word followed by
 * that many i64 elements in the data arena (one global per @array). Strings
 * are pointers into the string pool, so `print` goes through libc printf.
 *
 * Names are resolved per subroutine: `my` allocates a fresh slot, a plain $x
 * reuses the enclosing slot, and top-level scalars live in the data arena so
 * subroutines and the main chunk share one location. */
#include "miniperl.h"
#include "diag.h"

#include <stdarg.h>
#include <stdlib.h>

typedef struct {
    char name[256];
    unsigned slot;
    bool is_str;
} MplVar;

typedef struct {
    char name[256];
    uint32_t off;         /* first word is the element count */
    uint32_t cap;
} MplArray;

typedef struct {
    IPCore *core;
    MplVar vars[MPL_MAX_VARS];
    unsigned nvars;
    unsigned loop_depth;
    uint32_t break_labels[32];
    uint32_t continue_labels[32];
    bool is_sub;
    unsigned nparams;          /* @_ holds params 0..nparams-1 */
} MplLower;

typedef struct {
    MplProgram *prog;
    char **global_names;
    uint32_t *global_cells;
    bool *global_str;
    unsigned nglobals;
    MplArray arrays[64];
    unsigned narrays;
    unsigned fn_cores[MPL_MAX_FUNCS];
} MplUnit;

static MplUnit g_unit;

/* --- IR helpers ----------------------------------------------------------- */

static uint16_t mpl_node(uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_micro_diag_error_at(0, 0, "miniperl: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t mpl_const(int64_t v) {
    uint32_t idx = cf_add_const(v);
    return mpl_node(OP_CONST, FLAG_PURE | (v >= 0 ? FLAG_NONNEG : 0), 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx);
}

static unsigned mpl_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(0, 0, "miniperl: too many local slots in function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static uint16_t mpl_slot_read(unsigned slot) {
    return mpl_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)slot);
}

static void mpl_slot_write(unsigned slot, uint16_t value) {
    mpl_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}

static uint32_t mpl_global_alloc(const char *name) {
    g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
    if (g_cf.global_count >= MAX_GLOBALS || 8u > DATA_ARENA_SIZE - g_cf.data_used)
        cf_micro_diag_error_at(0, 0, "miniperl: global storage limit exceeded");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    memset(g, 0, sizeof(*g));
    g->type = (CType){.base = TY_I64};
    g->data_off = off;
    g->byte_size = 8;
    g->is_static = true;
    g->alignment = 8;
    snprintf(g->name, sizeof(g->name), "%s", name);
    g_cf.data_used += 8;
    return off;
}

static uint16_t mpl_glob_addr(uint32_t off) {
    return mpl_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)off);
}

static uint16_t mpl_glob_load(uint32_t off) {
    return mpl_node(OP_MEM_LD, FLAG_PURE, MEM_I64, mpl_glob_addr(off),
                    WIRE_NONE, WIRE_NONE, 0);
}

static void mpl_glob_store(uint32_t off, uint16_t value) {
    mpl_node(OP_MEM_ST, 0, MEM_I64, mpl_glob_addr(off), WIRE_NONE, value, 0);
}

static uint16_t mpl_str_addr(const char *s) {
    uint32_t off = cf_store_literal(s, strlen(s) + 1);
    return mpl_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)off);
}

/* --- externs -------------------------------------------------------------- */

static int mpl_extern(const char *name, uint8_t nparams, bool variadic,
                      CType ret, const CType *params) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_micro_diag_error_at(0, 0, "miniperl: too many native symbols");
    unsigned id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    memset(e, 0, sizeof(*e));
    e->ret_type = ret;
    e->num_params = nparams;
    e->is_variadic = variadic ? 1 : 0;
    e->param_offset = cf_reserve_param_types(nparams);
    cf_str_terminate(e->name, (CfStr){name, strlen(name)});
    if (nparams > 0 && params)
        memcpy(g_cf.param_types + e->param_offset, params, nparams * sizeof(CType));
    return (int)id;
}

/* OP_ARG nodes carry their argument index in aux; `next` is the vararg list
 * link. Fixed arguments use UINT16_MAX, the first vararg links to 0, and
 * OP_EXTERN_CALL.next is the vararg count. */
static uint16_t mpl_call_extn(MplLower *l, int id, uint8_t nargs,
                              const uint16_t *args) {
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t a = mpl_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a].next = UINT16_MAX;
    }
    uint16_t call = mpl_node(OP_EXTERN_CALL, 0, nargs, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, id);
    g_cf.nodes[call].next = 0;
    if (l) l->core->has_calls = true;
    return call;
}

/* printf/strlen-like call where the first `fixed` arguments are positional
 * and the rest are variadic: those chain through OP_ARG.next and the call
 * records how many there are. */
static uint16_t mpl_call_vararg(MplLower *l, int id, uint8_t nargs,
                                const uint16_t *args, uint8_t fixed) {
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t a = mpl_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[a].next = i < fixed ? UINT16_MAX :
                             (i == nargs - 1 ? 0 : (uint16_t)(i + 1));
    }
    uint16_t call = mpl_node(OP_EXTERN_CALL, 0, nargs, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, id);
    g_cf.nodes[call].next = nargs > fixed ? (uint16_t)(nargs - fixed) : 0;
    if (l) l->core->has_calls = true;
    return call;
}

static uint16_t mpl_call_ext1(MplLower *l, int id, uint16_t a0) {
    uint16_t args[1] = {a0};
    return mpl_call_extn(l, id, 1, args);
}

static int mpl_printf_id(void) {
    CType params[1] = {{.base = TY_I8, .ptr_depth = 1}};
    return mpl_extern("printf", 1, true, (CType){.base = TY_I32}, params);
}

static int mpl_exit_id(void) {
    CType params[1] = {{.base = TY_I32}};
    return mpl_extern("exit", 1, false, (CType){.base = TY_VOID}, params);
}

static int mpl_strlen_id(void) {
    CType params[1] = {{.base = TY_I8, .ptr_depth = 1}};
    return mpl_extern("strlen", 1, false, (CType){.base = TY_I64}, params);
}

static void mpl_printf_str(MplLower *l, const char *s) {
    uint16_t addr = mpl_str_addr(s);
    mpl_call_ext1(l, mpl_printf_id(), addr);
}

static void mpl_printf_str_str(MplLower *l, const char *fmt, uint16_t str) {
    uint16_t addr = mpl_str_addr(fmt);
    uint16_t args[2] = {addr, str};
    mpl_call_vararg(l, mpl_printf_id(), 2, args, 1);
}

static void mpl_printf_str_int(MplLower *l, const char *fmt, uint16_t val) {
    uint16_t addr = mpl_str_addr(fmt);
    uint16_t args[2] = {addr, val};
    mpl_call_vararg(l, mpl_printf_id(), 2, args, 1);
}

/* --- scope helpers -------------------------------------------------------- */

/* A rough static type: does this variable hold a string pointer? Strings are
 * pointers into the pool, so printing one must use %s, not %lld. */
static bool mpl_var_is_str(MplLower *l, const char *name) {
    for (unsigned i = l->nvars; i-- > 0;)
        if (!strcmp(l->vars[i].name, name)) return l->vars[i].is_str;
    for (unsigned i = 0; i < g_unit.nglobals; i++)
        if (!strcmp(g_unit.global_names[i], name)) return g_unit.global_str[i];
    return false;
}

static void mpl_var_set_str(MplLower *l, const char *name, bool is_str) {
    for (unsigned i = l->nvars; i-- > 0;) {
        if (!strcmp(l->vars[i].name, name)) {
            l->vars[i].is_str = is_str;
            return;
        }
    }
    for (unsigned i = 0; i < g_unit.nglobals; i++)
        if (!strcmp(g_unit.global_names[i], name)) g_unit.global_str[i] = is_str;
}

/* Is this expression known to produce a string pointer? */
static bool mpl_expr_is_str(MplLower *l, MplExpr *e) {
    if (!e) return false;
    if (e->kind == MPL_E_STR) return true;
    if (e->kind == MPL_E_VAR) return mpl_var_is_str(l, e->text);
    if (e->kind == MPL_E_OP) return !strcmp(e->text, ".");
    return false;
}

static bool mpl_is_global(const char *name) {
    for (unsigned i = 0; i < g_unit.nglobals; i++)
        if (!strcmp(g_unit.global_names[i], name)) return true;
    return false;
}

/* Resolve a scalar: 0 means a local slot, 1 a global cell address. */
static int mpl_resolve(MplLower *l, const char *name, unsigned *slot,
                       uint32_t *glob) {
    for (unsigned i = l->nvars; i-- > 0;) {
        if (!strcmp(l->vars[i].name, name)) {
            *slot = l->vars[i].slot;
            return 0;
        }
    }
    for (unsigned i = 0; i < g_unit.nglobals; i++) {
        if (!strcmp(g_unit.global_names[i], name)) {
            *glob = g_unit.global_cells[i];
            return 1;
        }
    }
    if (l->nvars == MPL_MAX_VARS)
        cf_micro_diag_error_at(0, 0, "miniperl: too many variables in scope");
    unsigned slot_id = mpl_new_slot(l->core);
    mpl_slot_write(slot_id, mpl_const(0));
    snprintf(l->vars[l->nvars].name, sizeof(l->vars[l->nvars].name), "%s", name);
    l->vars[l->nvars].slot = slot_id;
    l->nvars++;
    *slot = slot_id;
    return 0;
}

static MplArray *mpl_array_find(const char *name) {
    for (unsigned i = 0; i < g_unit.narrays; i++)
        if (!strcmp(g_unit.arrays[i].name, name)) return &g_unit.arrays[i];
    return NULL;
}

static unsigned mpl_find_sub(const char *name) {
    for (unsigned i = 0; i < g_unit.prog->nsubs; i++)
        if (!strcmp(g_unit.prog->subs[i].name, name)) return i;
    return UINT32_MAX;
}

static int mpl_cmp_cc(const char *op) {
    if (!strcmp(op, "==")) return CC_EQ;
    if (!strcmp(op, "!=")) return CC_NE;
    if (!strcmp(op, "<")) return CC_LT;
    if (!strcmp(op, ">")) return CC_GT;
    if (!strcmp(op, "<=")) return CC_LE;
    if (!strcmp(op, ">=")) return CC_GE;
    return -1;
}

/* --- expressions ---------------------------------------------------------- */

static uint16_t mpl_lower_expr(MplLower *l, MplExpr *e);

/* @_ is the argument array of the current subroutine: its params bound as
 * slots, so `my ($n) = @_;` and `$_[0]` both read them. */

/* The i-th argument of the current subroutine: parameter slots are the first
 * nparams slots the setup allocated and the binder named. */
static uint16_t mpl_arg_get(MplLower *l, unsigned i) {
    if (i >= l->nparams) return mpl_const(0);
    return mpl_slot_read(i);
}

/* Element address of @a[index]. */
static uint16_t mpl_elem_addr(MplArray *a, uint16_t index) {
    uint16_t base = mpl_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, (int32_t)(a->off + 8));
    uint16_t bytes = mpl_node(OP_MUL, FLAG_PURE, 0, index, mpl_const(8),
                              WIRE_NONE, 0);
    return mpl_node(OP_ADD, FLAG_PURE, 0, base, bytes, WIRE_NONE, 0);
}

static uint16_t mpl_array_push(MplLower *l, MplArray *a, uint16_t v) {
    (void)l;
    uint16_t len = mpl_glob_load(a->off);
    uint16_t addr = mpl_elem_addr(a, len);
    mpl_node(OP_MEM_ST, 0, MEM_I64, addr, WIRE_NONE, v, 0);
    uint16_t newlen = mpl_node(OP_ADD, FLAG_PURE, 0, len, mpl_const(1),
                               WIRE_NONE, 0);
    mpl_glob_store(a->off, newlen);
    return newlen;
}

static uint16_t mpl_array_pop(MplLower *l, MplArray *a) {
    (void)l;
    uint16_t len = mpl_glob_load(a->off);
    uint16_t newlen = mpl_node(OP_SUB, FLAG_PURE, 0, len, mpl_const(1),
                               WIRE_NONE, 0);
    uint16_t addr = mpl_elem_addr(a, newlen);
    uint16_t v = mpl_node(OP_MEM_LD, FLAG_PURE, MEM_I64, addr, WIRE_NONE,
                          WIRE_NONE, 0);
    mpl_glob_store(a->off, newlen);
    return v;
}

/* `$a . $b`: snprintf("%s%s") into a character buffer in the data arena.
 * Each concatenation gets its own slot, so nested concatenations do not
 * overwrite each other. */
static uint16_t mpl_concat(MplLower *l, uint16_t a, uint16_t b) {
    g_cf.data_used = (g_cf.data_used + 15u) & ~15u;
    const uint32_t size = 1024;
    if (g_cf.global_count >= MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_micro_diag_error_at(0, 0, "miniperl: string buffer limit exceeded");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    memset(g, 0, sizeof(*g));
    g->type = (CType){.base = TY_I8};
    g->data_off = off;
    g->byte_size = size;
    g->is_static = true;
    g->alignment = 16;
    snprintf(g->name, sizeof(g->name), "__cf_mpl_buf");
    g_cf.data_used += size;
    uint16_t buf = mpl_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                            WIRE_NONE, (int32_t)off);
    CType params[3] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_U64},
                       {.base = TY_I8, .ptr_depth = 1}};
    int id = mpl_extern("snprintf", 3, true, (CType){.base = TY_I32}, params);
    uint16_t fmt = mpl_str_addr("%s%s");
    uint16_t args[5] = {buf, mpl_const(size), fmt, a, b};
    mpl_call_vararg(l, id, 5, args, 3);
    return buf;
}

static uint16_t mpl_lower_call(MplLower *l, MplExpr *e) {
    const char *name = e->text;
    if (!strcmp(name, "print") || !strcmp(name, "say")) {
        for (unsigned i = 0; i < e->nargs; i++) {
            uint16_t v = mpl_lower_expr(l, e->args[i]);
            bool is_str = mpl_expr_is_str(l, e->args[i]);
            if (is_str) mpl_printf_str_str(l, "%s", v);
            else mpl_printf_str_int(l, "%lld", v);
        }
        if (!strcmp(name, "say")) mpl_printf_str(l, "\n");
        return mpl_const(e->nargs);
    }
    if (!strcmp(name, "length")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "miniperl: length takes one argument");
        return mpl_call_ext1(l, mpl_strlen_id(), mpl_lower_expr(l, e->args[0]));
    }
    if (!strcmp(name, "exit")) {
        uint16_t code = e->nargs ? mpl_lower_expr(l, e->args[0]) : mpl_const(0);
        mpl_call_ext1(l, mpl_exit_id(), code);
        return mpl_const(0);
    }
    if (!strcmp(name, "abs")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "miniperl: abs takes one argument");
        uint16_t v = mpl_lower_expr(l, e->args[0]);
        uint16_t z = mpl_const(0);
        uint16_t neg = mpl_node(OP_SUB, FLAG_PURE, 0, z, v, WIRE_NONE, 0);
        return mpl_node(OP_MUX_CMP_IMM, FLAG_PURE, CC_LT, neg, v, v, 0);
    }
    if (!strcmp(name, "int") || !strcmp(name, "scalar") || !strcmp(name, "defined")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "miniperl: %s takes one argument", name);
        return mpl_lower_expr(l, e->args[0]);
    }
    if (!strcmp(name, "push")) {
        if (e->nargs < 2 || e->args[0]->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "miniperl: push expects @array, value");
        MplArray *a = mpl_array_find(e->args[0]->text);
        if (!a) cf_micro_diag_error_at(e->line, 0, "miniperl: unknown array '%s'", e->args[0]->text);
        uint16_t v = mpl_lower_expr(l, e->args[1]);
        return mpl_array_push(l, a, v);
    }
    if (!strcmp(name, "pop")) {
        if (e->nargs != 1 || e->args[0]->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "miniperl: pop expects @array");
        MplArray *a = mpl_array_find(e->args[0]->text);
        if (!a) cf_micro_diag_error_at(e->line, 0, "miniperl: unknown array '%s'", e->args[0]->text);
        return mpl_array_pop(l, a);
    }
    unsigned sub = mpl_find_sub(name);
    if (sub != UINT32_MAX) {
        MplSub *fn = &g_unit.prog->subs[sub];
        if (e->nargs > fn->nparams)
            cf_micro_diag_error_at(e->line, 0,
                "miniperl: %s takes %u argument(s), got %u", name,
                fn->nparams, e->nargs);
        uint16_t args[MPL_MAX_ARGS];
        for (unsigned i = 0; i < e->nargs; i++)
            args[i] = mpl_lower_expr(l, e->args[i]);
        for (unsigned i = e->nargs; i < fn->nparams; i++) args[i] = mpl_const(0);
        for (unsigned i = 0; i < fn->nparams; i++) {
            uint16_t a = mpl_node(OP_ARG, 0, (uint8_t)i, args[i], WIRE_NONE,
                                  WIRE_NONE, 8);
            g_cf.nodes[a].next = UINT16_MAX;
        }
        uint16_t call = mpl_node(OP_CORE_CALL, 0, (uint8_t)fn->nparams,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                 (int32_t)g_unit.fn_cores[sub]);
        g_cf.nodes[call].next = 0;
        l->core->has_calls = true;
        return call;
    }
    cf_micro_diag_error_at(e->line, 0, "miniperl: unknown function '%s'", name);
}

static uint16_t mpl_lower_expr(MplLower *l, MplExpr *e) {
    switch (e->kind) {
    case MPL_E_NUM:
        return mpl_const(e->num);
    case MPL_E_STR:
        return mpl_str_addr(e->str);
    case MPL_E_VAR: {
        if (e->text[0] == '@') {
            MplArray *a = mpl_array_find(e->text);
            if (!a) cf_micro_diag_error_at(e->line, 0, "miniperl: unknown array '%s'", e->text);
            return mpl_glob_load(a->off);
        }
        if (e->text[0] == '%')
            cf_micro_diag_error_at(e->line, 0, "miniperl: hashes are not supported yet");
        unsigned slot = 0;
        uint32_t glob = 0;
        if (mpl_resolve(l, e->text, &slot, &glob) == 1)
            return mpl_glob_load(glob);
        return mpl_slot_read(slot);
    }
    case MPL_E_LIST:
        cf_micro_diag_error_at(e->line, 0, "miniperl: list literals are not supported yet");
    case MPL_E_UNARY: {
        uint16_t a = mpl_lower_expr(l, e->a);
        if (!strcmp(e->text, "-")) {
            uint16_t z = mpl_const(0);
            return mpl_node(OP_SUB, FLAG_PURE, 0, z, a, WIRE_NONE, 0);
        }
        if (!strcmp(e->text, "+")) return a;
        if (!strcmp(e->text, "!"))
            return mpl_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, a, WIRE_NONE, WIRE_NONE, 0);
        if (!strcmp(e->text, "~"))
            return mpl_node(OP_BITNOT, FLAG_PURE, 0, a, WIRE_NONE, WIRE_NONE, 0);
        cf_micro_diag_error_at(e->line, 0, "miniperl: unsupported unary '%s'", e->text);
    }
    case MPL_E_INCDEC: {
        if (e->a->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "miniperl: ++/-- expects a scalar variable");
        unsigned slot = 0;
        uint32_t glob = 0;
        bool is_glob = mpl_resolve(l, e->a->text, &slot, &glob) == 1;
        uint16_t old = is_glob ? mpl_glob_load(glob) : mpl_slot_read(slot);
        uint16_t nv = mpl_node(e->text[0] == '+' ? OP_ADD : OP_SUB, FLAG_PURE, 0,
                               old, mpl_const(1), WIRE_NONE, 0);
        if (is_glob) mpl_glob_store(glob, nv);
        else mpl_slot_write(slot, nv);
        return e->num ? old : nv;
    }
    case MPL_E_ASSIGN: {
        if (e->a->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "miniperl: assignment target must be a variable");
        if (e->a->text[0] == '@') {
            MplArray *a = mpl_array_find(e->a->text);
            if (!a) cf_micro_diag_error_at(e->line, 0, "miniperl: unknown array '%s'", e->a->text);
            uint16_t v = mpl_lower_expr(l, e->b);
            uint16_t addr = mpl_elem_addr(a, mpl_const(0));
            mpl_node(OP_MEM_ST, 0, MEM_I64, addr, WIRE_NONE, v, 0);
            mpl_glob_store(a->off, mpl_const(1));
            return v;
        }
        unsigned slot = 0;
        uint32_t glob = 0;
        bool is_glob = mpl_resolve(l, e->a->text, &slot, &glob) == 1;
        uint16_t rhs = mpl_lower_expr(l, e->b);
        mpl_var_set_str(l, e->a->text, mpl_expr_is_str(l, e->b));
        if (strcmp(e->text, "=") != 0) {
            uint16_t cur = is_glob ? mpl_glob_load(glob) : mpl_slot_read(slot);
            if (!strcmp(e->text, "+=")) rhs = mpl_node(OP_ADD, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (!strcmp(e->text, "-=")) rhs = mpl_node(OP_SUB, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (!strcmp(e->text, "*=")) rhs = mpl_node(OP_MUL, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (!strcmp(e->text, "/=")) rhs = mpl_node(OP_SDIV, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (!strcmp(e->text, ".=")) rhs = mpl_concat(l, cur, rhs);
        }
        if (is_glob) mpl_glob_store(glob, rhs);
        else mpl_slot_write(slot, rhs);
        return rhs;
    }
    case MPL_E_OP: {
        uint16_t a = mpl_lower_expr(l, e->a);
        uint16_t b = mpl_lower_expr(l, e->b);
        if (!strcmp(e->text, "+")) return mpl_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (!strcmp(e->text, "-")) return mpl_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (!strcmp(e->text, "*")) return mpl_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (!strcmp(e->text, "/")) return mpl_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (!strcmp(e->text, "%")) return mpl_node(OP_SMOD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (!strcmp(e->text, ".")) return mpl_concat(l, a, b);
        if (!strcmp(e->text, "&&"))
            return mpl_node(OP_MUX, FLAG_PURE, 0, b, mpl_const(0), a, 0);
        if (!strcmp(e->text, "||"))
            return mpl_node(OP_MUX, FLAG_PURE, 0, a, b, a, 0);
        int cc = mpl_cmp_cc(e->text);
        if (cc >= 0)
            return mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, (uint8_t)cc, a, b, WIRE_NONE, 0);
        cf_micro_diag_error_at(e->line, 0, "miniperl: unsupported operator '%s'", e->text);
    }
    case MPL_E_TERNARY: {
        uint16_t c = mpl_lower_expr(l, e->a);
        uint16_t t = mpl_lower_expr(l, e->b);
        uint16_t f = mpl_lower_expr(l, e->c);
        return mpl_node(OP_MUX, FLAG_PURE, 0, t, f, c, 0);
    }
    case MPL_E_CALL:
        return mpl_lower_call(l, e);
    }
    cf_micro_diag_error_at(e->line, 0, "miniperl: unsupported expression");
}

/* --- statements ----------------------------------------------------------- */

static void mpl_lower_stmt(MplLower *l, MplStmt *s);

static void mpl_lower_block(MplLower *l, MplStmt **body, unsigned n) {
    for (unsigned i = 0; i < n; i++) mpl_lower_stmt(l, body[i]);
}

static void mpl_lower_stmt(MplLower *l, MplStmt *s) {
    switch (s->kind) {
    case MPL_S_BLOCK:
        mpl_lower_block(l, s->body, s->nbody);
        return;
    case MPL_S_EXPR:
        (void)mpl_lower_expr(l, s->e);
        return;
    case MPL_S_DECL: {
        /* `my ($a, $b) = @_;`: the parameters are already bound to slots
         * 0..nparams-1 by the sub binder, so this is a no-op for those names.
         * Names beyond the supplied arguments stay zero. */
        if (s->decl_my && s->e && s->e->kind == MPL_E_VAR &&
            !strcmp(s->e->text, "@_")) {
            for (unsigned i = 0; i < s->nnames; i++) {
                unsigned slot = 0;
                uint32_t glob = 0;
                if (mpl_resolve(l, s->names[i], &slot, &glob) == 0 && i < l->nparams)
                    mpl_slot_write(slot, mpl_arg_get(l, i));
            }
            return;
        }
        if (s->text[0] == '%')
            cf_micro_diag_error_at(s->line, 0, "miniperl: hashes are not supported yet");
        unsigned slot = 0;
        uint32_t glob = 0;
        int is_glob = mpl_resolve(l, s->text, &slot, &glob);
        uint16_t init = s->e ? mpl_lower_expr(l, s->e) : mpl_const(0);
        mpl_var_set_str(l, s->text, mpl_expr_is_str(l, s->e));
        if (is_glob) mpl_glob_store(glob, init);
        else mpl_slot_write(slot, init);
        return;
    }
    case MPL_S_PRINT: {
        if (s->e) {
            uint16_t v = mpl_lower_expr(l, s->e);
            /* A string literal or a variable known to hold a string prints
             * with %s; everything else (including arithmetic) is an integer. */
            bool is_str = mpl_expr_is_str(l, s->e);
            if (is_str) mpl_printf_str_str(l, "%s", v);
            else mpl_printf_str_int(l, "%lld", v);
        }
        if (!strcmp(s->text, "say")) mpl_printf_str(l, "\n");
        return;
    }
    case MPL_S_IF: {
        uint16_t c = mpl_lower_expr(l, s->e);
        uint32_t else_l = cf_new_label(s->line), end_l = cf_new_label(s->line);
        mpl_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)else_l);
        mpl_lower_block(l, s->body, s->nbody);
        bool has_else = s->nels > 0;
        if (has_else)
            mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_l);
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)else_l);
        for (unsigned i = 0; i < s->nels; i++) {
            MplStmt *branch = s->els[i];
            if (branch->kind == MPL_S_IF) {
                uint16_t bc = mpl_lower_expr(l, branch->e);
                uint32_t next_l = cf_new_label(branch->line);
                mpl_node(OP_BRZ, 0, 0, bc, WIRE_NONE, WIRE_NONE, (int32_t)next_l);
                mpl_lower_block(l, branch->body, branch->nbody);
                mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_l);
                mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_l);
            } else {
                mpl_lower_block(l, branch->body, branch->nbody);
            }
        }
        if (has_else)
            mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end_l);
        return;
    }
    case MPL_S_WHILE: {
        uint32_t top = cf_new_label(s->line), done = cf_new_label(s->line);
        if (l->loop_depth >= 32) mpl_die(s->line, "loops nested too deeply");
        unsigned depth = l->loop_depth++;
        l->break_labels[depth] = done;
        l->continue_labels[depth] = top;
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
        uint16_t c = mpl_lower_expr(l, s->e);
        mpl_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)done);
        mpl_lower_block(l, s->body, s->nbody);
        mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        l->loop_depth--;
        return;
    }
    case MPL_S_FOR: {
        if (!s->e || s->e->kind != MPL_E_VAR || s->e->text[0] != '@')
            cf_micro_diag_error_at(s->line, 0, "miniperl: foreach expects an @array");
        MplArray *a = mpl_array_find(s->e->text);
        if (!a) cf_micro_diag_error_at(s->line, 0, "miniperl: unknown array '%s'", s->e->text);
        unsigned vslot = 0;
        uint32_t vglob = 0;
        (void)mpl_resolve(l, s->text, &vslot, &vglob);
        unsigned islot = mpl_new_slot(l->core);
        mpl_slot_write(islot, mpl_const(0));
        uint32_t top = cf_new_label(s->line), done = cf_new_label(s->line),
                 cont = cf_new_label(s->line);
        if (l->loop_depth >= 32) mpl_die(s->line, "loops nested too deeply");
        unsigned depth = l->loop_depth++;
        l->break_labels[depth] = done;
        l->continue_labels[depth] = cont;
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
        uint16_t i = mpl_slot_read(islot);
        uint16_t len = mpl_glob_load(a->off);
        uint16_t c = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, len, WIRE_NONE, 0);
        mpl_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)done);
        uint16_t addr = mpl_elem_addr(a, i);
        uint16_t elem = mpl_node(OP_MEM_LD, FLAG_PURE, MEM_I64, addr, WIRE_NONE, WIRE_NONE, 0);
        mpl_slot_write(vslot, elem);
        mpl_lower_block(l, s->body, s->nbody);
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cont);
        uint16_t ni = mpl_node(OP_ADD, FLAG_PURE, 0, mpl_slot_read(islot),
                               mpl_const(1), WIRE_NONE, 0);
        mpl_slot_write(islot, ni);
        mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        l->loop_depth--;
        return;
    }
    case MPL_S_RETURN: {
        uint16_t v = s->e ? mpl_lower_expr(l, s->e) : mpl_const(0);
        mpl_node(OP_RET, 0, 0, v, WIRE_NONE, WIRE_NONE, 0);
        return;
    }
    case MPL_S_LOOPCTRL: {
        if (!strcmp(s->text, "exit")) {
            uint16_t code = s->e ? mpl_lower_expr(l, s->e) : mpl_const(0);
            mpl_call_ext1(l, mpl_exit_id(), code);
            mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        if (!strcmp(s->text, "die")) {
            mpl_printf_str(l, "died\n");
            mpl_call_ext1(l, mpl_exit_id(), mpl_const(1));
            mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        if (!l->loop_depth)
            cf_micro_diag_error_at(s->line, 0, "miniperl: %s outside a loop", s->text);
        unsigned depth = l->loop_depth - 1;
        uint32_t target = !strcmp(s->text, "last") ? l->break_labels[depth]
                                                   : l->continue_labels[depth];
        mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)target);
        return;
    }
    case MPL_S_SUB:
        return;
    }
    cf_micro_diag_error_at(s->line, 0, "miniperl: unsupported statement");
}

/* --- program -------------------------------------------------------------- */

static void mpl_setup_core(unsigned core_id, const char *name, unsigned arity,
                           bool is_main) {
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "%s", name);
    core->is_defined = true;
    core->is_static = !is_main;
    core->ret_type = (CType){.base = is_main ? TY_I32 : TY_I64};
    core->num_params = (uint8_t)arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (unsigned i = 0; i < arity; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
        (void)mpl_new_slot(core);
    }
    if (is_main) g_cf.main_core_id = (int32_t)core_id;
}

/* Top-level scalars and arrays become data-arena globals so subroutines and
 * the main chunk share them. */
static void mpl_scan_globals(MplProgram *prog) {
    for (unsigned i = 0; i < prog->ntop; i++) {
        MplStmt *s = prog->top[i];
        if (s->kind == MPL_S_DECL && s->text[0] != '@') {
            if (mpl_is_global(s->text)) continue;
            g_unit.global_names = realloc(g_unit.global_names,
                (g_unit.nglobals + 1) * sizeof(*g_unit.global_names));
            g_unit.global_cells = realloc(g_unit.global_cells,
                (g_unit.nglobals + 1) * sizeof(*g_unit.global_cells));
            g_unit.global_str = realloc(g_unit.global_str,
                (g_unit.nglobals + 1) * sizeof(*g_unit.global_str));
            if (!g_unit.global_names || !g_unit.global_cells || !g_unit.global_str)
                mpl_die(s->line, "out of memory");
            g_unit.global_str[g_unit.nglobals] = false;
            g_unit.global_names[g_unit.nglobals] = strdup(s->text);
            g_unit.global_cells[g_unit.nglobals] = mpl_global_alloc(s->text);
            g_unit.nglobals++;
        }
    }
    /* Arrays: a length word plus element storage. */
    for (unsigned i = 0; i < prog->ntop; i++) {
        MplStmt *s = prog->top[i];
        const char *aname = NULL;
        if (s->kind == MPL_S_EXPR && s->e && s->e->kind == MPL_E_CALL &&
            !strcmp(s->e->text, "push") && s->e->nargs > 0 &&
            s->e->args[0]->kind == MPL_E_VAR)
            aname = s->e->args[0]->text;
        if (!aname || aname[0] != '@' || mpl_array_find(aname)) continue;
        if (g_unit.narrays >= 64)
            mpl_die(s->line, "too many arrays");
        g_cf.data_used = (g_cf.data_used + 7u) & ~7u;
        uint32_t size = 8u + 8u * 4096u;
        if (g_cf.global_count >= MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
            mpl_die(s->line, "array storage limit exceeded");
        MplArray *a = &g_unit.arrays[g_unit.narrays++];
        memset(a, 0, sizeof(*a));
        snprintf(a->name, sizeof(a->name), "%s", aname);
        a->off = g_cf.data_used;
        a->cap = 4096;
        GlobalVar *g = &g_cf.globals[g_cf.global_count++];
        memset(g, 0, sizeof(*g));
        g->type = (CType){.base = TY_I64};
        g->data_off = a->off;
        g->byte_size = size;
        g->is_static = true;
        g->alignment = 8;
        snprintf(g->name, sizeof(g->name), "__cf_mpl_arr_%s", aname + 1);
        g_cf.data_used += size;
    }
}

static void mpl_lower_sub(MplProgram *prog, unsigned idx) {
    MplSub *sub = &prog->subs[idx];
    MplLower l;
    memset(&l, 0, sizeof(l));
    l.core = &g_cf.cores[g_unit.fn_cores[idx]];
    l.is_sub = true;
    IPCore *core = l.core;
    core->start_node = g_cf.node_count;
    l.nparams = sub->nparams;
    for (unsigned i = 0; i < sub->nparams; i++) {
        if (l.nvars >= MPL_MAX_VARS)
            mpl_die(sub->line, "too many parameters");
        snprintf(l.vars[l.nvars].name, sizeof(l.vars[l.nvars].name), "%s",
                 sub->params[i]->text);
        l.vars[l.nvars].slot = i;
        l.nvars++;
    }
    mpl_lower_block(&l, sub->body, sub->nbody);
    mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
}

void mpl_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    static MplProgram prog;
    memset(&g_unit, 0, sizeof(g_unit));
    memset(&prog, 0, sizeof(prog));
    mpl_parse(source, path, &prog);
    g_unit.prog = &prog;

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("miniperl", path, source);

    mpl_scan_globals(&prog);

    unsigned main_core = g_cf.core_count++;
    mpl_setup_core(main_core, "main", 0, true);
    for (unsigned i = 0; i < prog.nsubs; i++) {
        unsigned core = g_cf.core_count++;
        g_unit.fn_cores[i] = core;
        mpl_setup_core(core, prog.subs[i].name, prog.subs[i].nparams, false);
    }

    for (unsigned i = 0; i < prog.nsubs; i++) mpl_lower_sub(&prog, i);

    MplLower ml;
    memset(&ml, 0, sizeof(ml));
    ml.core = &g_cf.cores[main_core];
    MplLower *l = &ml;
    IPCore *main = ml.core;
    main->start_node = g_cf.node_count;
    mpl_lower_block(l, prog.top, prog.ntop);
    mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;

    int64_t parsed = cf_now_ns();
    cf_codegen(start, parsed, cf_now_ns());
}
