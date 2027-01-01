/* cfperl: direct IR lowering for the bootstrap subset.
 *
 * Scalars live in slots unless a subroutine references a top-level name.
 * Read-only integer arrays use packed literals. Mutable integer arrays
 * grow on hosted targets and use bounded storage on small targets. */
#include "cfperl.h"
#include "diag.h"

#include <stdarg.h>
#include <stdlib.h>

typedef struct {
    CfStr name;
    uint32_t slot;  /* global byte offset if shared */
    bool shared;
    CType type;
    enum { MPL_NONE, MPL_FILE, MPL_DIR } handle;
} MplVar;

typedef struct {
    CfStr name;
    uint32_t off, items, cap;
    unsigned count;      /* nonzero for a read-only literal */
    uint8_t scale;
    bool mutated;
} MplArray;

typedef struct {
    IPCore *core;
    MplVar vars[MPL_MAX_VARS];
    unsigned nvars;
    unsigned loop_depth;
    uint32_t break_labels[32];
    uint32_t continue_labels[32];
    unsigned nparams;          /* @_ holds params 0..nparams-1 */
} MplLower;

enum { MPL_NUMBER, MPL_TEXT, MPL_LENGTH, MPL_APPEND, MPL_HELPERS };
enum { MPL_BUF_SIZE = 1024, MPL_STACK_CAP = 4096 };

typedef struct MplBuffer {
    struct MplBuffer *next;
    uint32_t off, cap;
} MplBuffer;

typedef struct {
    unsigned helpers[MPL_HELPERS];
    MplBuffer *buffers;
    MplProgram *prog;
    MplVar *globals;
    unsigned nglobals;
    MplArray arrays[64];
    unsigned narrays;
    unsigned fn_cores[MPL_MAX_FUNCS];
} MplUnit;

static MplUnit g_unit;

/* A scalar must hold either an integer or a pointer. On small targets
 * wider arguments use an indirect ABI, so use the native word throughout. */
static uint8_t mpl_type(void) {
    return cf_ptr_size() == 2 ? TY_I16 : cf_ptr_size() == 4 ? TY_I32 : TY_I64;
}

static uint8_t mpl_mem(void) {
    return cf_ptr_size() == 2 ? MEM_I16 : cf_ptr_size() == 4 ? MEM_I32 : MEM_I64;
}

static uint8_t mpl_scale(void) {
    return cf_ptr_size() == 2 ? 1 : cf_ptr_size() == 4 ? 2 : 3;
}

static const char *mpl_int_format(void) {
    return cf_ptr_size() == 8 ? "%lld" : "%d";
}

/* --- IR helpers ----------------------------------------------------------- */

static uint16_t mpl_node(uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_micro_diag_error_at(0, 0, "cfperl: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t mpl_const(int64_t v) {
    uint32_t idx = cf_add_const(v);
    return mpl_node(OP_CONST, FLAG_PURE | (v >= 0 ? FLAG_NONNEG : 0), 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)idx);
}

static unsigned mpl_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(0, 0, "cfperl: too many local slots in function");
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

/* These flat images load the literal pool into writable RAM and have
 * no separate global-data relocation. Reserve zeroed storage in the image. */
static bool mpl_flat_ram(void) {
    return cf_target_cpm() || g_cf.target_arch == ARCH_6502;
}

static uint32_t mpl_global_alloc(CfStr name, uint32_t size) {
    if (mpl_flat_ram()) {
        uint32_t off = cf_reserve_literal(size);
        memset(g_cf.str_pool + off, 0, size);
        return off;
    }
    uint32_t align = cf_ptr_size();
    g_cf.data_used = (g_cf.data_used + align - 1) & ~(align - 1);
    if (g_cf.global_count >= MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        cf_micro_diag_error_at(0, 0, "cfperl: global storage limit exceeded");
    uint32_t off = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    memset(g, 0, sizeof(*g));
    g->type = (CType){.base = mpl_type()};
    g->data_off = off;
    g->byte_size = size;
    g->is_static = true;
    g->alignment = align;
    cf_str_terminate(g->name, name);
    g_cf.data_used += size;
    return off;
}

static uint16_t mpl_glob_addr(uint32_t off) {
    return mpl_node(mpl_flat_ram() ? OP_STR_ADDR : OP_GLOB_ADDR, FLAG_PURE, 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
}

static uint16_t mpl_glob_load(uint32_t off) {
    return mpl_node(OP_MEM_LD, FLAG_PURE, mpl_mem(), mpl_glob_addr(off),
                    WIRE_NONE, WIRE_NONE, 0);
}

static void mpl_glob_store(uint32_t off, uint16_t value) {
    mpl_node(OP_MEM_ST, 0, mpl_mem(), mpl_glob_addr(off), WIRE_NONE, value, 0);
}

static uint16_t mpl_str_addr(CfStr s) {
    uint32_t off = cf_reserve_literal(s.len + 1);
    cf_str_terminate((char *)g_cf.str_pool + off, s);
    return mpl_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)off);
}

/* --- externs -------------------------------------------------------------- */

static int mpl_extern(const char *name, uint8_t nparams, bool variadic,
                      CType ret, const CType *params) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        cf_micro_diag_error_at(0, 0, "cfperl: too many native symbols");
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

/* Keep fixed arguments separate from the numbered vararg slots. */
static uint16_t mpl_call(MplLower *l, uint8_t op, unsigned id,
                         const uint16_t *args, uint8_t nargs, uint8_t fixed) {
    for (uint8_t i = 0; i < nargs; i++) {
        unsigned width = cf_ptr_size();
        if (op == OP_EXTERN_CALL && i < fixed)
            width = cf_type_size(g_cf.param_types[g_cf.externs[id].param_offset + i]);
        uint16_t a = mpl_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, width);
        g_cf.nodes[a].next = i < fixed ? UINT16_MAX : (uint16_t)(i - fixed);
    }
    uint16_t call = mpl_node(op, 0, nargs, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)id);
    g_cf.nodes[call].next = nargs - fixed;
    l->core->has_calls = true;
    return call;
}

static uint16_t mpl_call_ext1(MplLower *l, int id, uint16_t a0) {
    return mpl_call(l, OP_EXTERN_CALL, id, &a0, 1, 1);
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
    return mpl_extern("strlen", 1, false, (CType){.base = mpl_type()}, params);
}

static void mpl_printf_str(MplLower *l, const char *s) {
    uint16_t addr = mpl_str_addr(cf_str_cstr(s));
    mpl_call_ext1(l, mpl_printf_id(), addr);
}

static void mpl_printf_str_str(MplLower *l, const char *fmt, uint16_t str) {
    uint16_t addr = mpl_str_addr(cf_str_cstr(fmt));
    uint16_t args[2] = {addr, str};
    mpl_call(l, OP_EXTERN_CALL, mpl_printf_id(), args, 2, 1);
}

static void mpl_printf_str_int(MplLower *l, const char *fmt, uint16_t val) {
    uint16_t addr = mpl_str_addr(cf_str_cstr(fmt));
    uint16_t args[2] = {addr, val};
    mpl_call(l, OP_EXTERN_CALL, mpl_printf_id(), args, 2, 1);
}

/* --- scope helpers -------------------------------------------------------- */

static MplVar *mpl_global(CfStr name) {
    for (unsigned i = 0; i < g_unit.nglobals; i++)
        if (cf_str_eq(g_unit.globals[i].name, name)) return &g_unit.globals[i];
    return NULL;
}

static MplVar *mpl_lookup(MplLower *l, CfStr name) {
    for (unsigned i = l->nvars; i-- > 0;)
        if (cf_str_eq(l->vars[i].name, name)) return &l->vars[i];
    return mpl_global(name);
}

static const CType mpl_string = {.base = TY_I8, .ptr_depth = 1};

static CType mpl_expr_type(MplLower *l, MplExpr *e);

static const StructField *mpl_field(MplLower *l, MplExpr *e) {
    CType ptr = mpl_expr_type(l, e->a);
    if (!ptr.ptr_depth || ptr.base < TY_STRUCT_BASE ||
        (unsigned)(ptr.base - TY_STRUCT_BASE) >= g_unit.prog->nrecords)
        mpl_die(e->line, "field access requires ptr<Struct>");
    const StructDef *record = &g_unit.prog->records[ptr.base - TY_STRUCT_BASE];
    for (unsigned i = 0; i < record->num_fields; i++)
        if (cf_str_eq(record->fields[i].name, e->text)) return &record->fields[i];
    mpl_die(e->line, "%s has no field '%.*s'", record->name, CF_STR_FMT(e->text));
}

/* AUDIT[BLACK] PERL-02 (source): flow-insensitive var->type mutation -> SIGSEGV; sub str -> raw addr */
static CType mpl_expr_type(MplLower *l, MplExpr *e) {
    CType number = {.base = mpl_type()};
    if (!e) return number;
    if (e->kind == MPL_E_FIELD) return mpl_field(l, e)->type;
    if (e->kind == MPL_E_CALL || e->kind == MPL_E_EXTERN) {
        MplExtern *fn = mpl_external(g_unit.prog->externs, e->text);
        if (fn) return fn->result;
    }
    if (e->kind == MPL_E_VAR) {
        MplVar *v = mpl_lookup(l, e->text);
        if (v) return v->type;
    }
    if (e->kind == MPL_E_STR || e->kind == MPL_E_READ || e->kind == MPL_E_READDIR ||
        (e->kind == MPL_E_OP && MPL_IS(e->text, "."))) return mpl_string;
    return number;
}

static bool mpl_is_string(CType type) {
    return type.ptr_depth && type.base == TY_I8;
}

static bool mpl_expr_is_str(MplLower *l, MplExpr *e) {
    return mpl_is_string(mpl_expr_type(l, e));
}

/* AUDIT[BLACK] PERL-01 (verified): no block scopes; my $x in sub/block overwrites outer/global $x */
static MplVar *mpl_resolve(MplLower *l, CfStr name) {
    MplVar *v = mpl_lookup(l, name);
    if (v) {
        /* Subs lower before main. Only a reference outside main forces a
         * top-level scalar into addressable storage. */
        if (v->slot == UINT32_MAX) {
            v->shared = true;
            v->slot = mpl_global_alloc(name, cf_ptr_size());
        }
        return v;
    }
    if (l->nvars == MPL_MAX_VARS)
        cf_micro_diag_error_at(0, 0, "cfperl: too many variables in scope");
    v = &l->vars[l->nvars++];
    v->name = name;
    v->slot = mpl_new_slot(l->core);
    mpl_slot_write(v->slot, mpl_const(0));
    return v;
}

static uint16_t mpl_read(MplVar *v) {
    return v->shared ? mpl_glob_load(v->slot) : mpl_slot_read(v->slot);
}

static void mpl_write(MplVar *v, uint16_t value) {
    if (v->shared) mpl_glob_store(v->slot, value);
    else mpl_slot_write(v->slot, value);
}

static MplArray *mpl_array_find(CfStr name) {
    for (unsigned i = 0; i < g_unit.narrays; i++)
        if (cf_str_eq(g_unit.arrays[i].name, name)) return &g_unit.arrays[i];
    return NULL;
}

static unsigned mpl_find_sub(CfStr name) {
    for (unsigned i = 0; i < g_unit.prog->nsubs; i++)
        if (cf_str_eq(g_unit.prog->subs[i].name, name)) return i;
    return UINT32_MAX;
}

static int mpl_cmp_cc(CfStr op) {
    if (MPL_IS(op, "==")) return CC_EQ;
    if (MPL_IS(op, "!=")) return CC_NE;
    if (MPL_IS(op, "<")) return CC_LT;
    if (MPL_IS(op, ">")) return CC_GT;
    if (MPL_IS(op, "<=")) return CC_LE;
    if (MPL_IS(op, ">=")) return CC_GE;
    return -1;
}

/* --- expressions ---------------------------------------------------------- */

static uint16_t mpl_lower_expr(MplLower *l, MplExpr *e);

#include "mpl_io.inc"
#include "mpl_console.inc"

/* @_ is the argument array of the current subroutine: its params bound as
 * slots, so `my ($n) = @_;` and `$_[0]` both read them. */

/* The i-th argument of the current subroutine: parameter slots are the first
 * nparams slots the setup allocated and the binder named. */
static uint16_t mpl_arg_get(MplLower *l, unsigned i) {
    if (i >= l->nparams) return mpl_const(0);
    return mpl_slot_read(i);
}

/* Always relocate the base symbol. Inline storage skips the length
 * word with a memory displacement. Heap storage holds only elements. */
static uint16_t mpl_array_length(MplArray *a) {
    return a->count ? mpl_const(a->count) : mpl_glob_load(a->off);
}

static uint16_t mpl_elem_load(MplArray *a, uint16_t index) {
    if (a->count) {
        static const uint8_t kinds[] = {MEM_U8, MEM_U16, MEM_U32, MEM_I64};
        uint16_t base = mpl_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                 WIRE_NONE, (int32_t)a->off);
        return mpl_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(kinds[a->scale], a->scale),
                        base, index, WIRE_NONE, 0);
    }
    return mpl_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(mpl_mem(), mpl_scale()),
                    a->items ? mpl_glob_load(a->items) : mpl_glob_addr(a->off),
                    index, WIRE_NONE, a->items ? 0 : cf_ptr_size());
}

static void mpl_elem_store(MplArray *a, uint16_t index, uint16_t value) {
    mpl_node(OP_MEM_ST, 0, MEM_AUX(mpl_mem(), mpl_scale()),
             a->items ? mpl_glob_load(a->items) : mpl_glob_addr(a->off),
             index, value, a->items ? 0 : cf_ptr_size());
}

static uint16_t mpl_array_push(MplLower *l, MplArray *a, uint16_t v) {
    uint16_t len = mpl_glob_load(a->off);
    uint32_t room = cf_new_label(0);
    uint16_t cap = a->items ? mpl_glob_load(a->cap) : mpl_const(MPL_STACK_CAP);
    uint16_t full = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, len, cap, WIRE_NONE, 0);
    mpl_label(OP_BRZ, full, room);
    if (a->items) {
        uint32_t fail = cf_new_label(0);
        uint16_t limit = mpl_const(cf_ptr_size() == 4 ? INT32_MAX / 8 - 4 : INT64_MAX / 16 - 4);
        uint16_t safe = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, cap, limit, WIRE_NONE, 0);
        mpl_label(OP_BRZ, safe, fail);
        uint16_t next = mpl_binary(OP_ADD, mpl_binary(OP_ADD, cap, cap), mpl_const(4));
        uint16_t bytes = mpl_binary(OP_MUL, next, mpl_const(cf_ptr_size()));
        CType params[] = {mpl_string, {.base = mpl_type()}};
        int id = mpl_extern("realloc", 2, false, mpl_string, params);
        uint16_t args[] = {mpl_glob_load(a->items), bytes};
        uint16_t ptr = mpl_call(l, OP_EXTERN_CALL, id, args, 2, 2);
        mpl_label(OP_BRZ, ptr, fail);
        mpl_glob_store(a->items, ptr);
        mpl_glob_store(a->cap, next);
        mpl_label(OP_JMP, WIRE_NONE, room);
        mpl_label(OP_LABEL, WIRE_NONE, fail);
        mpl_call_ext1(l, mpl_exit_id(), mpl_const(1));
    }
    mpl_node(OP_RET, 0, 0, mpl_const(1), WIRE_NONE, WIRE_NONE, 0);
    mpl_label(OP_LABEL, WIRE_NONE, room);
    mpl_elem_store(a, len, v);
    uint16_t newlen = mpl_node(OP_ADD, FLAG_PURE, 0, len, mpl_const(1),
                               WIRE_NONE, 0);
    mpl_glob_store(a->off, newlen);
    return newlen;
}

static uint16_t mpl_array_pop(MplLower *l, MplArray *a) {
    unsigned slot = mpl_new_slot(l->core);
    mpl_slot_write(slot, mpl_const(0));
    uint32_t done = cf_new_label(0);
    uint16_t len = mpl_glob_load(a->off);
    mpl_label(OP_BRZ, len, done);
    uint16_t index = mpl_binary(OP_SUB, len, mpl_const(1));
    mpl_slot_write(slot, mpl_elem_load(a, index));
    mpl_glob_store(a->off, index);
    mpl_label(OP_LABEL, WIRE_NONE, done);
    return mpl_slot_read(slot);
}

static uint16_t mpl_pair_format(bool left_str, bool right_str) {
    char fmt[9];
    int len = snprintf(fmt, sizeof(fmt), "%s%s", left_str ? "%s" : mpl_int_format(),
                       right_str ? "%s" : mpl_int_format());
    return mpl_str_addr(cf_str(fmt, (size_t)len));
}

/* Stored concatenations use a separate buffer for each expression. */
/* AUDIT[BLACK] PERL-03 (source): 1024B static buffer per AST site truncates & aliases across calls */
static uint16_t mpl_concat(MplLower *l, uint16_t a, bool left_str, uint16_t b, bool right_str) {
    const uint32_t size = MPL_BUF_SIZE;
    uint32_t off = mpl_global_alloc(CF_STR_LIT("__cf_mpl_buf"), size);
    uint16_t buf = mpl_glob_addr(off);
    if (mpl_console()) {
        if (!left_str || !right_str)
            mpl_die(0, "stored console concatenations require two strings");
        uint16_t len = mpl_helper(l, MPL_APPEND, (uint16_t[]){a, buf, mpl_const(0)});
        mpl_helper(l, MPL_APPEND, (uint16_t[]){b, buf, len});
        return buf;
    }
    CType params[3] = {{.base = TY_I8, .ptr_depth = 1}, {.base = cf_ptr_size() == 4 ? TY_U32 : TY_U64},
                       {.base = TY_I8, .ptr_depth = 1}};
    int id = mpl_extern("snprintf", 3, true, (CType){.base = TY_I32}, params);
    uint16_t fmt = mpl_pair_format(left_str, right_str);
    uint16_t args[5] = {buf, mpl_const(size), fmt, a, b};
    mpl_call(l, OP_EXTERN_CALL, id, args, 5, 3);
    return buf;
}

/* Clear unspecified upper bits on narrow ABI results. The same conversion
 * supplies the sign/zero extension required for narrow fixed arguments. */
static uint16_t mpl_convert(uint16_t value, CType type) {
    if (type.ptr_depth) return value;
    if (type.base == TY_VOID) return mpl_const(0);
    unsigned shift = 8 * (cf_ptr_size() - cf_type_size(type));
    if (!shift) return value;
    bool uns = type.base == TY_U8 || type.base == TY_U16 || type.base == TY_U32;
    uint16_t high = mpl_node(OP_SHL_IMM, FLAG_PURE, shift, value, WIRE_NONE, WIRE_NONE, 0);
    return mpl_node(uns ? OP_LSR_IMM : OP_ASR_IMM, FLAG_PURE, shift, high, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t mpl_foreign_call(MplLower *l, MplExpr *e, MplExtern *fn) {
    if (fn->arity != e->nargs)
        mpl_die(e->line, "%.*s takes %u argument(s), got %u", CF_STR_FMT(fn->name), fn->arity, e->nargs);
    uint16_t args[MPL_MAX_ARGS];
    for (unsigned i = 0; i < fn->arity; i++) {
        MplExpr *arg = e->args[i];
        CType type = fn->params[i];
        CType actual = mpl_expr_type(l, arg);
        bool null = arg->kind == MPL_E_NUM && !arg->num;
        bool valid = !type.ptr_depth ? !actual.ptr_depth :
                     type.base == TY_VOID ? actual.ptr_depth || null :
                     actual.ptr_depth && type.base == actual.base;
        if (!valid) mpl_die(arg->line, "%.*s argument %u expects %s", CF_STR_FMT(fn->name),
                            i + 1, !type.ptr_depth ? "an integer" : type.base == TY_I8 ? "str" : "ptr");
        args[i] = mpl_convert(mpl_lower_expr(l, arg), type);
    }
    char name[CF_IDENT_SIZE];
    cf_str_terminate(name, fn->name);
    int id = mpl_extern(name, fn->arity, false, fn->result, fn->params);
    uint16_t result = mpl_call(l, OP_EXTERN_CALL, id, args, fn->arity, fn->arity);
    return mpl_convert(result, fn->result);
}

/* Decimal length includes a minus sign. Signed division works even for
 * the most negative integer, without building a temporary string. */
static uint16_t mpl_decimal_length(MplLower *l, uint16_t v) {
    unsigned n = mpl_new_slot(l->core), digits = mpl_new_slot(l->core);
    mpl_slot_write(n, v);
    mpl_slot_write(digits, mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                   v, mpl_const(0), WIRE_NONE, 0));
    uint32_t top = cf_new_label(0), done = cf_new_label(0);
    mpl_label(OP_LABEL, WIRE_NONE, top);
    mpl_slot_write(digits, mpl_binary(OP_ADD, mpl_slot_read(digits), mpl_const(1)));
    uint16_t q = mpl_binary(OP_SDIV, mpl_slot_read(n), mpl_const(10));
    mpl_slot_write(n, q);
    mpl_label(OP_BRZ, q, done);
    mpl_label(OP_JMP, WIRE_NONE, top);
    mpl_label(OP_LABEL, WIRE_NONE, done);
    return mpl_slot_read(digits);
}

static uint16_t mpl_lower_call(MplLower *l, MplExpr *e) {
    CfStr name = e->text;
    MplExtern *fn = mpl_external(g_unit.prog->externs, name);
    if (fn) return mpl_foreign_call(l, e, fn);
    if (MPL_IS(name, "print") || MPL_IS(name, "say")) {
        if (mpl_console()) {
            for (unsigned i = 0; i < e->nargs; i++) mpl_console_print(l, e->args[i], false);
            if (MPL_IS(name, "say")) mpl_newline(l);
            return mpl_const(e->nargs);
        }
        for (unsigned i = 0; i < e->nargs; i++) {
            uint16_t v = mpl_lower_expr(l, e->args[i]);
            bool is_str = mpl_expr_is_str(l, e->args[i]);
            if (is_str) mpl_printf_str_str(l, "%s", v);
            else mpl_printf_str_int(l, mpl_int_format(), v);
        }
        if (MPL_IS(name, "say")) mpl_printf_str(l, "\n");
        return mpl_const(e->nargs);
    }
    if (MPL_IS(name, "length")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "cfperl: length takes one argument");
        if (e->args[0]->kind == MPL_E_STR) return mpl_const(e->args[0]->text.len);
        if (e->args[0]->kind == MPL_E_NUM) {
            char buf[32];
            return mpl_const(snprintf(buf, sizeof(buf), "%lld", (long long)e->args[0]->num));
        }
        uint16_t str = mpl_lower_expr(l, e->args[0]);
        if (!mpl_expr_is_str(l, e->args[0])) return mpl_decimal_length(l, str);
        str = mpl_node(OP_MUX, FLAG_PURE, 0, str, mpl_str_addr(CF_STR_LIT("")), str, 0);
        if (mpl_console()) return mpl_helper(l, MPL_LENGTH, &str);
        return mpl_call_ext1(l, mpl_strlen_id(), str);
    }
    if (MPL_IS(name, "exit")) {
        uint16_t code = e->nargs ? mpl_lower_expr(l, e->args[0]) : mpl_const(0);
        mpl_call_ext1(l, mpl_exit_id(), code);
        return mpl_const(0);
    }
    if (MPL_IS(name, "abs")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "cfperl: abs takes one argument");
        uint16_t v = mpl_lower_expr(l, e->args[0]);
        uint16_t z = mpl_const(0);
        uint16_t neg = mpl_node(OP_SUB, FLAG_PURE, 0, z, v, WIRE_NONE, 0);
        return mpl_node(OP_MUX_CMP_IMM, FLAG_PURE, CC_LT, neg, v, v, 0);
    }
    if (MPL_IS(name, "int") || MPL_IS(name, "scalar") || MPL_IS(name, "defined")) {
        if (e->nargs != 1)
            cf_micro_diag_error_at(e->line, 0, "cfperl: %.*s takes one argument", CF_STR_FMT(name));
        return mpl_lower_expr(l, e->args[0]);
    }
    if (MPL_IS(name, "push")) {
        if (e->nargs < 2 || e->args[0]->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "cfperl: push expects @array, value");
        MplArray *a = mpl_array_find(e->args[0]->text);
        if (!a) cf_micro_diag_error_at(e->line, 0, "cfperl: unknown array '%.*s'", CF_STR_FMT(e->args[0]->text));
        if (a->count) return WIRE_NONE; /* already in the literal pool */
        uint16_t v = mpl_lower_expr(l, e->args[1]);
        return mpl_array_push(l, a, v);
    }
    if (MPL_IS(name, "pop")) {
        if (e->nargs != 1 || e->args[0]->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "cfperl: pop expects @array");
        MplArray *a = mpl_array_find(e->args[0]->text);
        if (!a) cf_micro_diag_error_at(e->line, 0, "cfperl: unknown array '%.*s'", CF_STR_FMT(e->args[0]->text));
        return mpl_array_pop(l, a);
    }
    unsigned sub = mpl_find_sub(name);
    if (sub != UINT32_MAX) {
        MplSub *fn = &g_unit.prog->subs[sub];
        if (e->nargs > fn->nparams)
            cf_micro_diag_error_at(e->line, 0,
                "cfperl: %.*s takes %u argument(s), got %u", CF_STR_FMT(name),
                fn->nparams, e->nargs);
        uint16_t args[MPL_MAX_ARGS];
        for (unsigned i = 0; i < e->nargs; i++)
            args[i] = mpl_lower_expr(l, e->args[i]);
        for (unsigned i = e->nargs; i < fn->nparams; i++) args[i] = mpl_const(0);
        return mpl_call(l, OP_CORE_CALL, g_unit.fn_cores[sub], args, fn->nparams, fn->nparams);
    }
    cf_micro_diag_error_at(e->line, 0, "cfperl: unknown function '%.*s'", CF_STR_FMT(name));
}

static uint16_t mpl_lower_expr(MplLower *l, MplExpr *e) {
    switch (e->kind) {
    case MPL_E_FIELD: {
        const StructField *field = mpl_field(l, e);
        uint16_t base = mpl_lower_expr(l, e->a);
        CType t = field->type;
        if (t.is_array) return mpl_binary(OP_ADD, base, mpl_const(field->offset));
        static const uint8_t kinds[] = {
            [TY_I8] = MEM_I8, [TY_U8] = MEM_U8, [TY_I16] = MEM_I16, [TY_U16] = MEM_U16,
            [TY_I32] = MEM_I32, [TY_U32] = MEM_U32, [TY_I64] = MEM_I64, [TY_U64] = MEM_I64
        };
        return mpl_node(OP_MEM_LD, FLAG_PURE, t.ptr_depth ? mpl_mem() : kinds[t.base],
                        base, WIRE_NONE, WIRE_NONE, (int32_t)field->offset);
    }
    case MPL_E_MATCH: {
        mpl_require_stdio(e->line);
        MplVar *topic = mpl_lookup(l, CF_STR_LIT("$_"));
        if (!topic || !mpl_is_string(topic->type)) mpl_die(e->line, "match requires a string in $_");
        CType params[] = {mpl_string, mpl_string};
        int id = mpl_extern("strstr", 2, false, mpl_string, params);
        uint16_t args[] = {mpl_read(topic), mpl_str_addr(e->text)};
        uint16_t hit = mpl_call(l, OP_EXTERN_CALL, id, args, 2, 2);
        return mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, hit, mpl_const(0), WIRE_NONE, 0);
    }
    case MPL_E_READDIR:
        return mpl_readdir(l, e);
    case MPL_E_READ:
        return mpl_readline(l, e);
    case MPL_E_NUM:
        return mpl_const(e->num);
    case MPL_E_STR:
        return mpl_str_addr(e->text);
    case MPL_E_VAR: {
        if (e->text.ptr[0] == '@') {
            MplArray *a = mpl_array_find(e->text);
            if (!a) cf_micro_diag_error_at(e->line, 0, "cfperl: unknown array '%.*s'", CF_STR_FMT(e->text));
            return mpl_array_length(a);
        }
        if (e->text.ptr[0] == '%')
            cf_micro_diag_error_at(e->line, 0, "cfperl: hashes are not supported yet");
        return mpl_read(mpl_resolve(l, e->text));
    }
    case MPL_E_METHOD: case MPL_E_HASHREF:
    case MPL_E_INDEX: case MPL_E_REAL: case MPL_E_LIST:
        cf_micro_diag_error_at(e->line, 0, "cfperl: list literals are not supported yet");
    case MPL_E_UNARY: {
        uint16_t a = mpl_lower_expr(l, e->a);
        if (MPL_IS(e->text, "-")) {
            uint16_t z = mpl_const(0);
            return mpl_node(OP_SUB, FLAG_PURE, 0, z, a, WIRE_NONE, 0);
        }
        if (MPL_IS(e->text, "+")) return a;
        if (MPL_IS(e->text, "!"))
            return mpl_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, a, WIRE_NONE, WIRE_NONE, 0);
        if (MPL_IS(e->text, "~"))
            return mpl_node(OP_BITNOT, FLAG_PURE, 0, a, WIRE_NONE, WIRE_NONE, 0);
        cf_micro_diag_error_at(e->line, 0, "cfperl: unsupported unary '%.*s'", CF_STR_FMT(e->text));
    }
    case MPL_E_INCDEC: {
        if (e->a->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "cfperl: ++/-- expects a scalar variable");
        MplVar *var = mpl_resolve(l, e->a->text);
        uint16_t old = mpl_read(var);
        uint16_t nv = mpl_node(e->text.ptr[0] == '+' ? OP_ADD : OP_SUB, FLAG_PURE, 0,
                               old, mpl_const(1), WIRE_NONE, 0);
        mpl_write(var, nv);
        return e->num ? old : nv;
    }
    case MPL_E_ASSIGN: {
        if (e->a->kind != MPL_E_VAR)
            cf_micro_diag_error_at(e->line, 0, "cfperl: assignment target must be a variable");
        if (e->a->text.ptr[0] == '@') {
            MplArray *a = mpl_array_find(e->a->text);
            if (!a) cf_micro_diag_error_at(e->line, 0, "cfperl: unknown array '%.*s'", CF_STR_FMT(e->a->text));
            uint16_t v = mpl_lower_expr(l, e->b);
            mpl_glob_store(a->off, mpl_const(0));
            mpl_array_push(l, a, v);
            return v;
        }
        MplVar *var = mpl_resolve(l, e->a->text);
        uint16_t rhs = mpl_lower_expr(l, e->b);
        bool string = mpl_expr_is_str(l, e->b);
        if (!MPL_IS(e->text, "=")) {
            uint16_t cur = mpl_read(var);
            if (MPL_IS(e->text, "+=")) rhs = mpl_node(OP_ADD, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (MPL_IS(e->text, "-=")) rhs = mpl_node(OP_SUB, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (MPL_IS(e->text, "*=")) rhs = mpl_node(OP_MUL, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (MPL_IS(e->text, "/=")) rhs = mpl_node(OP_SDIV, FLAG_PURE, 0, cur, rhs, WIRE_NONE, 0);
            else if (MPL_IS(e->text, ".=")) rhs = mpl_concat(l, cur, mpl_is_string(var->type), rhs, string);
            string = MPL_IS(e->text, ".=");
        }
        var->type = MPL_IS(e->text, "=") ? mpl_expr_type(l, e->b) :
                    string ? mpl_string : (CType){.base = mpl_type()};
        mpl_write(var, rhs);
        return rhs;
    }
    case MPL_E_OP: {
        uint16_t a = mpl_lower_expr(l, e->a);
        /* A guard may protect a pointer dereference or a side effect. */
        if (MPL_IS(e->text, "&&") || MPL_IS(e->text, "||")) {
            uint32_t done = cf_new_label(e->line);
            unsigned result = mpl_new_slot(l->core);
            mpl_slot_write(result, a);
            mpl_label(MPL_IS(e->text, "&&") ? OP_BRZ : OP_BRNZ, a, done);
            mpl_slot_write(result, mpl_lower_expr(l, e->b));
            mpl_label(OP_LABEL, WIRE_NONE, done);
            return mpl_slot_read(result);
        }
        bool concat = MPL_IS(e->text, ".");
        bool left_str = concat && mpl_expr_is_str(l, e->a);
        uint16_t b = mpl_lower_expr(l, e->b);
        if (concat) return mpl_concat(l, a, left_str, b, mpl_expr_is_str(l, e->b));
        if (MPL_IS(e->text, "+")) return mpl_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (MPL_IS(e->text, "-")) return mpl_node(OP_SUB, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (MPL_IS(e->text, "*")) return mpl_node(OP_MUL, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        /* AUDIT[BLACK] PERL-04 (verified): direct / uses integer OP_SDIV (7/2==3) vs dynamic double 3.5 */
        if (MPL_IS(e->text, "/")) return mpl_node(OP_SDIV, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        if (MPL_IS(e->text, "%")) return mpl_node(OP_SMOD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        int cc = mpl_cmp_cc(e->text);
        if (cc >= 0)
            return mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, (uint8_t)cc, a, b, WIRE_NONE, 0);
        cf_micro_diag_error_at(e->line, 0, "cfperl: unsupported operator '%.*s'", CF_STR_FMT(e->text));
    }
    case MPL_E_TERNARY: {
        uint16_t c = mpl_lower_expr(l, e->a);
        if (e->b->kind == MPL_E_NUM && e->c->kind == MPL_E_NUM)
            return mpl_node(OP_MUX, FLAG_PURE, 0, mpl_const(e->b->num), mpl_const(e->c->num), c, 0);
        uint32_t other = cf_new_label(e->line), done = cf_new_label(e->line);
        unsigned result = mpl_new_slot(l->core);
        mpl_label(OP_BRZ, c, other);
        mpl_slot_write(result, mpl_lower_expr(l, e->b));
        mpl_label(OP_JMP, WIRE_NONE, done);
        mpl_label(OP_LABEL, WIRE_NONE, other);
        mpl_slot_write(result, mpl_lower_expr(l, e->c));
        mpl_label(OP_LABEL, WIRE_NONE, done);
        return mpl_slot_read(result);
    }
    case MPL_E_EXTERN:
    case MPL_E_CALL:
        return mpl_lower_call(l, e);
    }
    cf_micro_diag_error_at(e->line, 0, "cfperl: unsupported expression");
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
            MPL_IS(s->e->text, "@_")) {
            for (unsigned i = 0; i < s->nnames; i++) {
                MplVar *var = mpl_resolve(l, s->names[i]);
                if (i < l->nparams && (var->shared || var->slot != i))
                    mpl_write(var, mpl_arg_get(l, i));
            }
            return;
        }
        if (s->text.ptr[0] == '@' && !s->e) return;
        if (s->text.ptr[0] == '%')
            cf_micro_diag_error_at(s->line, 0, "cfperl: hashes are not supported yet");
        MplVar *var = mpl_resolve(l, s->text);
        uint16_t init = s->e ? mpl_lower_expr(l, s->e) : mpl_const(0);
        var->type = mpl_expr_type(l, s->e);
        mpl_write(var, init);
        return;
    }
    case MPL_S_OPEN: case MPL_S_CLOSE: case MPL_S_OPENDIR: case MPL_S_CLOSEDIR:
        mpl_file_stmt(l, s);
        return;
    case MPL_S_PRINT: {
        if (mpl_console() && (!s->handle.len || MPL_IS(s->handle, "STDOUT"))) {
            mpl_console_print(l, s->e, MPL_IS(s->text, "say"));
            return;
        }
        uint16_t stream = s->handle.len && !MPL_IS(s->handle, "STDOUT")
                        ? mpl_stream(l, s->handle, s->line) : WIRE_NONE;
        MplExpr *e = s->e;
        /* Print concatenated strings directly, without a bounded temporary. */
        if (e && e->kind == MPL_E_OP && MPL_IS(e->text, ".")) {
            uint16_t a = mpl_lower_expr(l, e->a);
            bool left_str = mpl_expr_is_str(l, e->a);
            uint16_t b = mpl_lower_expr(l, e->b);
            bool right_str = mpl_expr_is_str(l, e->b);
            if (stream == WIRE_NONE) {
                uint16_t args[] = {mpl_pair_format(left_str, right_str), a, b};
                mpl_call(l, OP_EXTERN_CALL, mpl_printf_id(), args, 3, 1);
            } else {
                mpl_fprint(l, stream, a, left_str);
                mpl_fprint(l, stream, b, right_str);
            }
        } else if (e) {
            uint16_t v = mpl_lower_expr(l, e);
            bool string = mpl_expr_is_str(l, e);
            if (stream != WIRE_NONE) mpl_fprint(l, stream, v, string);
            else if (string) mpl_printf_str_str(l, "%s", v);
            else mpl_printf_str_int(l, mpl_int_format(), v);
        }
        if (MPL_IS(s->text, "say")) {
            if (stream == WIRE_NONE) mpl_printf_str(l, "\n");
            else mpl_fprint(l, stream, mpl_str_addr(CF_STR_LIT("\n")), true);
        }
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
        if (s->e->kind == MPL_E_READ || s->e->kind == MPL_E_READDIR) {
            MplVar *topic = mpl_resolve(l, CF_STR_LIT("$_"));
            topic->type = mpl_string;
            mpl_write(topic, c);
        }
        mpl_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)done);
        mpl_lower_block(l, s->body, s->nbody);
        mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
        mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
        l->loop_depth--;
        return;
    }
    case MPL_S_FOR: {
        if (!s->e || s->e->kind != MPL_E_VAR || s->e->text.ptr[0] != '@')
            cf_micro_diag_error_at(s->line, 0, "cfperl: foreach expects an @array");
        MplArray *a = mpl_array_find(s->e->text);
        if (!a) cf_micro_diag_error_at(s->line, 0, "cfperl: unknown array '%.*s'", CF_STR_FMT(s->e->text));
        MplVar *iter = mpl_resolve(l, s->text);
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
        uint16_t len = mpl_array_length(a);
        uint16_t c = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, len, WIRE_NONE, 0);
        mpl_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)done);
        uint16_t elem = mpl_elem_load(a, i);
        mpl_write(iter, elem);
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
        if (MPL_IS(s->text, "exit")) {
            uint16_t code = s->e ? mpl_lower_expr(l, s->e) : mpl_const(0);
            if (mpl_console()) {
                if (l->core != &g_cf.cores[g_cf.main_core_id])
                    mpl_die(s->line, "console exit is only available in main");
                mpl_node(OP_RET, 0, 0, code, WIRE_NONE, WIRE_NONE, 0);
                return;
            }
            mpl_call_ext1(l, mpl_exit_id(), code);
            mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        if (MPL_IS(s->text, "die")) {
            mpl_die_message(l, s->e, s->line, "died\n");
            mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
            return;
        }
        if (!l->loop_depth)
            cf_micro_diag_error_at(s->line, 0, "cfperl: %.*s outside a loop", CF_STR_FMT(s->text));
        unsigned depth = l->loop_depth - 1;
        uint32_t target = MPL_IS(s->text, "last") ? l->break_labels[depth]
                                                   : l->continue_labels[depth];
        mpl_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)target);
        return;
    }
    case MPL_S_SUB:
        return;
    }
    cf_micro_diag_error_at(s->line, 0, "cfperl: unsupported statement");
}

/* --- program -------------------------------------------------------------- */

static void mpl_setup_core(unsigned core_id, CfStr name, unsigned arity,
                           bool is_main) {
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    cf_str_terminate(core->name, name);
    core->is_defined = true;
    core->is_static = !is_main;
    core->ret_type = (CType){.base = is_main ? TY_I32 : mpl_type()};
    core->num_params = (uint8_t)arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (unsigned i = 0; i < arity; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = mpl_type()};
        (void)mpl_new_slot(core);
    }
    if (is_main) g_cf.main_core_id = (int32_t)core_id;
}

/* A prefix of literal pushes can be stored in the literal pool if no
 * other statement, including a subroutine body, can change the array. */
static MplArray *mpl_array(CfStr name, int line) {
    MplArray *a = mpl_array_find(name);
    if (a) return a;
    if (g_unit.narrays == 64) mpl_die(line, "too many arrays");
    a = &g_unit.arrays[g_unit.narrays++];
    a->name = name;
    return a;
}

static void mpl_scan_writes(MplExpr *e) {
    if (!e) return;
    MplExpr *dst = NULL;
    if (e->kind == MPL_E_CALL && e->nargs && (MPL_IS(e->text, "push") || MPL_IS(e->text, "pop")))
        dst = e->args[0];
    else if (e->kind == MPL_E_ASSIGN) dst = e->a;
    if (dst && dst->kind == MPL_E_VAR && dst->text.ptr[0] == '@')
        mpl_array(dst->text, e->line)->mutated = true;
    mpl_scan_writes(e->a);
    mpl_scan_writes(e->b);
    mpl_scan_writes(e->c);
    for (unsigned i = 0; i < e->nargs; i++) mpl_scan_writes(e->args[i]);
}

static void mpl_scan_block(MplStmt **body, unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        MplStmt *s = body[i];
        mpl_scan_writes(s->e);
        mpl_scan_block(s->body, s->nbody);
        mpl_scan_block(s->els, s->nels);
    }
}

static void mpl_scan_globals(MplProgram *prog) {
    g_unit.globals = mpl_alloc(prog->ntop * sizeof(*g_unit.globals));
    unsigned prefix = 0;
    for (unsigned i = 0; i < prog->ntop; i++) {
        MplStmt *s = prog->top[i];
        if (s->kind == MPL_S_DECL) {
            if (s->text.ptr[0] == '@') {
                mpl_array(s->text, s->line);
                if (i == prefix && !s->e) prefix++;
            } else if (!mpl_global(s->text)) {
                MplVar *v = &g_unit.globals[g_unit.nglobals++];
                v->name = s->text;
                v->slot = UINT32_MAX;
            }
        }
        MplExpr *e = s->e;
        if (i == prefix && s->kind == MPL_S_EXPR && e->kind == MPL_E_CALL &&
            MPL_IS(e->text, "push") && e->nargs == 2 && e->args[0]->kind == MPL_E_VAR &&
            e->args[0]->text.ptr[0] == '@' && e->args[1]->kind == MPL_E_NUM) {
            MplArray *a = mpl_array(e->args[0]->text, s->line);
            uint64_t value = (uint64_t)e->args[1]->num;
            uint8_t scale = value <= UINT8_MAX ? 0 : value <= UINT16_MAX ? 1 :
                            value <= UINT32_MAX ? 2 : 3;
            if (scale > mpl_scale()) scale = mpl_scale();
            if (scale > a->scale) a->scale = scale;
            a->count++;
            prefix++;
        }
    }
    if (prefix < prog->ntop) mpl_scan_block(prog->top + prefix, prog->ntop - prefix);
    for (unsigned i = 0; i < prog->nsubs; i++)
        mpl_scan_block(prog->subs[i].body, prog->subs[i].nbody);

    for (unsigned i = 0; i < g_unit.narrays; i++) {
        MplArray *a = &g_unit.arrays[i];
        if (a->mutated || !a->count) {
            a->count = 0;
            if (mpl_console() || (g_cf.cli_flags & CLI_BARE_METAL) ||
                g_cf.target_arch == ARCH_JVM || g_cf.target_arch == ARCH_WASM) {
                a->off = mpl_global_alloc(a->name, cf_ptr_size() * (1 + MPL_STACK_CAP));
            } else {
                a->off = mpl_global_alloc(a->name, cf_ptr_size());
                a->items = mpl_global_alloc(CF_STR_LIT("__mpl_items"), cf_ptr_size());
                a->cap = mpl_global_alloc(CF_STR_LIT("__mpl_cap"), cf_ptr_size());
            }
            continue;
        }
        unsigned width = 1u << a->scale;
        while (g_cf.str_used % width) cf_store_literal("", 1);
        a->off = cf_reserve_literal((size_t)a->count * width);
        uint8_t *dst = (uint8_t *)g_cf.str_pool + a->off;
        for (unsigned j = 0; j < prefix; j++) {
            MplStmt *s = prog->top[j];
            if (s->kind != MPL_S_EXPR || !cf_str_eq(s->e->args[0]->text, a->name)) continue;
            uint64_t value = (uint64_t)s->e->args[1]->num;
            for (unsigned k = 0; k < width; k++) {
                dst[cf_target_big_endian() ? width - 1 - k : k] = (uint8_t)value;
                value >>= 8;
            }
            dst += width;
        }
    }
}

static void mpl_lower_sub(MplProgram *prog, unsigned idx) {
    MplSub *sub = &prog->subs[idx];
    MplLower l;
    memset(&l, 0, sizeof(l));
    l.core = &g_cf.cores[g_unit.fn_cores[idx]];
    IPCore *core = l.core;
    core->start_node = g_cf.node_count;
    l.nparams = sub->nparams;
    for (unsigned i = 0; i < sub->nparams; i++) {
        if (l.nvars >= MPL_MAX_VARS)
            mpl_die(sub->line, "too many parameters");
        l.vars[l.nvars].name = sub->params[i];
        l.vars[l.nvars].slot = i;
        l.nvars++;
    }
    mpl_lower_block(&l, sub->body, sub->nbody);
    /* AUDIT[RED] PERL-12 (source): direct subs return 0 instead of implicit last-expression value */
    if (!sub->nbody || sub->body[sub->nbody - 1]->kind != MPL_S_RETURN)
        mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
}

#if CF_FRONTEND_C
#include "mpl_dynamic.inc"
#endif

void cfperl_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    static MplProgram prog;
    memset(&g_unit, 0, sizeof(g_unit));
    mpl_parse(cf_str_cstr(source), path, &prog);
    g_unit.prog = &prog;

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("cfperl", path, source);

    if (prog.dynamic) {
#if CF_FRONTEND_C
        if (mpl_console()) mpl_die(0, "dynamic values require a hosted target");
        mpl_dynamic_program(&prog);
        mpl_release();
        return;
#else
        mpl_die(0, "dynamic values require a build with the C frontend enabled");
#endif
    }

    mpl_scan_globals(&prog);

    unsigned main_core = g_cf.core_count++;
    mpl_setup_core(main_core, CF_STR_LIT("main"), 0, true);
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
    for (unsigned i = 0; i < g_unit.nglobals; i++) {
        MplVar *v = &g_unit.globals[i];
        if (v->shared) continue;
        if (main->num_locals >= MAX_LOCALS - MPL_MAX_VARS) {
            v->shared = true;
            v->slot = mpl_global_alloc(v->name, cf_ptr_size());
        } else {
            v->slot = mpl_new_slot(main);
            mpl_slot_write(v->slot, mpl_const(0));
        }
    }
    mpl_lower_block(l, prog.top, prog.ntop);
    mpl_free_lines(l);
    for (unsigned i = 0; i < g_unit.narrays; i++) {
        MplArray *a = &g_unit.arrays[i];
        if (!a->items) continue;
        int id = mpl_extern("free", 1, false, (CType){.base = TY_VOID}, &mpl_string);
        mpl_call_ext1(l, id, mpl_glob_load(a->items));
        mpl_glob_store(a->items, mpl_const(0));
        mpl_glob_store(a->cap, mpl_const(0));
        mpl_glob_store(a->off, mpl_const(0));
    }
    if (g_cf.node_count == main->start_node || g_cf.nodes[g_cf.node_count - 1].op != OP_RET)
        mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
    main->end_node = g_cf.node_count;
    mpl_emit_helpers();

    mpl_release();
    int64_t parsed = cf_now_ns();
    cf_codegen(start, parsed, cf_now_ns());
}
