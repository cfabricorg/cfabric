/* Native dynamic Wren vertical slice: boxed-value runtime + C emission.
 * Included by micro_wren_native.c after wren_native_sema.inc. */

#include "wren_native_vm_runtime.inc"
#include "wren_native_bytecode_runtime.inc"

typedef struct WrnBcGen WrnBcGen;

typedef struct WrnFastLoopCtx {
    int src_slot, it_slot, tid, exclusive;
} WrnFastLoopCtx;

typedef struct WrnCodegen {
    WArena *arena;
    WrnInfo *info;
    MicroBuf *out;
    WClass *current_class;
    WMethod *current_method;
    WClosure *current_closure;
    WModule *current_module;
    int ic_next;
    int *sym_nongc;        /* symbols whose receivers only return primitive constants */
    int nsym_nongc;
    int tmp_next;          /* unique ids for for-loop temporaries */
    int temp_next;         /* unique ids for expression root temporaries */
    unsigned char *temp_may_ref; /* per-temp: may hold a GC-managed value */
    int temp_may_cap;
    int func_temp_start;   /* first root temporary of the current function */
    int func_temp_max;     /* high-water root temporary count for declaration */
    WLocal **func_locals;  /* local slots rooted for the current function */
    int nfunc_locals, capfunc_locals;
    int fast_temp_next;    /* unboxed numeric-specialization temporaries */
    int *fast_temp_ty;
    int fast_temp_cap;
    int func_fast_temp_start;
    int *fast_vstack;
    int fast_vsp, fast_vcap;
    WrnFastLoopCtx fast_loops[32];
    int fast_nloops;
    unsigned char fast_known_fields[256];
    int fast_guard_count;
    WrnBcGen *fast_bc;
    int fast_proto_id;
    bool fast_is_closure;
    bool fast_uses_self_fields;
    char **lits;          /* interned string literal pool */
    size_t *lit_lens;
    int nlits, caplits;
    bool current_needs_roots;
    WLocal **fast_alias_src;
    WLocal **fast_alias_dst;
    int nfast_alias, capfast_alias;
    bool suppress_top_fast;
    int feat_fiber, feat_str_ops, feat_seq, feat_coll_mut, feat_random;
    int feat_map, feat_str_core, feat_ic, feat_list;
    int feat_printall, feat_same, feat_num_ops, feat_range, feat_entry, feat_closure;
    int feat_vm;
    int global_array_mode;
    int feat_deopt;
    uint64_t bc_op_mask;
    uint32_t bc_rop_mask, bc_uop_mask;
    int emit_mod_id;       /* module id for VM caller-module tracking */
    int emit_vm_track;     /* emit enter/leave around the current function */
    bool in_module_init;   /* current function is a module body */
} WrnCodegen;

static char *wrng_fmt(WArena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        va_end(ap);
        cf_die(0, "wren-native: internal format failure");
    }
    char *p = (char *)w_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

static const char *wrn_class_c(WrnCodegen *g, WClass *c) {
    return wrng_fmt(g->arena, "wrn_cls_%d", c->id);
}
static const char *wrn_builtin_class_c(int id) {
    switch ((WBuiltinClass)id) {
        case WBC_OBJECT: return "wrn_builtin_object";
        case WBC_CLASS: return "wrn_builtin_class";
        case WBC_SEQUENCE: return "wrn_builtin_sequence";
        case WBC_NUM: return "wrn_builtin_num";
        case WBC_STRING: return "wrn_builtin_string";
        case WBC_BOOL: return "wrn_builtin_bool";
        case WBC_NULL: return "wrn_builtin_null";
        case WBC_LIST: return "wrn_builtin_list";
        case WBC_MAP: return "wrn_builtin_map";
        case WBC_RANGE: return "wrn_builtin_range";
        case WBC_FN: return "wrn_builtin_fn";
        case WBC_FIBER: return "wrn_builtin_fiber";
        case WBC_SYSTEM: return "wrn_builtin_system";
        case WBC_MAP_SEQUENCE: return "wrn_builtin_map_sequence";
        case WBC_SKIP_SEQUENCE: return "wrn_builtin_skip_sequence";
        case WBC_TAKE_SEQUENCE: return "wrn_builtin_take_sequence";
        case WBC_WHERE_SEQUENCE: return "wrn_builtin_where_sequence";
        case WBC_MAP_KEY_SEQUENCE: return "wrn_builtin_map_key_sequence";
        case WBC_MAP_VALUE_SEQUENCE: return "wrn_builtin_map_value_sequence";
        case WBC_MAP_ENTRY: return "wrn_builtin_map_entry";
        case WBC_STRING_BYTE_SEQUENCE: return "wrn_builtin_string_byte_sequence";
        case WBC_STRING_CODEPOINT_SEQUENCE: return "wrn_builtin_string_codepoint_sequence";
        default: cf_die(0, "wren-native: internal error: unknown built-in class");
    }
    return "wrn_builtin_object";
}
static const char *wrn_sfield_c(WrnCodegen *g, WClass *c, int slot) {
    return wrng_fmt(g->arena, "wrn_sf_%d_%d", c->id, slot);
}
static bool wrn_direct_receiver(WExpr *e) {
    if (!e || e->kind != WE_VAR) return false;
    return e->local || e->upval_ref || e->class_ref || e->builtin_class;
}

static const char *wrn_fn_c(WrnCodegen *g, WMethod *m) {
    if (m && m->native_const_getter > 0)
        return wrng_fmt(g->arena, "wrn_const_getter_%d",
                        m->native_const_getter - 1);
    return wrng_fmt(g->arena, "wrn_fn_%d", m->id);
}
static const char *wrn_fast_c(WrnCodegen *g, WMethod *m) {
    return wrng_fmt(g->arena, "wrn_fast_%d", m->id);
}
static const char *wrn_init_c(WrnCodegen *g, WMethod *m) {
    return wrng_fmt(g->arena, "wrn_init_%d", m->id);
}
static const char *wrn_local_c(WrnCodegen *g, WLocal *l) {
    if (l->is_global)
        return g->global_array_mode ? wrng_fmt(g->arena, "wrn_gv[%d]", l->id)
                                    : wrng_fmt(g->arena, "wrn_g%d", l->id);
    return wrng_fmt(g->arena, "wrn_v%d", l->id);
}

static void wrn_fast_alias_add(WrnCodegen *g, WLocal *src, WLocal *dst) {
    if (g->nfast_alias == g->capfast_alias) {
        int ncap = g->capfast_alias ? g->capfast_alias * 2 : 8;
        g->fast_alias_src = (WLocal **)w_array_grow(g->arena, g->fast_alias_src,
                                                    (size_t)g->nfast_alias,
                                                    (size_t)ncap, sizeof(WLocal *));
        g->fast_alias_dst = (WLocal **)w_array_grow(g->arena, g->fast_alias_dst,
                                                    (size_t)g->nfast_alias,
                                                    (size_t)ncap, sizeof(WLocal *));
        g->capfast_alias = ncap;
    }
    g->fast_alias_src[g->nfast_alias] = src;
    g->fast_alias_dst[g->nfast_alias] = dst;
    g->nfast_alias++;
}

static const char *wrn_fast_var_c(WrnCodegen *g, WLocal *l) {
    for (int i = 0; i < g->nfast_alias; i++) {
        if (g->fast_alias_src[i] == l) return wrn_local_c(g, g->fast_alias_dst[i]);
    }
    return wrn_local_c(g, l);
}

static void wrn_lit_add(WrnCodegen *g, char *s, size_t len) {
    for (int i = 0; i < g->nlits; i++) {
        if (g->lit_lens[i] == len && memcmp(g->lits[i], s, len) == 0) return;
    }
    if (g->nlits == g->caplits) {
        int ncap = g->caplits ? g->caplits * 2 : 16;
        g->lits = (char **)w_array_grow(g->arena, g->lits,
                                        (size_t)g->nlits, (size_t)ncap,
                                        sizeof(char *));
        g->lit_lens = (size_t *)w_array_grow(g->arena, g->lit_lens,
                                             (size_t)g->nlits, (size_t)ncap,
                                             sizeof(size_t));
        g->caplits = ncap;
    }
    g->lits[g->nlits] = s;
    g->lit_lens[g->nlits] = len;
    g->nlits++;
}

static int wrn_lit_id(WrnCodegen *g, const char *s, size_t len) {
    for (int i = 0; i < g->nlits; i++) {
        if (g->lit_lens[i] == len && memcmp(g->lits[i], s, len) == 0) return i;
    }
    cf_die(0, "wren-native: internal error: uncollected string literal");
    return 0;
}

static void wrn_collect_lits_stmt(WrnCodegen *g, WStmt *st);

static int wrn_sym_name_is(const char *key, const char *name) {
    if (!key) return 0;
    if (strncmp(key, "m:", 2) == 0 || strncmp(key, "g:", 2) == 0) key += 2;
    else return 0;
    size_t n = strlen(name);
    return strncmp(key, name, n) == 0 && (key[n] == '\0' || key[n] == '/');
}

static void wrn_note_method_symbol(WrnCodegen *g, int sym) {
    if (sym < 0 || !g->info || sym >= g->info->nsymbols) return;
    const char *key = g->info->symbols[sym];
    if (!key) return;
    static const char *const str_ops[] = {
        "split", "replace", "trim", "trimStart", "trimEnd"
    };
    static const char *const seq_ops[] = {
        "all", "any", "contains", "each", "isEmpty", "map",
        "where", "take", "skip", "reduce", "join", "toList", "iterate",
        "iteratorValue", "toString"
    };
    static const char *const mut_ops[] = {
        "addAll", "insert", "removeAt", "remove", "indexOf", "swap",
        "sort", "clear"
    };
    static const char *const str_core_ops[] = {
        "count", "toString", "contains", "startsWith", "endsWith",
        "indexOf", "bytes", "codePoints", "fromCodePoint", "fromByte",
        "fromString", "name", "error"
    };
    static const char *const list_ops[] = {
        "add", "addAll", "insert", "removeAt", "remove", "indexOf",
        "swap", "sort", "clear", "filled", "toList"
    };
    static const char *const num_ops[] = {
        "abs", "floor", "ceil", "round", "truncate", "sign",
        "isInteger", "isInfinity", "isNan", "acos", "asin", "atan",
        "cbrt", "cos", "exp", "fraction", "log", "log2", "sin",
        "sqrt", "tan", "pi", "largest", "smallest", "minSafeInteger",
        "maxSafeInteger", "min", "max", "pow", "clamp",
        "toString", "fromString"
    };
    static const char *const entry_ops[] = {
        "key", "value"
    };
    static const char *const map_ops[] = {
        "containsKey", "keys", "values"
    };
    if (strcmp(key, "m:count/1") == 0) g->feat_seq = 1;
    for (size_t i = 0; i < sizeof(str_ops) / sizeof(str_ops[0]); i++)
        if (wrn_sym_name_is(key, str_ops[i])) g->feat_str_ops = 1;
    for (size_t i = 0; i < sizeof(seq_ops) / sizeof(seq_ops[0]); i++)
        if (wrn_sym_name_is(key, seq_ops[i])) g->feat_seq = 1;
    for (size_t i = 0; i < sizeof(mut_ops) / sizeof(mut_ops[0]); i++)
        if (wrn_sym_name_is(key, mut_ops[i])) g->feat_coll_mut = 1;
    for (size_t i = 0; i < sizeof(str_core_ops) / sizeof(str_core_ops[0]); i++)
        if (wrn_sym_name_is(key, str_core_ops[i])) g->feat_str_core = 1;
    for (size_t i = 0; i < sizeof(map_ops) / sizeof(map_ops[0]); i++)
        if (wrn_sym_name_is(key, map_ops[i])) g->feat_map = 1;
    for (size_t i = 0; i < sizeof(list_ops) / sizeof(list_ops[0]); i++)
        if (wrn_sym_name_is(key, list_ops[i])) g->feat_list = 1;
    for (size_t i = 0; i < sizeof(num_ops) / sizeof(num_ops[0]); i++)
        if (wrn_sym_name_is(key, num_ops[i])) g->feat_num_ops = 1;
    for (size_t i = 0; i < sizeof(entry_ops) / sizeof(entry_ops[0]); i++)
        if (wrn_sym_name_is(key, entry_ops[i])) g->feat_entry = 1;
    if (wrn_sym_name_is(key, "same")) g->feat_same = 1;
    if (wrn_sym_name_is(key, "printAll") || wrn_sym_name_is(key, "writeAll"))
        g->feat_printall = 1;
}

static void wrn_collect_lits_expr(WrnCodegen *g, WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_STRING:
            g->feat_str_core = 1;
            wrn_lit_add(g, e->as.sval, e->slen);
            break;
        case WE_VAR:
            if (e->builtin_class == WBC_FIBER ||
                (e->as.name && strcmp(e->as.name, "Fiber") == 0))
                g->feat_fiber = 1;
            else if (e->builtin_class == WBC_MAP ||
                     (e->as.name && strcmp(e->as.name, "Map") == 0))
                g->feat_map = 1;
            else if (e->builtin_class == WBC_STRING ||
                     (e->as.name && strcmp(e->as.name, "String") == 0))
                g->feat_str_core = 1;
            else if (e->builtin_class == WBC_LIST ||
                     (e->as.name && strcmp(e->as.name, "List") == 0))
                g->feat_list = 1;
            else if (e->builtin_class == WBC_NUM ||
                     (e->as.name && strcmp(e->as.name, "Num") == 0))
                g->feat_num_ops = 1;
            else if (e->builtin_class == WBC_RANGE ||
                     (e->as.name && strcmp(e->as.name, "Range") == 0))
                g->feat_range = 1;
            else if (e->builtin_class == WBC_MAP_ENTRY ||
                     (e->as.name && strcmp(e->as.name, "MapEntry") == 0))
                g->feat_entry = 1;
            else if (e->builtin_class == WBC_FN ||
                     (e->as.name && strcmp(e->as.name, "Fn") == 0))
                g->feat_closure = 1;
            else if (e->builtin_class == WBC_OBJECT ||
                     (e->as.name && strcmp(e->as.name, "Object") == 0))
                g->feat_same = 1;
            if (e->native_sym >= 0 && !e->method && !e->upval_ref &&
                !e->local && !e->class_ref && !e->builtin_class)
                g->feat_ic = 1;
            break;
        case WE_ASSIGN:
        case WE_COMPOUND:
            if (e->as.assign.target && e->as.assign.target->kind == WE_MEMBER)
                g->feat_ic = 1;
            wrn_collect_lits_expr(g, e->as.assign.target);
            wrn_collect_lits_expr(g, e->as.assign.value);
            break;
        case WE_BINARY:
            if (e->as.binary.op == WB_RANGE || e->as.binary.op == WB_RANGE_EXCL)
                g->feat_range = 1;
            wrn_collect_lits_expr(g, e->as.binary.left);
            wrn_collect_lits_expr(g, e->as.binary.right);
            break;
        case WE_UNARY:
            wrn_collect_lits_expr(g, e->as.unary.operand);
            break;
        case WE_TERNARY:
            wrn_collect_lits_expr(g, e->as.ternary.cond);
            wrn_collect_lits_expr(g, e->as.ternary.then_e);
            wrn_collect_lits_expr(g, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            if (e->call_kind == WCALL_INSTANCE) {
                if (!e->method) g->feat_ic = 1;
                wrn_note_method_symbol(g, e->native_sym);
            }
            wrn_collect_lits_expr(g, e->as.member.obj);
            break;
        case WE_CALL:
            if (e->call_kind == WCALL_PRINTALL || e->call_kind == WCALL_WRITEALL)
                g->feat_printall = 1;
            if (e->call_kind == WCALL_FIBER_NEW ||
                e->call_kind == WCALL_FIBER_YIELD ||
                e->call_kind == WCALL_FIBER_ABORT)
                g->feat_fiber = 1;
            if (!e->method &&
                e->call_kind != WCALL_PRINT && e->call_kind != WCALL_WRITE &&
                e->call_kind != WCALL_GC && e->call_kind != WCALL_FN_NEW &&
                e->call_kind != WCALL_PRINTALL && e->call_kind != WCALL_WRITEALL &&
                e->call_kind != WCALL_FIBER_NEW && e->call_kind != WCALL_FIBER_YIELD &&
                e->call_kind != WCALL_FIBER_ABORT && e->call_kind != WCALL_SUPER)
                g->feat_ic = 1;
            if (e->call_kind == WCALL_INSTANCE || e->call_kind == WCALL_SUPER)
                wrn_note_method_symbol(g, e->native_sym);
            wrn_collect_lits_expr(g, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrn_collect_lits_expr(g, e->as.call.args[i]);
            break;
        case WE_LIST:
            g->feat_list = 1;
            for (int i = 0; i < e->as.list.count; i++)
                wrn_collect_lits_expr(g, e->as.list.items[i]);
            break;
        case WE_MAP:
            g->feat_map = 1;
            for (int i = 0; i < e->as.map.count; i++) {
                wrn_collect_lits_expr(g, e->as.map.keys[i]);
                wrn_collect_lits_expr(g, e->as.map.vals[i]);
            }
            break;
        case WE_INDEX:
            wrn_collect_lits_expr(g, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrn_collect_lits_expr(g, e->as.index.indices[i]);
            break;
        case WE_FN:
            g->feat_closure = 1;
            if (e->as.fn) wrn_collect_lits_stmt(g, e->as.fn->body);
            break;
        default:
            break;
    }
}

static void wrn_collect_lits_stmt(WrnCodegen *g, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_collect_lits_stmt(g, st->as.block.items[i]);
            break;
        case WS_VAR:
            wrn_collect_lits_expr(g, st->as.var.init);
            break;
        case WS_EXPR:
            wrn_collect_lits_expr(g, st->as.expr.expr);
            break;
        case WS_IF:
            wrn_collect_lits_expr(g, st->as.ifs.cond);
            wrn_collect_lits_stmt(g, st->as.ifs.then_s);
            wrn_collect_lits_stmt(g, st->as.ifs.else_s);
            break;
        case WS_WHILE:
            wrn_collect_lits_expr(g, st->as.whiles.cond);
            wrn_collect_lits_stmt(g, st->as.whiles.body);
            break;
        case WS_FOR:
            g->feat_range = 1;
            if (st->as.fors.collection)
                wrn_collect_lits_expr(g, st->as.fors.iterable);
            else {
                wrn_collect_lits_expr(g, st->as.fors.start);
                wrn_collect_lits_expr(g, st->as.fors.end);
            }
            wrn_collect_lits_stmt(g, st->as.fors.body);
            break;
        case WS_RETURN:
            wrn_collect_lits_expr(g, st->as.ret);
            break;
        default:
            break;
    }
}

static void wrn_indent(WrnCodegen *g, int n) {
    for (int i = 0; i < n; i++) mb_puts(g->out, "    ");
}

static void wrn_c_string(WrnCodegen *g, const char *s) {
    mb_putc(g->out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': mb_puts(g->out, "\\\""); break;
            case '\\': mb_puts(g->out, "\\\\"); break;
            case '\n': mb_puts(g->out, "\\n"); break;
            case '\r': mb_puts(g->out, "\\r"); break;
            case '\t': mb_puts(g->out, "\\t"); break;
            default:
                if (c >= 32 && c < 127) mb_putc(g->out, (char)c);
                else mb_printf(g->out, "\\%03o", (unsigned)c);
        }
    }
    mb_putc(g->out, '"');
}

static void wrn_c_string_len(WrnCodegen *g, const char *s, size_t len) {
    mb_putc(g->out, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': mb_puts(g->out, "\\\""); break;
            case '\\': mb_puts(g->out, "\\\\"); break;
            case '\n': mb_puts(g->out, "\\n"); break;
            case '\r': mb_puts(g->out, "\\r"); break;
            case '\t': mb_puts(g->out, "\\t"); break;
            default:
                if (c >= 32 && c < 127) mb_putc(g->out, (char)c);
                else mb_printf(g->out, "\\%03o", (unsigned)c);
        }
    }
    mb_putc(g->out, '"');
}

static int wrn_sym_id(WrnInfo *info, const char *key) {
    for (int i = 0; i < info->nsymbols; i++) {
        if (strcmp(info->symbols[i], key) == 0) return i;
    }
    return -1;
}

/* Shared bytecode opcode set used by the generated dynamic meta VM and the
 * compact numeric deopt prototypes.  One instruction model (WrnBcInsn) and
 * one switch dispatch execute both streams. */
#define WRN_BC_OP_LIST(X) \
    X(NOP) X(CONST_NUM) X(CONST_BOOL) X(CONST_NULL) X(CONST_STR) \
    X(THIS) X(VAR) X(STORE_VAR) X(SET_MODULE) \
    X(GET_FIELD) X(STORE_FIELD) X(GET_PROPERTY) X(SET_PROPERTY) \
    X(SUPER_VALUE) X(SUPER_PROPERTY) \
    X(GET_INDEX) X(SET_INDEX) X(INDEX_COMPOUND) \
    X(LIST) X(MAP) X(BINOP) X(UNARY) X(TOBOOL) \
    X(DUP) X(POP) X(SWAP) \
    X(JMP) X(JZ) X(JT) X(TRUTHY_JZ) X(TRUTHY_JT) \
    X(CALL_METHOD) X(CALL_BARE) X(CALL_SUPER) X(CALL_SUPER_SELF) X(CALL_VALUE) \
    X(CLOSURE) X(ENV_PUSH) X(ENV_POP) X(DEFINE) \
    X(ITERATE) X(ITERATOR_VALUE) X(RANGE_INCL) X(RANGE_EXCL) \
    X(CLASS) X(RETURN) \
    X(PUSH_LOCAL) X(STORE_LOCAL) X(PUSH_FIELD_SLOT) X(STORE_FIELD_SLOT) X(CALL_FN) \
    X(PUSH_UPVAL) X(STORE_UPVAL)

#define WRN_BC_OP_ENUM(name) WRN_OP_##name,
enum { WRN_BC_OP_LIST(WRN_BC_OP_ENUM) WRN_OP_COUNT };
#undef WRN_BC_OP_ENUM

static const char *const wrn_bc_op_names[] = {
#define WRN_BC_OP_NAME(name) "WRN_OP_" #name,
    WRN_BC_OP_LIST(WRN_BC_OP_NAME)
#undef WRN_BC_OP_NAME
};

/* ------------------------------------------- compact deopt bytecode */
typedef struct WrnBcConstGen {
    int tag;
    int bval;
    double num;
} WrnBcConstGen;

typedef struct WrnBcInsnGen {
    int op;
    int a, b, c;
    double d;
} WrnBcInsnGen;

typedef struct WrnBcLoop {
    int *breaks;
    int nb, cb;
    int *conts;
    int nc, cc;
} WrnBcLoop;

struct WrnBcGen {
    WrnBcInsnGen *ins;
    int nins, capins;
    int *ins_depth;
    WMethod **fns;
    int nfns, capfns;
    WLocal **locals;
    int nlocals, caplocals;
    int next_temp_slot;
    int nparams;
    int is_instance;
    int failed;
};

static void wrn_bc_fail(WrnBcGen *g) { g->failed = 1; }

static WrnBcInsnGen *wrn_bc_new(WrnBcGen *g, int op) {
    if (g->nins >= g->capins) {
        int ncap = g->capins ? g->capins * 2 : 64;
        WrnBcInsnGen *ni = (WrnBcInsnGen *)realloc(
            g->ins, sizeof(WrnBcInsnGen) * (size_t)ncap);
        if (!ni) cf_die(0, "wren-native: out of memory building bytecode");
        g->ins = ni;
        g->capins = ncap;
    }
    WrnBcInsnGen *in = &g->ins[g->nins++];
    memset(in, 0, sizeof(*in));
    in->op = op;
    return in;
}

static int wrn_bc_emit(WrnBcGen *g, int op) {
    wrn_bc_new(g, op);
    return g->nins - 1;
}

static int wrn_bc_emit_a(WrnBcGen *g, int op, int a) {
    wrn_bc_new(g, op)->a = a;
    return g->nins - 1;
}

static int wrn_bc_emit_ab(WrnBcGen *g, int op, int a, int b) {
    WrnBcInsnGen *in = wrn_bc_new(g, op);
    in->a = a;
    in->b = b;
    return g->nins - 1;
}

static int wrn_bc_jump(WrnBcGen *g, int op) {
    return wrn_bc_emit(g, op);
}

static void wrn_bc_patch(WrnBcGen *g, int pos, int target) {
    if (pos >= 0 && pos < g->nins) g->ins[pos].a = target;
}

static void wrn_bc_emit_const(WrnBcGen *g, WrnBcConstGen c) {
    if (c.tag == 0) wrn_bc_new(g, WRN_OP_CONST_NUM)->d = c.num;
    else if (c.tag == 1) wrn_bc_new(g, WRN_OP_CONST_BOOL)->a = c.bval;
    else wrn_bc_new(g, WRN_OP_CONST_NULL);
}

static void wrn_bc_add_local(WrnBcGen *g, WLocal *l) {
    if (!l) return;
    for (int i = 0; i < g->nlocals; i++)
        if (g->locals[i] == l) return;
    if (g->nlocals == g->caplocals) {
        int ncap = g->caplocals ? g->caplocals * 2 : 8;
        WLocal **nl = (WLocal **)realloc(g->locals, sizeof(WLocal *) * (size_t)ncap);
        if (!nl) cf_die(0, "wren-native: out of memory building bytecode");
        g->locals = nl;
        g->caplocals = ncap;
    }
    g->locals[g->nlocals++] = l;
}

static int wrn_bc_local(WrnBcGen *g, WLocal *l) {
    for (int i = 0; i < g->nlocals; i++)
        if (g->locals[i] == l) return i;
    wrn_bc_fail(g);
    return 0;
}

static void wrn_bc_collect_locals_stmt(WrnBcGen *g, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_bc_collect_locals_stmt(g, st->as.block.items[i]);
            return;
        case WS_VAR:
            wrn_bc_add_local(g, st->as.var.local);
            return;
        case WS_IF:
            wrn_bc_collect_locals_stmt(g, st->as.ifs.then_s);
            wrn_bc_collect_locals_stmt(g, st->as.ifs.else_s);
            return;
        case WS_WHILE:
            wrn_bc_collect_locals_stmt(g, st->as.whiles.body);
            return;
        case WS_FOR:
            wrn_bc_add_local(g, st->as.fors.local);
            wrn_bc_collect_locals_stmt(g, st->as.fors.body);
            return;
        default:
            return;
    }
}

static int wrn_bc_fn_index(WrnBcGen *g, WMethod *m) {
    if (!m) { wrn_bc_fail(g); return 0; }
    for (int i = 0; i < g->nfns; i++)
        if (g->fns[i] == m) return i;
    if (g->nfns >= 65535) { wrn_bc_fail(g); return 0; }
    if (g->nfns == g->capfns) {
        int ncap = g->capfns ? g->capfns * 2 : 8;
        WMethod **nf = (WMethod **)realloc(g->fns, sizeof(WMethod *) * (size_t)ncap);
        if (!nf) cf_die(0, "wren-native: out of memory building bytecode");
        g->fns = nf;
        g->capfns = ncap;
    }
    g->fns[g->nfns] = m;
    return g->nfns++;
}

static void wrn_bc_loop_break(WrnBcLoop *loop, int pos) {
    if (!loop) return;
    if (loop->nb == loop->cb) {
        loop->cb = loop->cb ? loop->cb * 2 : 4;
        loop->breaks = (int *)realloc(loop->breaks, sizeof(int) * (size_t)loop->cb);
    }
    loop->breaks[loop->nb++] = pos;
}

static void wrn_bc_loop_cont(WrnBcLoop *loop, int pos) {
    if (!loop) return;
    if (loop->nc == loop->cc) {
        loop->cc = loop->cc ? loop->cc * 2 : 4;
        loop->conts = (int *)realloc(loop->conts, sizeof(int) * (size_t)loop->cc);
    }
    loop->conts[loop->nc++] = pos;
}

static void wrn_bc_emit_expr(WrnBcGen *g, WExpr *e);
static void wrn_bc_emit_stmt(WrnBcGen *g, WStmt *st, WrnBcLoop *loop);

static void wrn_bc_store_target(WrnBcGen *g, WExpr *t) {
    if (!t) { wrn_bc_fail(g); return; }
    if (t->kind == WE_VAR && t->upval_ref) {
        wrn_bc_emit_a(g, WRN_OP_STORE_UPVAL, t->upval_index);
    } else if (t->kind == WE_VAR && t->local) {
        wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, wrn_bc_local(g, t->local));
    } else if (t->kind == WE_FIELD && t->field) {
        wrn_bc_emit_a(g, WRN_OP_STORE_FIELD_SLOT, t->field->slot);
    } else {
        wrn_bc_fail(g);
    }
}

static void wrn_bc_load_target(WrnBcGen *g, WExpr *t) {
    if (!t) { wrn_bc_fail(g); return; }
    if (t->kind == WE_VAR && t->upval_ref) {
        t->native_resume_pc = g->nins;
        wrn_bc_emit_a(g, WRN_OP_PUSH_UPVAL, t->upval_index);
    } else if (t->kind == WE_VAR && t->local) {
        wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, wrn_bc_local(g, t->local));
    } else if (t->kind == WE_FIELD && t->field) {
        t->native_resume_pc = g->nins;
        wrn_bc_emit_a(g, WRN_OP_PUSH_FIELD_SLOT, t->field->slot);
    } else {
        wrn_bc_fail(g);
    }
}

static void wrn_bc_emit_expr(WrnBcGen *g, WExpr *e) {
    if (g->failed || !e) { wrn_bc_fail(g); return; }
    switch (e->kind) {
        case WE_INT:
            { WrnBcConstGen c = {0, 0, (double)e->as.ival}; wrn_bc_emit_const(g, c); }
            return;
        case WE_FLOAT:
            { WrnBcConstGen c = {0, 0, e->as.fval}; wrn_bc_emit_const(g, c); }
            return;
        case WE_BOOL:
            { WrnBcConstGen c = {1, e->as.bval ? 1 : 0, 0.0}; wrn_bc_emit_const(g, c); }
            return;
        case WE_NULL:
            { WrnBcConstGen c = {2, 0, 0.0}; wrn_bc_emit_const(g, c); }
            return;
        case WE_VAR:
            if (e->upval_ref) {
                e->native_resume_pc = g->nins;
                wrn_bc_emit_a(g, WRN_OP_PUSH_UPVAL, e->upval_index);
                return;
            }
            wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, wrn_bc_local(g, e->local));
            return;
        case WE_FIELD:
            if (!e->field) { wrn_bc_fail(g); return; }
            e->native_resume_pc = g->nins;
            wrn_bc_emit_a(g, WRN_OP_PUSH_FIELD_SLOT, e->field->slot);
            return;
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if (op == WB_AND || op == WB_OR) {
                wrn_bc_emit_expr(g, e->as.binary.left);
                wrn_bc_emit(g, WRN_OP_DUP);
                int j = wrn_bc_jump(g, op == WB_AND ? WRN_OP_TRUTHY_JZ : WRN_OP_TRUTHY_JT);
                wrn_bc_emit(g, WRN_OP_POP);
                wrn_bc_emit_expr(g, e->as.binary.right);
                wrn_bc_patch(g, j, g->nins);
                return;
            }
            wrn_bc_emit_expr(g, e->as.binary.left);
            wrn_bc_emit_expr(g, e->as.binary.right);
            wrn_bc_emit_a(g, WRN_OP_BINOP, op);
            return;
        }
        case WE_UNARY:
            wrn_bc_emit_expr(g, e->as.unary.operand);
            wrn_bc_emit_a(g, WRN_OP_UNARY, e->as.unary.op);
            return;
        case WE_TERNARY: {
            wrn_bc_emit_expr(g, e->as.ternary.cond);
            int jz = wrn_bc_jump(g, WRN_OP_TRUTHY_JZ);
            wrn_bc_emit_expr(g, e->as.ternary.then_e);
            int jmp = wrn_bc_jump(g, WRN_OP_JMP);
            wrn_bc_patch(g, jz, g->nins);
            wrn_bc_emit_expr(g, e->as.ternary.else_e);
            wrn_bc_patch(g, jmp, g->nins);
            return;
        }
        case WE_ASSIGN:
            wrn_bc_emit_expr(g, e->as.assign.value);
            wrn_bc_emit(g, WRN_OP_DUP);
            wrn_bc_store_target(g, e->as.assign.target);
            return;
        case WE_COMPOUND:
            wrn_bc_emit_expr(g, e->as.assign.value);
            wrn_bc_load_target(g, e->as.assign.target);
            wrn_bc_emit(g, WRN_OP_SWAP);
            wrn_bc_emit_a(g, WRN_OP_BINOP, e->as.assign.op);
            wrn_bc_emit(g, WRN_OP_DUP);
            wrn_bc_store_target(g, e->as.assign.target);
            return;
        case WE_CALL: {
            if (!e->method || e->as.call.nargs > 64 || e->as.call.nargs > 255) {
                wrn_bc_fail(g);
                return;
            }
            for (int i = 0; i < e->as.call.nargs; i++)
                wrn_bc_emit_expr(g, e->as.call.args[i]);
            int idx = wrn_bc_fn_index(g, e->method);
            wrn_bc_emit_ab(g, WRN_OP_CALL_FN, idx, e->as.call.nargs);
            return;
        }
        default:
            wrn_bc_fail(g);
            return;
    }
}

static void wrn_bc_emit_stmt(WrnBcGen *g, WStmt *st, WrnBcLoop *loop) {
    if (g->failed || !st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_bc_emit_stmt(g, st->as.block.items[i], loop);
            return;
        case WS_VAR:
            wrn_bc_emit_expr(g, st->as.var.init);
            wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, wrn_bc_local(g, st->as.var.local));
            return;
        case WS_EXPR:
            wrn_bc_emit_expr(g, st->as.expr.expr);
            wrn_bc_emit(g, WRN_OP_POP);
            return;
        case WS_IF: {
            wrn_bc_emit_expr(g, st->as.ifs.cond);
            int jz = wrn_bc_jump(g, WRN_OP_JZ);
            wrn_bc_emit_stmt(g, st->as.ifs.then_s, loop);
            if (st->as.ifs.else_s) {
                int jmp = wrn_bc_jump(g, WRN_OP_JMP);
                wrn_bc_patch(g, jz, g->nins);
                wrn_bc_emit_stmt(g, st->as.ifs.else_s, loop);
                wrn_bc_patch(g, jmp, g->nins);
            } else {
                wrn_bc_patch(g, jz, g->nins);
            }
            return;
        }
        case WS_WHILE: {
            int start = g->nins;
            wrn_bc_emit_expr(g, st->as.whiles.cond);
            int jz = wrn_bc_jump(g, WRN_OP_JZ);
            WrnBcLoop inner;
            memset(&inner, 0, sizeof(inner));
            wrn_bc_emit_stmt(g, st->as.whiles.body, &inner);
            for (int i = 0; i < inner.nc; i++)
                wrn_bc_patch(g, inner.conts[i], start);
            int back = wrn_bc_jump(g, WRN_OP_JMP);
            if (back >= 0) wrn_bc_patch(g, back, start);
            int end = g->nins;
            wrn_bc_patch(g, jz, end);
            for (int i = 0; i < inner.nb; i++)
                wrn_bc_patch(g, inner.breaks[i], end);
            (void)loop;
            free(inner.breaks);
            free(inner.conts);
            return;
        }
        case WS_FOR: {
            if (!st->as.fors.start || !st->as.fors.end) { wrn_bc_fail(g); return; }
            int src_slot = g->next_temp_slot++;
            int it_slot = g->next_temp_slot++;
            st->native_src_slot = src_slot;
            st->native_it_slot = it_slot;
            wrn_bc_emit_expr(g, st->as.fors.start);
            wrn_bc_emit_expr(g, st->as.fors.end);
            wrn_bc_emit(g, st->as.fors.exclusive ? WRN_OP_RANGE_EXCL : WRN_OP_RANGE_INCL);
            wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, src_slot);
            WrnBcConstGen nullc = {2, 0, 0.0};
            wrn_bc_emit_const(g, nullc);
            wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, it_slot);
            int start = g->nins;
            wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, src_slot);
            wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, it_slot);
            wrn_bc_emit(g, WRN_OP_ITERATE);
            wrn_bc_emit(g, WRN_OP_DUP);
            wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, it_slot);
            int jz = wrn_bc_jump(g, WRN_OP_TRUTHY_JZ);
            wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, src_slot);
            wrn_bc_emit_a(g, WRN_OP_PUSH_LOCAL, it_slot);
            wrn_bc_emit(g, WRN_OP_ITERATOR_VALUE);
            wrn_bc_emit_a(g, WRN_OP_STORE_LOCAL, wrn_bc_local(g, st->as.fors.local));
            WrnBcLoop inner;
            memset(&inner, 0, sizeof(inner));
            wrn_bc_emit_stmt(g, st->as.fors.body, &inner);
            for (int i = 0; i < inner.nc; i++)
                wrn_bc_patch(g, inner.conts[i], start);
            int back = wrn_bc_jump(g, WRN_OP_JMP);
            wrn_bc_patch(g, back, start);
            int end = g->nins;
            wrn_bc_patch(g, jz, end);
            for (int i = 0; i < inner.nb; i++)
                wrn_bc_patch(g, inner.breaks[i], end);
            (void)loop;
            free(inner.breaks);
            free(inner.conts);
            return;
        }
        case WS_BREAK: {
            if (!loop) { wrn_bc_fail(g); return; }
            int p = wrn_bc_jump(g, WRN_OP_JMP);
            wrn_bc_loop_break(loop, p);
            return;
        }
        case WS_CONTINUE: {
            if (!loop) { wrn_bc_fail(g); return; }
            int p = wrn_bc_jump(g, WRN_OP_JMP);
            wrn_bc_loop_cont(loop, p);
            return;
        }
        case WS_RETURN:
            if (st->as.ret) wrn_bc_emit_expr(g, st->as.ret);
            else { WrnBcConstGen c = {2, 0, 0.0}; wrn_bc_emit_const(g, c); }
            wrn_bc_emit(g, WRN_OP_RETURN);
            return;
        default:
            wrn_bc_fail(g);
            return;
    }
}

static int wrn_bc_stack_effect(const WrnBcInsnGen *in) {
    switch (in->op) {
        case WRN_OP_CONST_NUM:
        case WRN_OP_CONST_BOOL:
        case WRN_OP_CONST_NULL:
        case WRN_OP_PUSH_LOCAL:
        case WRN_OP_PUSH_FIELD_SLOT:
        case WRN_OP_PUSH_UPVAL:
            return 1;
        case WRN_OP_STORE_LOCAL:
        case WRN_OP_STORE_FIELD_SLOT:
        case WRN_OP_STORE_UPVAL:
        case WRN_OP_POP:
        case WRN_OP_JZ:
        case WRN_OP_JT:
        case WRN_OP_TRUTHY_JZ:
        case WRN_OP_TRUTHY_JT:
        case WRN_OP_BINOP:
        case WRN_OP_RANGE_INCL:
        case WRN_OP_RANGE_EXCL:
        case WRN_OP_ITERATE:
        case WRN_OP_ITERATOR_VALUE:
        case WRN_OP_RETURN:
            return -1;
        case WRN_OP_UNARY:
        case WRN_OP_TOBOOL:
        case WRN_OP_SWAP:
        case WRN_OP_JMP:
            return 0;
        case WRN_OP_DUP:
            return 1;
        case WRN_OP_CALL_FN:
            return 1 - in->b;
        default:
            return 0;
    }
}

static void wrn_bc_compute_depths(WrnBcGen *g) {
    g->ins_depth = (int *)malloc(sizeof(int) * (size_t)(g->nins > 0 ? g->nins : 1));
    if (!g->ins_depth) cf_die(0, "wren-native: out of memory computing bytecode depth");
    for (int i = 0; i < g->nins; i++) g->ins_depth[i] = -1;
    if (g->nins == 0) return;
    int *queue = (int *)malloc(sizeof(int) * (size_t)(g->nins * 2 + 2));
    if (!queue) cf_die(0, "wren-native: out of memory computing bytecode depth");
    int head = 0, tail = 0;
    g->ins_depth[0] = 0;
    queue[tail++] = 0;
    while (head < tail) {
        int pc = queue[head++];
        WrnBcInsnGen *in = &g->ins[pc];
        int nextd = g->ins_depth[pc] + wrn_bc_stack_effect(in);
        if (nextd < 0) nextd = 0;
        if (in->op == WRN_OP_RETURN) continue;
        if (in->op == WRN_OP_JMP) {
            int t = in->a;
            if (t >= 0 && t < g->nins && g->ins_depth[t] < 0) {
                g->ins_depth[t] = nextd;
                queue[tail++] = t;
            }
            continue;
        }
        if (pc + 1 < g->nins && g->ins_depth[pc + 1] < 0) {
            g->ins_depth[pc + 1] = nextd;
            queue[tail++] = pc + 1;
        }
        if (in->op == WRN_OP_JZ || in->op == WRN_OP_JT ||
            in->op == WRN_OP_TRUTHY_JZ || in->op == WRN_OP_TRUTHY_JT) {
            int t = in->a;
            if (t >= 0 && t < g->nins && g->ins_depth[t] < 0) {
                g->ins_depth[t] = nextd;
                queue[tail++] = t;
            }
        }
    }
    free(queue);
}

static WrnBcGen *wrn_bc_build_method(WMethod *m) {
    WrnBcGen *g = (WrnBcGen *)calloc(1, sizeof(WrnBcGen));
    if (!g) cf_die(0, "wren-native: out of memory building bytecode");
    for (int i = 0; i < m->nparams; i++)
        wrn_bc_add_local(g, m->params[i].local);
    if (m->kind == WM_GETTER && m->getter_expr) {
        wrn_bc_emit_expr(g, m->getter_expr);
        wrn_bc_emit(g, WRN_OP_RETURN);
    } else {
        wrn_bc_collect_locals_stmt(g, m->body);
        g->next_temp_slot = g->nlocals;
        wrn_bc_emit_stmt(g, m->body, NULL);
    }
    g->nparams = m->nparams;
    g->is_instance = m->is_static ? 0 : 1;
    if (g->failed)
        cf_die(0, "wren-native: internal error: cannot lower numeric fast method to bytecode");
    wrn_bc_compute_depths(g);
    return g;
}

static WrnBcGen *wrn_bc_build_closure(WClosure *cl) {
    WrnBcGen *g = (WrnBcGen *)calloc(1, sizeof(WrnBcGen));
    if (!g) cf_die(0, "wren-native: out of memory building closure bytecode");
    for (int i = 0; i < cl->nparams; i++)
        wrn_bc_add_local(g, cl->params[i].local);
    wrn_bc_collect_locals_stmt(g, cl->body);
    g->next_temp_slot = g->nlocals;
    wrn_bc_emit_stmt(g, cl->body, NULL);
    g->nparams = cl->nparams;
    g->is_instance = 0;
    if (g->failed)
        cf_die(0, "wren-native: internal error: cannot lower numeric closure to bytecode");
    wrn_bc_compute_depths(g);
    return g;
}

/* A compact boxed-value runtime is emitted with the program.  Values remain
 * flat tagged structs, while strings and instances share a GC header and an
 * allocation list.  Collection is precise and non-moving; generated frames
 * keep every local/temporary WrnVal slot on the shadow root stack. */
static void wrn_emit_runtime(WrnCodegen *g) {
    MicroBuf *o = g->out;
    mb_emit_prelude(o);
    mb_puts(o, "#include <stdlib.h>\n#include <string.h>\n#include <math.h>\n#include <stdint.h>\n#include <time.h>\n\n");
    mb_puts(o,
#include "../ir/gc_core_header.inc"
    );
    mb_puts(o, "\n");
    mb_puts(o,
#include "../ir/ic_core_header.inc"
    );
    mb_puts(o, "\n");
    mb_printf(o, "#define WRN_FEAT_FIBER %d\n", g->feat_fiber ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_STR_OPS %d\n", g->feat_str_ops ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_SEQ %d\n", g->feat_seq ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_COLL_MUT %d\n", g->feat_coll_mut ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_RANDOM %d\n", g->feat_random ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_VM %d\n", g->feat_vm ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_DEOPT %d\n", g->feat_deopt ? 1 : 0);
    mb_printf(o, "#define WRN_CORE_FIBER %d\n", g->feat_fiber ? 1 : 0);
    mb_printf(o, "#define WRN_CORE_MAP %d\n", g->feat_map ? 1 : 0);
    mb_printf(o, "#define WRN_CORE_STR %d\n", g->feat_str_core ? 1 : 0);
    mb_printf(o, "#define WRN_CORE_IC %d\n", g->feat_ic ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_LIST %d\n", g->feat_list ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_PRINTALL %d\n", g->feat_printall ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_SAME %d\n", g->feat_same ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_NUM_OPS %d\n", g->feat_num_ops ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_RANGE %d\n", g->feat_range ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_ENTRY %d\n", g->feat_entry ? 1 : 0);
    mb_printf(o, "#define WRN_FEAT_CLOSURE %d\n", g->feat_closure ? 1 : 0);
    mb_printf(o, "#define WRN_BC_OP_MASK 0x%llxULL\n", (unsigned long long)g->bc_op_mask);
    mb_printf(o, "#define WRN_BC_ROP_MASK 0x%xu\n", g->bc_rop_mask);
    mb_printf(o, "#define WRN_BC_UOP_MASK 0x%xu\n", g->bc_uop_mask);
    mb_printf(o, "#define WRN_PROG_GLOBALS %d\n", g->global_array_mode ? 1 : 0);
    mb_puts(o, "enum {\n");
    for (int i = 0; i < WRN_OP_COUNT; i++)
        mb_printf(o, "    %s = %d,\n", wrn_bc_op_names[i], i);
    mb_puts(o, "};\n");
    mb_puts(o, "typedef enum {\n"
               "    ROP_ADD, ROP_SUB, ROP_MUL, ROP_DIV, ROP_MOD,\n"
               "    ROP_BITAND, ROP_BITOR, ROP_BITXOR, ROP_SHL, ROP_SHR,\n"
               "    ROP_EQ, ROP_NE, ROP_LT, ROP_LE, ROP_GT, ROP_GE,\n"
               "    ROP_AND, ROP_OR, ROP_IS, ROP_RANGE, ROP_RANGE_EXCL\n"
               "} ROp;\n");
    mb_printf(o, "#define WRN_SYM_ABS %d\n", wrn_sym_id(g->info, "g:abs"));
    mb_printf(o, "#define WRN_SYM_FLOOR %d\n", wrn_sym_id(g->info, "g:floor"));
    mb_printf(o, "#define WRN_SYM_CEIL %d\n", wrn_sym_id(g->info, "g:ceil"));
    mb_printf(o, "#define WRN_SYM_ROUND %d\n", wrn_sym_id(g->info, "g:round"));
    mb_printf(o, "#define WRN_SYM_TRUNCATE %d\n", wrn_sym_id(g->info, "g:truncate"));
    mb_printf(o, "#define WRN_SYM_SIGN %d\n", wrn_sym_id(g->info, "g:sign"));
    mb_printf(o, "#define WRN_SYM_ISINTEGER %d\n", wrn_sym_id(g->info, "g:isInteger"));
    mb_printf(o, "#define WRN_SYM_ISINFINITY %d\n", wrn_sym_id(g->info, "g:isInfinity"));
    mb_printf(o, "#define WRN_SYM_ISNAN %d\n", wrn_sym_id(g->info, "g:isNan"));
    mb_printf(o, "#define WRN_SYM_COUNT %d\n", wrn_sym_id(g->info, "g:count"));
    mb_printf(o, "#define WRN_SYM_TOSTRING %d\n", wrn_sym_id(g->info, "g:toString"));
    mb_printf(o, "#define WRN_SYM_TYPE %d\n", wrn_sym_id(g->info, "g:type"));
    mb_printf(o, "#define WRN_SYM_ATTRIBUTES %d\n", wrn_sym_id(g->info, "g:attributes"));
    mb_printf(o, "#define WRN_SYM_SELF %d\n", wrn_sym_id(g->info, "g:self"));
    mb_printf(o, "#define WRN_SYM_METHODS %d\n", wrn_sym_id(g->info, "g:methods"));
    mb_printf(o, "#define WRN_SYM_ARITY %d\n", wrn_sym_id(g->info, "g:arity"));
    mb_printf(o, "#define WRN_SYM_ISDONE %d\n", wrn_sym_id(g->info, "g:isDone"));
    mb_printf(o, "#define WRN_SYM_FROM %d\n", wrn_sym_id(g->info, "g:from"));
    mb_printf(o, "#define WRN_SYM_TO %d\n", wrn_sym_id(g->info, "g:to"));
    mb_printf(o, "#define WRN_SYM_MIN %d\n", wrn_sym_id(g->info, "g:min"));
    mb_printf(o, "#define WRN_SYM_MAX %d\n", wrn_sym_id(g->info, "g:max"));
    mb_printf(o, "#define WRN_SYM_ISINCLUSIVE %d\n", wrn_sym_id(g->info, "g:isInclusive"));
    mb_printf(o, "#define WRN_SYM_TOLIST %d\n", wrn_sym_id(g->info, "g:toList"));
    mb_printf(o, "#define WRN_SYM_ISEMPTY %d\n", wrn_sym_id(g->info, "g:isEmpty"));
    mb_printf(o, "#define WRN_SYM_KEYS %d\n", wrn_sym_id(g->info, "g:keys"));
    mb_printf(o, "#define WRN_SYM_VALUES %d\n", wrn_sym_id(g->info, "g:values"));
    mb_printf(o, "#define WRN_SYM_KEY %d\n", wrn_sym_id(g->info, "g:key"));
    mb_printf(o, "#define WRN_SYM_VALUE %d\n", wrn_sym_id(g->info, "g:value"));
    mb_printf(o, "#define WRN_SYM_ALL %d\n", wrn_sym_id(g->info, "m:all/1"));
    mb_printf(o, "#define WRN_SYM_ANY %d\n", wrn_sym_id(g->info, "m:any/1"));
    mb_printf(o, "#define WRN_SYM_COUNT_FN %d\n", wrn_sym_id(g->info, "m:count/1"));
    mb_printf(o, "#define WRN_SYM_EACH %d\n", wrn_sym_id(g->info, "m:each/1"));
    mb_printf(o, "#define WRN_SYM_MAP_M %d\n", wrn_sym_id(g->info, "m:map/1"));
    mb_printf(o, "#define WRN_SYM_WHERE %d\n", wrn_sym_id(g->info, "m:where/1"));
    mb_printf(o, "#define WRN_SYM_TAKE %d\n", wrn_sym_id(g->info, "m:take/1"));
    mb_printf(o, "#define WRN_SYM_SKIP %d\n", wrn_sym_id(g->info, "m:skip/1"));
    mb_printf(o, "#define WRN_SYM_REDUCE_1 %d\n", wrn_sym_id(g->info, "m:reduce/1"));
    mb_printf(o, "#define WRN_SYM_REDUCE_2 %d\n", wrn_sym_id(g->info, "m:reduce/2"));
    mb_printf(o, "#define WRN_SYM_JOIN_0 %d\n", wrn_sym_id(g->info, "m:join/0"));
    mb_printf(o, "#define WRN_SYM_JOIN_1 %d\n", wrn_sym_id(g->info, "m:join/1"));
    mb_printf(o, "#define WRN_SYM_ADDALL %d\n", wrn_sym_id(g->info, "m:addAll/1"));
    mb_printf(o, "#define WRN_SYM_CLEAR %d\n", wrn_sym_id(g->info, "m:clear/0"));
    mb_printf(o, "#define WRN_SYM_INSERT %d\n", wrn_sym_id(g->info, "m:insert/2"));
    mb_printf(o, "#define WRN_SYM_REMOVEAT %d\n", wrn_sym_id(g->info, "m:removeAt/1"));
    mb_printf(o, "#define WRN_SYM_REMOVE %d\n", wrn_sym_id(g->info, "m:remove/1"));
    mb_printf(o, "#define WRN_SYM_INDEXOF %d\n", wrn_sym_id(g->info, "m:indexOf/1"));
    mb_printf(o, "#define WRN_SYM_SWAP %d\n", wrn_sym_id(g->info, "m:swap/2"));
    mb_printf(o, "#define WRN_SYM_SORT_0 %d\n", wrn_sym_id(g->info, "m:sort/0"));
    mb_printf(o, "#define WRN_SYM_SORT_1 %d\n", wrn_sym_id(g->info, "m:sort/1"));
    mb_printf(o, "#define WRN_SYM_ITERATE %d\n", wrn_sym_id(g->info, "m:iterate/1"));
    mb_printf(o, "#define WRN_SYM_ITERATORVALUE %d\n", wrn_sym_id(g->info, "m:iteratorValue/1"));
    mb_printf(o, "#define WRN_SYM_BYTES %d\n", wrn_sym_id(g->info, "g:bytes"));
    mb_printf(o, "#define WRN_SYM_CODEPOINTS %d\n", wrn_sym_id(g->info, "g:codePoints"));
    mb_printf(o, "#define WRN_SYM_SPLIT %d\n", wrn_sym_id(g->info, "m:split/1"));
    mb_printf(o, "#define WRN_SYM_REPLACE %d\n", wrn_sym_id(g->info, "m:replace/2"));
    mb_printf(o, "#define WRN_SYM_TRIM_0 %d\n", wrn_sym_id(g->info, "m:trim/0"));
    mb_printf(o, "#define WRN_SYM_TRIM_1 %d\n", wrn_sym_id(g->info, "m:trim/1"));
    mb_printf(o, "#define WRN_SYM_TRIMSTART_0 %d\n", wrn_sym_id(g->info, "m:trimStart/0"));
    mb_printf(o, "#define WRN_SYM_TRIMSTART_1 %d\n", wrn_sym_id(g->info, "m:trimStart/1"));
    mb_printf(o, "#define WRN_SYM_TRIMEND_0 %d\n", wrn_sym_id(g->info, "m:trimEnd/0"));
    mb_printf(o, "#define WRN_SYM_TRIMEND_1 %d\n", wrn_sym_id(g->info, "m:trimEnd/1"));
    mb_printf(o, "#define WRN_SYM_INDEXOF_2 %d\n", wrn_sym_id(g->info, "m:indexOf/2"));
    mb_printf(o, "#define WRN_SYM_FROMCODEPOINT %d\n", wrn_sym_id(g->info, "m:fromCodePoint/1"));
    mb_printf(o, "#define WRN_SYM_FROMBYTE %d\n", wrn_sym_id(g->info, "m:fromByte/1"));
    mb_printf(o, "#define WRN_SYM_PRINT_0 %d\n", wrn_sym_id(g->info, "m:print/0"));
    mb_printf(o, "#define WRN_SYM_PRINT_1 %d\n", wrn_sym_id(g->info, "m:print/1"));
    mb_printf(o, "#define WRN_SYM_WRITE_0 %d\n", wrn_sym_id(g->info, "m:write/0"));
    mb_printf(o, "#define WRN_SYM_WRITE_1 %d\n", wrn_sym_id(g->info, "m:write/1"));
    mb_printf(o, "#define WRN_SYM_YIELD_0 %d\n", wrn_sym_id(g->info, "m:yield/0"));
    mb_printf(o, "#define WRN_SYM_YIELD_1 %d\n", wrn_sym_id(g->info, "m:yield/1"));
    mb_printf(o, "#define WRN_SYM_ABORT %d\n", wrn_sym_id(g->info, "m:abort/1"));
    mb_printf(o, "#define WRN_SYM_CURRENT %d\n", wrn_sym_id(g->info, "g:current"));
    mb_printf(o, "#define WRN_SYM_ERROR %d\n", wrn_sym_id(g->info, "g:error"));
    mb_printf(o, "#define WRN_SYM_SUSPEND %d\n", wrn_sym_id(g->info, "m:suspend/0"));
    mb_printf(o, "#define WRN_SYM_TRY_0 %d\n", wrn_sym_id(g->info, "m:try/0"));
    mb_printf(o, "#define WRN_SYM_TRY_1 %d\n", wrn_sym_id(g->info, "m:try/1"));
    mb_printf(o, "#define WRN_SYM_TRANSFER_0 %d\n", wrn_sym_id(g->info, "m:transfer/0"));
    mb_printf(o, "#define WRN_SYM_TRANSFER_1 %d\n", wrn_sym_id(g->info, "m:transfer/1"));
    mb_printf(o, "#define WRN_SYM_TRANSFERERROR %d\n", wrn_sym_id(g->info, "m:transferError/1"));
    mb_printf(o, "#define WRN_SYM_ACOS %d\n", wrn_sym_id(g->info, "g:acos"));
    mb_printf(o, "#define WRN_SYM_ASIN %d\n", wrn_sym_id(g->info, "g:asin"));
    mb_printf(o, "#define WRN_SYM_ATAN %d\n", wrn_sym_id(g->info, "g:atan"));
    mb_printf(o, "#define WRN_SYM_CBRT %d\n", wrn_sym_id(g->info, "g:cbrt"));
    mb_printf(o, "#define WRN_SYM_COS %d\n", wrn_sym_id(g->info, "g:cos"));
    mb_printf(o, "#define WRN_SYM_EXP %d\n", wrn_sym_id(g->info, "g:exp"));
    mb_printf(o, "#define WRN_SYM_FRACTION %d\n", wrn_sym_id(g->info, "g:fraction"));
    mb_printf(o, "#define WRN_SYM_LOG %d\n", wrn_sym_id(g->info, "g:log"));
    mb_printf(o, "#define WRN_SYM_LOG2 %d\n", wrn_sym_id(g->info, "g:log2"));
    mb_printf(o, "#define WRN_SYM_SIN %d\n", wrn_sym_id(g->info, "g:sin"));
    mb_printf(o, "#define WRN_SYM_SQRT %d\n", wrn_sym_id(g->info, "g:sqrt"));
    mb_printf(o, "#define WRN_SYM_TAN %d\n", wrn_sym_id(g->info, "g:tan"));
    mb_printf(o, "#define WRN_SYM_PI %d\n", wrn_sym_id(g->info, "g:pi"));
    mb_printf(o, "#define WRN_SYM_LARGEST %d\n", wrn_sym_id(g->info, "g:largest"));
    mb_printf(o, "#define WRN_SYM_SMALLEST %d\n", wrn_sym_id(g->info, "g:smallest"));
    mb_printf(o, "#define WRN_SYM_MINSAME %d\n", wrn_sym_id(g->info, "g:minSafeInteger"));
    mb_printf(o, "#define WRN_SYM_MAXSAME %d\n", wrn_sym_id(g->info, "g:maxSafeInteger"));
    mb_printf(o, "#define WRN_SYM_NAME %d\n", wrn_sym_id(g->info, "g:name"));
    mb_printf(o, "#define WRN_SYM_SUPERTYPE %d\n", wrn_sym_id(g->info, "g:supertype"));
    mb_printf(o, "#define WRN_SYM_ATAN_M %d\n", wrn_sym_id(g->info, "m:atan/1"));
    mb_printf(o, "#define WRN_SYM_CLAMP %d\n", wrn_sym_id(g->info, "m:clamp/2"));
    mb_printf(o, "#define WRN_SYM_MIN_M %d\n", wrn_sym_id(g->info, "m:min/1"));
    mb_printf(o, "#define WRN_SYM_MAX_M %d\n", wrn_sym_id(g->info, "m:max/1"));
    mb_printf(o, "#define WRN_SYM_POW %d\n", wrn_sym_id(g->info, "m:pow/1"));
    mb_printf(o, "#define WRN_SYM_SAME %d\n", wrn_sym_id(g->info, "m:same/2"));
    mb_printf(o, "#define WRN_SYM_FROMSTRING %d\n", wrn_sym_id(g->info, "m:fromString/1"));
    mb_printf(o, "#define WRN_SYM_PRINTALL %d\n", wrn_sym_id(g->info, "m:printAll/1"));
    mb_printf(o, "#define WRN_SYM_WRITEALL %d\n", wrn_sym_id(g->info, "m:writeAll/1"));
    mb_printf(o, "#define WRN_SYM_NEW_2 %d\n", wrn_sym_id(g->info, "m:new/2"));
    mb_printf(o, "#define WRN_SYM_NEW_1 %d\n", wrn_sym_id(g->info, "m:new/1"));
    mb_printf(o, "#define WRN_SYM_NEW %d\n", wrn_sym_id(g->info, "m:new/0"));
    mb_printf(o, "#define WRN_SYM_FILLED %d\n", wrn_sym_id(g->info, "m:filled/2"));
    mb_printf(o, "#define WRN_SYM_CONTAINS %d\n", wrn_sym_id(g->info, "m:contains/1"));
    mb_printf(o, "#define WRN_SYM_ADD %d\n", wrn_sym_id(g->info, "m:add/1"));
    mb_printf(o, "#define WRN_SYM_CONTAINSKEY %d\n", wrn_sym_id(g->info, "m:containsKey/1"));
    mb_printf(o, "#define WRN_SYM_STARTSWITH %d\n", wrn_sym_id(g->info, "m:startsWith/1"));
    mb_printf(o, "#define WRN_SYM_ENDSWITH %d\n", wrn_sym_id(g->info, "m:endsWith/1"));
    mb_printf(o, "#define WRN_SYM_OP_ADD %d\n", wrn_sym_id(g->info, "m:+/1"));
    mb_printf(o, "#define WRN_SYM_OP_SUB %d\n", wrn_sym_id(g->info, "m:-/1"));
    mb_printf(o, "#define WRN_SYM_OP_MUL %d\n", wrn_sym_id(g->info, "m:*/1"));
    mb_printf(o, "#define WRN_SYM_OP_DIV %d\n", wrn_sym_id(g->info, "m://1"));
    mb_printf(o, "#define WRN_SYM_OP_MOD %d\n", wrn_sym_id(g->info, "m:%/1"));
    mb_printf(o, "#define WRN_SYM_OP_LT %d\n", wrn_sym_id(g->info, "m:</1"));
    mb_printf(o, "#define WRN_SYM_OP_GT %d\n", wrn_sym_id(g->info, "m:>/1"));
    mb_printf(o, "#define WRN_SYM_OP_LE %d\n", wrn_sym_id(g->info, "m:<=/1"));
    mb_printf(o, "#define WRN_SYM_OP_GE %d\n", wrn_sym_id(g->info, "m:>=/1"));
    mb_printf(o, "#define WRN_SYM_OP_EQ %d\n", wrn_sym_id(g->info, "m:==/1"));
    mb_printf(o, "#define WRN_SYM_OP_NE %d\n", wrn_sym_id(g->info, "m:!=/1"));
    mb_printf(o, "#define WRN_SYM_OP_AND %d\n", wrn_sym_id(g->info, "m:&/1"));
    mb_printf(o, "#define WRN_SYM_OP_OR %d\n", wrn_sym_id(g->info, "m:|/1"));
    mb_printf(o, "#define WRN_SYM_OP_XOR %d\n", wrn_sym_id(g->info, "m:^/1"));
    mb_printf(o, "#define WRN_SYM_OP_SHL %d\n", wrn_sym_id(g->info, "m:<</1"));
    mb_printf(o, "#define WRN_SYM_OP_SHR %d\n", wrn_sym_id(g->info, "m:>>/1"));
    mb_printf(o, "#define WRN_SYM_OP_BITNOT %d\n", wrn_sym_id(g->info, "m:~/0"));
    mb_printf(o, "#define WRN_SYM_OP_NEG %d\n", wrn_sym_id(g->info, "m:-/0"));
    mb_printf(o, "#define WRN_SYM_OP_NOT %d\n", wrn_sym_id(g->info, "m:!/0"));
    mb_printf(o, "#define WRN_SYM_OP_IS %d\n", wrn_sym_id(g->info, "m:is/1"));
    mb_puts(o, "static const int wrn_call_syms[17] = {");
    for (int i = 0; i <= 16; i++) {
        char key[32];
        snprintf(key, sizeof(key), "m:call/%d", i);
        if (i) mb_puts(o, ", ");
        mb_printf(o, "%d", wrn_sym_id(g->info, key));
    }
    mb_puts(o, "};\n\n");
    mb_puts(o,
        "#define WRV_NULL 0\n"
        "#define WRV_NUM 1\n"
        "#define WRV_BOOL 2\n"
        "#define WRV_STR 3\n"
        "#define WRV_OBJ 4\n"
        "#define WRV_CLASS 5\n"
        "#define WRV_LIST 6\n"
        "#define WRV_MAP 7\n"
        "#define WRV_FN 8\n"
        "#define WRV_CELL 9\n"
        "#define WRV_FIBER 10\n"
        "#define WRV_RANGE 11\n"
        "#define WRV_SEQ 12\n"
        "#define WRV_ENTRY 13\n"
        "#define WRV_ENV 14\n"
        "#define WRN_INSTANCE 0\n"
        "#define WRN_STATIC 1\n"
        "#define WRN_CTOR 2\n"
        "#define WRN_GC_STR 1\n"
        "#define WRN_GC_OBJ 2\n"
        "#define WRN_GC_LIST 3\n"
        "#define WRN_GC_MAP 4\n"
        "#define WRN_GC_FN 5\n"
        "#define WRN_GC_CELL 6\n"
        "#define WRN_GC_FIBER 7\n"
        "#define WRN_GC_RANGE 8\n"
        "#define WRN_GC_SEQ 9\n"
        "#define WRN_GC_ENTRY 10\n"
        "#define WRN_GC_ENV 11\n"
        "#define WRN_SEQ_MAP 1\n"
        "#define WRN_SEQ_WHERE 2\n"
        "#define WRN_SEQ_TAKE 3\n"
        "#define WRN_SEQ_SKIP 4\n"
        "#define WRN_SEQ_KEYS 5\n"
        "#define WRN_SEQ_VALUES 6\n"
        "#define WRN_SEQ_STR_BYTES 7\n"
        "#define WRN_SEQ_STR_CODEPOINTS 8\n"
        "#define WRN_MAX_ROOTS 65536\n\n"
        "typedef struct WrnClass WrnClass;\n"
        "typedef uint64_t WrnVal;\n"
        "typedef struct WrnObj WrnObj;\n"
        "typedef struct WrnStr WrnStr;\n"
        "typedef struct WrnList WrnList;\n"
        "typedef struct WrnMap WrnMap;\n"
        "typedef struct WrnCell WrnCell;\n"
        "typedef struct WrnClosure WrnClosure;\n"
        "typedef struct WrnFiber WrnFiber;\n"
        "typedef struct WrnRange WrnRange;\n"
        "typedef struct WrnSeq WrnSeq;\n"
        "typedef struct WrnEntry WrnEntry;\n"
        "typedef struct WrnEnv WrnEnv;\n"
        "typedef struct WrnProto WrnProto;\n"
        "typedef struct WrnModuleRt WrnModuleRt;\n"
        "typedef WrnVal (*WrnFn)(WrnVal, int, WrnVal *);\n"
        "typedef WrnVal (*WrnClosureFn)(WrnClosure *, int, WrnVal *);\n"
        "typedef struct WrnBcInsn {\n"
        "    int op; int a, b, c; double d; const char *s; void *ptr;\n"
        "} WrnBcInsn;\n"
        "typedef struct WrnBcProto {\n"
        "    const WrnFn *fns; int nfns;\n"
        "    int nlocals; int nparams; int is_instance;\n"
        "    const WrnBcInsn *ins; int nins; int capins; int is_deopt;\n"
        "} WrnBcProto;\n"
        "struct WrnStr {\n"
        "    size_t length;\n"
        "    uint64_t hash;\n"
        "    char *chars;\n"
        "};\n\n"
        "typedef struct WrnMethod {\n"
        "    int sym;\n"
        "    int kind;\n"
        "    WrnFn fn;\n"
        "    WrnProto *proto;\n"
        "    WrnClass *owner;\n"
        "    WrnFn init_fn;\n"
        "    int fast_slot;\n"
        "} WrnMethod;\n\n"
        "struct WrnClass {\n"
        "    const char *name;\n"
        "    WrnClass *parent;\n"
        "    int nfields;\n"
        "    const WrnMethod *methods;\n"
        "    int nmethods;\n"
        "    int native_kind;\n"
        "    const char **field_names;\n"
        "    void *dyn;\n"
        "    WrnClass *meta;\n"
        "    int builtin;\n"
        "};\n\n"
        "#define WRN_NATIVE_KIND_RANDOM 1\n"
        "static WrnClass wrn_builtin_object = {\"Object\", 0, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_class = {\"Class\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_class_attrs = {\"ClassAttributes\", &wrn_builtin_object, 2, 0, 0};\n"
        "static WrnClass wrn_builtin_sequence = {\"Sequence\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_num = {\"Num\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_string = {\"String\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_bool = {\"Bool\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_null = {\"Null\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_list = {\"List\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_map = {\"Map\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_range = {\"Range\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_fn = {\"Fn\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_fiber = {\"Fiber\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_system = {\"System\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_map_sequence = {\"MapSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_skip_sequence = {\"SkipSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_take_sequence = {\"TakeSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_where_sequence = {\"WhereSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_map_key_sequence = {\"MapKeySequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_map_value_sequence = {\"MapValueSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_map_entry = {\"MapEntry\", &wrn_builtin_object, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_string_byte_sequence = {\"StringByteSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_string_codepoint_sequence = {\"StringCodePointSequence\", &wrn_builtin_sequence, 0, 0, 0, 0, 0, 0, 0, 1};\n"
        "static WrnClass wrn_builtin_object_meta = {\"Object metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_class_meta = {\"Class metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_class_attrs_meta = {\"ClassAttributes metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_sequence_meta = {\"Sequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_num_meta = {\"Num metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_string_meta = {\"String metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_bool_meta = {\"Bool metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_null_meta = {\"Null metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_list_meta = {\"List metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_map_meta = {\"Map metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_range_meta = {\"Range metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_fn_meta = {\"Fn metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_fiber_meta = {\"Fiber metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_system_meta = {\"System metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_map_sequence_meta = {\"MapSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_skip_sequence_meta = {\"SkipSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_take_sequence_meta = {\"TakeSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_where_sequence_meta = {\"WhereSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_map_key_sequence_meta = {\"MapKeySequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_map_value_sequence_meta = {\"MapValueSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_map_entry_meta = {\"MapEntry metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_string_byte_sequence_meta = {\"StringByteSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static WrnClass wrn_builtin_string_codepoint_sequence_meta = {\"StringCodePointSequence metaclass\", &wrn_builtin_class, 0, 0, 0};\n"
        "static void wrn_init_metaclasses(void) {\n"
        "    wrn_builtin_object.meta = &wrn_builtin_object_meta;\n"
        "    wrn_builtin_class.meta = &wrn_builtin_class_meta;\n"
        "    wrn_builtin_class_attrs.meta = &wrn_builtin_class_attrs_meta;\n"
        "    wrn_builtin_sequence.meta = &wrn_builtin_sequence_meta;\n"
        "    wrn_builtin_num.meta = &wrn_builtin_num_meta;\n"
        "    wrn_builtin_string.meta = &wrn_builtin_string_meta;\n"
        "    wrn_builtin_bool.meta = &wrn_builtin_bool_meta;\n"
        "    wrn_builtin_null.meta = &wrn_builtin_null_meta;\n"
        "    wrn_builtin_list.meta = &wrn_builtin_list_meta;\n"
        "    wrn_builtin_map.meta = &wrn_builtin_map_meta;\n"
        "    wrn_builtin_range.meta = &wrn_builtin_range_meta;\n"
        "    wrn_builtin_fn.meta = &wrn_builtin_fn_meta;\n"
        "    wrn_builtin_fiber.meta = &wrn_builtin_fiber_meta;\n"
        "    wrn_builtin_system.meta = &wrn_builtin_system_meta;\n"
        "    wrn_builtin_map_sequence.meta = &wrn_builtin_map_sequence_meta;\n"
        "    wrn_builtin_skip_sequence.meta = &wrn_builtin_skip_sequence_meta;\n"
        "    wrn_builtin_take_sequence.meta = &wrn_builtin_take_sequence_meta;\n"
        "    wrn_builtin_where_sequence.meta = &wrn_builtin_where_sequence_meta;\n"
        "    wrn_builtin_map_key_sequence.meta = &wrn_builtin_map_key_sequence_meta;\n"
        "    wrn_builtin_map_value_sequence.meta = &wrn_builtin_map_value_sequence_meta;\n"
        "    wrn_builtin_map_entry.meta = &wrn_builtin_map_entry_meta;\n"
        "    wrn_builtin_string_byte_sequence.meta = &wrn_builtin_string_byte_sequence_meta;\n"
        "    wrn_builtin_string_codepoint_sequence.meta = &wrn_builtin_string_codepoint_sequence_meta;\n"
        "}\n"
        "static WrnClass *wrn_metaclass_of(WrnClass *cls) { if (cls == &wrn_builtin_class) return &wrn_builtin_class; if (cls && cls->meta) return cls->meta; return &wrn_builtin_class; }\n\n"
        "struct WrnObj {\n"
        "    WrnClass *cls;\n"
        "    int nfields;\n"
        "    WrnVal *fields;\n"
        "};\n\n"
        "#define WRN_QNAN      0x7ffc000000000000ULL\n"
        "#define WRN_SIGN_BIT  0x8000000000000000ULL\n"
        "#define WRN_TAG_PTR   0xfffc000000000000ULL\n"
        "#define WRN_PTR_MASK  0x0000fffffffffffcULL\n"
        "#define WRN_VAL_NULL  (WRN_QNAN | 1ULL)\n"
        "#define WRN_VAL_FALSE (WRN_QNAN | 2ULL)\n"
        "#define WRN_VAL_TRUE  (WRN_QNAN | 3ULL)\n"
        "static inline int wrn_v_is_num(WrnVal v) { return (v & WRN_QNAN) != WRN_QNAN; }\n"
        "static inline int wrn_v_is_gc(WrnVal v)  { return (v & (WRN_TAG_PTR | 1ULL)) == WRN_TAG_PTR; }\n"
        "static inline void *wrn_v_ptr(WrnVal v)  { return (void *)(uintptr_t)(v & WRN_PTR_MASK); }\n"
        "static inline int wrn_v_bool(WrnVal v)   { return v == WRN_VAL_TRUE; }\n"
        "static inline double wrn_v_dbl(WrnVal v) { union { uint64_t u; double d; } x; x.u = v; return x.d; }\n"
        "static inline WrnVal wrn_v_from_dbl(double d) { union { uint64_t u; double d; } x; x.d = d; return (x.u & WRN_QNAN) == WRN_QNAN ? WRN_QNAN : x.u; }\n"
        "static inline WrnVal wrn_v_gc(const void *p)  { return p ? (WRN_TAG_PTR | (uint64_t)(uintptr_t)p) : WRN_VAL_NULL; }\n"
        "static inline WrnVal wrn_v_cls(const void *c) { return c ? (WRN_TAG_PTR | 1ULL | (uint64_t)(uintptr_t)c) : WRN_VAL_NULL; }\n"
        "static inline int wrn_v_tag(WrnVal v) {\n"
        "    if ((v & WRN_QNAN) != WRN_QNAN) return WRV_NUM;\n"
        "    if ((v & WRN_TAG_PTR) == WRN_TAG_PTR) {\n"
        "        if (v & 1ULL) return WRV_CLASS;\n"
        "        uint32_t k = (((CfGcHeader *)(uintptr_t)(v & WRN_PTR_MASK))[-1].kind_flags) & CF_GC_KIND_MASK;\n"
        "        return k <= 2u ? (int)(k + 2u) : (int)(k + 3u);\n"
        "    }\n"
        "    return v == WRN_VAL_NULL ? WRV_NULL : WRV_BOOL;\n"
        "}\n"
        "static WrnVal wrn_bc_exec_shared(WrnBcProto *p, void *frame, void *env,\n"
        "                                 WrnVal self, int argc, WrnVal *argv);\n\n"
        "struct WrnFiber {\n"
        "    WrnVal fn;\n"
        "    WrnVal result;\n"
        "    WrnVal error;\n"
        "    WrnVal start_value;\n"
        "    WrnVal deliver;\n"
        "    WrnVal **root_slots;\n"
        "    size_t root_top;\n"
        "    size_t root_cap;\n"
        "    void *ctx;\n"
        "    int done;\n"
        "    int started;\n"
        "    int state;\n"
        "    int is_root;\n"
        "    int err_line;\n"
        "    WrnFiber *caller;\n"
        "    WrnFiber *all_next;\n"
        "};\n"

        "struct WrnCell {\n"
        "    WrnVal value;\n"
        "};\n\n"
        "struct WrnClosure {\n"
        "    WrnClosureFn fn;\n"
        "    WrnVal self;\n"
        "    int arity;\n"
        "    int nupvals;\n"
        "    WrnCell **upvals;\n"
        "    WrnProto *proto;\n"
        "    WrnEnv *env;\n"
        "    WrnClass *owner_class;\n"
        "    const char *method_name;\n"
        "    int method_kind;\n"
        "    int is_static;\n"
        "    WrnModuleRt *module;\n"
        "};\n\n"
        "struct WrnList {\n"
        "    int count;\n"
        "    int cap;\n"
        "    WrnVal *items;\n"
        "};\n\n"
        "struct WrnMap {\n"
        "    void *omap;\n"
        "};\n\n"
        "struct WrnRange {\n"
        "    double from;\n"
        "    double to;\n"
        "    int inclusive;\n"
        "};\n\n"
        "struct WrnSeq {\n"
        "    int kind;\n"
        "    int count;\n"
        "    int taken;\n"
        "    WrnVal source;\n"
        "    WrnVal fn;\n"
        "};\n\n"
        "struct WrnEntry {\n"
        "    WrnVal key;\n"
        "    WrnVal value;\n"
        "};\n\n"
        "typedef struct WrnModVar { const char *name; WrnVal *slot; } WrnModVar;\n"
        "typedef struct WrnModDynVar { const char *name; WrnVal *slot; } WrnModDynVar;\n"
        "struct WrnModuleRt {\n"
        "    const char *name;\n"
        "    const WrnModVar *vars;\n"
        "    int nvars;\n"
        "    WrnModDynVar *dyn;\n"
        "    int ndyn, capdyn;\n"
        "};\n"
        "typedef struct WrnEnvEntry { const char *name; WrnCell *cell; } WrnEnvEntry;\n"
        "struct WrnEnv { WrnEnv *parent; WrnEnvEntry *entries; int count, cap; };\n"
        "#if WRN_FEAT_DEOPT\n"
        "static int wrn_deopt_forced_flag = -1;\n"
        "static int wrn_deopt_forced_init(void);\n"
        "#define wrn_deopt_forced() (wrn_deopt_forced_flag >= 0 ? wrn_deopt_forced_flag : wrn_deopt_forced_init())\n"
        "#endif\n"
        "#if WRN_FEAT_VM\n"
        "static WrnVal wrn_vm_call_closure(WrnClosure *cl, int argc, WrnVal *args);\n"
        "static WrnVal wrn_vm_invoke_method(const WrnMethod *m, WrnVal recv, int argc, WrnVal *args);\n"
        "static void wrn_vm_scan_roots(void);\n"
        "static void wrn_vm_sym_init(const char **names, int count);\n"
        "static void wrn_vm_mod_enter(int id);\n"
        "static void wrn_vm_mod_leave(void);\n"
        "static WrnModuleRt *wrn_vm_caller_module(void);\n"
        "static WrnVal wrn_meta_compile(WrnVal source, WrnVal is_expr, WrnVal print_errors);\n"
        "static WrnVal wrn_meta_get_module_variables(WrnVal name);\n"
        "static void wrn_vm_register_modules(WrnModuleRt **mods, int count);\n"
        "#endif\n\n"
        "typedef CfRtICEntry WrnIC;\n\n"
        "static const char *wrn_err_file = \"<unknown>\";\n"
        "static int wrn_err_line = 1;\n"
        "static const char *wrn_err_func = \"(script)\";\n"
        "static const char *const *wrn_err_sym_names = 0;\n"
        "static int wrn_err_sym_count = 0;\n"
        "static WrnVal wrn_class_attributes(WrnClass *cls);\n"
        "static WrnFiber *wrn_current_fiber = 0;\n"
        "static WrnFiber *wrn_all_fibers = 0;\n"
        "#if WRN_FEAT_FIBER\n"
        "static void wrn_raise_message(const char *msg);\n"
        "#endif\n"
        "static void wrn_fail(const char *msg) {\n"
        "#if WRN_FEAT_FIBER\n"
        "    if (wrn_current_fiber) { wrn_raise_message(msg); return; }\n"
        "#endif\n"
        "    fprintf(stderr, \"%s\\n\", msg);\n"
        "    fprintf(stderr, \"[%s line %d] in %s\\n\", wrn_err_file, wrn_err_line, wrn_err_func);\n"
        "    exit(70);\n"
        "}\n"
        "static void wrn_fail_at(const char *msg, int line) {\n"
        "    wrn_err_line = line;\n"
        "    wrn_fail(msg);\n"
        "}\n"

        "static WrnVal wrn_call_op(WrnVal recv, int sym, int argc, WrnVal *args);\n"
        "static WrnVal wrn_missing_method(WrnVal recv, int sym, int argc);\n"
        "static WrnVal wrn_iterate(WrnVal seq, WrnVal iter);\n"
        "static WrnVal wrn_iterator_value(WrnVal seq, WrnVal iter);\n"
        "static int wrn_truthy(WrnVal v);\n\n"
        "static WrnVal **wrn_gc_globals = 0;\n"
        "static int wrn_gc_nglobals = 0;\n"
        "static WrnVal **wrn_root_slots = 0;\n"
        "static size_t wrn_root_top = 0;\n"
        "static size_t wrn_root_cap = 0;\n"
        "static void *wrn_gc_heap = 0;\n"
        "static void wrn_root_grow(void) {\n"
        "    size_t ncap = wrn_root_cap ? wrn_root_cap * 2 : 64;\n"
        "    if (ncap > WRN_MAX_ROOTS) ncap = WRN_MAX_ROOTS;\n"
        "    if (ncap <= wrn_root_top) wrn_fail(\"shadow root stack overflow\");\n"
        "    WrnVal **ns = (WrnVal **)realloc(wrn_root_slots, ncap * sizeof(WrnVal *));\n"
        "    if (!ns) wrn_fail(\"out of memory growing shadow root stack\");\n"
        "    wrn_root_slots = ns;\n"
        "    wrn_root_cap = ncap;\n"
        "}\n"
        "static inline void wrn_root_push(WrnVal *slot) {\n"
        "    if (wrn_root_top >= wrn_root_cap) wrn_root_grow();\n"
        "    wrn_root_slots[wrn_root_top++] = slot;\n"
        "}\n"
        "static inline void wrn_root_pop_to(size_t base) {\n"
        "    if (base <= wrn_root_top) wrn_root_top = base;\n"
        "}\n"
        "static void wrn_gc_set_globals(WrnVal **roots, int count) {\n"
        "    wrn_gc_globals = roots;\n"
        "    wrn_gc_nglobals = count;\n"
        "}\n"
        "#if WRN_PROG_GLOBALS\n"
        "static WrnVal *wrn_prog_globals = 0;\n"
        "static int wrn_prog_nglobals = 0;\n"
        "static void wrn_gc_set_prog_globals(WrnVal *globals, int count) {\n"
        "    wrn_prog_globals = globals;\n"
        "    wrn_prog_nglobals = count;\n"
        "}\n"
        "#endif\n"
        "typedef struct WrnRtConfig {\n"
        "    WrnVal **gc_globals;\n"
        "    int gc_nglobals;\n"
        "    WrnVal *prog_globals;\n"
        "    int prog_nglobals;\n"
        "    const char **sym_names;\n"
        "    int nsymbols;\n"
        "    const char *err_file;\n"
        "    int tostring_sym;\n"
        "} WrnRtConfig;\n"
        "static void wrn_rt_configure(const WrnRtConfig *cfg) {\n"
        "    if (!cfg) return;\n"
        "    wrn_gc_set_globals(cfg->gc_globals, cfg->gc_nglobals);\n"
        "#if WRN_PROG_GLOBALS\n"
        "    wrn_gc_set_prog_globals(cfg->prog_globals, cfg->prog_nglobals);\n"
        "#endif\n"
        "    if (cfg->sym_names && cfg->nsymbols > 0) {\n"
        "        wrn_err_sym_names = cfg->sym_names;\n"
        "        wrn_err_sym_count = cfg->nsymbols;\n"
        "    }\n"
        "    if (cfg->err_file) wrn_err_file = cfg->err_file;\n"
        "    wrn_tostring_sym = cfg->tostring_sym;\n"
        "}\n"
        "static void wrn_gc_mark_val(WrnVal v) {\n"
        "    if (wrn_v_is_gc(v)) cfrt_gc_mark(wrn_gc_heap, wrn_v_ptr(v));\n"
        "}\n"
        "static void wrn_gc_trace(void *ctx, void *obj, unsigned int kind) {\n"
        "    (void)ctx;\n"
        "    if (kind == WRN_GC_OBJ) {\n"
        "        WrnObj *o = (WrnObj *)obj;\n"
        "        for (int i = 0; i < o->nfields; i++) wrn_gc_mark_val(o->fields[i]);\n"
        "    } else if (kind == WRN_GC_LIST) {\n"
        "#if WRN_FEAT_LIST\n"
        "        WrnList *list = (WrnList *)obj;\n"
        "        for (int i = 0; i < list->count; i++) wrn_gc_mark_val(list->items[i]);\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    } else if (kind == WRN_GC_MAP) {\n"
        "        WrnMap *map = (WrnMap *)obj;\n"
        "        uint64_t count = cfrt_omap_count(map->omap);\n"
        "        for (uint64_t i = 0; i < count; i++) {\n"
        "            WrnVal *k = (WrnVal *)cfrt_omap_key_at(map->omap, i);\n"
        "            WrnVal *v = (WrnVal *)cfrt_omap_val_at(map->omap, i);\n"
        "            if (k) wrn_gc_mark_val(*k);\n"
        "            if (v) wrn_gc_mark_val(*v);\n"
        "        }\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_FN) {\n"
        "#if WRN_FEAT_CLOSURE\n"
        "        WrnClosure *fn = (WrnClosure *)obj;\n"
        "        wrn_gc_mark_val(fn->self);\n"
        "        for (int i = 0; i < fn->nupvals; i++) {\n"
        "            if (fn->upvals[i]) cfrt_gc_mark(wrn_gc_heap, fn->upvals[i]);\n"
        "        }\n"
        "        if (fn->env) cfrt_gc_mark(wrn_gc_heap, fn->env);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_CELL) {\n"
        "#if WRN_FEAT_CLOSURE\n"
        "        WrnCell *cell = (WrnCell *)obj;\n"
        "        wrn_gc_mark_val(cell->value);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_FIBER) {\n"
        "#if WRN_FEAT_FIBER\n"
        "        WrnFiber *f = (WrnFiber *)obj;\n"
        "        wrn_gc_mark_val(f->fn);\n"
        "        wrn_gc_mark_val(f->result);\n"
        "        wrn_gc_mark_val(f->error);\n"
        "        wrn_gc_mark_val(f->start_value);\n"
        "        wrn_gc_mark_val(f->deliver);\n"
        "        if (f->caller) cfrt_gc_mark(wrn_gc_heap, f->caller);\n"
        "        if (f == wrn_current_fiber) {\n"
        "            for (size_t i = 0; i < wrn_root_top; i++) {\n"
        "                if (wrn_root_slots[i]) wrn_gc_mark_val(*wrn_root_slots[i]);\n"
        "            }\n"
        "        } else {\n"
        "            for (size_t i = 0; i < f->root_top; i++) {\n"
        "                if (f->root_slots[i]) wrn_gc_mark_val(*f->root_slots[i]);\n"
        "            }\n"
        "        }\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_SEQ) {\n"
        "#if WRN_FEAT_SEQ || WRN_CORE_STR || WRN_CORE_MAP\n"
        "        WrnSeq *s = (WrnSeq *)obj;\n"
        "        wrn_gc_mark_val(s->source);\n"
        "        wrn_gc_mark_val(s->fn);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_ENTRY) {\n"
        "#if WRN_FEAT_ENTRY || WRN_CORE_MAP\n"
        "        WrnEntry *e = (WrnEntry *)obj;\n"
        "        wrn_gc_mark_val(e->key);\n"
        "        wrn_gc_mark_val(e->value);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_ENV) {\n"
        "#if WRN_FEAT_VM\n"
        "        WrnEnv *en = (WrnEnv *)obj;\n"
        "        if (en->parent) cfrt_gc_mark(wrn_gc_heap, en->parent);\n"
        "        for (int i = 0; i < en->count; i++) {\n"
        "            if (en->entries[i].cell) cfrt_gc_mark(wrn_gc_heap, en->entries[i].cell);\n"
        "        }\n"
        "#endif\n"
        "    }\n"
        "}\n"
        "static void wrn_gc_cleanup(void *ctx, void *obj, unsigned int kind) {\n"
        "    (void)ctx;\n"
        "    if (kind == WRN_GC_LIST) {\n"
        "#if WRN_FEAT_LIST\n"
        "        free(((WrnList *)obj)->items);\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    } else if (kind == WRN_GC_MAP) {\n"
        "        WrnMap *map = (WrnMap *)obj;\n"
        "        cfrt_omap_free(map->omap);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_FN) {\n"
        "#if WRN_FEAT_CLOSURE\n"
        "        free(((WrnClosure *)obj)->upvals);\n"
        "#endif\n"
        "#if WRN_CORE_FIBER\n"
        "    } else if (kind == WRN_GC_FIBER) {\n"
        "        WrnFiber *f = (WrnFiber *)obj;\n"
        "        if (f->ctx) cfrt_fiber_free(f->ctx);\n"
        "        free(f->root_slots);\n"
        "#endif\n"
        "    } else if (kind == WRN_GC_ENV) {\n"
        "#if WRN_FEAT_VM\n"
        "        free(((WrnEnv *)obj)->entries);\n"
        "#endif\n"
        "    }\n"
        "}\n"
        "static void wrn_gc_scan_roots(void *ctx) {\n"
        "    (void)ctx;\n"
        "    for (int i = 0; i < wrn_gc_nglobals; i++) wrn_gc_mark_val(*wrn_gc_globals[i]);\n"
        "#if WRN_PROG_GLOBALS\n"
        "    for (int i = 0; i < wrn_prog_nglobals; i++) wrn_gc_mark_val(wrn_prog_globals[i]);\n"
        "#endif\n"
        "    for (size_t i = 0; i < wrn_root_top; i++) {\n"
        "        if (wrn_root_slots[i]) wrn_gc_mark_val(*wrn_root_slots[i]);\n"
        "    }\n"
        "#if WRN_FEAT_FIBER\n"
        "    if (wrn_current_fiber) cfrt_gc_mark(wrn_gc_heap, wrn_current_fiber);\n"
        "    for (WrnFiber *wf = wrn_all_fibers; wf; wf = wf->all_next)\n"
        "        cfrt_gc_mark(wrn_gc_heap, wf);\n"
        "#endif\n"
        "#if WRN_FEAT_VM\n"
        "    wrn_vm_scan_roots();\n"
        "#endif\n"
        "}\n"
        "static void wrn_gc_begin(void) {\n"
        "    wrn_gc_heap = cfrt_gc_init();\n"
        "    cfrt_gc_set_trace(wrn_gc_heap, (void *)wrn_gc_trace, (void *)wrn_gc_cleanup, wrn_gc_heap);\n"
        "    cfrt_gc_set_root(wrn_gc_heap, (void *)wrn_gc_scan_roots, wrn_gc_heap);\n"
        "    const char *s = getenv(\"CF_WREN_NATIVE_GC_STRESS\");\n"
        "    if (s && s[0] && strcmp(s, \"0\") != 0) cfrt_gc_set_stress(wrn_gc_heap, 1);\n"
        "}\n"
        "#define wrn_gc_alloc(bytes, kind) cf_gc_alloc_fast((CfGcHeap *)wrn_gc_heap, (size_t)(bytes), (uint32_t)(kind))\n"
        "static WrnVal wrn_gc_run(void) { if (wrn_gc_heap) cfrt_gc_collect(wrn_gc_heap); return WRN_VAL_NULL; }\n\n"
        "#define wrn_null() (WRN_VAL_NULL)\n"
        "#define wrn_num(x) (wrn_v_from_dbl((double)(x)))\n"
        "#define wrn_bool(x) ((x) ? WRN_VAL_TRUE : WRN_VAL_FALSE)\n"
        "static WrnVal wrn_str_n(const char *s, size_t len) {\n"
        "    size_t bytes = sizeof(WrnStr) + len + 1;\n"
        "    WrnStr *str = (WrnStr *)wrn_gc_alloc(bytes, WRN_GC_STR);\n"
        "    str->length = len;\n"
        "    str->hash = 0;\n"
        "    str->chars = (char *)(str + 1);\n"
        "    if (len) memcpy(str->chars, s, len);\n"
        "    str->chars[len] = '\\0';\n"
        "    return wrn_v_gc(str);\n"
        "}\n"
        "static WrnVal wrn_str(const char *s) { return wrn_str_n(s, strlen(s)); }\n"
        "static void wrn_format_num(double x, char *buf, size_t cap) {\n"
        "    if (isnan(x)) snprintf(buf, cap, \"nan\");\n"
        "    else if (isinf(x)) snprintf(buf, cap, x < 0 ? \"-infinity\" : \"infinity\");\n"
        "    else snprintf(buf, cap, \"%.14g\", x);\n"
        "}\n"
        "#if WRN_FEAT_NUM_OPS\n"
        "static WrnVal wrn_num_from_string(WrnVal v) {\n"
        "    if (wrn_v_tag(v) != WRV_STR || !((WrnStr *)wrn_v_ptr(v))) wrn_fail(\"Argument must be a string.\");\n"
        "    const char *s = ((WrnStr *)wrn_v_ptr(v))->chars; size_t n = ((WrnStr *)wrn_v_ptr(v))->length;\n"
        "    size_t a = 0, b = n;\n"
        "    while (a < b && (s[a] == ' ' || s[a] == '\\t' || s[a] == '\\r' || s[a] == '\\n')) a++;\n"
        "    while (b > a && (s[b-1] == ' ' || s[b-1] == '\\t' || s[b-1] == '\\r' || s[b-1] == '\\n')) b--;\n"
        "    if (a >= b) return wrn_null();\n"
        "    size_t len = b - a;\n"
        "    size_t i = 0; bool digits = false;\n"
        "    if (s[a+i] == '+' || s[a+i] == '-') i++;\n"
        "    while (i < len && s[a+i] >= '0' && s[a+i] <= '9') { digits = true; i++; }\n"
        "    if (i < len && s[a+i] == '.') { i++; while (i < len && s[a+i] >= '0' && s[a+i] <= '9') { digits = true; i++; } }\n"
        "    if (!digits) return wrn_null();\n"
        "    if (i < len && (s[a+i] == 'e' || s[a+i] == 'E')) {\n"
        "        i++; if (i < len && (s[a+i] == '+' || s[a+i] == '-')) i++;\n"
        "        size_t ed = i; while (i < len && s[a+i] >= '0' && s[a+i] <= '9') i++;\n"
        "        if (i == ed) return wrn_null();\n"
        "    }\n"
        "    if (i != len) return wrn_null();\n"
        "    char *tmp = (char *)malloc(len + 1); if (!tmp) wrn_fail(\"out of memory\");\n"
        "    memcpy(tmp, s + a, len); tmp[len] = '\\0';\n"
        "    double d = strtod(tmp, 0); free(tmp);\n"
        "    if (!isfinite(d)) wrn_fail(\"Number literal is too large.\");\n"
        "    return wrn_num(d);\n"
        "}\n"
        "#endif\n"
        "static WrnVal wrn_obj_val(WrnObj *obj) { return wrn_v_gc(obj); }\n"
        "static WrnVal wrn_class_val(WrnClass *cls) { return wrn_v_cls(cls); }\n"
        "static WrnVal wrn_list_val(WrnList *l) { return wrn_v_gc(l); }\n"
        "static WrnVal wrn_map_val(WrnMap *m) { return wrn_v_gc(m); }\n"
        "#if WRN_FEAT_FIBER\n"
        "static WrnVal wrn_fiber_val(WrnFiber *f) { return wrn_v_gc(f); }\n"
        "#endif\n"
        "static WrnVal wrn_range_val(WrnRange *r) { return wrn_v_gc(r); }\n"
        "static WrnVal wrn_seq_val(WrnSeq *s) { return wrn_v_gc(s); }\n"
        "static WrnVal wrn_entry_val(WrnEntry *e) { return wrn_v_gc(e); }\n"
        "static void wrn_range_fmt(WrnRange *r, char *buf, size_t cap) {\n"
        "    snprintf(buf, cap, \"%.14g%s%.14g\", r->from, r->inclusive ? \"..\" : \"...\", r->to);\n"
        "}\n"
        "static WrnVal wrn_range_to_string(WrnRange *r) {\n"
        "    char buf[96];\n"
        "    wrn_range_fmt(r, buf, sizeof(buf));\n"
        "    return wrn_str(buf);\n"
        "}\n"
        "static int wrn_range_contains(WrnRange *r, WrnVal value) {\n"
        "    if (wrn_v_tag(value) != WRV_NUM) return 0;\n"
        "    double x = wrn_v_dbl(value), from = r->from, to = r->to;\n"
        "    if (from <= to) {\n"
        "        if (x < from) return 0;\n"
        "        if (r->inclusive ? x > to : x >= to) return 0;\n"
        "    } else {\n"
        "        if (x > from) return 0;\n"
        "        if (r->inclusive ? x < to : x <= to) return 0;\n"
        "    }\n"
        "    double diff = x - from;\n"
        "    return floor(diff) == diff;\n"
        "}\n"
        "static int wrn_range_count(WrnRange *r) {\n"
        "    double diff = r->from <= r->to ? r->to - r->from : r->from - r->to;\n"
        "    if (diff < 0.0) return 0;\n"
        "    if (r->inclusive) return (int)floor(diff) + 1;\n"
        "    return (int)ceil(diff);\n"
        "}\n"
        "static WrnVal wrn_range_new(WrnVal from, WrnVal to, int inclusive) {\n"
        "    if (wrn_v_tag(from) != WRV_NUM) wrn_fail(\"Left hand side of range must be a number.\");\n"
        "    if (wrn_v_tag(to) != WRV_NUM) wrn_fail(\"Right hand side of range must be a number.\");\n"
        "    WrnRange *r = (WrnRange *)wrn_gc_alloc(sizeof(WrnRange), WRN_GC_RANGE);\n"
        "    r->from = wrn_v_dbl(from); r->to = wrn_v_dbl(to); r->inclusive = inclusive;\n"
        "    return wrn_range_val(r);\n"
        "}\n"
        "static WrnVal wrn_range_incl(WrnVal a, WrnVal b) { return wrn_range_new(a, b, 1); }\n"
        "static WrnVal wrn_range_excl(WrnVal a, WrnVal b) { return wrn_range_new(a, b, 0); }\n\n"
        "static WrnVal wrn_new_obj(WrnClass *cls) {\n"
        "    size_t bytes = sizeof(WrnObj) + (size_t)cls->nfields * sizeof(WrnVal);\n"
        "    WrnObj *obj = (WrnObj *)wrn_gc_alloc(bytes, WRN_GC_OBJ);\n"
        "    obj->cls = cls;\n"
        "    obj->nfields = cls->nfields;\n"
        "    obj->fields = (WrnVal *)(obj + 1);\n"
        "    for (int i = 0; i < cls->nfields; i++) obj->fields[i] = wrn_null();\n"
        "    if (cls->native_kind == WRN_NATIVE_KIND_RANDOM && cls->nfields > 16)\n"
        "        obj->fields[16] = wrn_num(0);\n"
        "    return wrn_obj_val(obj);\n"
        "}\n"
        "static WrnVal wrn_attrs_new(WrnVal self_map, WrnVal methods_map) {\n"
        "    WrnVal out = wrn_new_obj(&wrn_builtin_class_attrs);\n"
        "    if (wrn_v_tag(out) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(out)) && ((WrnObj *)wrn_v_ptr(out))->nfields >= 2) {\n"
        "        ((WrnObj *)wrn_v_ptr(out))->fields[0] = self_map;\n"
        "        ((WrnObj *)wrn_v_ptr(out))->fields[1] = methods_map;\n"
        "    }\n"
        "    return out;\n"
        "}\n\n"
        "#if WRN_FEAT_RANDOM\n"
        "static WrnObj *wrn_random_obj(WrnVal self) {\n"
        "    if (wrn_v_tag(self) != WRV_OBJ || !((WrnObj *)wrn_v_ptr(self))) wrn_fail(\"Random receiver expected\");\n"
        "    return ((WrnObj *)wrn_v_ptr(self));\n"
        "}\n"
        "static void wrn_random_state_set(WrnObj *o, int i, uint32_t v) {\n"
        "    o->fields[i] = wrn_num((double)v);\n"
        "}\n"
        "static uint32_t wrn_random_advance(WrnObj *o) {\n"
        "    uint32_t a, b, c, d;\n"
        "    uint32_t idx = (uint32_t)wrn_v_dbl(o->fields[16]);\n"
        "    a = (uint32_t)wrn_v_dbl(o->fields[idx]);\n"
        "    c = (uint32_t)wrn_v_dbl(o->fields[(idx + 13) & 15]);\n"
        "    b = a ^ c ^ (a << 16) ^ (c << 15);\n"
        "    c = (uint32_t)wrn_v_dbl(o->fields[(idx + 9) & 15]);\n"
        "    c ^= (c >> 11);\n"
        "    a = b ^ c;\n"
        "    wrn_random_state_set(o, (int)idx, a);\n"
        "    d = a ^ ((a << 5) & 0xda442d24U);\n"
        "    idx = (idx + 15) & 15;\n"
        "    o->fields[16] = wrn_num((double)idx);\n"
        "    a = (uint32_t)wrn_v_dbl(o->fields[idx]);\n"
        "    uint32_t nv = a ^ b ^ d ^ (a << 2) ^ (b << 18) ^ (c << 28);\n"
        "    wrn_random_state_set(o, (int)idx, nv);\n"
        "    return nv;\n"
        "}\n"
        "static WrnVal wrn_random_seed0(WrnVal self) {\n"
        "    WrnObj *o = wrn_random_obj(self);\n"
        "    srand((uint32_t)time(NULL));\n"
        "    for (int i = 0; i < 16; i++) wrn_random_state_set(o, i, (uint32_t)rand());\n"
        "    return self;\n"
        "}\n"
        "static WrnVal wrn_random_seed1(WrnVal self, WrnVal seed) {\n"
        "    if (wrn_v_tag(seed) != WRV_NUM) wrn_fail(\"Seed must be a number.\");\n"
        "    WrnObj *o = wrn_random_obj(self);\n"
        "    srand((uint32_t)wrn_v_dbl(seed));\n"
        "    for (int i = 0; i < 16; i++) wrn_random_state_set(o, i, (uint32_t)rand());\n"
        "    return self;\n"
        "}\n"
        "static WrnVal wrn_random_seed16(WrnVal self, WrnVal *argv) {\n"
        "    WrnObj *o = wrn_random_obj(self);\n"
        "    for (int i = 0; i < 16; i++) {\n"
        "        if (wrn_v_tag(argv[i]) != WRV_NUM) wrn_fail(\"Seed element must be a number.\");\n"
        "        wrn_random_state_set(o, i, (uint32_t)wrn_v_dbl(argv[i]));\n"
        "    }\n"
        "    return self;\n"
        "}\n"
        "static WrnVal wrn_random_float(WrnVal self) {\n"
        "    WrnObj *o = wrn_random_obj(self);\n"
        "    double result = (double)wrn_random_advance(o) * (1 << 21);\n"
        "    result += (double)(wrn_random_advance(o) & ((1 << 21) - 1));\n"
        "    result /= 9007199254740992.0;\n"
        "    return wrn_num(result);\n"
        "}\n"
        "static WrnVal wrn_random_int0(WrnVal self) {\n"
        "    WrnObj *o = wrn_random_obj(self);\n"
        "    return wrn_num((double)wrn_random_advance(o));\n"
        "}\n"
        "#endif\n\n"
        "static WrnVal wrn_cell_new(WrnVal value) {\n"
        "    WrnCell *cell = (WrnCell *)wrn_gc_alloc(sizeof(WrnCell), WRN_GC_CELL);\n"
        "    cell->value = value;\n"
        "    return wrn_v_gc(cell);\n"
        "}\n"
        "static WrnCell *wrn_cell_ptr(WrnVal v) {\n"
        "    if (wrn_v_tag(v) != WRV_CELL || !((WrnCell *)wrn_v_ptr(v))) wrn_fail(\"internal error: invalid upvalue cell\");\n"
        "    return ((WrnCell *)wrn_v_ptr(v));\n"
        "}\n"
        "static WrnVal wrn_cell_get(WrnVal cellv) { return wrn_cell_ptr(cellv)->value; }\n"
        "static WrnVal wrn_cell_set(WrnVal cellv, WrnVal value) {\n"
        "    wrn_cell_ptr(cellv)->value = value; return value;\n"
        "}\n"
        "static WrnVal wrn_fn_new(WrnClosureFn fn, WrnVal self, int arity, int nupvals, WrnCell **upvals) {\n"
        "    WrnClosure *cl = (WrnClosure *)wrn_gc_alloc(sizeof(WrnClosure), WRN_GC_FN);\n"
        "    cl->fn = fn; cl->self = self; cl->arity = arity; cl->nupvals = nupvals;\n"
        "    cl->proto = 0; cl->env = 0; cl->owner_class = 0; cl->method_name = 0;\n"
        "    cl->method_kind = 0; cl->is_static = 0; cl->module = 0;\n"
        "    cl->upvals = 0;\n"
        "    if (nupvals > 0) {\n"
        "        cl->upvals = (WrnCell **)malloc(sizeof(WrnCell *) * (size_t)nupvals);\n"
        "        if (!cl->upvals) wrn_fail(\"out of memory\");\n"
        "        for (int i = 0; i < nupvals; i++) cl->upvals[i] = upvals[i];\n"
        "    }\n"
        "    return wrn_v_gc(cl);\n"
        "}\n"
        "static WrnVal wrn_fn_as(WrnVal v) {\n"
        "    if (wrn_v_tag(v) != WRV_FN || !((WrnClosure *)wrn_v_ptr(v))) wrn_fail(\"Argument must be a function.\");\n"
        "    return v;\n"
        "}\n"
        "static inline WrnVal wrn_closure_invoke(WrnClosure *cl, int argc, WrnVal *args) {\n"
        "#if WRN_FEAT_VM\n"
        "    if (!cl->fn) return wrn_vm_call_closure(cl, argc, args);\n"
        "#endif\n"
        "    return cl->fn(cl, argc, args);\n"
        "}\n"
        "static inline WrnVal wrn_method_invoke(const WrnMethod *m, WrnVal recv, int argc, WrnVal *args) {\n"
        "#if WRN_FEAT_VM\n"
        "    if (!m->fn) return wrn_vm_invoke_method(m, recv, argc, args);\n"
        "#endif\n"
        "    return m->fn(recv, argc, args);\n"
        "}\n"
        "static WrnVal wrn_upval_get(WrnClosure *cl, int idx) {\n"
        "    if (!cl || idx < 0 || idx >= cl->nupvals || !cl->upvals[idx]) wrn_fail(\"invalid upvalue access\");\n"
        "    return cl->upvals[idx]->value;\n"
        "}\n"
        "static WrnVal wrn_upval_set(WrnClosure *cl, int idx, WrnVal value) {\n"
        "    if (!cl || idx < 0 || idx >= cl->nupvals || !cl->upvals[idx]) wrn_fail(\"invalid upvalue assignment\");\n"
        "    cl->upvals[idx]->value = value; return value;\n"
        "}\n"
        "static inline WrnVal wrn_call_fn(WrnVal recv, int argc, WrnVal *args) {\n"
        "    if (wrn_v_tag(recv) != WRV_FN || !((WrnClosure *)wrn_v_ptr(recv))) {\n"
        "        int sym = wrn_call_syms[argc <= 16 ? argc : 1];\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "    WrnClosure *cl = ((WrnClosure *)wrn_v_ptr(recv));\n"
        "    if (argc < cl->arity) wrn_fail(\"Function expects more arguments.\");\n"
        "    size_t wrn_base = wrn_root_top;\n"
        "    wrn_root_push(&recv);\n"
        "    for (int wrn_ai = 0; wrn_ai < cl->arity; wrn_ai++) {\n"
        "        WrnVal *wrn_av = &args[wrn_ai];\n"
        "        if (!wrn_v_is_gc(*wrn_av)) continue;\n"
        "        wrn_root_push(wrn_av);\n"
        "    }\n"
        "    WrnVal r = wrn_closure_invoke(cl, cl->arity, args);\n"
        "    wrn_root_pop_to(wrn_base);\n"
        "    return r;\n"
        "}\n\n"
        "#if WRN_FEAT_FIBER\n"
        "#define WRN_FIBER_OTHER 0\n"
        "#define WRN_FIBER_ROOT 1\n"
        "#define WRN_FIBER_TRY 2\n"
        "static int wrn_fiber_has_error(WrnFiber *f) {\n"
        "    return f && wrn_v_tag(f->error) != WRV_NULL;\n"
        "}\n"
        "static inline WrnVal wrn_fiber_switch_to(WrnFiber *to, WrnVal value) {\n"
        "    WrnFiber *from = wrn_current_fiber;\n"
        "    if (!from || !to) wrn_fail(\"invalid fiber switch\");\n"
        "    if (to == from) return value;\n"
        "    if (!to->started && !to->is_root) {\n"
        "        to->started = 1;\n"
        "        to->start_value = value;\n"
        "    }\n"
        "    to->deliver = value;\n"
        "    from->root_slots = wrn_root_slots;\n"
        "    from->root_top = wrn_root_top;\n"
        "    from->root_cap = wrn_root_cap;\n"
        "    from->err_line = wrn_err_line;\n"
        "    wrn_root_slots = to->root_slots;\n"
        "    wrn_root_top = to->root_top;\n"
        "    wrn_root_cap = to->root_cap;\n"
        "    wrn_err_line = to->err_line;\n"
        "    wrn_current_fiber = to;\n"
        "    void *sent = &to->deliver;\n"
        "    void *got = cfrt_fiber_switch(to->is_root ? 0 : to->ctx, sent);\n"
        "    wrn_current_fiber = from;\n"
        "    return got ? *(WrnVal *)got : wrn_null();\n"
        "}\n"
        "static void *wrn_fiber_entry(void *arg) {\n"
        "    WrnFiber *f = (WrnFiber *)arg;\n"
        "    WrnVal ret = wrn_null();\n"
        "    if (wrn_v_tag(f->fn) == WRV_FN && ((WrnClosure *)wrn_v_ptr(f->fn))) {\n"
        "        int arity = ((WrnClosure *)wrn_v_ptr(f->fn))->arity;\n"
        "        if (arity == 0) {\n"
        "            ret = wrn_call_fn(f->fn, 0, 0);\n"
        "        } else if (arity == 1) {\n"
        "            WrnVal args[1];\n"
        "            args[0] = f->start_value;\n"
        "            ret = wrn_call_fn(f->fn, 1, args);\n"
        "        } else {\n"
        "            wrn_fail(\"Function cannot take more than one parameter.\");\n"
        "        }\n"
        "    }\n"
        "    f->result = ret;\n"
        "    f->done = 1;\n"
        "    WrnFiber *caller = f->caller;\n"
        "    if (caller) {\n"
        "        f->caller = 0;\n"
        "        wrn_fiber_switch_to(caller, ret);\n"
        "        abort();\n"
        "    }\n"
        "    fflush(stdout);\n"
        "    exit(0);\n"
        "    return 0;\n"
        "}\n"
        "static WrnFiber *wrn_fiber_alloc(WrnVal fn, int is_root) {\n"
        "    WrnFiber *f = (WrnFiber *)wrn_gc_alloc(sizeof(WrnFiber), WRN_GC_FIBER);\n"
        "    memset(f, 0, sizeof(WrnFiber));\n"
        "    f->fn = fn;\n"
        "    f->result = wrn_null();\n"
        "    f->error = wrn_null();\n"
        "    f->start_value = wrn_null();\n"
        "    f->deliver = wrn_null();\n"
        "    f->root_slots = 0;\n"
        "    f->root_top = 0;\n"
        "    f->root_cap = 0;\n"
        "    f->ctx = 0;\n"
        "    f->done = 0;\n"
        "    f->started = is_root ? 1 : 0;\n"
        "    f->state = is_root ? WRN_FIBER_ROOT : WRN_FIBER_OTHER;\n"
        "    f->is_root = is_root;\n"
        "    f->err_line = 1;\n"
        "    f->caller = 0;\n"
        "    f->all_next = wrn_all_fibers;\n"
        "    wrn_all_fibers = f;\n"
        "    return f;\n"
        "}\n"
        "static void wrn_fiber_init_root(void) {\n"
        "    WrnFiber *f = wrn_fiber_alloc(wrn_null(), 1);\n"
        "    wrn_current_fiber = f;\n"
        "    wrn_err_line = f->err_line;\n"
        "}\n"
        "static WrnVal wrn_fiber_new(WrnVal fn) {\n"
        "    if (wrn_v_tag(fn) != WRV_FN || !((WrnClosure *)wrn_v_ptr(fn))) wrn_fail(\"Argument must be a function.\");\n"
        "    if (((WrnClosure *)wrn_v_ptr(fn))->arity > 1) wrn_fail(\"Function cannot take more than one parameter.\");\n"
        "    WrnFiber *f = wrn_fiber_alloc(fn, 0);\n"
        "    f->ctx = cfrt_fiber_create((void *)wrn_fiber_entry, f, 0);\n"
        "    if (!f->ctx) wrn_fail(\"out of memory creating fiber\");\n"
        "    return wrn_fiber_val(f);\n"
        "}\n"
        "static void wrn_print_error_value(WrnVal error) {\n"
        "    if (wrn_v_tag(error) == WRV_STR && ((WrnStr *)wrn_v_ptr(error))) {\n"
        "        fwrite(((WrnStr *)wrn_v_ptr(error))->chars, 1, ((WrnStr *)wrn_v_ptr(error))->length, stderr);\n"
        "        fputc('\\n', stderr);\n"
        "    } else {\n"
        "        fprintf(stderr, \"[error object]\\n\");\n"
        "    }\n"
        "}\n"
        "static void wrn_fiber_throw_from(WrnFiber *origin, WrnVal error, int line) {\n"
        "    WrnFiber *cur = origin;\n"
        "    while (cur) {\n"
        "        cur->error = error;\n"
        "        if (cur->state == WRN_FIBER_TRY) {\n"
        "            WrnFiber *catcher = cur->caller;\n"
        "            if (catcher) {\n"
        "                wrn_fiber_switch_to(catcher, error);\n"
        "                abort();\n"
        "            }\n"
        "        }\n"
        "        WrnFiber *caller = cur->caller;\n"
        "        cur->caller = 0;\n"
        "        cur = caller;\n"
        "    }\n"
        "    wrn_print_error_value(error);\n"
        "    fprintf(stderr, \"[%s line %d] in %s\\n\", wrn_err_file, line, wrn_err_func);\n"
        "    fflush(stdout);\n"
        "    exit(70);\n"
        "}\n"
        "static void wrn_fiber_raise_val(WrnVal error) {\n"
        "    WrnFiber *origin = wrn_current_fiber;\n"
        "    int line = wrn_err_line;\n"
        "    if (!origin) {\n"
        "        wrn_print_error_value(error);\n"
        "        fprintf(stderr, \"[%s line %d] in %s\\n\", wrn_err_file, line, wrn_err_func);\n"
        "        fflush(stdout);\n"
        "        exit(70);\n"
        "    }\n"
        "    wrn_fiber_throw_from(origin, error, line);\n"
        "}\n"
        "static void wrn_raise_message(const char *msg) {\n"
        "    wrn_fiber_raise_val(wrn_str(msg));\n"
        "}\n"
        "static WrnVal wrn_fiber_abort(WrnVal arg) {\n"
        "    if (wrn_v_tag(arg) == WRV_NULL) return wrn_class_val(&wrn_builtin_fiber);\n"
        "    wrn_fiber_raise_val(arg);\n"
        "    return wrn_null();\n"
        "}\n"
        "static WrnVal wrn_fiber_enter(WrnVal recv, int argc, WrnVal *args, int is_call, int is_try, const char *verb) {\n"
        "    if (wrn_v_tag(recv) != WRV_FIBER || !((WrnFiber *)wrn_v_ptr(recv))) wrn_fail(\"Fiber expected\");\n"
        "    WrnFiber *f = ((WrnFiber *)wrn_v_ptr(recv));\n"
        "    if (argc > 1) wrn_fail(\"Fiber method takes at most one argument\");\n"
        "    WrnVal value = argc > 0 ? args[0] : wrn_null();\n"
        "    if (wrn_fiber_has_error(f)) {\n"
        "        char msg[128];\n"
        "        snprintf(msg, sizeof(msg), \"Cannot %s an aborted fiber.\", verb);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "    if (is_call) {\n"
        "        if (f->caller) wrn_fail(\"Fiber has already been called.\");\n"
        "        if (f->is_root) wrn_fail(\"Cannot call root fiber.\");\n"
        "        f->caller = wrn_current_fiber;\n"
        "    }\n"
        "    if (f->done) {\n"
        "        char msg[128];\n"
        "        snprintf(msg, sizeof(msg), \"Cannot %s a finished fiber.\", verb);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "    if (is_try) f->state = WRN_FIBER_TRY;\n"
        "    return wrn_fiber_switch_to(f, value);\n"
        "}\n"
        "static inline WrnVal wrn_fiber_call(WrnVal recv, int argc, WrnVal *args) {\n"
        "    if (wrn_v_tag(recv) != WRV_FIBER || !((WrnFiber *)wrn_v_ptr(recv))) wrn_fail(\"Fiber expected\");\n"
        "    WrnFiber *f = ((WrnFiber *)wrn_v_ptr(recv));\n"
        "    if (argc > 1) wrn_fail(\"Fiber method takes at most one argument\");\n"
        "    if (wrn_v_tag(f->error) != WRV_NULL) wrn_fail(\"Cannot call an aborted fiber.\");\n"
        "    if (f->caller) wrn_fail(\"Fiber has already been called.\");\n"
        "    if (f->is_root) wrn_fail(\"Cannot call root fiber.\");\n"
        "    f->caller = wrn_current_fiber;\n"
        "    if (f->done) wrn_fail(\"Cannot call a finished fiber.\");\n"
        "    return wrn_fiber_switch_to(f, argc > 0 ? args[0] : wrn_null());\n"
        "}\n"
        "static WrnVal wrn_fiber_try(WrnVal recv, int argc, WrnVal *args) {\n"
        "    return wrn_fiber_enter(recv, argc, args, 1, 1, \"try\");\n"
        "}\n"
        "static WrnVal wrn_fiber_transfer(WrnVal recv, int argc, WrnVal *args) {\n"
        "    return wrn_fiber_enter(recv, argc, args, 0, 0, \"transfer to\");\n"
        "}\n"
        "static WrnVal wrn_fiber_transfer_error(WrnVal recv, WrnVal error) {\n"
        "    if (wrn_v_tag(recv) != WRV_FIBER || !((WrnFiber *)wrn_v_ptr(recv))) wrn_fail(\"Fiber expected\");\n"
        "    WrnFiber *f = ((WrnFiber *)wrn_v_ptr(recv));\n"
        "    if (wrn_fiber_has_error(f) || f->done) {\n"
        "        wrn_fiber_raise_val(error);\n"
        "        return wrn_null();\n"
        "    }\n"
        "    wrn_fiber_throw_from(f, error, wrn_err_line);\n"
        "    return wrn_null();\n"
        "}\n"
        "static inline WrnVal wrn_fiber_yield(WrnVal value) {\n"
        "    WrnFiber *f = wrn_current_fiber;\n"
        "    if (!f) wrn_fail(\"Fiber.yield called outside a fiber\");\n"
        "    WrnFiber *caller = f->caller;\n"
        "    f->caller = 0;\n"
        "    f->state = WRN_FIBER_OTHER;\n"
        "    if (!caller) {\n"
        "        fflush(stdout);\n"
        "        exit(0);\n"
        "    }\n"
        "    return wrn_fiber_switch_to(caller, value);\n"
        "}\n"
        "#endif\n"
        "static inline WrnVal wrn_field_get(WrnVal self, int slot) {\n"
        "    if (wrn_v_tag(self) != WRV_OBJ || !((WrnObj *)wrn_v_ptr(self))) wrn_fail(\"field access on a non-instance\");\n"
        "    if (slot < 0 || slot >= ((WrnObj *)wrn_v_ptr(self))->nfields) wrn_fail(\"invalid field slot\");\n"
        "    return ((WrnObj *)wrn_v_ptr(self))->fields[slot];\n"
        "}\n"
        "static inline WrnVal wrn_field_set(WrnVal self, int slot, WrnVal value) {\n"
        "    if (wrn_v_tag(self) != WRV_OBJ || !((WrnObj *)wrn_v_ptr(self))) wrn_fail(\"field assignment on a non-instance\");\n"
        "    if (slot < 0 || slot >= ((WrnObj *)wrn_v_ptr(self))->nfields) wrn_fail(\"invalid field slot\");\n"
        "    ((WrnObj *)wrn_v_ptr(self))->fields[slot] = value;\n"
        "    return value;\n"
        "}\n\n"
        "static inline int wrn_key_eq(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) != wrn_v_tag(b)) return 0;\n"
        "    switch (wrn_v_tag(a)) {\n"
        "        case WRV_NULL: return 1;\n"
        "        case WRV_NUM: {\n"
        "            uint64_t ab = 0, bb = 0;\n"
        "            ab = a;\n"
        "            bb = b;\n"
        "            return ab == bb;\n"
        "        }\n"
        "        case WRV_BOOL: return wrn_v_bool(a) == wrn_v_bool(b);\n"
        "        case WRV_STR: return ((WrnStr *)wrn_v_ptr(a)) == ((WrnStr *)wrn_v_ptr(b)) || (((WrnStr *)wrn_v_ptr(a))->length == ((WrnStr *)wrn_v_ptr(b))->length && memcmp(((WrnStr *)wrn_v_ptr(a))->chars, ((WrnStr *)wrn_v_ptr(b))->chars, ((WrnStr *)wrn_v_ptr(a))->length) == 0);\n"
        "        case WRV_OBJ: return ((WrnObj *)wrn_v_ptr(a)) == ((WrnObj *)wrn_v_ptr(b));\n"
        "        case WRV_CLASS: return ((WrnClass *)wrn_v_ptr(a)) == ((WrnClass *)wrn_v_ptr(b));\n"
        "        case WRV_LIST: return ((WrnList *)wrn_v_ptr(a)) == ((WrnList *)wrn_v_ptr(b));\n"
        "        case WRV_MAP: return ((WrnMap *)wrn_v_ptr(a)) == ((WrnMap *)wrn_v_ptr(b));\n"
        "        case WRV_FN: return ((WrnClosure *)wrn_v_ptr(a)) == ((WrnClosure *)wrn_v_ptr(b));\n"
        "        case WRV_CELL: return ((WrnCell *)wrn_v_ptr(a)) == ((WrnCell *)wrn_v_ptr(b));\n"
        "        case WRV_FIBER: return ((WrnFiber *)wrn_v_ptr(a)) == ((WrnFiber *)wrn_v_ptr(b));\n"
        "        case WRV_RANGE: return ((WrnRange *)wrn_v_ptr(a))->from == ((WrnRange *)wrn_v_ptr(b))->from && ((WrnRange *)wrn_v_ptr(a))->to == ((WrnRange *)wrn_v_ptr(b))->to && ((WrnRange *)wrn_v_ptr(a))->inclusive == ((WrnRange *)wrn_v_ptr(b))->inclusive;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "static inline unsigned int wrn_hash_val(WrnVal v) {\n"
        "    unsigned int h = 2166136261u;\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(v) == WRV_STR) {\n"
        "        if (((WrnStr *)wrn_v_ptr(v))->hash == 0)\n"
        "            ((WrnStr *)wrn_v_ptr(v))->hash = cfrt_str_hash(((WrnStr *)wrn_v_ptr(v))->chars, (uint64_t)((WrnStr *)wrn_v_ptr(v))->length);\n"
        "        return (unsigned int)((WrnStr *)wrn_v_ptr(v))->hash;\n"
        "    }\n"
        "#endif\n"
        "    uintptr_t bits = 0;\n"
        "    if (wrn_v_tag(v) == WRV_NUM) {\n"
        "        uint64_t raw = 0;\n"
        "        raw = v;\n"
        "        bits = (uintptr_t)((uint32_t)raw ^ (uint32_t)(raw >> 32));\n"
        "    } else if (wrn_v_tag(v) == WRV_BOOL) {\n"
        "        bits = (uintptr_t)(wrn_v_bool(v) + 3);\n"
        "    } else if (wrn_v_tag(v) == WRV_OBJ) {\n"
        "        bits = (uintptr_t)((WrnObj *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_CLASS) {\n"
        "        bits = (uintptr_t)((WrnClass *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_LIST) {\n"
        "        bits = (uintptr_t)((WrnList *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_MAP) {\n"
        "        bits = (uintptr_t)((WrnMap *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_FN) {\n"
        "        bits = (uintptr_t)((WrnClosure *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_CELL) {\n"
        "        bits = (uintptr_t)((WrnCell *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_FIBER) {\n"
        "        bits = (uintptr_t)((WrnFiber *)wrn_v_ptr(v));\n"
        "    } else if (wrn_v_tag(v) == WRV_RANGE) {\n"
        "        uint64_t fb = 0, tb = 0;\n"
        "        double f = ((WrnRange *)wrn_v_ptr(v))->from == 0.0 ? 0.0 : ((WrnRange *)wrn_v_ptr(v))->from;\n"
        "        double t = ((WrnRange *)wrn_v_ptr(v))->to == 0.0 ? 0.0 : ((WrnRange *)wrn_v_ptr(v))->to;\n"
        "        memcpy(&fb, &f, sizeof(fb));\n"
        "        memcpy(&tb, &t, sizeof(tb));\n"
        "        bits = (uintptr_t)(fb ^ (tb * 1099511628211ULL) ^ (uint64_t)(uint32_t)((WrnRange *)wrn_v_ptr(v))->inclusive);\n"
        "    }\n"
        "    unsigned int x = (unsigned int)(bits ^ (bits >> 32) ^ (uintptr_t)wrn_v_tag(v) * 2654435761u);\n"
        "    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;\n"
        "    return x;\n"
        "}\n"
        "#if WRN_FEAT_LIST\n"
        "static WrnVal wrn_list_new(int count, WrnVal *items) {\n"
        "    WrnList *list = (WrnList *)wrn_gc_alloc(sizeof(WrnList), WRN_GC_LIST);\n"
        "    list->count = count;\n"
        "    list->cap = count > 4 ? count : 4;\n"
        "    list->items = (WrnVal *)malloc(sizeof(WrnVal) * (size_t)list->cap);\n"
        "    if (!list->items) wrn_fail(\"out of memory\");\n"
        "    for (int i = 0; i < count; i++) list->items[i] = items[i];\n"
        "    return wrn_list_val(list);\n"
        "}\n"
        "static inline void wrn_list_ensure(WrnList *list, int need) {\n"
        "    if (need <= list->cap) return;\n"
        "    int ncap = list->cap ? list->cap : 4;\n"
        "    while (ncap < need) ncap *= 2;\n"
        "    WrnVal *items = (WrnVal *)realloc(list->items, sizeof(WrnVal) * (size_t)ncap);\n"
        "    if (!items) wrn_fail(\"out of memory\");\n"
        "    list->items = items;\n"
        "    list->cap = ncap;\n"
        "}\n"
        "static inline WrnVal wrn_list_add(WrnVal recv, WrnVal value) {\n"
        "    if (wrn_v_tag(recv) != WRV_LIST || !((WrnList *)wrn_v_ptr(recv))) wrn_fail(\"List.add receiver expected\");\n"
        "    WrnList *list = ((WrnList *)wrn_v_ptr(recv));\n"
        "    wrn_list_ensure(list, list->count + 1);\n"
        "    list->items[list->count++] = value;\n"
        "    return value;\n"
        "}\n"
        "\n"
        "#endif\n"
        "static WrnVal wrn_add_slow(WrnVal a, WrnVal b);\n"
        "static inline int wrn_validate_int_d(double value, const char *argname) {\n"
        "    if (trunc(value) != value) {\n"
        "        char buf[128];\n"
        "        snprintf(buf, sizeof(buf), \"%s must be an integer.\", argname);\n"
        "        wrn_fail(buf);\n"
        "    }\n"
        "    return 1;\n"
        "}\n"
        "static inline int wrn_validate_index_d(double value, int count, const char *argname) {\n"
        "    if (trunc(value) != value) {\n"
        "        char buf[128];\n"
        "        snprintf(buf, sizeof(buf), \"%s must be an integer.\", argname);\n"
        "        wrn_fail(buf);\n"
        "    }\n"
        "    if (value < 0.0) value = (double)count + value;\n"
        "    if (!(value >= 0.0 && value < (double)count)) {\n"
        "        char buf[128];\n"
        "        snprintf(buf, sizeof(buf), \"%s out of bounds.\", argname);\n"
        "        wrn_fail(buf);\n"
        "    }\n"
        "    return (int)value;\n"
        "}\n"
        "static inline int wrn_validate_index(WrnVal v, int count, const char *argname) {\n"
        "    if (wrn_v_tag(v) != WRV_NUM) {\n"
        "        char buf[128];\n"
        "        snprintf(buf, sizeof(buf), \"%s must be a number.\", argname);\n"
        "        wrn_fail(buf);\n"
        "    }\n"
        "    return wrn_validate_index_d(wrn_v_dbl(v), count, argname);\n"
        "}\n"
        "static void wrn_validate_arg_int(WrnVal v, const char *argname) {\n"
        "    if (wrn_v_tag(v) != WRV_NUM) {\n"
        "        char buf[128];\n"
        "        snprintf(buf, sizeof(buf), \"%s must be a number.\", argname);\n"
        "        wrn_fail(buf);\n"
        "    }\n"
        "    (void)wrn_validate_int_d(wrn_v_dbl(v), argname);\n"
        "}\n"
        "static int wrn_count_arg(WrnVal v) {\n"
        "    if (wrn_v_tag(v) != WRV_NUM) wrn_fail(\"Count must be a non-negative integer.\");\n"
        "    double d = wrn_v_dbl(v);\n"
        "    if (!(d >= 0.0) || trunc(d) != d || d > 2147483647.0)\n"
        "        wrn_fail(\"Count must be a non-negative integer.\");\n"
        "    return (int)d;\n"
        "}\n"
        "static int wrn_calc_range(WrnRange *r, int length, int *out_count, int *out_step) {\n"
        "    *out_step = 0;\n"
        "    if (r->from == (double)length &&\n"
        "        r->to == (r->inclusive ? -1.0 : (double)length)) {\n"
        "        *out_count = 0;\n"
        "        return 0;\n"
        "    }\n"
        "    int from = wrn_validate_index_d(r->from, length, \"Range start\");\n"
        "    double value = r->to;\n"
        "    (void)wrn_validate_int_d(value, \"Range end\");\n"
        "    if (value < 0.0) value = (double)length + value;\n"
        "    if (!r->inclusive) {\n"
        "        if (value == (double)from) {\n"
        "            *out_count = 0;\n"
        "            return from;\n"
        "        }\n"
        "        value += value >= (double)from ? -1.0 : 1.0;\n"
        "    }\n"
        "    if (!(value >= 0.0 && value < (double)length))\n"
        "        wrn_fail(\"Range end out of bounds.\");\n"
        "    int to = (int)value;\n"
        "    int diff = from - to;\n"
        "    if (diff < 0) diff = -diff;\n"
        "    *out_count = diff + 1;\n"
        "    *out_step = from < to ? 1 : -1;\n"
        "    return from;\n"
        "}\n"
        "#if WRN_CORE_STR\n"
        "static WrnVal wrn_str_slice_range(WrnStr *s, WrnRange *r) {\n"
        "    int count = 0, step = 0;\n"
        "    int start = wrn_calc_range(r, (int)s->length, &count, &step);\n"
        "    size_t total = 0;\n"
        "    for (int i = 0; i < count; i++) {\n"
        "        int index = start + i * step;\n"
        "        total += (size_t)cfrt_utf8_decode_len((unsigned char)s->chars[index]);\n"
        "    }\n"
        "    WrnStr *out = (WrnStr *)wrn_gc_alloc(sizeof(WrnStr) + total + 1, WRN_GC_STR);\n"
        "    out->length = total;\n"
        "    out->hash = 0;\n"
        "    out->chars = (char *)(out + 1);\n"
        "    if (total) memset(out->chars, 0, total);\n"
        "    size_t pos = 0;\n"
        "    for (int i = 0; i < count; i++) {\n"
        "        int index = start + i * step;\n"
        "        int32_t cp = cfrt_utf8_decode(s->chars + index,\n"
        "                                      (uint64_t)(s->length - (size_t)index));\n"
        "        if (cp != -1) pos += (size_t)cfrt_utf8_encode(cp, out->chars + pos);\n"
        "    }\n"
        "    out->chars[total] = '\\0';\n"
        "    WrnVal v = wrn_v_gc(out);\n"
        "    return v;\n"
        "}\n"
        "static int32_t wrn_str_code_point_num(WrnStr *s, int index) {\n"
        "    return cfrt_utf8_decode(s->chars + index,\n"
        "                            (uint64_t)(s->length - (size_t)index));\n"
        "}\n"
        "static WrnVal wrn_str_code_point_at(WrnStr *s, int index) {\n"
        "    int32_t cp = wrn_str_code_point_num(s, index);\n"
        "    if (cp == -1) {\n"
        "        char b = s->chars[index];\n"
        "        return wrn_str_n(&b, 1);\n"
        "    }\n"
        "    char buf[4];\n"
        "    uint64_t n = cfrt_utf8_encode(cp, buf);\n"
        "    return wrn_str_n(buf, (size_t)n);\n"
        "}\n"
        "static int wrn_str_code_count(WrnStr *s) {\n"
        "    if (s->length == 0) return 0;\n"
        "    int count = 1;\n"
        "    for (size_t i = 1; i < s->length; i++) {\n"
        "        if (((unsigned char)s->chars[i] & 0xc0u) != 0x80u) count++;\n"
        "    }\n"
        "    return count;\n"
        "}\n"
        "static WrnVal wrn_str_iterate_impl(WrnStr *s, WrnVal iter, int bytes_mode) {\n"
        "    if (wrn_v_tag(iter) == WRV_NULL) {\n"
        "        if (s->length == 0) return wrn_bool(0);\n"
        "        return wrn_num(0.0);\n"
        "    }\n"
        "    if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "    double d = wrn_v_dbl(iter);\n"
        "    if (trunc(d) != d) wrn_fail(\"Iterator must be an integer.\");\n"
        "    if (d < 0.0) return wrn_bool(0);\n"
        "    d += 1.0;\n"
        "    if (bytes_mode) {\n"
        "        if (d >= (double)s->length) return wrn_bool(0);\n"
        "        return wrn_num(d);\n"
        "    }\n"
        "    while (d < (double)s->length &&\n"
        "           (((unsigned char)s->chars[(size_t)d] & 0xc0u) == 0x80u))\n"
        "        d += 1.0;\n"
        "    if (d >= (double)s->length) return wrn_bool(0);\n"
        "    return wrn_num(d);\n"
        "}\n"
        "static int wrn_str_find_from(WrnStr *s, WrnStr *needle, int start) {\n"
        "    if (needle->length == 0) return start;\n"
        "    if ((uint64_t)start > (uint64_t)s->length ||\n"
        "        (uint64_t)needle->length > (uint64_t)s->length - (uint64_t)start)\n"
        "        return -1;\n"
        "    uint64_t idx = cfrt_str_find(s->chars + start,\n"
        "                                 (uint64_t)s->length - (uint64_t)start,\n"
        "                                 needle->chars, (uint64_t)needle->length);\n"
        "    if (idx == ~(uint64_t)0) return -1;\n"
        "    return start + (int)idx;\n"
        "}\n"
        "static WrnVal wrn_str_repeat(WrnVal recv, WrnVal countv) {\n"
        "    int count = wrn_count_arg(countv);\n"
        "    WrnVal outv = wrn_null();\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&recv);\n"
        "    wrn_root_push(&outv);\n"
        "    WrnStr *s = ((WrnStr *)wrn_v_ptr(recv));\n"
        "    if (count == 0) {\n"
        "        outv = wrn_str(\"\");\n"
        "        wrn_root_pop_to(base);\n"
        "        return outv;\n"
        "    }\n"
        "    if (s->length > ((size_t)-1 - sizeof(WrnStr) - 1) / (size_t)count)\n"
        "        wrn_fail(\"out of memory\");\n"
        "    size_t total = s->length * (size_t)count;\n"
        "    WrnStr *out = (WrnStr *)wrn_gc_alloc(sizeof(WrnStr) + total + 1, WRN_GC_STR);\n"
        "    out->length = total;\n"
        "    out->hash = 0;\n"
        "    out->chars = (char *)(out + 1);\n"
        "    for (int i = 0; i < count; i++)\n"
        "        memcpy(out->chars + (size_t)i * s->length, s->chars, s->length);\n"
        "    out->chars[total] = '\\0';\n"
        "    outv = wrn_v_gc(out);\n"
        "    wrn_root_pop_to(base);\n"
        "    return outv;\n"
        "}\n"
        "#endif\n"
        "#if WRN_FEAT_STR_OPS\n"
        "static WrnVal wrn_str_split(WrnVal recv, WrnVal delim) {\n"
        "    if (wrn_v_tag(delim) != WRV_STR || !((WrnStr *)wrn_v_ptr(delim)) || ((WrnStr *)wrn_v_ptr(delim))->length == 0)\n"
        "        wrn_fail(\"Delimiter must be a non-empty string.\");\n"
        "    WrnVal result = wrn_null();\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&recv);\n"
        "    wrn_root_push(&delim);\n"
        "    wrn_root_push(&result);\n"
        "    WrnStr *s = ((WrnStr *)wrn_v_ptr(recv));\n"
        "    WrnStr *d = ((WrnStr *)wrn_v_ptr(delim));\n"
        "    result = wrn_list_new(0, 0);\n"
        "    size_t size = s->length;\n"
        "    size_t dlen = d->length;\n"
        "    size_t last = 0;\n"
        "    while (last < size) {\n"
        "        uint64_t idx = cfrt_str_find(s->chars + last,\n"
        "                                     (uint64_t)(size - last),\n"
        "                                     d->chars, (uint64_t)dlen);\n"
        "        if (idx == ~(uint64_t)0) break;\n"
        "        size_t at = last + (size_t)idx;\n"
        "        WrnRange r = {(double)last, (double)at, 0};\n"
        "        WrnVal piece = wrn_str_slice_range(s, &r);\n"
        "        size_t pb = wrn_root_top;\n"
        "        wrn_root_push(&piece);\n"
        "        wrn_list_add(result, piece);\n"
        "        wrn_root_pop_to(pb);\n"
        "        last = at + dlen;\n"
        "    }\n"
        "    WrnVal tail = wrn_null();\n"
        "    if (last < size) {\n"
        "        WrnRange r = {(double)last, -1.0, 1};\n"
        "        tail = wrn_str_slice_range(s, &r);\n"
        "    } else {\n"
        "        tail = wrn_str(\"\");\n"
        "    }\n"
        "    size_t tb = wrn_root_top;\n"
        "    wrn_root_push(&tail);\n"
        "    wrn_list_add(result, tail);\n"
        "    wrn_root_pop_to(tb);\n"
        "    wrn_root_pop_to(base);\n"
        "    return result;\n"
        "}\n"
        "static WrnVal wrn_str_replace(WrnVal recv, WrnVal fromv, WrnVal tov) {\n"
        "    if (wrn_v_tag(fromv) != WRV_STR || !((WrnStr *)wrn_v_ptr(fromv)) || ((WrnStr *)wrn_v_ptr(fromv))->length == 0)\n"
        "        wrn_fail(\"From must be a non-empty string.\");\n"
        "    if (wrn_v_tag(tov) != WRV_STR || !((WrnStr *)wrn_v_ptr(tov)))\n"
        "        wrn_fail(\"To must be a string.\");\n"
        "    WrnVal result = wrn_null();\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&recv);\n"
        "    wrn_root_push(&fromv);\n"
        "    wrn_root_push(&tov);\n"
        "    wrn_root_push(&result);\n"
        "    WrnStr *s = ((WrnStr *)wrn_v_ptr(recv));\n"
        "    WrnStr *f = ((WrnStr *)wrn_v_ptr(fromv));\n"
        "    result = wrn_str(\"\");\n"
        "    size_t size = s->length;\n"
        "    size_t flen = f->length;\n"
        "    size_t last = 0;\n"
        "    while (last < size) {\n"
        "        uint64_t idx = cfrt_str_find(s->chars + last,\n"
        "                                     (uint64_t)(size - last),\n"
        "                                     f->chars, (uint64_t)flen);\n"
        "        if (idx == ~(uint64_t)0) break;\n"
        "        size_t at = last + (size_t)idx;\n"
        "        WrnRange r = {(double)last, (double)at, 0};\n"
        "        WrnVal piece = wrn_str_slice_range(s, &r);\n"
        "        size_t pb = wrn_root_top;\n"
        "        wrn_root_push(&piece);\n"
        "        result = wrn_add_slow(result, piece);\n"
        "        wrn_root_pop_to(pb);\n"
        "        result = wrn_add_slow(result, tov);\n"
        "        last = at + flen;\n"
        "    }\n"
        "    if (last < size) {\n"
        "        WrnRange r = {(double)last, -1.0, 1};\n"
        "        WrnVal tail = wrn_str_slice_range(s, &r);\n"
        "        size_t tb = wrn_root_top;\n"
        "        wrn_root_push(&tail);\n"
        "        result = wrn_add_slow(result, tail);\n"
        "        wrn_root_pop_to(tb);\n"
        "    }\n"
        "    wrn_root_pop_to(base);\n"
        "    return result;\n"
        "}\n"
        "static int wrn_str_trim_has(const char *chars, size_t length, int cp) {\n"
        "    if (length == 0) return 0;\n"
        "    size_t i = 0;\n"
        "    for (;;) {\n"
        "        int v = (int)cfrt_utf8_decode(chars + i, (uint64_t)(length - i));\n"
        "        if (v == cp) return 1;\n"
        "        i++;\n"
        "        while (i < length && (((unsigned char)chars[i] & 0xc0u) == 0x80u)) i++;\n"
        "        if (i >= length) return 0;\n"
        "    }\n"
        "}\n"
        "static WrnVal wrn_str_trim_impl(WrnVal recv, const char *chars, size_t charlen,\n"
        "                                int do_start, int do_end) {\n"
        "    WrnStr *s = ((WrnStr *)wrn_v_ptr(recv));\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&recv);\n"
        "    int start = 0;\n"
        "    if (do_start) {\n"
        "        if (s->length == 0) {\n"
        "            wrn_root_pop_to(base);\n"
        "            return wrn_str(\"\");\n"
        "        }\n"
        "        size_t idx = 0;\n"
        "        for (;;) {\n"
        "            int cp = (int)wrn_str_code_point_num(s, (int)idx);\n"
        "            if (!wrn_str_trim_has(chars, charlen, cp)) break;\n"
        "            idx++;\n"
        "            while (idx < s->length &&\n"
        "                   (((unsigned char)s->chars[idx] & 0xc0u) == 0x80u)) idx++;\n"
        "            if (idx >= s->length) {\n"
        "                wrn_root_pop_to(base);\n"
        "                return wrn_str(\"\");\n"
        "            }\n"
        "        }\n"
        "        start = (int)idx;\n"
        "    }\n"
        "    int end = -1;\n"
        "    if (do_end) {\n"
        "        end = (int)s->length - 1;\n"
        "        while (end >= start) {\n"
        "            int cp = (int)wrn_str_code_point_num(s, end);\n"
        "            if (cp != -1 && !wrn_str_trim_has(chars, charlen, cp)) break;\n"
        "            end--;\n"
        "        }\n"
        "        if (end < start) {\n"
        "            wrn_root_pop_to(base);\n"
        "            return wrn_str(\"\");\n"
        "        }\n"
        "    }\n"
        "    WrnRange r = {(double)start, (double)end, 1};\n"
        "    WrnVal out = wrn_str_slice_range(s, &r);\n"
        "    wrn_root_pop_to(base);\n"
        "    return out;\n"
        "}\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "static uint64_t wrn_omap_hash_cb(const void *p) {\n"
        "    return (uint64_t)wrn_hash_val(*(const WrnVal *)p);\n"
        "}\n"
        "static int wrn_omap_eq_cb(const void *a, const void *b) {\n"
        "    return wrn_key_eq(*(const WrnVal *)a, *(const WrnVal *)b);\n"
        "}\n"
        "static inline void wrn_validate_map_key(WrnVal key) {\n"
        "    if (wrn_v_tag(key) == WRV_NUM || wrn_v_tag(key) == WRV_STR || wrn_v_tag(key) == WRV_BOOL ||\n"
        "        wrn_v_tag(key) == WRV_NULL || wrn_v_tag(key) == WRV_CLASS || wrn_v_tag(key) == WRV_RANGE)\n"
        "        return;\n"
        "    if (wrn_v_tag(key) == WRV_LIST || wrn_v_tag(key) == WRV_MAP || wrn_v_tag(key) == WRV_OBJ ||\n"
        "        wrn_v_tag(key) == WRV_FN || wrn_v_tag(key) == WRV_FIBER || wrn_v_tag(key) == WRV_SEQ ||\n"
        "        wrn_v_tag(key) == WRV_ENTRY || wrn_v_tag(key) == WRV_CELL)\n"
        "        wrn_fail(\"Key must be a value type.\");\n"
        "}\n"
        "static inline WrnVal wrn_map_get(WrnMap *map, WrnVal key) {\n"
        "    wrn_validate_map_key(key);\n"
        "    if (!map || !map->omap) wrn_fail(\"internal error: invalid map\");\n"
        "    WrnVal *v = (WrnVal *)cfrt_omap_get(map->omap, (void *)&key);\n"
        "    return v ? *v : wrn_null();\n"
        "}\n"
        "static inline WrnVal wrn_map_set(WrnVal recv, WrnVal key, WrnVal value) {\n"
        "    wrn_validate_map_key(key);\n"
        "    if (wrn_v_tag(recv) != WRV_MAP || !((WrnMap *)wrn_v_ptr(recv))) wrn_fail(\"map receiver expected\");\n"
        "    WrnMap *map = ((WrnMap *)wrn_v_ptr(recv));\n"
        "    if (!map->omap) wrn_fail(\"internal error: invalid map\");\n"
        "    WrnVal *v = (WrnVal *)cfrt_omap_set(map->omap, (void *)&key, (void *)&value);\n"
        "    return v ? *v : value;\n"
        "}\n"
        "static inline int wrn_map_contains_key(WrnMap *map, WrnVal key) {\n"
        "    wrn_validate_map_key(key);\n"
        "    if (!map || !map->omap) wrn_fail(\"internal error: invalid map\");\n"
        "    return cfrt_omap_get(map->omap, (void *)&key) != 0;\n"
        "}\n"
        "static WrnVal wrn_map_new(int count, WrnVal *keys, WrnVal *vals) {\n"
        "    WrnMap *map = (WrnMap *)wrn_gc_alloc(sizeof(WrnMap), WRN_GC_MAP);\n"
        "    map->omap = cfrt_omap_create((uint64_t)sizeof(WrnVal), (uint64_t)sizeof(WrnVal),\n"
        "                                 (void *)wrn_omap_hash_cb, (void *)wrn_omap_eq_cb);\n"
        "    if (!map->omap) wrn_fail(\"out of memory\");\n"
        "    WrnVal result = wrn_map_val(map);\n"
        "    for (int i = 0; i < count; i++) wrn_map_set(result, keys[i], vals[i]);\n"
        "    return result;\n"
        "}\n"
        "#endif\n"
        "static inline WrnVal wrn_index_get(WrnVal recv, int argc, WrnVal *indices, int sym) {\n"
        "#if WRN_CORE_MAP\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv)))\n"
        "        return wrn_map_get(((WrnMap *)wrn_v_ptr(recv)), indices[0]);\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv)) && wrn_v_tag(indices[0]) == WRV_NUM) {\n"
        "        int i = wrn_validate_index(indices[0], ((WrnList *)wrn_v_ptr(recv))->count, \"Subscript\");\n"
        "        return ((WrnList *)wrn_v_ptr(recv))->items[i];\n"
        "    }\n"
        "#endif\n"
        "    return wrn_index_get_rest(recv, argc, indices, sym);\n"
        "}\n"
        "static WrnVal wrn_index_get_rest(WrnVal recv, int argc, WrnVal *indices, int sym) {\n"
        "#if WRN_FEAT_LIST\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv))) {\n"
        "        WrnVal idx = indices[0];\n"
        "        if (wrn_v_tag(idx) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(idx))) {\n"
        "            int count = 0, step = 0;\n"
        "            int start = wrn_calc_range(((WrnRange *)wrn_v_ptr(idx)), ((WrnList *)wrn_v_ptr(recv))->count, &count, &step);\n"
        "            WrnVal result = wrn_null();\n"
        "            size_t base = wrn_root_top;\n"
        "            wrn_root_push(&result);\n"
        "            result = wrn_list_new(0, 0);\n"
        "            for (int i = 0; i < count; i++) {\n"
        "                WrnVal item = ((WrnList *)wrn_v_ptr(recv))->items[start + i * step];\n"
        "                size_t ib = wrn_root_top;\n"
        "                wrn_root_push(&item);\n"
        "                wrn_list_add(result, item);\n"
        "                wrn_root_pop_to(ib);\n"
        "            }\n"
        "            wrn_root_pop_to(base);\n"
        "            return result;\n"
        "        }\n"
        "        if (wrn_v_tag(idx) != WRV_NUM) wrn_fail(\"Subscript must be a number or a range.\");\n"
        "        int i = wrn_validate_index(idx, ((WrnList *)wrn_v_ptr(recv))->count, \"Subscript\");\n"
        "        return ((WrnList *)wrn_v_ptr(recv))->items[i];\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_STR\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_STR && ((WrnStr *)wrn_v_ptr(recv))) {\n"
        "        WrnVal idx = indices[0];\n"
        "        if (wrn_v_tag(idx) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(idx)))\n"
        "            return wrn_str_slice_range(((WrnStr *)wrn_v_ptr(recv)), ((WrnRange *)wrn_v_ptr(idx)));\n"
        "        if (wrn_v_tag(idx) == WRV_NUM) {\n"
        "            int i = wrn_validate_index(idx, (int)((WrnStr *)wrn_v_ptr(recv))->length, \"Subscript\");\n"
        "            return wrn_str_code_point_at(((WrnStr *)wrn_v_ptr(recv)), i);\n"
        "        }\n"
        "        wrn_fail(\"Subscript must be a number or a range.\");\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_STR\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_SEQ && ((WrnSeq *)wrn_v_ptr(recv)) &&\n"
        "        (((WrnSeq *)wrn_v_ptr(recv))->kind == WRN_SEQ_STR_BYTES || ((WrnSeq *)wrn_v_ptr(recv))->kind == WRN_SEQ_STR_CODEPOINTS)) {\n"
        "        if (wrn_v_tag(((WrnSeq *)wrn_v_ptr(recv))->source) != WRV_STR || !((WrnStr *)wrn_v_ptr(((WrnSeq *)wrn_v_ptr(recv))->source)))\n"
        "            wrn_fail(\"invalid string sequence\");\n"
        "        WrnStr *sv = ((WrnStr *)wrn_v_ptr(((WrnSeq *)wrn_v_ptr(recv))->source));\n"
        "        int i = wrn_validate_index(indices[0], (int)sv->length, \"Index\");\n"
        "        if (((WrnSeq *)wrn_v_ptr(recv))->kind == WRN_SEQ_STR_BYTES)\n"
        "            return wrn_num((double)(unsigned char)sv->chars[i]);\n"
        "        return wrn_num((double)wrn_str_code_point_num(sv, i));\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv))) {\n"
        "        return wrn_map_get(((WrnMap *)wrn_v_ptr(recv)), indices[0]);\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(recv) == WRV_OBJ || wrn_v_tag(recv) == WRV_CLASS)\n"
        "        return wrn_call_op(recv, sym, argc, indices);\n"
        "    wrn_fail(\"indexing requires a List, Map or subscript method\");\n"
        "    return wrn_null();\n"
        "}\n"
        "static inline WrnVal wrn_index_set(WrnVal recv, int argc, WrnVal *indices, WrnVal value, int sym) {\n"
        "#if WRN_CORE_MAP\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv)))\n"
        "        return wrn_map_set(recv, indices[0], value);\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv)) && wrn_v_tag(indices[0]) == WRV_NUM) {\n"
        "        int i = wrn_validate_index(indices[0], ((WrnList *)wrn_v_ptr(recv))->count, \"Subscript\");\n"
        "        ((WrnList *)wrn_v_ptr(recv))->items[i] = value;\n"
        "        return value;\n"
        "    }\n"
        "#endif\n"
        "    return wrn_index_set_rest(recv, argc, indices, value, sym);\n"
        "}\n"
        "static WrnVal wrn_index_set_rest(WrnVal recv, int argc, WrnVal *indices, WrnVal value, int sym) {\n"
        "#if WRN_FEAT_LIST\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv))) {\n"
        "        WrnVal idx = indices[0];\n"
        "        int i = wrn_validate_index(idx, ((WrnList *)wrn_v_ptr(recv))->count, \"Subscript\");\n"
        "        ((WrnList *)wrn_v_ptr(recv))->items[i] = value;\n"
        "        return value;\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    if (argc == 1 && wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv))) return wrn_map_set(recv, indices[0], value);\n"
        "#endif\n"
        "    if (wrn_v_tag(recv) == WRV_OBJ || wrn_v_tag(recv) == WRV_CLASS) {\n"
        "        WrnVal args[65];\n"
        "        if (argc > 64) wrn_fail(\"too many subscript arguments\");\n"
        "        for (int i = 0; i < argc; i++) args[i] = indices[i];\n"
        "        args[argc] = value;\n"
        "        return wrn_call_op(recv, sym, argc + 1, args);\n"
        "    }\n"
        "    wrn_fail(\"indexed assignment requires a List, Map or subscript method\");\n"
        "    return wrn_null();\n"
        "}\n"
        "static int wrn_as_bool_slow(WrnVal v) {\n"
        "    (void)v;\n"
        "    wrn_fail(\"condition or logical operand is not a Bool\");\n"
        "    return 0;\n"
        "}\n"
        "static double wrn_as_num_slow(WrnVal v) {\n"
        "    (void)v;\n"
        "    wrn_fail(\"Right operand must be a number.\");\n"
        "    return 0.0;\n"
        "}\n"
        "static int wrn_as_bool(WrnVal v) { if (wrn_v_tag(v) == WRV_BOOL) return wrn_v_bool(v); return wrn_as_bool_slow(v); }\n"
        "static double wrn_as_num(WrnVal v) { if (wrn_v_tag(v) == WRV_NUM) return wrn_v_dbl(v); return wrn_as_num_slow(v); }\n"
        "static WrnVal wrn_add_slow(WrnVal a, WrnVal b) {\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(a) == WRV_STR) {\n"
        "        if (wrn_v_tag(b) != WRV_STR) wrn_fail(\"Right operand must be a string.\");\n"
        "        size_t base = wrn_root_top;\n"
        "        wrn_root_push(&a);\n"
        "        wrn_root_push(&b);\n"
        "        size_t la = ((WrnStr *)wrn_v_ptr(a))->length, lb = ((WrnStr *)wrn_v_ptr(b))->length;\n"
        "        size_t bytes = sizeof(WrnStr) + la + lb + 1;\n"
        "        WrnStr *str = (WrnStr *)wrn_gc_alloc(bytes, WRN_GC_STR);\n"
        "        str->length = la + lb;\n"
        "        str->hash = 0;\n"
        "        str->chars = (char *)(str + 1);\n"
        "        memcpy(str->chars, ((WrnStr *)wrn_v_ptr(a))->chars, la);\n"
        "        memcpy(str->chars + la, ((WrnStr *)wrn_v_ptr(b))->chars, lb);\n"
        "        str->chars[la + lb] = '\\0';\n"
        "        WrnVal v = wrn_v_gc(str);\n"
        "        wrn_root_pop_to(base);\n"
        "        return v;\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(a) == WRV_LIST && ((WrnList *)wrn_v_ptr(a))) {\n"
        "        size_t base = wrn_root_top;\n"
        "        WrnVal result = wrn_null();\n"
        "        wrn_root_push(&a);\n"
        "        wrn_root_push(&b);\n"
        "        wrn_root_push(&result);\n"
        "        result = wrn_list_new(((WrnList *)wrn_v_ptr(a))->count, ((WrnList *)wrn_v_ptr(a))->items);\n"
        "        WrnVal it = wrn_null();\n"
        "        for (;;) {\n"
        "            it = wrn_iterate(b, it);\n"
        "            if (!wrn_truthy(it)) break;\n"
        "            WrnVal v = wrn_iterator_value(b, it);\n"
        "            size_t vb = wrn_root_top;\n"
        "            wrn_root_push(&v);\n"
        "            wrn_list_add(result, v);\n"
        "            wrn_root_pop_to(vb);\n"
        "        }\n"
        "        wrn_root_pop_to(base);\n"
        "        return result;\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) {\n"
        "        WrnVal args[1]; args[0] = b;\n"
        "        return wrn_call_op(a, WRN_SYM_OP_ADD, 1, args);\n"
        "    }\n"
        "    if (wrn_v_tag(a) == WRV_NUM) {\n"
        "        if (wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "        return wrn_num(wrn_v_dbl(a) + wrn_v_dbl(b));\n"
        "    }\n"
        "    return wrn_missing_method(a, WRN_SYM_OP_ADD, 1);\n"
        "}\n"
        "static WrnVal wrn_sub_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_SUB, 1, args); }\n"
        "    return wrn_num(wrn_as_num(a) - wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_mul_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_MUL, 1, args); }\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(a) == WRV_STR && ((WrnStr *)wrn_v_ptr(a))) return wrn_str_repeat(a, b);\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(a) == WRV_LIST && ((WrnList *)wrn_v_ptr(a))) {\n"
        "        if (wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Count must be a non-negative integer.\");\n"
        "        double d = wrn_v_dbl(b);\n"
        "        if (!(d >= 0.0) || d != floor(d) || d > 2147483647.0)\n"
        "            wrn_fail(\"Count must be a non-negative integer.\");\n"
        "        int count = (int)d;\n"
        "        size_t base = wrn_root_top;\n"
        "        WrnVal result = wrn_null();\n"
        "        wrn_root_push(&a);\n"
        "        wrn_root_push(&result);\n"
        "        result = wrn_list_new(0, 0);\n"
        "        for (int k = 0; k < count; k++) {\n"
        "            for (int i = 0; i < ((WrnList *)wrn_v_ptr(a))->count; i++) {\n"
        "                WrnVal item = ((WrnList *)wrn_v_ptr(a))->items[i];\n"
        "                size_t ib = wrn_root_top;\n"
        "                wrn_root_push(&item);\n"
        "                wrn_list_add(result, item);\n"
        "                wrn_root_pop_to(ib);\n"
        "            }\n"
        "        }\n"
        "        wrn_root_pop_to(base);\n"
        "        return result;\n"
        "    }\n"
        "#endif\n"
        "    return wrn_num(wrn_as_num(a) * wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_div_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_DIV, 1, args); }\n"
        "    return wrn_num(wrn_as_num(a) / wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_mod_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_MOD, 1, args); }\n"
        "    double x = wrn_as_num(a), y = wrn_as_num(b);\n"
        "    double q = x / y;\n"
        "    double r = x - (double)(long long)q * y;\n"
        "    return wrn_num(r);\n"
        "}\n"
        "static WrnVal wrn_neg_slow(WrnVal a) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) return wrn_call_op(a, WRN_SYM_OP_NEG, 0, 0);\n"
        "    return wrn_num(-wrn_as_num(a));\n"
        "}\n"
        "static WrnVal wrn_not_slow(WrnVal a) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) return wrn_call_op(a, WRN_SYM_OP_NOT, 0, 0);\n"
        "    return wrn_bool(!wrn_truthy(a));\n"
        "}\n"
        "static uint32_t wrn_bit_u32(double x) {\n"
        "    if (!(x > 0.0)) return 0u;\n"
        "    if (x >= 4294967295.0) return 4294967295u;\n"
        "    return (uint32_t)x;\n"
        "}\n"
        "static WrnVal wrn_bitand_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_AND, 1, args); }\n"
        "    if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '&' expects numeric operands\");\n"
        "    return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) & wrn_bit_u32(wrn_v_dbl(b))));\n"
        "}\n"
        "static WrnVal wrn_bitor_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_OR, 1, args); }\n"
        "    if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '|' expects numeric operands\");\n"
        "    return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) | wrn_bit_u32(wrn_v_dbl(b))));\n"
        "}\n"
        "static WrnVal wrn_bitxor_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_XOR, 1, args); }\n"
        "    if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '^' expects numeric operands\");\n"
        "    return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) ^ wrn_bit_u32(wrn_v_dbl(b))));\n"
        "}\n"
        "static WrnVal wrn_shl_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_SHL, 1, args); }\n"
        "    if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '<<' expects numeric operands\");\n"
        "    return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) << (wrn_bit_u32(wrn_v_dbl(b)) & 31u)));\n"
        "}\n"
        "static WrnVal wrn_shr_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_SHR, 1, args); }\n"
        "    if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) != WRV_NUM) wrn_fail(\"Right operand must be a number.\");\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '>>' expects numeric operands\");\n"
        "    return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) >> (wrn_bit_u32(wrn_v_dbl(b)) & 31u)));\n"
        "}\n"
        "static WrnVal wrn_bitnot_slow(WrnVal a) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) return wrn_call_op(a, WRN_SYM_OP_BITNOT, 0, 0);\n"
        "    if (wrn_v_tag(a) != WRV_NUM) wrn_fail(\"operator '~' expects a numeric operand\");\n"
        "    return wrn_num((double)(~wrn_bit_u32(wrn_v_dbl(a))));\n"
        "}\n"
        "static WrnVal wrn_lt_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_LT, 1, args); }\n"
        "    return wrn_bool(wrn_as_num(a) < wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_le_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_LE, 1, args); }\n"
        "    return wrn_bool(wrn_as_num(a) <= wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_gt_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_GT, 1, args); }\n"
        "    return wrn_bool(wrn_as_num(a) > wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_ge_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_GE, 1, args); }\n"
        "    return wrn_bool(wrn_as_num(a) >= wrn_as_num(b));\n"
        "}\n"
        "static WrnVal wrn_eq_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_EQ, 1, args); }\n"
        "    if (wrn_v_tag(a) != wrn_v_tag(b)) return wrn_bool(0);\n"
        "    switch (wrn_v_tag(a)) {\n"
        "        case WRV_NULL: return wrn_bool(1);\n"
        "        case WRV_NUM: return wrn_bool(wrn_v_dbl(a) == wrn_v_dbl(b));\n"
        "        case WRV_BOOL: return wrn_bool(wrn_v_bool(a) == wrn_v_bool(b));\n"
        "        case WRV_STR: return wrn_bool(((WrnStr *)wrn_v_ptr(a))->length == ((WrnStr *)wrn_v_ptr(b))->length && memcmp(((WrnStr *)wrn_v_ptr(a))->chars, ((WrnStr *)wrn_v_ptr(b))->chars, ((WrnStr *)wrn_v_ptr(a))->length) == 0);\n"
        "        case WRV_OBJ: return wrn_bool(((WrnObj *)wrn_v_ptr(a)) == ((WrnObj *)wrn_v_ptr(b)));\n"
        "        case WRV_CLASS: return wrn_bool(((WrnClass *)wrn_v_ptr(a)) == ((WrnClass *)wrn_v_ptr(b)));\n"
        "        case WRV_LIST: return wrn_bool(((WrnList *)wrn_v_ptr(a)) == ((WrnList *)wrn_v_ptr(b)));\n"
        "        case WRV_MAP: return wrn_bool(((WrnMap *)wrn_v_ptr(a)) == ((WrnMap *)wrn_v_ptr(b)));\n"
        "        case WRV_FN: return wrn_bool(((WrnClosure *)wrn_v_ptr(a)) == ((WrnClosure *)wrn_v_ptr(b)));\n"
        "        case WRV_FIBER: return wrn_bool(((WrnFiber *)wrn_v_ptr(a)) == ((WrnFiber *)wrn_v_ptr(b)));\n"
        "        case WRV_RANGE: return wrn_bool(((WrnRange *)wrn_v_ptr(a))->from == ((WrnRange *)wrn_v_ptr(b))->from && ((WrnRange *)wrn_v_ptr(a))->to == ((WrnRange *)wrn_v_ptr(b))->to && ((WrnRange *)wrn_v_ptr(a))->inclusive == ((WrnRange *)wrn_v_ptr(b))->inclusive);\n"
        "    }\n"
        "    return wrn_bool(0);\n"
        "}\n"
        "static WrnVal wrn_ne_slow(WrnVal a, WrnVal b) {\n"
        "    if (wrn_v_tag(a) == WRV_OBJ || wrn_v_tag(a) == WRV_CLASS) { WrnVal args[1]; args[0] = b; return wrn_call_op(a, WRN_SYM_OP_NE, 1, args); }\n"
        "    return wrn_bool(!wrn_v_bool(wrn_eq_slow(a, b)));\n"
        "}\n"
        "static WrnClass *wrn_value_class(WrnVal v) {\n"
        "    switch (wrn_v_tag(v)) {\n"
        "        case WRV_NUM: return &wrn_builtin_num;\n"
        "        case WRV_BOOL: return &wrn_builtin_bool;\n"
        "        case WRV_STR: return &wrn_builtin_string;\n"
        "        case WRV_NULL: return &wrn_builtin_null;\n"
        "        case WRV_OBJ: return (((WrnObj *)wrn_v_ptr(v)) && ((WrnObj *)wrn_v_ptr(v))->cls) ? ((WrnObj *)wrn_v_ptr(v))->cls : &wrn_builtin_object;\n"
        "        case WRV_CLASS: return &wrn_builtin_class;\n"
        "        case WRV_LIST: return &wrn_builtin_list;\n"
        "        case WRV_MAP: return &wrn_builtin_map;\n"
        "        case WRV_FN: return &wrn_builtin_fn;\n"
        "        case WRV_FIBER: return &wrn_builtin_fiber;\n"
        "        case WRV_RANGE: return &wrn_builtin_range;\n"
        "        case WRV_SEQ: {\n"
        "            if (!((WrnSeq *)wrn_v_ptr(v))) return &wrn_builtin_sequence;\n"
        "            switch (((WrnSeq *)wrn_v_ptr(v))->kind) {\n"
        "                case WRN_SEQ_MAP: return &wrn_builtin_map_sequence;\n"
        "                case WRN_SEQ_WHERE: return &wrn_builtin_where_sequence;\n"
        "                case WRN_SEQ_TAKE: return &wrn_builtin_take_sequence;\n"
        "                case WRN_SEQ_SKIP: return &wrn_builtin_skip_sequence;\n"
        "                case WRN_SEQ_KEYS: return &wrn_builtin_map_key_sequence;\n"
        "                case WRN_SEQ_VALUES: return &wrn_builtin_map_value_sequence;\n"
        "                case WRN_SEQ_STR_BYTES: return &wrn_builtin_string_byte_sequence;\n"
        "                case WRN_SEQ_STR_CODEPOINTS: return &wrn_builtin_string_codepoint_sequence;\n"
        "                default: return &wrn_builtin_sequence;\n"
        "            }\n"
        "        }\n"
        "        case WRV_ENTRY: return &wrn_builtin_map_entry;\n"
        "        default: return &wrn_builtin_object;\n"
        "    }\n"
        "}\n"
        "static WrnClass *wrn_type_of(WrnVal v) {\n"
        "    if (wrn_v_tag(v) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(v))) return wrn_metaclass_of(((WrnClass *)wrn_v_ptr(v)));\n"
        "    return wrn_value_class(v);\n"
        "}\n"
        "static void wrn_sym_signature(int sym, char *out, size_t cap) {\n"
        "    const char *key = (wrn_err_sym_names && sym >= 0 && sym < wrn_err_sym_count) ? wrn_err_sym_names[sym] : \"\";\n"
        "    char kind = (key && key[0]) ? key[0] : 'm';\n"
        "    const char *name = (key && key[1] == ':') ? key + 2 : key;\n"
        "    if (kind == 'm') {\n"
        "        const char *slash = strrchr(name, '/');\n"
        "        int argc = 0;\n"
        "        size_t nlen = strlen(name);\n"
        "        if (slash) { argc = atoi(slash + 1); nlen = (size_t)(slash - name); }\n"
        "        size_t at = 0;\n"
        "        if (nlen >= cap) nlen = cap - 1;\n"
        "        memcpy(out + at, name, nlen); at += nlen;\n"
        "        if (at + 2 < cap) { out[at++] = '('; }\n"
        "        for (int i = 0; i < argc; i++) {\n"
        "            if (i && at + 2 < cap) out[at++] = ',';\n"
        "            if (at + 2 < cap) out[at++] = '_';\n"
        "        }\n"
        "        if (at + 2 < cap) out[at++] = ')';\n"
        "        out[at] = '\\0';\n"
        "    } else if (kind == 's') {\n"
        "        snprintf(out, cap, \"%s=(_)\", name);\n"
        "    } else {\n"
        "        snprintf(out, cap, \"%s\", name);\n"
        "    }\n"
        "}\n"
        "static const char *wrn_receiver_display(WrnVal recv, int *meta) {\n"
        "    *meta = 0;\n"
        "    switch (wrn_v_tag(recv)) {\n"
        "        case WRV_OBJ: return (((WrnObj *)wrn_v_ptr(recv)) && ((WrnObj *)wrn_v_ptr(recv))->cls) ? ((WrnObj *)wrn_v_ptr(recv))->cls->name : \"Object\";\n"
        "        case WRV_CLASS: if (((WrnClass *)wrn_v_ptr(recv)) == &wrn_builtin_class) { *meta = 0; return \"Class\"; } *meta = 1; return ((WrnClass *)wrn_v_ptr(recv)) ? ((WrnClass *)wrn_v_ptr(recv))->name : \"Class\";\n"
        "        case WRV_NUM: return \"Num\";\n"
        "        case WRV_BOOL: return \"Bool\";\n"
        "        case WRV_STR: return \"String\";\n"
        "        case WRV_NULL: return \"Null\";\n"
        "        case WRV_LIST: return \"List\";\n"
        "        case WRV_MAP: return \"Map\";\n"
        "        case WRV_RANGE: return \"Range\";\n"
        "        case WRV_FN: return \"Fn\";\n"
        "        case WRV_FIBER: return \"Fiber\";\n"
        "        case WRV_SEQ: {\n"
        "            if (!((WrnSeq *)wrn_v_ptr(recv))) return \"Sequence\";\n"
        "            switch (((WrnSeq *)wrn_v_ptr(recv))->kind) {\n"
        "                case WRN_SEQ_MAP: return \"MapSequence\";\n"
        "                case WRN_SEQ_WHERE: return \"WhereSequence\";\n"
        "                case WRN_SEQ_TAKE: return \"TakeSequence\";\n"
        "                case WRN_SEQ_SKIP: return \"SkipSequence\";\n"
        "                case WRN_SEQ_KEYS: return \"MapKeySequence\";\n"
        "                case WRN_SEQ_VALUES: return \"MapValueSequence\";\n"
        "                case WRN_SEQ_STR_BYTES: return \"StringByteSequence\";\n"
        "                case WRN_SEQ_STR_CODEPOINTS: return \"StringCodePointSequence\";\n"
        "                default: return \"Sequence\";\n"
        "            }\n"
        "        }\n"
        "        case WRV_ENTRY: return \"MapEntry\";\n"
        "        default: return \"Object\";\n"
        "    }\n"
        "}\n"
        "static WrnVal wrn_missing_method(WrnVal recv, int sym, int argc) {\n"
        "    (void)argc;\n"
        "    char sig[256];\n"
        "    wrn_sym_signature(sym, sig, sizeof(sig));\n"
        "    int meta = 0;\n"
        "    const char *name = wrn_receiver_display(recv, &meta);\n"
        "    char msg[512];\n"
        "    snprintf(msg, sizeof(msg), \"%s%s does not implement '%s'.\",\n"
        "             name, meta ? \" metaclass\" : \"\", sig);\n"
        "    wrn_fail(msg);\n"
        "    return wrn_null();\n"
        "}\n"
        "static WrnVal wrn_missing_method_named(const char *cls, int sym) {\n"
        "    char sig[256];\n"
        "    wrn_sym_signature(sym, sig, sizeof(sig));\n"
        "    char msg[512];\n"
        "    snprintf(msg, sizeof(msg), \"%s does not implement '%s'.\", cls, sig);\n"
        "    wrn_fail(msg);\n"
        "    return wrn_null();\n"
        "}\n"
        "static const WrnMethod *wrn_lookup(WrnClass *cls, int sym, int recv_tag);\n"
        "static WrnVal wrn_is(WrnVal value, WrnVal rhs) {\n"
        "    if (wrn_v_tag(value) == WRV_OBJ || wrn_v_tag(value) == WRV_CLASS) {\n"
        "        WrnClass *cls = (wrn_v_tag(value) == WRV_OBJ) ? (((WrnObj *)wrn_v_ptr(value)) ? ((WrnObj *)wrn_v_ptr(value))->cls : 0) : ((WrnClass *)wrn_v_ptr(value));\n"
        "        const WrnMethod *m = wrn_lookup(cls, WRN_SYM_OP_IS, wrn_v_tag(value));\n"
        "        if (m) { WrnVal args[1]; args[0] = rhs; return wrn_method_invoke(m, value, 1, args); }\n"
        "    }\n"
        "    if (wrn_v_tag(rhs) != WRV_CLASS || !((WrnClass *)wrn_v_ptr(rhs))) wrn_fail(\"Right operand must be a class.\");\n"
        "    for (WrnClass *c = wrn_value_class(value); c; c = c->parent) {\n"
        "        if (c == ((WrnClass *)wrn_v_ptr(rhs))) return wrn_bool(1);\n"
        "    }\n"
        "    return wrn_bool(0);\n"
        "}\n"
        "static WrnVal wrn_add(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num(wrn_v_dbl(a) + wrn_v_dbl(b)); return wrn_add_slow(a, b); }\n"
        "static WrnVal wrn_sub(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num(wrn_v_dbl(a) - wrn_v_dbl(b)); return wrn_sub_slow(a, b); }\n"
        "static WrnVal wrn_mul(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num(wrn_v_dbl(a) * wrn_v_dbl(b)); return wrn_mul_slow(a, b); }\n"
        "static WrnVal wrn_div(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num(wrn_v_dbl(a) / wrn_v_dbl(b)); return wrn_div_slow(a, b); }\n"
        "static WrnVal wrn_mod(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num(wrn_v_dbl(a) - (double)(long long)(wrn_v_dbl(a) / wrn_v_dbl(b)) * wrn_v_dbl(b)); return wrn_mod_slow(a, b); }\n"
        "static WrnVal wrn_neg(WrnVal a) { if (wrn_v_tag(a) == WRV_NUM) return wrn_num(-wrn_v_dbl(a)); return wrn_neg_slow(a); }\n"
        "static WrnVal wrn_not(WrnVal a) { if (wrn_v_tag(a) == WRV_BOOL) return wrn_bool(!wrn_v_bool(a)); return wrn_not_slow(a); }\n"
        "static WrnVal wrn_lt(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) < wrn_v_dbl(b)); return wrn_lt_slow(a, b); }\n"
        "static WrnVal wrn_le(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) <= wrn_v_dbl(b)); return wrn_le_slow(a, b); }\n"
        "static WrnVal wrn_gt(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) > wrn_v_dbl(b)); return wrn_gt_slow(a, b); }\n"
        "static WrnVal wrn_ge(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) >= wrn_v_dbl(b)); return wrn_ge_slow(a, b); }\n"
        "static WrnVal wrn_eq(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) == wrn_v_dbl(b)); if (wrn_v_tag(a) == WRV_NULL) return wrn_bool(wrn_v_tag(b) == WRV_NULL); if (wrn_v_tag(b) == WRV_NULL && wrn_v_tag(a) != WRV_OBJ && wrn_v_tag(a) != WRV_CLASS) return wrn_bool(0); return wrn_eq_slow(a, b); }\n"
        "static WrnVal wrn_ne(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_bool(wrn_v_dbl(a) != wrn_v_dbl(b)); if (wrn_v_tag(a) == WRV_NULL) return wrn_bool(wrn_v_tag(b) != WRV_NULL); if (wrn_v_tag(b) == WRV_NULL && wrn_v_tag(a) != WRV_OBJ && wrn_v_tag(a) != WRV_CLASS) return wrn_bool(1); return wrn_ne_slow(a, b); }\n"
        "static WrnVal wrn_bitand(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) & wrn_bit_u32(wrn_v_dbl(b)))); return wrn_bitand_slow(a, b); }\n"
        "static WrnVal wrn_bitor(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) | wrn_bit_u32(wrn_v_dbl(b)))); return wrn_bitor_slow(a, b); }\n"
        "static WrnVal wrn_bitxor(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) ^ wrn_bit_u32(wrn_v_dbl(b)))); return wrn_bitxor_slow(a, b); }\n"
        "static WrnVal wrn_shl(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) << (wrn_bit_u32(wrn_v_dbl(b)) & 31u))); return wrn_shl_slow(a, b); }\n"
        "static WrnVal wrn_shr(WrnVal a, WrnVal b) { if (wrn_v_tag(a) == WRV_NUM && wrn_v_tag(b) == WRV_NUM) return wrn_num((double)(wrn_bit_u32(wrn_v_dbl(a)) >> (wrn_bit_u32(wrn_v_dbl(b)) & 31u))); return wrn_shr_slow(a, b); }\n"
        "static WrnVal wrn_bitnot(WrnVal a) { if (wrn_v_tag(a) == WRV_NUM) return wrn_num((double)(~wrn_bit_u32(wrn_v_dbl(a)))); return wrn_bitnot_slow(a); }\n\n"
        "static const WrnMethod *wrn_lookup(WrnClass *cls, int sym, int recv_tag) {\n"
        "    if (!cls) return 0;\n"
        "    for (WrnClass *k = cls; k; k = k->parent) {\n"
        "        for (int i = 0; i < k->nmethods; i++) {\n"
        "            const WrnMethod *m = &k->methods[i];\n"
        "            if (m->sym != sym) continue;\n"
        "            if (recv_tag == WRV_CLASS && (m->kind == WRN_STATIC || m->kind == WRN_CTOR)) return m;\n"
        "            if (recv_tag == WRV_OBJ && m->kind == WRN_INSTANCE) return m;\n"
        "        }\n"
        "        if (recv_tag == WRV_CLASS) break;\n"
        "    }\n"
        "    return 0;\n"
        "}\n\n"
        "static void *wrn_ic_resolve(uint64_t cls_key, uint64_t sym_tag) {\n"
        "    WrnClass *cls = (WrnClass *)(uintptr_t)cls_key;\n"
        "    int sym = (int)(uint32_t)(sym_tag & 0xffffffffu);\n"
        "    int tag = (int)(uint32_t)(sym_tag >> 32);\n"
        "    return (void *)wrn_lookup(cls, sym, tag);\n"
        "}\n"
        "#if !WRN_FEAT_VM\n"
        "typedef struct WrnPolyEntry { uint64_t k1, k2; const WrnMethod *m; } WrnPolyEntry;\n"
        "#define WRN_POLY_GROUPS 128\n"
        "#define WRN_POLY_WAYS 4\n"
        "static WrnPolyEntry wrn_poly_ic[WRN_POLY_GROUPS * WRN_POLY_WAYS];\n"
        "static unsigned int wrn_poly_hash(uint64_t k1, uint64_t k2) {\n"
        "    uint64_t h = k1 * 11400714819323198485ULL ^ (k2 + 0x9e3779b97f4a7c15ULL);\n"
        "    h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 32;\n"
        "    return (unsigned int)(h & (WRN_POLY_GROUPS - 1));\n"
        "}\n"
        "static const WrnMethod *wrn_poly_lookup(uint64_t k1, uint64_t k2) {\n"
        "    unsigned int g = wrn_poly_hash(k1, k2) * WRN_POLY_WAYS;\n"
        "    for (int i = 0; i < WRN_POLY_WAYS; i++) {\n"
        "        WrnPolyEntry *e = &wrn_poly_ic[g + (unsigned int)i];\n"
        "        if (e->m && e->k1 == k1 && e->k2 == k2) return e->m;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "static void wrn_poly_insert(uint64_t k1, uint64_t k2, const WrnMethod *m) {\n"
        "    if (!m) return;\n"
        "    unsigned int g = wrn_poly_hash(k1, k2) * WRN_POLY_WAYS;\n"
        "    WrnPolyEntry *empty = 0;\n"
        "    for (int i = 0; i < WRN_POLY_WAYS; i++) {\n"
        "        WrnPolyEntry *e = &wrn_poly_ic[g + (unsigned int)i];\n"
        "        if (e->m && e->k1 == k1 && e->k2 == k2) { e->m = m; return; }\n"
        "        if (!e->m && !empty) empty = e;\n"
        "    }\n"
        "    if (!empty) empty = &wrn_poly_ic[g + (unsigned int)((k2 >> 2) & (WRN_POLY_WAYS - 1))];\n"
        "    empty->k1 = k1; empty->k2 = k2; empty->m = m;\n"
        "}\n"
        "#endif\n"
        "static WrnVal wrn_call_op(WrnVal recv, int sym, int argc, WrnVal *args) {\n"
        "    WrnClass *cls = 0;\n"
        "    if (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv))) cls = ((WrnObj *)wrn_v_ptr(recv))->cls;\n"
        "    else if (wrn_v_tag(recv) == WRV_CLASS) cls = ((WrnClass *)wrn_v_ptr(recv));\n"
        "    uint64_t k2 = ((uint64_t)(uint32_t)wrn_v_tag(recv) << 32) | (uint32_t)sym;\n"
        "    const WrnMethod *m = 0;\n"
        "#if !WRN_FEAT_VM\n"
        "    m = wrn_poly_lookup((uint64_t)(uintptr_t)cls, k2);\n"
        "#endif\n"
        "    if (!m) {\n"
        "        m = wrn_lookup(cls, sym, wrn_v_tag(recv));\n"
        "#if !WRN_FEAT_VM\n"
        "        if (m) wrn_poly_insert((uint64_t)(uintptr_t)cls, k2, m);\n"
        "#endif\n"
        "    }\n"
        "    if (!m) {\n"
        "        if (sym == WRN_SYM_OP_EQ || sym == WRN_SYM_OP_NE) {\n"
        "            int eq = 0;\n"
        "            if (argc == 1 && wrn_v_tag(recv) == WRV_OBJ && wrn_v_tag(args[0]) == WRV_OBJ)\n"
        "                eq = ((WrnObj *)wrn_v_ptr(recv)) == ((WrnObj *)wrn_v_ptr(args[0]));\n"
        "            else if (argc == 1 && wrn_v_tag(recv) == WRV_CLASS && wrn_v_tag(args[0]) == WRV_CLASS)\n"
        "                eq = ((WrnClass *)wrn_v_ptr(recv)) == ((WrnClass *)wrn_v_ptr(args[0]));\n"
        "            return wrn_bool(sym == WRN_SYM_OP_NE ? !eq : eq);\n"
        "        }\n"
        "        if (sym == WRN_SYM_OP_NOT) return wrn_bool(0);\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "    return wrn_method_invoke(m, recv, argc, args);\n"
        "}\n\n"
        "static inline int wrn_truthy(WrnVal v) {\n"
        "    if (wrn_v_tag(v) == WRV_NULL) return 0;\n"
        "    if (wrn_v_tag(v) == WRV_BOOL && !wrn_v_bool(v)) return 0;\n"
        "    return 1;\n"
        "}\n"
        "static const char *wrn_seq_type_name(int kind) {\n"
        "    switch (kind) {\n"
        "        case WRN_SEQ_MAP: return \"MapSequence\";\n"
        "        case WRN_SEQ_WHERE: return \"WhereSequence\";\n"
        "        case WRN_SEQ_TAKE: return \"TakeSequence\";\n"
        "        case WRN_SEQ_SKIP: return \"SkipSequence\";\n"
        "        case WRN_SEQ_KEYS: return \"MapKeySequence\";\n"
        "        case WRN_SEQ_VALUES: return \"MapValueSequence\";\n"
        "        case WRN_SEQ_STR_BYTES: return \"StringByteSequence\";\n"
        "        case WRN_SEQ_STR_CODEPOINTS: return \"StringCodePointSequence\";\n"
        "        default: return \"Sequence\";\n"
        "    }\n"
        "}\n"
        "static WrnVal wrn_seq_new(int kind, WrnVal source, WrnVal fn, int count) {\n"
        "    WrnSeq *s = (WrnSeq *)wrn_gc_alloc(sizeof(WrnSeq), WRN_GC_SEQ);\n"
        "    s->kind = kind;\n"
        "    s->count = count;\n"
        "    s->taken = 0;\n"
        "    s->source = source;\n"
        "    s->fn = fn;\n"
        "    return wrn_seq_val(s);\n"
        "}\n"
        "static WrnVal wrn_entry_new(WrnVal key, WrnVal value) {\n"
        "    WrnEntry *e = (WrnEntry *)wrn_gc_alloc(sizeof(WrnEntry), WRN_GC_ENTRY);\n"
        "    e->key = key;\n"
        "    e->value = value;\n"
        "    return wrn_entry_val(e);\n"
        "}\n"
        "static int wrn_iter_index(WrnVal iter, int count) {\n"
        "    return wrn_validate_index(iter, count, \"Iterator\");\n"
        "}\n"
        "static WrnVal wrn_iterate(WrnVal seq, WrnVal iter) {\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(seq) == WRV_STR && ((WrnStr *)wrn_v_ptr(seq)))\n"
        "        return wrn_str_iterate_impl(((WrnStr *)wrn_v_ptr(seq)), iter, 0);\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(seq) == WRV_LIST && ((WrnList *)wrn_v_ptr(seq))) {\n"
        "        WrnList *l = ((WrnList *)wrn_v_ptr(seq));\n"
        "        if (wrn_v_tag(iter) == WRV_NULL) {\n"
        "            if (l->count == 0) return wrn_bool(0);\n"
        "            return wrn_num(0.0);\n"
        "        }\n"
        "        if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "        double d = wrn_v_dbl(iter);\n"
        "        int i = (int)d;\n"
        "        if ((double)i != d) wrn_fail(\"Iterator must be an integer.\");\n"
        "        if (i < 0 || i >= l->count - 1) return wrn_bool(0);\n"
        "        return wrn_num((double)(i + 1));\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(seq) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(seq))) {\n"
        "        WrnRange *r = ((WrnRange *)wrn_v_ptr(seq));\n"
        "        if (r->from == r->to && !r->inclusive) return wrn_bool(0);\n"
        "        if (wrn_v_tag(iter) == WRV_NULL) return wrn_num(r->from);\n"
        "        if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "        double it = wrn_v_dbl(iter);\n"
        "        if (r->from < r->to) {\n"
        "            it += 1.0;\n"
        "            if (it > r->to) return wrn_bool(0);\n"
        "        } else {\n"
        "            it -= 1.0;\n"
        "            if (it < r->to) return wrn_bool(0);\n"
        "        }\n"
        "        if (!r->inclusive && it == r->to) return wrn_bool(0);\n"
        "        return wrn_num(it);\n"
        "    }\n"
        "#if WRN_CORE_MAP\n"
        "    if (wrn_v_tag(seq) == WRV_MAP && ((WrnMap *)wrn_v_ptr(seq))) {\n"
        "        uint64_t n = cfrt_omap_count(((WrnMap *)wrn_v_ptr(seq))->omap);\n"
        "        if (n == 0) return wrn_bool(0);\n"
        "        if (wrn_v_tag(iter) == WRV_NULL) return wrn_num(1.0);\n"
        "        if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "        double d = wrn_v_dbl(iter);\n"
        "        int i = (int)d;\n"
        "        if ((double)i != d) wrn_fail(\"Iterator must be an integer.\");\n"
        "        if (i < 0) return wrn_bool(0);\n"
        "        if ((uint64_t)i >= n) return wrn_bool(0);\n"
        "        return wrn_num((double)(i + 1));\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(seq) == WRV_SEQ && ((WrnSeq *)wrn_v_ptr(seq))) {\n"
        "        WrnSeq *s = ((WrnSeq *)wrn_v_ptr(seq));\n"
        "#if WRN_CORE_STR\n"
        "        if (s->kind == WRN_SEQ_STR_BYTES || s->kind == WRN_SEQ_STR_CODEPOINTS) {\n"
        "            if (wrn_v_tag(s->source) != WRV_STR || !((WrnStr *)wrn_v_ptr(s->source)))\n"
        "                wrn_fail(\"invalid string sequence\");\n"
        "            return wrn_str_iterate_impl(((WrnStr *)wrn_v_ptr(s->source)), iter,\n"
        "                                       s->kind == WRN_SEQ_STR_BYTES);\n"
        "        }\n"
        "#endif\n"
        "        if (s->kind == WRN_SEQ_MAP || s->kind == WRN_SEQ_KEYS || s->kind == WRN_SEQ_VALUES)\n"
        "            return wrn_iterate(s->source, iter);\n"
        "        if (s->kind == WRN_SEQ_WHERE) {\n"
        "            WrnVal it = iter;\n"
        "            for (;;) {\n"
        "                it = wrn_iterate(s->source, it);\n"
        "                if (!wrn_truthy(it)) return it;\n"
        "                WrnVal v = wrn_iterator_value(s->source, it);\n"
        "                WrnVal args[1]; args[0] = v;\n"
        "                WrnVal r = wrn_call_fn(s->fn, 1, args);\n"
        "                if (wrn_truthy(r)) return it;\n"
        "            }\n"
        "        }\n"
        "        if (s->kind == WRN_SEQ_TAKE) {\n"
        "            if (wrn_truthy(iter)) s->taken = s->taken + 1;\n"
        "            else s->taken = 1;\n"
        "            if (s->taken > s->count) return wrn_null();\n"
        "            return wrn_iterate(s->source, iter);\n"
        "        }\n"
        "        if (s->kind == WRN_SEQ_SKIP) {\n"
        "            if (wrn_truthy(iter)) return wrn_iterate(s->source, iter);\n"
        "            WrnVal it = wrn_iterate(s->source, iter);\n"
        "            int left = s->count;\n"
        "            while (left > 0 && wrn_truthy(it)) {\n"
        "                it = wrn_iterate(s->source, it);\n"
        "                left = left - 1;\n"
        "            }\n"
        "            return it;\n"
        "        }\n"
        "    }\n"
        "    if (wrn_v_tag(seq) == WRV_OBJ || wrn_v_tag(seq) == WRV_CLASS) {\n"
        "        WrnVal args[1]; args[0] = iter;\n"
        "        return wrn_call_op(seq, WRN_SYM_ITERATE, 1, args);\n"
        "    }\n"
        "    return wrn_missing_method(seq, WRN_SYM_ITERATE, 1);\n"
        "}\n"
        "static WrnVal wrn_iterator_value(WrnVal seq, WrnVal iter) {\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(seq) == WRV_STR && ((WrnStr *)wrn_v_ptr(seq))) {\n"
        "        int i = wrn_validate_index(iter, (int)((WrnStr *)wrn_v_ptr(seq))->length, \"Iterator\");\n"
        "        return wrn_str_code_point_at(((WrnStr *)wrn_v_ptr(seq)), i);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(seq) == WRV_LIST && ((WrnList *)wrn_v_ptr(seq))) {\n"
        "        int i = wrn_iter_index(iter, ((WrnList *)wrn_v_ptr(seq))->count);\n"
        "        return ((WrnList *)wrn_v_ptr(seq))->items[i];\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(seq) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(seq))) return iter;\n"
        "#if WRN_CORE_MAP\n"
        "    if (wrn_v_tag(seq) == WRV_MAP && ((WrnMap *)wrn_v_ptr(seq))) {\n"
        "        int count = (int)cfrt_omap_count(((WrnMap *)wrn_v_ptr(seq))->omap);\n"
        "        if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "        double id = wrn_v_dbl(iter);\n"
        "        int i = (int)id - 1;\n"
        "        if (trunc(id) != id) wrn_fail(\"Iterator must be an integer.\");\n"
        "        if (i < 0 || i >= count) wrn_fail(\"Iterator out of bounds.\");\n"
        "        WrnVal *k = (WrnVal *)cfrt_omap_key_at(((WrnMap *)wrn_v_ptr(seq))->omap, (uint64_t)i);\n"
        "        WrnVal *v = (WrnVal *)cfrt_omap_val_at(((WrnMap *)wrn_v_ptr(seq))->omap, (uint64_t)i);\n"
        "        return wrn_entry_new(k ? *k : wrn_null(), v ? *v : wrn_null());\n"
        "    }\n"
        "#endif\n"
        "    if (wrn_v_tag(seq) == WRV_SEQ && ((WrnSeq *)wrn_v_ptr(seq))) {\n"
        "        WrnSeq *s = ((WrnSeq *)wrn_v_ptr(seq));\n"
        "#if WRN_CORE_STR\n"
        "        if (s->kind == WRN_SEQ_STR_BYTES || s->kind == WRN_SEQ_STR_CODEPOINTS) {\n"
        "            if (wrn_v_tag(s->source) != WRV_STR || !((WrnStr *)wrn_v_ptr(s->source)))\n"
        "                wrn_fail(\"invalid string sequence\");\n"
        "            WrnStr *sv = ((WrnStr *)wrn_v_ptr(s->source));\n"
        "            int i = wrn_validate_index(iter, (int)sv->length, \"Index\");\n"
        "            if (s->kind == WRN_SEQ_STR_BYTES)\n"
        "                return wrn_num((double)(unsigned char)sv->chars[i]);\n"
        "            return wrn_num((double)wrn_str_code_point_num(sv, i));\n"
        "        }\n"
        "#endif\n"
        "        if (s->kind == WRN_SEQ_MAP) {\n"
        "            WrnVal sv = wrn_iterator_value(s->source, iter);\n"
        "            WrnVal args[1]; args[0] = sv;\n"
        "            return wrn_call_fn(s->fn, 1, args);\n"
        "        }\n"
        "        if (s->kind == WRN_SEQ_WHERE || s->kind == WRN_SEQ_TAKE || s->kind == WRN_SEQ_SKIP)\n"
        "            return wrn_iterator_value(s->source, iter);\n"
        "#if WRN_CORE_MAP\n"
        "        if (s->kind == WRN_SEQ_KEYS || s->kind == WRN_SEQ_VALUES) {\n"
        "            WrnVal mapv = s->source;\n"
        "            int count = (int)cfrt_omap_count(((WrnMap *)wrn_v_ptr(mapv))->omap);\n"
        "            if (wrn_v_tag(iter) != WRV_NUM) wrn_fail(\"Iterator must be a number.\");\n"
        "            double id = wrn_v_dbl(iter);\n"
        "            int i = (int)id - 1;\n"
        "            if (trunc(id) != id) wrn_fail(\"Iterator must be an integer.\");\n"
        "            if (i < 0 || i >= count) wrn_fail(\"Iterator out of bounds.\");\n"
        "            WrnVal *k = (WrnVal *)cfrt_omap_key_at(((WrnMap *)wrn_v_ptr(mapv))->omap, (uint64_t)i);\n"
        "            WrnVal *v = (WrnVal *)cfrt_omap_val_at(((WrnMap *)wrn_v_ptr(mapv))->omap, (uint64_t)i);\n"
        "            if (s->kind == WRN_SEQ_KEYS) return k ? *k : wrn_null();\n"
        "            return v ? *v : wrn_null();\n"
        "        }\n"
        "#endif\n"
        "    }\n"
        "    if (wrn_v_tag(seq) == WRV_OBJ || wrn_v_tag(seq) == WRV_CLASS) {\n"
        "        WrnVal args[1]; args[0] = iter;\n"
        "        return wrn_call_op(seq, WRN_SYM_ITERATORVALUE, 1, args);\n"
        "    }\n"
        "    return wrn_missing_method(seq, WRN_SYM_ITERATORVALUE, 1);\n"
        "}\n"
        "#if WRN_CORE_STR\n"
        "static WrnVal wrn_to_string_val(WrnVal v) {\n"
        "    switch (wrn_v_tag(v)) {\n"
        "        case WRV_NULL: return wrn_str(\"null\");\n"
        "        case WRV_BOOL: return wrn_str(wrn_v_bool(v) ? \"true\" : \"false\");\n"
        "        case WRV_NUM: {\n"
        "            char buf[64];\n"
        "            wrn_format_num(wrn_v_dbl(v), buf, sizeof(buf));\n"
        "            return wrn_str(buf);\n"
        "        }\n"
        "        case WRV_STR: return v;\n"
        "        case WRV_CLASS: return wrn_str(((WrnClass *)wrn_v_ptr(v)) ? ((WrnClass *)wrn_v_ptr(v))->name : \"Class\");\n"
        "        case WRV_FN: return wrn_str(\"<fn>\");\n"
        "        case WRV_FIBER: return wrn_str(\"instance of Fiber\");\n"
        "        case WRV_RANGE: return wrn_range_to_string(((WrnRange *)wrn_v_ptr(v)));\n"
        "        case WRV_SEQ: {\n"
        "            char buf[64];\n"
        "            snprintf(buf, sizeof(buf), \"instance of %s\",\n"
        "                     wrn_seq_type_name(((WrnSeq *)wrn_v_ptr(v)) ? ((WrnSeq *)wrn_v_ptr(v))->kind : 0));\n"
        "            return wrn_str(buf);\n"
        "        }\n"
        "        case WRV_ENTRY: {\n"
        "            if (!((WrnEntry *)wrn_v_ptr(v))) return wrn_str(\"[error object]\");\n"
        "            WrnVal result = wrn_to_string_val(((WrnEntry *)wrn_v_ptr(v))->key);\n"
        "            size_t base = wrn_root_top;\n"
        "            wrn_root_push(&result);\n"
        "            result = wrn_add(result, wrn_str(\":\"));\n"
        "            WrnVal vs = wrn_to_string_val(((WrnEntry *)wrn_v_ptr(v))->value);\n"
        "            size_t vb = wrn_root_top;\n"
        "            wrn_root_push(&vs);\n"
        "            result = wrn_add(result, vs);\n"
        "            wrn_root_pop_to(vb);\n"
        "            wrn_root_pop_to(base);\n"
        "            return result;\n"
        "        }\n"
        "        case WRV_OBJ: {\n"
        "            if (((WrnObj *)wrn_v_ptr(v)) && ((WrnObj *)wrn_v_ptr(v))->cls) {\n"
        "                const WrnMethod *m = wrn_lookup(((WrnObj *)wrn_v_ptr(v))->cls, WRN_SYM_TOSTRING, WRV_OBJ);\n"
        "                if (m) return wrn_method_invoke(m, v, 0, 0);\n"
        "                char buf[256];\n"
        "                snprintf(buf, sizeof(buf), \"instance of %s\", ((WrnObj *)wrn_v_ptr(v))->cls->name);\n"
        "                return wrn_str(buf);\n"
        "            }\n"
        "            return wrn_str(\"instance of Object\");\n"
        "        }\n"
        "#if WRN_FEAT_LIST\n"
        "        case WRV_LIST: {\n"
        "            WrnVal result = wrn_str(\"[\");\n"
        "            size_t base = wrn_root_top;\n"
        "            wrn_root_push(&result);\n"
        "            for (int i = 0; i < ((WrnList *)wrn_v_ptr(v))->count; i++) {\n"
        "                if (i) result = wrn_add(result, wrn_str(\", \"));\n"
        "                WrnVal s = wrn_to_string_val(((WrnList *)wrn_v_ptr(v))->items[i]);\n"
        "                size_t sb = wrn_root_top;\n"
        "                wrn_root_push(&s);\n"
        "                result = wrn_add(result, s);\n"
        "                wrn_root_pop_to(sb);\n"
        "            }\n"
        "            result = wrn_add(result, wrn_str(\"]\"));\n"
        "            wrn_root_pop_to(base);\n"
        "            return result;\n"
        "        }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "        case WRV_MAP: {\n"
        "            WrnVal result = wrn_str(\"{\");\n"
        "            size_t base = wrn_root_top;\n"
        "            wrn_root_push(&result);\n"
        "            uint64_t n = cfrt_omap_count(((WrnMap *)wrn_v_ptr(v))->omap);\n"
        "            for (uint64_t i = 0; i < n; i++) {\n"
        "                if (i) result = wrn_add(result, wrn_str(\", \"));\n"
        "                WrnVal *k = (WrnVal *)cfrt_omap_key_at(((WrnMap *)wrn_v_ptr(v))->omap, i);\n"
        "                WrnVal *val = (WrnVal *)cfrt_omap_val_at(((WrnMap *)wrn_v_ptr(v))->omap, i);\n"
        "                WrnVal ks = wrn_to_string_val(k ? *k : wrn_null());\n"
        "                size_t kb = wrn_root_top;\n"
        "                wrn_root_push(&ks);\n"
        "                result = wrn_add(result, ks);\n"
        "                result = wrn_add(result, wrn_str(\": \"));\n"
        "                wrn_root_pop_to(kb);\n"
        "                WrnVal vs = wrn_to_string_val(val ? *val : wrn_null());\n"
        "                size_t vb = wrn_root_top;\n"
        "                wrn_root_push(&vs);\n"
        "                result = wrn_add(result, vs);\n"
        "                wrn_root_pop_to(vb);\n"
        "            }\n"
        "            result = wrn_add(result, wrn_str(\"}\"));\n"
        "            wrn_root_pop_to(base);\n"
        "            return result;\n"
        "        }\n"
        "#endif\n"
        "        default:\n"
        "            if (wrn_v_tag(v) == WRV_SEQ) {\n"
        "                char buf[64];\n"
        "                snprintf(buf, sizeof(buf), \"instance of %s\",\n"
        "                         wrn_seq_type_name(((WrnSeq *)wrn_v_ptr(v)) ? ((WrnSeq *)wrn_v_ptr(v))->kind : 0));\n"
        "                return wrn_str(buf);\n"
        "            }\n"
        "            return wrn_str(\"<value>\");\n"
        "    }\n"
        "}\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "static inline int wrn_list_iterate_fast(WrnVal seq, WrnVal iter, WrnVal *out) {\n"
        "    if (wrn_v_tag(seq) != WRV_LIST || !((WrnList *)wrn_v_ptr(seq))) return 0;\n"
        "    WrnList *l = ((WrnList *)wrn_v_ptr(seq));\n"
        "    if (wrn_v_tag(iter) == WRV_NULL) {\n"
        "        *out = l->count == 0 ? wrn_bool(0) : wrn_num(0.0);\n"
        "        return 1;\n"
        "    }\n"
        "    if (wrn_v_tag(iter) == WRV_NUM) {\n"
        "        double d = wrn_v_dbl(iter);\n"
        "        int i = (int)d;\n"
        "        if ((double)i != d) return 0;\n"
        "        *out = (i < 0 || i >= l->count - 1) ? wrn_bool(0) : wrn_num((double)(i + 1));\n"
        "        return 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "static inline int wrn_list_iterator_value_fast(WrnVal seq, WrnVal iter, WrnVal *out) {\n"
        "    if (wrn_v_tag(seq) != WRV_LIST || !((WrnList *)wrn_v_ptr(seq)) || wrn_v_tag(iter) != WRV_NUM) return 0;\n"
        "    double d = wrn_v_dbl(iter);\n"
        "    int i = (int)d;\n"
        "    if ((double)i != d || i < 0 || i >= ((WrnList *)wrn_v_ptr(seq))->count) return 0;\n"
        "    *out = ((WrnList *)wrn_v_ptr(seq))->items[i];\n"
        "    return 1;\n"
        "}\n"
        "#endif\n"
        "static inline WrnVal wrn_iterate_fast(WrnVal seq, WrnVal iter) {\n"
        "    WrnVal out = wrn_null();\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_list_iterate_fast(seq, iter, &out)) return out;\n"
        "#endif\n"
        "    return wrn_iterate(seq, iter);\n"
        "}\n"
        "static inline WrnVal wrn_iterator_value_fast(WrnVal seq, WrnVal iter) {\n"
        "    WrnVal out = wrn_null();\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_list_iterator_value_fast(seq, iter, &out)) return out;\n"
        "#endif\n"
        "    return wrn_iterator_value(seq, iter);\n"
        "}\n"
        "#if WRN_FEAT_SEQ\n"
        "static int wrn_seq_count_arg(WrnVal v) {\n"
        "    if (wrn_v_tag(v) != WRV_NUM) wrn_fail(\"Count must be a non-negative integer.\");\n"
        "    double d = wrn_v_dbl(v);\n"
        "    if (!(d >= 0.0) || d != floor(d) || d > 2147483647.0)\n"
        "        wrn_fail(\"Count must be a non-negative integer.\");\n"
        "    return (int)d;\n"
        "}\n"
        "static WrnVal wrn_seq_to_list(WrnVal seq) {\n"
        "    WrnVal result = wrn_list_new(0, 0);\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&result);\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        size_t vb = wrn_root_top;\n"
        "        wrn_root_push(&v);\n"
        "        wrn_list_add(result, v);\n"
        "        wrn_root_pop_to(vb);\n"
        "    }\n"
        "    wrn_root_pop_to(base);\n"
        "    return result;\n"
        "}\n"
        "static WrnVal wrn_seq_each(WrnVal seq, WrnVal fn) {\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[1]; args[0] = v;\n"
        "        (void)wrn_call_fn(fn, 1, args);\n"
        "    }\n"
        "    return wrn_null();\n"
        "}\n"
        "static WrnVal wrn_seq_all(WrnVal seq, WrnVal fn) {\n"
        "    WrnVal it = wrn_null();\n"
        "    WrnVal last = wrn_bool(1);\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[1]; args[0] = v;\n"
        "        WrnVal r = wrn_call_fn(fn, 1, args);\n"
        "        if (!wrn_truthy(r)) return r;\n"
        "        last = r;\n"
        "    }\n"
        "    return last;\n"
        "}\n"
        "static WrnVal wrn_seq_any(WrnVal seq, WrnVal fn) {\n"
        "    WrnVal it = wrn_null();\n"
        "    WrnVal last = wrn_bool(0);\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[1]; args[0] = v;\n"
        "        WrnVal r = wrn_call_fn(fn, 1, args);\n"
        "        if (wrn_truthy(r)) return r;\n"
        "        last = r;\n"
        "    }\n"
        "    return last;\n"
        "}\n"
        "#endif\n"
        "static int wrn_seq_count_all_int(WrnVal seq) {\n"
        "    int n = 0;\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        (void)wrn_iterator_value_fast(seq, it);\n"
        "        n = n + 1;\n"
        "    }\n"
        "    return n;\n"
        "}\n"
        "#if WRN_FEAT_SEQ\n"
        "static int wrn_seq_count_fn_int(WrnVal seq, WrnVal fn) {\n"
        "    int n = 0;\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[1]; args[0] = v;\n"
        "        if (wrn_truthy(wrn_call_fn(fn, 1, args))) n = n + 1;\n"
        "    }\n"
        "    return n;\n"
        "}\n"
        "static int wrn_seq_contains_int(WrnVal seq, WrnVal value) {\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        if (wrn_truthy(wrn_eq(v, value))) return 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
        "static WrnVal wrn_seq_reduce1(WrnVal seq, WrnVal fn) {\n"
        "    WrnVal it = wrn_iterate_fast(seq, wrn_null());\n"
        "    if (!wrn_truthy(it)) wrn_fail(\"Can't reduce an empty sequence.\");\n"
        "    WrnVal acc = wrn_iterator_value_fast(seq, it);\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&acc);\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[2]; args[0] = acc; args[1] = v;\n"
        "        acc = wrn_call_fn(fn, 2, args);\n"
        "    }\n"
        "    wrn_root_pop_to(base);\n"
        "    return acc;\n"
        "}\n"
        "static WrnVal wrn_seq_reduce2(WrnVal seq, WrnVal seed, WrnVal fn) {\n"
        "    WrnVal acc = seed;\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&acc);\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        WrnVal args[2]; args[0] = acc; args[1] = v;\n"
        "        acc = wrn_call_fn(fn, 2, args);\n"
        "    }\n"
        "    wrn_root_pop_to(base);\n"
        "    return acc;\n"
        "}\n"
        "static WrnVal wrn_seq_join(WrnVal seq, WrnVal sep) {\n"
        "    if (wrn_v_tag(sep) != WRV_STR) wrn_fail(\"Right operand must be a string.\");\n"
        "    WrnVal result = wrn_str(\"\");\n"
        "    size_t base = wrn_root_top;\n"
        "    wrn_root_push(&result);\n"
        "    wrn_root_push(&sep);\n"
        "    int first = 1;\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        size_t vb = wrn_root_top;\n"
        "        wrn_root_push(&v);\n"
        "        if (!first) result = wrn_add(result, sep);\n"
        "        first = 0;\n"
        "        WrnVal s = wrn_to_string_val(v);\n"
        "        size_t sb = wrn_root_top;\n"
        "        wrn_root_push(&s);\n"
        "        result = wrn_add(result, s);\n"
        "        wrn_root_pop_to(sb);\n"
        "        wrn_root_pop_to(vb);\n"
        "    }\n"
        "    wrn_root_pop_to(base);\n"
        "    return result;\n"
        "}\n"
        "#endif\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "static int wrn_list_index_arg(WrnVal v, int count, int allow_end, const char *argname) {\n"
        "    return wrn_validate_index(v, count + (allow_end ? 1 : 0), argname);\n"
        "}\n"
        "static WrnVal wrn_list_insert(WrnVal recv, WrnVal idx, WrnVal value) {\n"
        "    WrnList *l = ((WrnList *)wrn_v_ptr(recv));\n"
        "    int i = wrn_list_index_arg(idx, l->count, 1, \"Index\");\n"
        "    wrn_list_ensure(l, l->count + 1);\n"
        "    if (i < l->count)\n"
        "        memmove(&l->items[i + 1], &l->items[i], sizeof(WrnVal) * (size_t)(l->count - i));\n"
        "    l->items[i] = value;\n"
        "    l->count++;\n"
        "    return value;\n"
        "}\n"
        "static WrnVal wrn_list_remove_at(WrnVal recv, WrnVal idx) {\n"
        "    WrnList *l = ((WrnList *)wrn_v_ptr(recv));\n"
        "    int i = wrn_list_index_arg(idx, l->count, 0, \"Index\");\n"
        "    WrnVal v = l->items[i];\n"
        "    if (i + 1 < l->count)\n"
        "        memmove(&l->items[i], &l->items[i + 1], sizeof(WrnVal) * (size_t)(l->count - i - 1));\n"
        "    l->count--;\n"
        "    return v;\n"
        "}\n"
        "static int wrn_list_index_of_int(WrnList *l, WrnVal value) {\n"
        "    for (int i = 0; i < l->count; i++) {\n"
        "        if (wrn_truthy(wrn_eq(l->items[i], value))) return i;\n"
        "    }\n"
        "    return -1;\n"
        "}\n"
        "static WrnVal wrn_list_add_all(WrnVal recv, WrnVal other) {\n"
        "    WrnList *l = ((WrnList *)wrn_v_ptr(recv));\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(other, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(other, it);\n"
        "        wrn_list_add(recv, v);\n"
        "    }\n"
        "    (void)l;\n"
        "    return other;\n"
        "}\n"
        "#if WRN_CORE_MAP\n"
        "static WrnVal wrn_map_remove(WrnMap *map, WrnVal key) {\n"
        "    wrn_validate_map_key(key);\n"
        "    WrnVal *found = (WrnVal *)cfrt_omap_get(map->omap, (void *)&key);\n"
        "    if (!found) return wrn_null();\n"
        "    WrnVal removed = *found;\n"
        "    void *next = cfrt_omap_create((uint64_t)sizeof(WrnVal), (uint64_t)sizeof(WrnVal),\n"
        "                                 (void *)wrn_omap_hash_cb, (void *)wrn_omap_eq_cb);\n"
        "    if (!next) wrn_fail(\"out of memory\");\n"
        "    uint64_t n = cfrt_omap_count(map->omap);\n"
        "    for (uint64_t i = 0; i < n; i++) {\n"
        "        WrnVal *k = (WrnVal *)cfrt_omap_key_at(map->omap, i);\n"
        "        WrnVal *v = (WrnVal *)cfrt_omap_val_at(map->omap, i);\n"
        "        if (!k || !v || wrn_key_eq(*k, key)) continue;\n"
        "        cfrt_omap_set(next, k, v);\n"
        "    }\n"
        "    cfrt_omap_free(map->omap);\n"
        "    map->omap = next;\n"
        "    return removed;\n"
        "}\n"
        "static WrnVal wrn_map_clear(WrnMap *map) {\n"
        "    void *next = cfrt_omap_create((uint64_t)sizeof(WrnVal), (uint64_t)sizeof(WrnVal),\n"
        "                                 (void *)wrn_omap_hash_cb, (void *)wrn_omap_eq_cb);\n"
        "    if (!next) wrn_fail(\"out of memory\");\n"
        "    cfrt_omap_free(map->omap);\n"
        "    map->omap = next;\n"
        "    return wrn_null();\n"
        "}\n"
        "#endif\n"
        "static void wrn_list_sort_with(WrnVal recv, WrnVal comparer) {\n"
        "    WrnList *l = ((WrnList *)wrn_v_ptr(recv));\n"
        "    for (int i = 1; i < l->count; i++) {\n"
        "        WrnVal value = l->items[i];\n"
        "        int j = i - 1;\n"
        "        while (j >= 0) {\n"
        "            WrnVal r;\n"
        "            if (wrn_v_tag(comparer) == WRV_FN) {\n"
        "                WrnVal args[2]; args[0] = value; args[1] = l->items[j];\n"
        "                r = wrn_call_fn(comparer, 2, args);\n"
        "            } else {\n"
        "                wrn_fail(\"Comparer must be a function.\");\n"
        "                r = wrn_bool(0);\n"
        "            }\n"
        "            if (!wrn_truthy(r)) break;\n"
        "            l->items[j + 1] = l->items[j];\n"
        "            j = j - 1;\n"
        "        }\n"
        "        l->items[j + 1] = value;\n"
        "    }\n"
        "}\n"
        "\n"
        "\n"
        "#endif\n"
        "static int wrn_class_is_a(WrnClass *cls, WrnClass *want) {\n"
        "    for (; cls; cls = cls->parent) if (cls == want) return 1;\n"
        "    return 0;\n"
        "}\n"
        "static int wrn_is_builtin_class(WrnClass *cls) { return cls && cls->builtin; }\n"
        "static void wrn_check_super(WrnVal slot, const char *subname, WrnClass *expected) {\n"
        "    char msg[512];\n"
        "    if (wrn_v_tag(slot) != WRV_CLASS || !((WrnClass *)wrn_v_ptr(slot))) {\n"
        "        snprintf(msg, sizeof(msg), \"Class '%s' cannot inherit from a non-class object.\", subname);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "    if (wrn_is_builtin_class(((WrnClass *)wrn_v_ptr(slot)))) {\n"
        "        snprintf(msg, sizeof(msg), \"Class '%s' cannot inherit from built-in class '%s'.\", subname, ((WrnClass *)wrn_v_ptr(slot))->name);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "    if (!expected) {\n"
        "        snprintf(msg, sizeof(msg), \"dynamic superclass for class '%s' is outside the native profile\", subname);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "    if (((WrnClass *)wrn_v_ptr(slot)) != expected) {\n"
        "        snprintf(msg, sizeof(msg), \"dynamic superclass for class '%s' is outside the native profile\", subname);\n"
        "        wrn_fail(msg);\n"
        "    }\n"
        "}\n"
        "static int wrn_builtin_static_call(WrnClass *cls, int sym, int argc, WrnVal *args, WrnVal *out) {\n"
        "#if WRN_FEAT_CLOSURE\n"
        "    if (cls == &wrn_builtin_fn) {\n"
        "        if (argc == 1 && sym == WRN_SYM_NEW_1) {\n"
        "            *out = wrn_fn_as(args[0]);\n"
        "            return 1;\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_FIBER\n"
        "    if (cls == &wrn_builtin_fiber) {\n"
        "        if (argc == 0 && sym == WRN_SYM_CURRENT) { *out = wrn_fiber_val(wrn_current_fiber); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_SUSPEND) { fflush(stdout); exit(0); }\n"
        "        if (argc == 1 && sym == WRN_SYM_NEW_1) { *out = wrn_fiber_new(args[0]); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_YIELD_0) { *out = wrn_fiber_yield(wrn_null()); return 1; }\n"
        "        if (argc == 1 && sym == WRN_SYM_YIELD_1) { *out = wrn_fiber_yield(args[0]); return 1; }\n"
        "        if (argc == 1 && sym == WRN_SYM_ABORT) { *out = wrn_fiber_abort(args[0]); return 1; }\n"
        "    }\n"
        "#endif\n"
        "    if (cls == &wrn_builtin_system) {\n"
        "        if (argc == 0 && sym == WRN_SYM_PRINT_0) { *out = wrn_print0(1); return 1; }\n"
        "        if (argc == 1 && sym == WRN_SYM_PRINT_1) { *out = wrn_print(args[0], 1); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_WRITE_0) { *out = wrn_print0(0); return 1; }\n"
        "        if (argc == 1 && sym == WRN_SYM_WRITE_1) { *out = wrn_print(args[0], 0); return 1; }\n"
        "#if WRN_FEAT_PRINTALL\n"
        "        if (argc == 1 && sym == WRN_SYM_PRINTALL) { *out = wrn_print_all(args[0], 1); return 1; }\n"
        "#endif\n"
        "#if WRN_FEAT_PRINTALL\n"
        "        if (argc == 1 && sym == WRN_SYM_WRITEALL) { *out = wrn_print_all(args[0], 0); return 1; }\n"
        "#endif\n"
        "    }\n"
        "#if WRN_CORE_STR\n"
        "    if (cls == &wrn_builtin_string) {\n"
        "        if (argc == 1 && sym == WRN_SYM_FROMCODEPOINT) {\n"
        "            wrn_validate_arg_int(args[0], \"Code point\");\n"
        "            double d = wrn_v_dbl(args[0]);\n"
        "            if (d < 0.0) wrn_fail(\"Code point cannot be negative.\");\n"
        "            if (d > 1114111.0) wrn_fail(\"Code point cannot be greater than 0x10ffff.\");\n"
        "            char buf[4];\n"
        "            uint64_t n = cfrt_utf8_encode((int32_t)d, buf);\n"
        "            *out = wrn_str_n(buf, (size_t)n);\n"
        "            return 1;\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_FROMBYTE) {\n"
        "            wrn_validate_arg_int(args[0], \"Byte\");\n"
        "            double d = wrn_v_dbl(args[0]);\n"
        "            if (d < 0.0) wrn_fail(\"Byte cannot be negative.\");\n"
        "            if (d > 255.0) wrn_fail(\"Byte cannot be greater than 0xff.\");\n"
        "            char b = (char)(int)d;\n"
        "            *out = wrn_str_n(&b, 1);\n"
        "            return 1;\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (cls == &wrn_builtin_list) {\n"
        "        if (argc == 0 && sym == WRN_SYM_NEW) {\n"
        "            *out = wrn_list_new(0, 0);\n"
        "            return 1;\n"
        "        }\n"
        "        if (argc == 2 && sym == WRN_SYM_FILLED) {\n"
        "            wrn_validate_arg_int(args[0], \"Size\");\n"
        "            double d = wrn_v_dbl(args[0]);\n"
        "            if (d < 0.0) wrn_fail(\"Size cannot be negative.\");\n"
        "            if (d > 2147483647.0) wrn_fail(\"out of memory\");\n"
        "            int count = (int)d;\n"
        "            WrnVal result = wrn_null();\n"
        "            size_t base = wrn_root_top;\n"
        "            wrn_root_push(&result);\n"
        "            wrn_root_push(&args[1]);\n"
        "            result = wrn_list_new(0, 0);\n"
        "            WrnList *l = ((WrnList *)wrn_v_ptr(result));\n"
        "            wrn_list_ensure(l, count);\n"
        "            for (int i = 0; i < count; i++) l->items[i] = args[1];\n"
        "            l->count = count;\n"
        "            wrn_root_pop_to(base);\n"
        "            *out = result;\n"
        "            return 1;\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    if (cls == &wrn_builtin_map) {\n"
        "        if (argc == 0 && sym == WRN_SYM_NEW) {\n"
        "            *out = wrn_map_new(0, 0, 0);\n"
        "            return 1;\n"
        "        }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_ENTRY || WRN_CORE_MAP\n"
        "    if (cls == &wrn_builtin_map_entry) {\n"
        "        if (argc == 2 && sym == WRN_SYM_NEW_2) { *out = wrn_entry_new(args[0], args[1]); return 1; }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_SAME\n"
        "    if (cls == &wrn_builtin_object) {\n"
        "        if (argc == 2 && sym == WRN_SYM_SAME) { *out = wrn_bool(wrn_key_eq(args[0], args[1])); return 1; }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_NUM_OPS\n"
        "    if (cls == &wrn_builtin_num) {\n"
        "        if (argc == 0 && sym == WRN_SYM_PI) { *out = wrn_num(3.14159265358979323846); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_LARGEST) { *out = wrn_num(1.7976931348623157e308); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_SMALLEST) { *out = wrn_num(2.2250738585072014e-308); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_MAXSAME) { *out = wrn_num(9007199254740991.0); return 1; }\n"
        "        if (argc == 0 && sym == WRN_SYM_MINSAME) { *out = wrn_num(-9007199254740991.0); return 1; }\n"
        "        if (argc == 1 && sym == WRN_SYM_FROMSTRING) { *out = wrn_num_from_string(args[0]); return 1; }\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_STR\n"
        "    if (argc == 0 && sym == WRN_SYM_TOSTRING) {\n"
        "        *out = wrn_str(cls ? cls->name : \"Class\");\n"
        "        return 1;\n"
        "    }\n"
        "#endif\n"
        "    return 0;\n"
        "}\n"
        "static WrnVal wrn_builtin_call(WrnVal recv, int sym, int argc, WrnVal *args) {\n"
        "    if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && argc == 0 && sym == WRN_SYM_NAME)\n"
        "        return wrn_str(((WrnClass *)wrn_v_ptr(recv))->name);\n"
        "    if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && argc == 0 && sym == WRN_SYM_SUPERTYPE)\n"
        "        return ((WrnClass *)wrn_v_ptr(recv))->parent ? wrn_class_val(((WrnClass *)wrn_v_ptr(recv))->parent) : wrn_null();\n"
        "    if (argc == 0 && sym == WRN_SYM_TYPE) return wrn_class_val(wrn_type_of(recv));\n"
        "    if (argc == 0 && sym == WRN_SYM_ATTRIBUTES) return wrn_null();\n"
        "    if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && wrn_is_builtin_class(((WrnClass *)wrn_v_ptr(recv)))) {\n"
        "        WrnVal out = wrn_null();\n"
        "        if (wrn_builtin_static_call(((WrnClass *)wrn_v_ptr(recv)), sym, argc, args, &out)) return out;\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#if WRN_FEAT_CLOSURE\n"
        "    if (wrn_v_tag(recv) == WRV_FN && ((WrnClosure *)wrn_v_ptr(recv))) {\n"
        "        WrnClosure *cl = ((WrnClosure *)wrn_v_ptr(recv));\n"
        "        if (argc == 0 && sym == WRN_SYM_TOSTRING) return wrn_str(\"<fn>\");\n"
        "        if (argc == 0 && sym == WRN_SYM_ARITY) return wrn_num((double)cl->arity);\n"
        "        if (argc <= 16 && sym == wrn_call_syms[argc]) return wrn_call_fn(recv, argc, args);\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_FIBER\n"
        "    if (wrn_v_tag(recv) == WRV_FIBER && ((WrnFiber *)wrn_v_ptr(recv))) {\n"
        "        if (argc == 0 && sym == WRN_SYM_ISDONE) return wrn_bool(((WrnFiber *)wrn_v_ptr(recv))->done || wrn_fiber_has_error(((WrnFiber *)wrn_v_ptr(recv))));\n"
        "        if (argc == 0 && sym == WRN_SYM_ERROR) return ((WrnFiber *)wrn_v_ptr(recv))->error;\n"
        "        if (argc == 0 && sym == wrn_call_syms[0]) return wrn_fiber_call(recv, 0, 0);\n"
        "        if (argc == 1 && sym == wrn_call_syms[1]) return wrn_fiber_call(recv, 1, args);\n"
        "        if (argc == 0 && sym == WRN_SYM_TRY_0) return wrn_fiber_try(recv, 0, 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRY_1) return wrn_fiber_try(recv, 1, args);\n"
        "        if (argc == 0 && sym == WRN_SYM_TRANSFER_0) return wrn_fiber_transfer(recv, 0, 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRANSFER_1) return wrn_fiber_transfer(recv, 1, args);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRANSFERERROR) return wrn_fiber_transfer_error(recv, args[0]);\n"
        "        if (argc == 0 && sym == WRN_SYM_TOSTRING) return wrn_str(\"instance of Fiber\");\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_ENTRY || WRN_CORE_MAP\n"
        "    if (wrn_v_tag(recv) == WRV_ENTRY && ((WrnEntry *)wrn_v_ptr(recv))) {\n"
        "        if (argc == 0 && sym == WRN_SYM_KEY) return ((WrnEntry *)wrn_v_ptr(recv))->key;\n"
        "        if (argc == 0 && sym == WRN_SYM_VALUE) return ((WrnEntry *)wrn_v_ptr(recv))->value;\n"
        "#if WRN_CORE_STR\n"
        "        if (argc == 0 && sym == WRN_SYM_TOSTRING) return wrn_to_string_val(recv);\n"
        "#endif\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(recv) == WRV_STR && ((WrnStr *)wrn_v_ptr(recv))) {\n"
        "        WrnStr *s = ((WrnStr *)wrn_v_ptr(recv));\n"
        "        if (argc == 0 && sym == WRN_SYM_COUNT)\n"
        "            return wrn_num((double)wrn_str_code_count(s));\n"
        "        if (argc == 0 && sym == WRN_SYM_TOSTRING) return recv;\n"
        "        if (argc == 0 && sym == WRN_SYM_BYTES)\n"
        "            return wrn_seq_new(WRN_SEQ_STR_BYTES, recv, wrn_null(), 0);\n"
        "        if (argc == 0 && sym == WRN_SYM_CODEPOINTS)\n"
        "            return wrn_seq_new(WRN_SEQ_STR_CODEPOINTS, recv, wrn_null(), 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_CONTAINS) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Argument must be a string.\");\n"
        "            return wrn_bool(wrn_str_find_from(s, ((WrnStr *)wrn_v_ptr(args[0])), 0) >= 0);\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_STARTSWITH) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Argument must be a string.\");\n"
        "            WrnStr *a = ((WrnStr *)wrn_v_ptr(args[0]));\n"
        "            return wrn_bool(a->length <= s->length &&\n"
        "                            memcmp(s->chars, a->chars, a->length) == 0);\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_ENDSWITH) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Argument must be a string.\");\n"
        "            WrnStr *a = ((WrnStr *)wrn_v_ptr(args[0]));\n"
        "            return wrn_bool(a->length <= s->length &&\n"
        "                            memcmp(s->chars + s->length - a->length,\n"
        "                                   a->chars, a->length) == 0);\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_INDEXOF) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Argument must be a string.\");\n"
        "            return wrn_num((double)wrn_str_find_from(s, ((WrnStr *)wrn_v_ptr(args[0])), 0));\n"
        "        }\n"
        "        if (argc == 2 && sym == WRN_SYM_INDEXOF_2) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Argument must be a string.\");\n"
        "            int start = wrn_validate_index(args[1], (int)s->length, \"Start\");\n"
        "            return wrn_num((double)wrn_str_find_from(s, ((WrnStr *)wrn_v_ptr(args[0])), start));\n"
        "        }\n"
        "#if WRN_FEAT_STR_OPS\n"
        "        if (argc == 1 && sym == WRN_SYM_SPLIT)\n"
        "            return wrn_str_split(recv, args[0]);\n"
        "        if (argc == 2 && sym == WRN_SYM_REPLACE)\n"
        "            return wrn_str_replace(recv, args[0], args[1]);\n"
        "        if (argc == 0 && sym == WRN_SYM_TRIM_0)\n"
        "            return wrn_str_trim_impl(recv, \"\\t\\r\\n \", 4, 1, 1);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRIM_1) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Characters must be a string.\");\n"
        "            return wrn_str_trim_impl(recv, ((WrnStr *)wrn_v_ptr(args[0]))->chars,\n"
        "                                     ((WrnStr *)wrn_v_ptr(args[0]))->length, 1, 1);\n"
        "        }\n"
        "        if (argc == 0 && sym == WRN_SYM_TRIMSTART_0)\n"
        "            return wrn_str_trim_impl(recv, \"\\t\\r\\n \", 4, 1, 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRIMSTART_1) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Characters must be a string.\");\n"
        "            return wrn_str_trim_impl(recv, ((WrnStr *)wrn_v_ptr(args[0]))->chars,\n"
        "                                     ((WrnStr *)wrn_v_ptr(args[0]))->length, 1, 0);\n"
        "        }\n"
        "        if (argc == 0 && sym == WRN_SYM_TRIMEND_0)\n"
        "            return wrn_str_trim_impl(recv, \"\\t\\r\\n \", 4, 0, 1);\n"
        "        if (argc == 1 && sym == WRN_SYM_TRIMEND_1) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_STR) wrn_fail(\"Characters must be a string.\");\n"
        "            return wrn_str_trim_impl(recv, ((WrnStr *)wrn_v_ptr(args[0]))->chars,\n"
        "                                     ((WrnStr *)wrn_v_ptr(args[0]))->length, 0, 1);\n"
        "        }\n"
        "#endif\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_SEQ\n"
        "    if (wrn_v_tag(recv) == WRV_LIST || wrn_v_tag(recv) == WRV_RANGE ||\n"
        "        wrn_v_tag(recv) == WRV_MAP || wrn_v_tag(recv) == WRV_SEQ ||\n"
        "        wrn_v_tag(recv) == WRV_STR ||\n"
        "        (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) && ((WrnObj *)wrn_v_ptr(recv))->cls &&\n"
        "         wrn_class_is_a(((WrnObj *)wrn_v_ptr(recv))->cls, &wrn_builtin_sequence))) {\n"
        "        if (argc == 0 && sym == WRN_SYM_TOSTRING) return wrn_to_string_val(recv);\n"
        "        if (argc == 0 && sym == WRN_SYM_TOLIST) return wrn_seq_to_list(recv);\n"
        "        if (argc == 0 && sym == WRN_SYM_ISEMPTY)\n"
        "            return wrn_bool(!wrn_truthy(wrn_iterate_fast(recv, wrn_null())));\n"
        "        if (argc == 1 && sym == WRN_SYM_ALL) return wrn_seq_all(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_ANY) return wrn_seq_any(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_CONTAINS) {\n"
        "            if (wrn_v_tag(recv) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(recv)))\n"
        "                return wrn_bool(wrn_range_contains(((WrnRange *)wrn_v_ptr(recv)), args[0]));\n"
        "            return wrn_bool(wrn_seq_contains_int(recv, args[0]));\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_COUNT_FN)\n"
        "            return wrn_num((double)wrn_seq_count_fn_int(recv, args[0]));\n"
        "        if (argc == 1 && sym == WRN_SYM_EACH) return wrn_seq_each(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_MAP_M)\n"
        "            return wrn_seq_new(WRN_SEQ_MAP, recv, args[0], 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_WHERE)\n"
        "            return wrn_seq_new(WRN_SEQ_WHERE, recv, args[0], 0);\n"
        "        if (argc == 1 && sym == WRN_SYM_TAKE)\n"
        "            return wrn_seq_new(WRN_SEQ_TAKE, recv, wrn_null(), wrn_seq_count_arg(args[0]));\n"
        "        if (argc == 1 && sym == WRN_SYM_SKIP)\n"
        "            return wrn_seq_new(WRN_SEQ_SKIP, recv, wrn_null(), wrn_seq_count_arg(args[0]));\n"
        "        if (argc == 1 && sym == WRN_SYM_ITERATE) return wrn_iterate_fast(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_ITERATORVALUE) return wrn_iterator_value_fast(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_REDUCE_1) return wrn_seq_reduce1(recv, args[0]);\n"
        "        if (argc == 2 && sym == WRN_SYM_REDUCE_2) return wrn_seq_reduce2(recv, args[0], args[1]);\n"
        "        if (argc == 0 && sym == WRN_SYM_JOIN_0) return wrn_seq_join(recv, wrn_str(\"\"));\n"
        "        if (argc == 1 && sym == WRN_SYM_JOIN_1) return wrn_seq_join(recv, args[0]);\n"
        "        if ((wrn_v_tag(recv) == WRV_SEQ || wrn_v_tag(recv) == WRV_OBJ) && argc == 0 && sym == WRN_SYM_COUNT)\n"
        "            return wrn_num((double)wrn_seq_count_all_int(recv));\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_NUM_OPS\n"
        "    if (wrn_v_tag(recv) == WRV_NUM) {\n"
        "        double x = wrn_v_dbl(recv);\n"
        "        if (argc == 0) {\n"
        "            if (sym == WRN_SYM_ABS) return wrn_num(fabs(x));\n"
        "            if (sym == WRN_SYM_FLOOR) return wrn_num(floor(x));\n"
        "            if (sym == WRN_SYM_CEIL) return wrn_num(ceil(x));\n"
        "            if (sym == WRN_SYM_ROUND) return wrn_num(round(x));\n"
        "            if (sym == WRN_SYM_TRUNCATE) return wrn_num(trunc(x));\n"
        "            if (sym == WRN_SYM_SIGN) return wrn_num(x > 0 ? 1.0 : (x < 0 ? -1.0 : 0.0));\n"
        "            if (sym == WRN_SYM_ISINTEGER) return wrn_bool(isfinite(x) && floor(x) == x);\n"
        "            if (sym == WRN_SYM_ISINFINITY) return wrn_bool(isinf(x) != 0);\n"
        "            if (sym == WRN_SYM_ISNAN) return wrn_bool(isnan(x) != 0);\n"
        "            if (sym == WRN_SYM_ACOS) return wrn_num(acos(x));\n"
        "            if (sym == WRN_SYM_ASIN) return wrn_num(asin(x));\n"
        "            if (sym == WRN_SYM_ATAN) return wrn_num(atan(x));\n"
        "            if (sym == WRN_SYM_CBRT) return wrn_num(cbrt(x));\n"
        "            if (sym == WRN_SYM_COS) return wrn_num(cos(x));\n"
        "            if (sym == WRN_SYM_EXP) return wrn_num(exp(x));\n"
        "            if (sym == WRN_SYM_FRACTION) { double ip = 0.0; return wrn_num(modf(x, &ip)); }\n"
        "            if (sym == WRN_SYM_LOG) return wrn_num(log(x));\n"
        "            if (sym == WRN_SYM_LOG2) return wrn_num(log2(x));\n"
        "            if (sym == WRN_SYM_SIN) return wrn_num(sin(x));\n"
        "            if (sym == WRN_SYM_SQRT) return wrn_num(sqrt(x));\n"
        "            if (sym == WRN_SYM_TAN) return wrn_num(tan(x));\n"
        "            if (sym == WRN_SYM_TOSTRING) {\n"
        "                char buf[64];\n"
        "                wrn_format_num(x, buf, sizeof(buf));\n"
        "                return wrn_str_n(buf, strlen(buf));\n"
        "            }\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_ATAN_M) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_NUM) wrn_fail(\"x value must be a number.\");\n"
        "            return wrn_num(atan2(x, wrn_v_dbl(args[0])));\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_MIN_M) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_NUM) wrn_fail(\"Other value must be a number.\");\n"
        "            return wrn_num(x < wrn_v_dbl(args[0]) ? x : wrn_v_dbl(args[0]));\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_MAX_M) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_NUM) wrn_fail(\"Other value must be a number.\");\n"
        "            return wrn_num(x > wrn_v_dbl(args[0]) ? x : wrn_v_dbl(args[0]));\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_POW) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_NUM) wrn_fail(\"Power value must be a number.\");\n"
        "            return wrn_num(pow(x, wrn_v_dbl(args[0])));\n"
        "        }\n"
        "        if (argc == 2 && sym == WRN_SYM_CLAMP) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_NUM) wrn_fail(\"Min value must be a number.\");\n"
        "            if (wrn_v_tag(args[1]) != WRV_NUM) wrn_fail(\"Max value must be a number.\");\n"
        "            double r = x < wrn_v_dbl(args[0]) ? wrn_v_dbl(args[0]) : (x > wrn_v_dbl(args[1]) ? wrn_v_dbl(args[1]) : x);\n"
        "            return wrn_num(r);\n"
        "        }\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_RANGE\n"
        "    if (wrn_v_tag(recv) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(recv))) {\n"
        "        WrnRange *r = ((WrnRange *)wrn_v_ptr(recv));\n"
        "        if (argc == 0) {\n"
        "            if (sym == WRN_SYM_FROM) return wrn_num(r->from);\n"
        "            if (sym == WRN_SYM_TO) return wrn_num(r->to);\n"
        "            if (sym == WRN_SYM_MIN) return wrn_num(r->from < r->to ? r->from : r->to);\n"
        "            if (sym == WRN_SYM_MAX) return wrn_num(r->from > r->to ? r->from : r->to);\n"
        "            if (sym == WRN_SYM_ISINCLUSIVE) return wrn_bool(r->inclusive);\n"
        "            if (sym == WRN_SYM_COUNT) return wrn_num((double)wrn_range_count(r));\n"
        "            if (sym == WRN_SYM_TOSTRING) return wrn_range_to_string(r);\n"
        "        } else if (argc == 1 && sym == WRN_SYM_CONTAINS) {\n"
        "            return wrn_bool(wrn_range_contains(r, args[0]));\n"
        "        }\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv))) {\n"
        "        WrnList *list = ((WrnList *)wrn_v_ptr(recv));\n"
        "        if (argc == 0 && sym == WRN_SYM_COUNT) return wrn_num((double)list->count);\n"
        "        if (argc == 1 && sym == WRN_SYM_ADD) return wrn_list_add(recv, args[0]);\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 1 && sym == WRN_SYM_ADDALL) return wrn_list_add_all(recv, args[0]);\n"
        "#endif\n"
        "        if (argc == 0 && sym == WRN_SYM_CLEAR) { list->count = 0; return wrn_null(); }\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 2 && sym == WRN_SYM_INSERT) return wrn_list_insert(recv, args[0], args[1]);\n"
        "#endif\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 1 && sym == WRN_SYM_REMOVEAT) return wrn_list_remove_at(recv, args[0]);\n"
        "        if (argc == 1 && sym == WRN_SYM_REMOVE) {\n"
        "            int i = wrn_list_index_of_int(list, args[0]);\n"
        "            if (i < 0) return wrn_null();\n"
        "            return wrn_list_remove_at(recv, wrn_num((double)i));\n"
        "        }\n"
        "#endif\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 1 && sym == WRN_SYM_INDEXOF)\n"
        "            return wrn_num((double)wrn_list_index_of_int(list, args[0]));\n"
        "#endif\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 2 && sym == WRN_SYM_SWAP) {\n"
        "            int a = wrn_list_index_arg(args[0], list->count, 0, \"Index 0\");\n"
        "            int b = wrn_list_index_arg(args[1], list->count, 0, \"Index 1\");\n"
        "            WrnVal t = list->items[a]; list->items[a] = list->items[b]; list->items[b] = t;\n"
        "            return wrn_null();\n"
        "        }\n"
        "#endif\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 0 && sym == WRN_SYM_SORT_0) {\n"
        "            for (int i = 1; i < list->count; i++) {\n"
        "                WrnVal value = list->items[i];\n"
        "                int j = i - 1;\n"
        "                while (j >= 0 && wrn_truthy(wrn_lt(value, list->items[j]))) {\n"
        "                    list->items[j + 1] = list->items[j];\n"
        "                    j--;\n"
        "                }\n"
        "                list->items[j + 1] = value;\n"
        "            }\n"
        "            return recv;\n"
        "        }\n"
        "        if (argc == 1 && sym == WRN_SYM_SORT_1) {\n"
        "            if (wrn_v_tag(args[0]) != WRV_FN) wrn_fail(\"Comparer must be a function.\");\n"
        "            wrn_list_sort_with(recv, args[0]);\n"
        "            return recv;\n"
        "        }\n"
        "#endif\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    if (wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv))) {\n"
        "        if (argc == 0 && sym == WRN_SYM_COUNT) return wrn_num((double)cfrt_omap_count(((WrnMap *)wrn_v_ptr(recv))->omap));\n"
        "        if (argc == 1 && sym == WRN_SYM_CONTAINSKEY)\n"
        "            return wrn_bool(wrn_map_contains_key(((WrnMap *)wrn_v_ptr(recv)), args[0]));\n"
        "        if (argc == 0 && sym == WRN_SYM_KEYS)\n"
        "            return wrn_seq_new(WRN_SEQ_KEYS, recv, wrn_null(), 0);\n"
        "        if (argc == 0 && sym == WRN_SYM_VALUES)\n"
        "            return wrn_seq_new(WRN_SEQ_VALUES, recv, wrn_null(), 0);\n"
        "#if WRN_FEAT_COLL_MUT\n"
        "        if (argc == 1 && sym == WRN_SYM_REMOVE) return wrn_map_remove(((WrnMap *)wrn_v_ptr(recv)), args[0]);\n"
        "        if (argc == 0 && sym == WRN_SYM_CLEAR) return wrn_map_clear(((WrnMap *)wrn_v_ptr(recv)));\n"
        "#endif\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_FEAT_SEQ || WRN_CORE_STR || WRN_CORE_MAP\n"
        "    if (wrn_v_tag(recv) == WRV_SEQ && ((WrnSeq *)wrn_v_ptr(recv))) {\n"
        "        if (argc == 0 && sym == WRN_SYM_COUNT) return wrn_num((double)wrn_seq_count_all_int(recv));\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_STR\n"
        "    if (wrn_v_tag(recv) == WRV_BOOL && argc == 0 && sym == WRN_SYM_TOSTRING)\n"
        "        return wrn_str(wrn_v_bool(recv) ? \"true\" : \"false\");\n"
        "    if (wrn_v_tag(recv) == WRV_NULL && argc == 0 && sym == WRN_SYM_TOSTRING)\n"
        "        return wrn_str(\"null\");\n"
        "#endif\n"
        "    return wrn_missing_method(recv, sym, argc);\n"
        "}\n\n"
        "static WrnVal wrn_call_ic(WrnIC *ic, WrnVal recv, int sym, int argc, WrnVal *args) {\n"
        "    if (argc == 0 && sym == WRN_SYM_ATTRIBUTES && wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)))\n"
        "        return wrn_class_attributes(((WrnClass *)wrn_v_ptr(recv)));\n"
        "    if (wrn_v_tag(recv) != WRV_OBJ && wrn_v_tag(recv) != WRV_CLASS) {\n"
        "#if WRN_FEAT_CLOSURE\n"
        "        if (wrn_v_tag(recv) == WRV_FN && ((WrnClosure *)wrn_v_ptr(recv))) {\n"
        "            if (argc <= 16 && sym == wrn_call_syms[argc])\n"
        "                return wrn_call_fn(recv, argc, args);\n"
        "        }\n"
        "#endif\n"
        "#if WRN_FEAT_FIBER\n"
        "        if (wrn_v_tag(recv) == WRV_FIBER && ((WrnFiber *)wrn_v_ptr(recv)) && argc <= 1 && sym == wrn_call_syms[argc])\n"
        "            return wrn_fiber_call(recv, argc, args);\n"
        "#endif\n"
        "#if WRN_FEAT_LIST\n"
        "        if (wrn_v_tag(recv) == WRV_LIST && ((WrnList *)wrn_v_ptr(recv))) {\n"
        "            if (argc == 1 && sym == WRN_SYM_ADD) return wrn_list_add(recv, args[0]);\n"
        "            if (argc == 0 && sym == WRN_SYM_COUNT)\n"
        "                return wrn_num((double)((WrnList *)wrn_v_ptr(recv))->count);\n"
        "        }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "        if (wrn_v_tag(recv) == WRV_MAP && ((WrnMap *)wrn_v_ptr(recv))) {\n"
        "            if (argc == 0 && sym == WRN_SYM_COUNT)\n"
        "                return wrn_num((double)cfrt_omap_count(((WrnMap *)wrn_v_ptr(recv))->omap));\n"
        "            if (argc == 1 && sym == WRN_SYM_CONTAINSKEY)\n"
        "                return wrn_bool(wrn_map_contains_key(((WrnMap *)wrn_v_ptr(recv)), args[0]));\n"
        "        }\n"
        "#endif\n"
        "#if WRN_CORE_STR\n"
        "        if (wrn_v_tag(recv) == WRV_STR && ((WrnStr *)wrn_v_ptr(recv))) {\n"
        "            if (argc == 0 && sym == WRN_SYM_COUNT)\n"
        "                return wrn_num((double)wrn_str_code_count(((WrnStr *)wrn_v_ptr(recv))));\n"
        "            if (argc == 0 && sym == WRN_SYM_TOSTRING) return recv;\n"
        "        }\n"
        "#endif\n"
        "        return wrn_builtin_call(recv, sym, argc, args);\n"
        "    }\n"
        "    if (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) && ((WrnObj *)wrn_v_ptr(recv))->cls == &wrn_builtin_class_attrs && argc == 0) {\n"
        "        if (sym == WRN_SYM_SELF) return ((WrnObj *)wrn_v_ptr(recv))->fields[0];\n"
        "        if (sym == WRN_SYM_METHODS) return ((WrnObj *)wrn_v_ptr(recv))->fields[1];\n"
        "    }\n"
        "    if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && wrn_is_builtin_class(((WrnClass *)wrn_v_ptr(recv))))\n"
        "        return wrn_builtin_call(recv, sym, argc, args);\n"
        "    WrnClass *cls = 0;\n"
        "    if (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv))) cls = ((WrnObj *)wrn_v_ptr(recv))->cls;\n"
        "    else if (wrn_v_tag(recv) == WRV_CLASS) cls = ((WrnClass *)wrn_v_ptr(recv));\n"
        "    else return wrn_missing_method(recv, sym, argc);\n"
        "    uint64_t k2 = ((uint64_t)(uint32_t)wrn_v_tag(recv) << 32) | (uint32_t)sym;\n"
        "    const WrnMethod *m = 0;\n"
        "    if (ic->valid && ic->key1 == (uint64_t)(uintptr_t)cls && ic->key2 == k2)\n"
        "        m = (const WrnMethod *)ic->value;\n"
        "    else if (ic->valid_b && ic->key1_b == (uint64_t)(uintptr_t)cls && ic->key2_b == k2)\n"
        "        m = (const WrnMethod *)ic->value_b;\n"
        "#if !WRN_FEAT_VM\n"
        "    if (!m) m = wrn_poly_lookup((uint64_t)(uintptr_t)cls, k2);\n"
        "#endif\n"
        "    if (!m) {\n"
        "        m = (const WrnMethod *)cfrt_ic_get((void *)ic,\n"
        "            (uint64_t)(uintptr_t)cls, k2, (void *)wrn_ic_resolve);\n"
        "#if !WRN_FEAT_VM\n"
        "        if (m) wrn_poly_insert((uint64_t)(uintptr_t)cls, k2, m);\n"
        "#endif\n"
        "    }\n"
        "    if (!m) {\n"
        "        if (argc == 0 && sym == WRN_SYM_TYPE) return wrn_class_val(wrn_type_of(recv));\n"
        "        if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && argc == 0 && sym == WRN_SYM_NAME)\n"
        "            return wrn_str(((WrnClass *)wrn_v_ptr(recv))->name);\n"
        "        if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && argc == 0 && sym == WRN_SYM_SUPERTYPE)\n"
        "            return ((WrnClass *)wrn_v_ptr(recv))->parent ? wrn_class_val(((WrnClass *)wrn_v_ptr(recv))->parent) : wrn_null();\n"
        "        if (argc == 0 && sym == WRN_SYM_OP_NOT) return wrn_bool(0);\n"
        "        if (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) && ((WrnObj *)wrn_v_ptr(recv))->cls &&\n"
        "            wrn_class_is_a(((WrnObj *)wrn_v_ptr(recv))->cls, &wrn_builtin_sequence))\n"
        "            return wrn_builtin_call(recv, sym, argc, args);\n"
        "        if (wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) && sym == WRN_SYM_TOSTRING) {\n"
        "            char buf[256];\n"
        "            snprintf(buf, sizeof(buf), \"instance of %s\", ((WrnObj *)wrn_v_ptr(recv))->cls->name);\n"
        "            return wrn_str_n(buf, strlen(buf));\n"
        "        }\n"
        "        if (wrn_v_tag(recv) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(recv)) && sym == WRN_SYM_TOSTRING)\n"
        "            return wrn_str(((WrnClass *)wrn_v_ptr(recv))->name);\n"
        "        return wrn_missing_method(recv, sym, argc);\n"
        "    }\n"
        "#if WRN_FEAT_DEOPT\n"
        "    if (!wrn_deopt_forced() && m->fast_slot > 0 && argc == 0 && wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) &&\n"
        "#else\n"
        "    if (m->fast_slot > 0 && argc == 0 && wrn_v_tag(recv) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(recv)) &&\n"
        "#endif\n"
        "        ((WrnObj *)wrn_v_ptr(recv))->cls && m->owner &&\n"
        "        wrn_class_is_a(((WrnObj *)wrn_v_ptr(recv))->cls, m->owner)) {\n"
        "        int wrn_fs = m->fast_slot - 1;\n"
        "        if (wrn_fs >= 0 && wrn_fs < ((WrnObj *)wrn_v_ptr(recv))->nfields &&\n"
        "            wrn_v_tag(((WrnObj *)wrn_v_ptr(recv))->fields[wrn_fs]) == WRV_NUM)\n"
        "            return ((WrnObj *)wrn_v_ptr(recv))->fields[wrn_fs];\n"
        "    }\n"
        "    return wrn_method_invoke(m, recv, argc, args);\n"
        "}\n\n"
        "static int wrn_tostring_sym = -1;\n"
        "static void wrn_print_value(WrnVal v) {\n"
        "    if (wrn_v_tag(v) == WRV_NULL) { fputs(\"null\", stdout); return; }\n"
        "    if (wrn_v_tag(v) == WRV_NUM) {\n"
        "        char buf[64];\n"
        "        wrn_format_num(wrn_v_dbl(v), buf, sizeof(buf));\n"
        "        fputs(buf, stdout); return;\n"
        "    }\n"
        "    if (wrn_v_tag(v) == WRV_BOOL) { fputs(wrn_v_bool(v) ? \"true\" : \"false\", stdout); return; }\n"
        "    if (wrn_v_tag(v) == WRV_STR) { fputs(((WrnStr *)wrn_v_ptr(v))->chars, stdout); return; }\n"
        "    if (wrn_v_tag(v) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(v))) {\n"
        "        const WrnMethod *m = wrn_lookup(((WrnClass *)wrn_v_ptr(v)), wrn_tostring_sym, WRV_CLASS);\n"
        "        if (m) {\n"
        "            WrnVal s = wrn_method_invoke(m, v, 0, 0);\n"
        "            if (wrn_v_tag(s) == WRV_STR) { fputs(((WrnStr *)wrn_v_ptr(s))->chars, stdout); return; }\n"
        "            fputs(\"[invalid toString]\", stdout); return;\n"
        "        }\n"
        "        fputs(((WrnClass *)wrn_v_ptr(v))->name, stdout); return;\n"
        "    }\n"
        "#if WRN_FEAT_CLOSURE\n"
        "    if (wrn_v_tag(v) == WRV_FN) { fputs(\"<fn>\", stdout); return; }\n"
        "#endif\n"
        "#if WRN_FEAT_FIBER\n"
        "    if (wrn_v_tag(v) == WRV_FIBER) { fputs(\"instance of Fiber\", stdout); return; }\n"
        "#endif\n"
        "#if WRN_FEAT_RANGE\n"
        "    if (wrn_v_tag(v) == WRV_RANGE && ((WrnRange *)wrn_v_ptr(v))) { char buf[96]; wrn_range_fmt(((WrnRange *)wrn_v_ptr(v)), buf, sizeof(buf)); fputs(buf, stdout); return; }\n"
        "#endif\n"
        "#if WRN_FEAT_SEQ || WRN_CORE_STR || WRN_CORE_MAP\n"
        "    if (wrn_v_tag(v) == WRV_SEQ && ((WrnSeq *)wrn_v_ptr(v))) { printf(\"instance of %s\", wrn_seq_type_name(((WrnSeq *)wrn_v_ptr(v))->kind)); return; }\n"
        "#endif\n"
        "#if WRN_FEAT_ENTRY || WRN_CORE_MAP\n"
        "    if (wrn_v_tag(v) == WRV_ENTRY && ((WrnEntry *)wrn_v_ptr(v))) { wrn_print_value(((WrnEntry *)wrn_v_ptr(v))->key); fputc(':', stdout); wrn_print_value(((WrnEntry *)wrn_v_ptr(v))->value); return; }\n"
        "#endif\n"
        "    if (wrn_v_tag(v) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(v))) {\n"
        "        const WrnMethod *m = wrn_lookup(((WrnObj *)wrn_v_ptr(v))->cls, wrn_tostring_sym, WRV_OBJ);\n"
        "        if (m) {\n"
        "            WrnVal s = wrn_method_invoke(m, v, 0, 0);\n"
        "            if (wrn_v_tag(s) == WRV_STR) { fputs(((WrnStr *)wrn_v_ptr(s))->chars, stdout); return; }\n"
        "            fputs(\"[invalid toString]\", stdout); return;\n"
        "        }\n"
        "        printf(\"instance of %s\", ((WrnObj *)wrn_v_ptr(v))->cls->name);\n"
        "        return;\n"
        "    }\n"
        "#if WRN_FEAT_LIST\n"
        "    if (wrn_v_tag(v) == WRV_LIST && ((WrnList *)wrn_v_ptr(v))) {\n"
        "        fputc('[', stdout);\n"
        "        for (int i = 0; i < ((WrnList *)wrn_v_ptr(v))->count; i++) {\n"
        "            if (i) fputs(\", \", stdout);\n"
        "            wrn_print_value(((WrnList *)wrn_v_ptr(v))->items[i]);\n"
        "        }\n"
        "        fputc(']', stdout);\n"
        "        return;\n"
        "    }\n"
        "#endif\n"
        "#if WRN_CORE_MAP\n"
        "    if (wrn_v_tag(v) == WRV_MAP && ((WrnMap *)wrn_v_ptr(v))) {\n"
        "        fputc('{', stdout);\n"
        "        uint64_t count = cfrt_omap_count(((WrnMap *)wrn_v_ptr(v))->omap);\n"
        "        for (uint64_t i = 0; i < count; i++) {\n"
        "            if (i) fputs(\", \", stdout);\n"
        "            WrnVal *k = (WrnVal *)cfrt_omap_key_at(((WrnMap *)wrn_v_ptr(v))->omap, i);\n"
        "            WrnVal *val = (WrnVal *)cfrt_omap_val_at(((WrnMap *)wrn_v_ptr(v))->omap, i);\n"
        "            wrn_print_value(k ? *k : wrn_null());\n"
        "            fputs(\": \", stdout);\n"
        "            wrn_print_value(val ? *val : wrn_null());\n"
        "        }\n"
        "        fputc('}', stdout);\n"
        "        return;\n"
        "    }\n"
        "#endif\n"
        "    fputs(\"<value>\", stdout);\n"
        "}\n"
        "static WrnVal wrn_print(WrnVal v, int newline) {\n"
        "    wrn_print_value(v);\n"
        "    if (newline) fputc('\\n', stdout);\n"
        "    return v;\n"
        "}\n"
        "static WrnVal wrn_print0(int newline) { if (newline) fputc('\\n', stdout); return wrn_null(); }\n"
        "#if WRN_FEAT_PRINTALL\n"
        "static WrnVal wrn_print_all(WrnVal seq, int newline) {\n"
        "    WrnVal it = wrn_null();\n"
        "    for (;;) {\n"
        "        it = wrn_iterate_fast(seq, it);\n"
        "        if (!wrn_truthy(it)) break;\n"
        "        WrnVal v = wrn_iterator_value_fast(seq, it);\n"
        "        wrn_print_value(v);\n"
        "    }\n"
        "    if (newline) fputc('\\n', stdout);\n"
        "    return wrn_null();\n"
        "}\n"
        "#endif\n"
        "static WrnVal wrn_default_tostring(WrnVal v) {\n"
        "    if (wrn_v_tag(v) == WRV_CLASS && ((WrnClass *)wrn_v_ptr(v))) return wrn_str(((WrnClass *)wrn_v_ptr(v))->name);\n"
        "    if (wrn_v_tag(v) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(v))) {\n"
        "        char buf[256];\n"
        "        snprintf(buf, sizeof(buf), \"instance of %s\", ((WrnObj *)wrn_v_ptr(v))->cls->name);\n"
        "        return wrn_str_n(buf, strlen(buf));\n"
        "    }\n"
        "    return wrn_str(\"instance of Object\");\n"
        "}\n\n");
    if (g->feat_vm) mb_puts(o, wrn_vm_runtime_src);
    if (g->feat_vm || g->feat_deopt) mb_puts(o, wrn_bc_runtime_src);
}

static const char *wrn_binop_fn(WBinOp op) {
    switch (op) {
        case WB_ADD: return "wrn_add";
        case WB_SUB: return "wrn_sub";
        case WB_MUL: return "wrn_mul";
        case WB_DIV: return "wrn_div";
        case WB_MOD: return "wrn_mod";
        case WB_EQ: return "wrn_eq";
        case WB_NE: return "wrn_ne";
        case WB_LT: return "wrn_lt";
        case WB_LE: return "wrn_le";
        case WB_GT: return "wrn_gt";
        case WB_GE: return "wrn_ge";
        case WB_IS: return "wrn_is";
        case WB_BITAND: return "wrn_bitand";
        case WB_BITOR: return "wrn_bitor";
        case WB_BITXOR: return "wrn_bitxor";
        case WB_SHL: return "wrn_shl";
        case WB_SHR: return "wrn_shr";
        case WB_RANGE: return "wrn_range_incl";
        case WB_RANGE_EXCL: return "wrn_range_excl";
        default: return "wrn_null";
    }
}

static int wrn_next_ic(WrnCodegen *g, int line, int col) {
    int id = g->ic_next++;
    if (g->ic_next > 4096)
        w_error(line, col, "native vertical slice supports at most 4096 call sites");
    return id;
}

static int wrn_static_prim(WExpr *e) {
    if (!e) return 0;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT: return 1;
        case WE_BOOL: return 2;
        case WE_NULL: return 3;
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            int lt = wrn_static_prim(e->as.binary.left);
            int rt = wrn_static_prim(e->as.binary.right);
            if (op == WB_EQ || op == WB_NE || op == WB_LT ||
                op == WB_LE || op == WB_GT || op == WB_GE || op == WB_IS) {
                if (op == WB_IS) return 2;
                if (lt == rt && (lt == 1 || lt == 2)) return 2;
                if ((op == WB_EQ || op == WB_NE) && lt && rt &&
                    (lt == 3 || rt == 3)) return 2;
                return 0;
            }
            if (op == WB_AND || op == WB_OR)
                return (lt == 2 && rt == 2) ? 2 : 0;
            if ((op == WB_ADD || op == WB_SUB || op == WB_MUL ||
                 op == WB_DIV || op == WB_MOD || op == WB_BITAND ||
                 op == WB_BITOR || op == WB_BITXOR || op == WB_SHL ||
                 op == WB_SHR) && lt == 1 && rt == 1)
                return 1;
            return 0;
        }
        case WE_UNARY: {
            int ot = wrn_static_prim(e->as.unary.operand);
            if (e->as.unary.op == WU_NEG || e->as.unary.op == WU_BITNOT)
                return ot == 1 ? 1 : 0;
            return ot == 2 ? 2 : 0;
        }
        case WE_TERNARY: {
            int ct = wrn_static_prim(e->as.ternary.cond);
            int at = wrn_static_prim(e->as.ternary.then_e);
            int bt = wrn_static_prim(e->as.ternary.else_e);
            if (ct == 2 && at == bt && (at == 1 || at == 2)) return at;
            if (ct && at && at == bt && at == 3) return 3;
            return 0;
        }
        case WE_ASSIGN: {
            WExpr *t = e->as.assign.target;
            if (t->kind != WE_VAR && t->kind != WE_FIELD) return 0;
            int vt = wrn_static_prim(e->as.assign.value);
            return (vt == 1 || vt == 2 || vt == 3) ? vt : 0;
        }
        default: return 0;
    }
}

static bool wrn_may_ref_g(WrnCodegen *g, WExpr *e) {
    if (!e) return false;
    int prim = wrn_static_prim(e);
    if (prim == 1 || prim == 2 || prim == 3) return false;
    switch (e->kind) {
        case WE_NULL:
        case WE_INT:
        case WE_FLOAT:
        case WE_BOOL:
            return false;
        case WE_STRING:
            return true;
        case WE_THIS:
        case WE_SUPER:
            return true;
        case WE_VAR:
            return e->class_ref == NULL && e->builtin_class == 0;
        case WE_FIELD:
            return true;
        case WE_MEMBER:
            if (g && e->native_sym >= 0 && e->native_sym < g->nsym_nongc &&
                g->sym_nongc && g->sym_nongc[e->native_sym])
                return false;
            return true;
        case WE_ASSIGN:
        case WE_COMPOUND:
            return true;
        case WE_BINARY:
            return true;
        case WE_UNARY:
            return true;
        case WE_TERNARY:
            return wrn_may_ref_g(g, e->as.ternary.then_e) ||
                   wrn_may_ref_g(g, e->as.ternary.else_e);
        case WE_CALL:
            return e->call_kind != WCALL_PRINT && e->call_kind != WCALL_WRITE &&
                   e->call_kind != WCALL_PRINTALL && e->call_kind != WCALL_WRITEALL;
        case WE_LIST:
        case WE_MAP:
        case WE_INDEX:
        case WE_FN:
            return true;
    }
    return true;
}

static bool wrn_expr_safe_rhs(WrnCodegen *g, WExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case WE_NULL:
        case WE_INT:
        case WE_FLOAT:
        case WE_BOOL:
        case WE_STRING:
        case WE_THIS:
        case WE_VAR:
        case WE_FIELD:
            return true;
        case WE_MEMBER:
            if (g && e->native_sym >= 0 && e->native_sym < g->nsym_nongc &&
                g->sym_nongc && g->sym_nongc[e->native_sym])
                return wrn_expr_safe_rhs(g, e->as.member.obj);
            return false;
        default:
            return false;
    }
}

static int wrn_new_temp_kind(WrnCodegen *g, bool may_ref) {
    int id = g->temp_next++;
    if (id >= g->temp_may_cap) {
        int oldcap = g->temp_may_cap;
        int ncap = oldcap ? oldcap * 2 : 64;
        while (ncap <= id) ncap *= 2;
        unsigned char *p = (unsigned char *)realloc(g->temp_may_ref, (size_t)ncap);
        if (!p) cf_die(0, "wren-native: out of memory tracking temporaries");
        memset(p + oldcap, 0, (size_t)(ncap - oldcap));
        g->temp_may_ref = p;
        g->temp_may_cap = ncap;
    }
    if (may_ref) g->temp_may_ref[id] = 1;
    if (id + 1 > g->func_temp_max) g->func_temp_max = id + 1;
    return id;
}

static int wrn_new_temp_for(WrnCodegen *g, WExpr *e) {
    return wrn_new_temp_kind(g, wrn_may_ref_g(g, e));
}

static void wrn_temp_ref(WrnCodegen *g, int id) {
    mb_printf(g->out, "wrn_t%d", id);
}

static void wrn_begin_function(WrnCodegen *g) {
    /* Expression temporaries are function-local and dead after each
     * statement; recycle their slots to keep large functions compact. */
    g->temp_next = 0;
    g->func_temp_start = 0;
    g->func_temp_max = 0;
    if (g->temp_may_ref && g->temp_may_cap > 0)
        memset(g->temp_may_ref, 0, (size_t)g->temp_may_cap);
    g->nfunc_locals = 0;
}

static void wrn_add_func_local(WrnCodegen *g, WLocal *l) {
    for (int i = 0; i < g->nfunc_locals; i++) {
        if (g->func_locals[i]->id == l->id) return;
    }
    if (g->nfunc_locals == g->capfunc_locals) {
        int ncap = g->capfunc_locals ? g->capfunc_locals * 2 : 8;
        g->func_locals = (WLocal **)w_array_grow(g->arena, g->func_locals,
                                                 (size_t)g->nfunc_locals,
                                                 (size_t)ncap, sizeof(WLocal *));
        g->capfunc_locals = ncap;
    }
    g->func_locals[g->nfunc_locals++] = l;
}

static void wrn_emit_expr(WrnCodegen *g, WExpr *e);
static void wrn_emit_stmt(WrnCodegen *g, WStmt *st, int indent);
static bool wrn_try_emit_top_numeric_for(WrnCodegen *g, WStmt *st, int indent);

static void wrn_emit_scoped_stmt(WrnCodegen *g, WStmt *st, int indent) {
    int base = g->temp_next;
    wrn_emit_stmt(g, st, indent);
    g->temp_next = base;
}

static void wrn_emit_body_stmts(WrnCodegen *g, WStmt *body, int indent) {
    if (!body) return;
    if (body->kind == WS_BLOCK) {
        for (int i = 0; i < body->as.block.n; i++)
            wrn_emit_scoped_stmt(g, body->as.block.items[i], indent);
    } else {
        wrn_emit_scoped_stmt(g, body, indent);
    }
}

/* Emit `wrn_tN = <expr>` without enclosing parentheses and return N.  Callers
 * place it inside a comma expression so evaluation order is explicit. */
static int wrn_emit_temp_assign(WrnCodegen *g, WExpr *e) {
    int t = wrn_new_temp_for(g, e);
    mb_printf(g->out, "wrn_t%d = ", t);
    wrn_emit_expr(g, e);
    return t;
}

static void wrn_emit_expr(WrnCodegen *g, WExpr *e) {
    if (!e) {
        mb_puts(g->out, "wrn_null()");
        return;
    }
    switch (e->kind) {
        case WE_INT:
            mb_printf(g->out, "wrn_num((double)%lldLL)", e->as.ival);
            break;
        case WE_FLOAT: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) { buf[n++] = '.'; buf[n++] = '0'; buf[n] = '\0'; }
            }
            mb_printf(g->out, "wrn_num((double)%s)", buf);
            break;
        }
        case WE_BOOL:
            mb_printf(g->out, "wrn_bool(%d)", e->as.bval ? 1 : 0);
            break;
        case WE_STRING:
            mb_printf(g->out, "wrn_lit%d", wrn_lit_id(g, e->as.sval, e->slen));
            break;
        case WE_NULL:
            mb_puts(g->out, "wrn_null()");
            break;
        case WE_THIS:
            mb_puts(g->out, "self");
            break;
        case WE_VAR:
            if (e->upval_ref) {
                mb_printf(g->out, "wrn_upval_get(wrn_cl, %d)", e->upval_index);
            } else if (e->local) {
                if (e->local->native_captured && !e->local->is_global)
                    mb_printf(g->out, "wrn_cell_get(%s)", wrn_local_c(g, e->local));
                else
                    mb_puts(g->out, wrn_local_c(g, e->local));
            } else if (e->class_ref) {
                mb_printf(g->out, "wrn_class_val(&%s)", wrn_class_c(g, e->class_ref));
            } else if (e->builtin_class) {
                mb_printf(g->out, "wrn_class_val(&%s)", wrn_builtin_class_c(e->builtin_class));
            } else if (e->method) {
                mb_printf(g->out, "%s(self, 0, 0)", wrn_fn_c(g, e->method));
            } else if (e->native_sym >= 0) {
                int ic = wrn_next_ic(g, e->line, e->col);
                mb_printf(g->out, "wrn_call_ic(&wrn_ic_pool[%d], self, %d, 0, 0)",
                          ic, e->native_sym);
            } else {
                cf_die(0, "wren-native: internal error: unresolved variable");
            }
            break;
        case WE_SUPER:
            if (e->method) mb_printf(g->out, "%s(self, 0, 0)", wrn_fn_c(g, e->method));
            else mb_puts(g->out, "self");
            break;
        case WE_FIELD:
            if (e->static_field_owner)
                mb_puts(g->out, wrn_sfield_c(g, e->static_field_owner,
                                             e->static_field_slot));
            else
                mb_printf(g->out, "wrn_field_get(self, %d)", e->field->slot);
            break;
        case WE_FN: {
            WClosure *cl = e->as.fn;
            mb_printf(g->out, "wrn_fn_new(wrn_clfn_%d, ", cl->id);
            if (g->current_method || g->current_closure) mb_puts(g->out, "self");
            else mb_puts(g->out, "wrn_null()");
            mb_printf(g->out, ", %d, %d, ", cl->nparams, cl->nupvals);
            if (cl->nupvals == 0) {
                mb_puts(g->out, "0");
            } else {
                mb_puts(g->out, "(WrnCell *[]){");
                for (int i = 0; i < cl->nupvals; i++) {
                    WUpval *u = &cl->upvals[i];
                    if (i) mb_puts(g->out, ", ");
                    if (u->local)
                        mb_printf(g->out, "wrn_cell_ptr(%s)", wrn_local_c(g, u->local));
                    else
                        mb_printf(g->out, "wrn_cl->upvals[%d]", u->parent_index);
                }
                mb_putc(g->out, '}');
            }
            mb_putc(g->out, ')');
            break;
        }
        case WE_LIST: {
            int count = e->as.list.count;
            int *at = count ? (int *)malloc(sizeof(int) * (size_t)count) : NULL;
            if (count && !at) cf_die(0, "wren-native: out of memory emitting list literal");
            bool any = false;
            mb_putc(g->out, '(');
            for (int i = 0; i < count; i++) {
                if (any) mb_puts(g->out, ", ");
                at[i] = wrn_new_temp_for(g, e->as.list.items[i]);
                mb_printf(g->out, "wrn_t%d = ", at[i]);
                wrn_emit_expr(g, e->as.list.items[i]);
                any = true;
            }
            if (any) mb_puts(g->out, ", ");
            mb_printf(g->out, "wrn_list_new(%d, ", count);
            if (count == 0) {
                mb_puts(g->out, "0");
            } else {
                mb_puts(g->out, "(WrnVal[]){");
                for (int i = 0; i < count; i++) {
                    if (i) mb_puts(g->out, ", ");
                    wrn_temp_ref(g, at[i]);
                }
                mb_putc(g->out, '}');
            }
            mb_puts(g->out, "))");
            free(at);
            break;
        }
        case WE_MAP: {
            int count = e->as.map.count;
            int *kt = count ? (int *)malloc(sizeof(int) * (size_t)count) : NULL;
            int *vt = count ? (int *)malloc(sizeof(int) * (size_t)count) : NULL;
            if (count && (!kt || !vt)) cf_die(0, "wren-native: out of memory emitting map literal");
            bool any = false;
            mb_putc(g->out, '(');
            for (int i = 0; i < count; i++) {
                if (any) mb_puts(g->out, ", ");
                kt[i] = wrn_new_temp_for(g, e->as.map.keys[i]);
                mb_printf(g->out, "wrn_t%d = ", kt[i]);
                wrn_emit_expr(g, e->as.map.keys[i]);
                mb_puts(g->out, ", ");
                vt[i] = wrn_new_temp_for(g, e->as.map.vals[i]);
                mb_printf(g->out, "wrn_t%d = ", vt[i]);
                wrn_emit_expr(g, e->as.map.vals[i]);
                any = true;
            }
            if (any) mb_puts(g->out, ", ");
            mb_printf(g->out, "wrn_map_new(%d, ", count);
            if (count == 0) {
                mb_puts(g->out, "0, 0");
            } else {
                mb_puts(g->out, "(WrnVal[]){");
                for (int i = 0; i < count; i++) {
                    if (i) mb_puts(g->out, ", ");
                    wrn_temp_ref(g, kt[i]);
                }
                mb_puts(g->out, "}, (WrnVal[]){");
                for (int i = 0; i < count; i++) {
                    if (i) mb_puts(g->out, ", ");
                    wrn_temp_ref(g, vt[i]);
                }
                mb_putc(g->out, '}');
            }
            mb_puts(g->out, "))");
            free(kt);
            free(vt);
            break;
        }
        case WE_INDEX: {
            int n = e->as.index.nindices;
            if (n > 64) w_error(e->line, e->col, "too many subscript arguments");
            mb_putc(g->out, '(');
            int ot = wrn_new_temp_for(g, e->as.index.obj);
            mb_printf(g->out, "wrn_t%d = ", ot);
            wrn_emit_expr(g, e->as.index.obj);
            int it[64];
            for (int i = 0; i < n; i++) {
                mb_puts(g->out, ", ");
                it[i] = wrn_new_temp_for(g, e->as.index.indices[i]);
                mb_printf(g->out, "wrn_t%d = ", it[i]);
                wrn_emit_expr(g, e->as.index.indices[i]);
            }
            mb_printf(g->out, ", wrn_index_get(wrn_t%d, %d, (WrnVal[]){", ot, n);
            for (int i = 0; i < n; i++) {
                if (i) mb_puts(g->out, ", ");
                wrn_temp_ref(g, it[i]);
            }
            mb_printf(g->out, "}, %d))", e->native_sym);
            break;
        }
        case WE_ASSIGN:
        case WE_COMPOUND: {
            WExpr *target = e->as.assign.target;
            bool compound = e->kind == WE_COMPOUND;
            WBinOp op = e->as.assign.op;
            if (target->kind == WE_INDEX) {
                int n = target->as.index.nindices;
                if (n > 64) w_error(target->line, target->col, "too many subscript arguments");
                mb_putc(g->out, '(');
                int ot = wrn_new_temp_for(g, target->as.index.obj);
                mb_printf(g->out, "wrn_t%d = ", ot);
                wrn_emit_expr(g, target->as.index.obj);
                int it[64];
                for (int i = 0; i < n; i++) {
                    mb_puts(g->out, ", ");
                    it[i] = wrn_new_temp_for(g, target->as.index.indices[i]);
                    mb_printf(g->out, "wrn_t%d = ", it[i]);
                    wrn_emit_expr(g, target->as.index.indices[i]);
                }
                mb_puts(g->out, ", ");
                int vt = wrn_emit_temp_assign(g, e->as.assign.value);
                mb_printf(g->out, ", wrn_index_set(wrn_t%d, %d, (WrnVal[]){", ot, n);
                for (int i = 0; i < n; i++) {
                    if (i) mb_puts(g->out, ", ");
                    wrn_temp_ref(g, it[i]);
                }
                mb_printf(g->out, "}, wrn_t%d, %d))", vt, target->native_sym);
                break;
            }
            if (target->kind == WE_MEMBER) {
                if (target->receiver) {
                    mb_putc(g->out, '(');
                    int rt = wrn_new_temp_for(g, target->receiver);
                    mb_printf(g->out, "wrn_t%d = ", rt);
                    wrn_emit_expr(g, target->receiver);
                    mb_puts(g->out, ", ");
                    int vt = wrn_emit_temp_assign(g, e->as.assign.value);
                    int ic = wrn_next_ic(g, e->line, e->col);
                    mb_printf(g->out, ", wrn_call_ic(&wrn_ic_pool[%d], wrn_t%d, %d, 1, (WrnVal[]){wrn_t%d}))",
                              ic, rt, target->native_sym, vt);
                } else {
                    mb_putc(g->out, '(');
                    int vt = wrn_emit_temp_assign(g, e->as.assign.value);
                    int ic = wrn_next_ic(g, e->line, e->col);
                    mb_printf(g->out, ", wrn_call_ic(&wrn_ic_pool[%d], self, %d, 1, (WrnVal[]){wrn_t%d}))",
                              ic, target->native_sym, vt);
                }
                break;
            }
            if (!compound && target->kind == WE_VAR && !target->upval_ref &&
                target->local &&
                !(target->local->native_captured && !target->local->is_global)) {
                mb_putc(g->out, '(');
                mb_printf(g->out, "%s = ", wrn_local_c(g, target->local));
                wrn_emit_expr(g, e->as.assign.value);
                mb_putc(g->out, ')');
                break;
            }
            mb_putc(g->out, '(');
            int vt = wrn_emit_temp_assign(g, e->as.assign.value);
            mb_puts(g->out, ", ");
            if (target->kind == WE_VAR && target->upval_ref) {
                if (compound)
                    mb_printf(g->out, "wrn_upval_set(wrn_cl, %d, %s(wrn_upval_get(wrn_cl, %d), ",
                              target->upval_index, wrn_binop_fn(op),
                              target->upval_index);
                else
                    mb_printf(g->out, "wrn_upval_set(wrn_cl, %d, ",
                              target->upval_index);
                wrn_temp_ref(g, vt);
                if (compound) mb_putc(g->out, ')');
                mb_putc(g->out, ')');
            } else if (target->kind == WE_VAR) {
                const char *name = wrn_local_c(g, target->local);
                if (target->local->native_captured && !target->local->is_global) {
                    if (compound)
                        mb_printf(g->out, "wrn_cell_set(%s, %s(wrn_cell_get(%s), ",
                                  name, wrn_binop_fn(op), name);
                    else
                        mb_printf(g->out, "wrn_cell_set(%s, ", name);
                    wrn_temp_ref(g, vt);
                    if (compound) mb_putc(g->out, ')');
                    mb_putc(g->out, ')');
                } else {
                    mb_printf(g->out, "%s = ", name);
                    if (compound) {
                        mb_printf(g->out, "%s(%s, ", wrn_binop_fn(op), name);
                        wrn_temp_ref(g, vt);
                        mb_putc(g->out, ')');
                    } else {
                        wrn_temp_ref(g, vt);
                    }
                }
            } else if (target->static_field_owner) {
                const char *sf = wrn_sfield_c(g, target->static_field_owner,
                                              target->static_field_slot);
                mb_printf(g->out, "(%s = ", sf);
                if (compound) {
                    mb_printf(g->out, "%s(%s, ", wrn_binop_fn(op), sf);
                    wrn_temp_ref(g, vt);
                    mb_putc(g->out, ')');
                } else {
                    wrn_temp_ref(g, vt);
                }
                mb_putc(g->out, ')');
            } else {
                mb_printf(g->out, "wrn_field_set(self, %d, ", target->field->slot);
                if (compound) {
                    mb_printf(g->out, "%s(wrn_field_get(self, %d), ",
                              wrn_binop_fn(op), target->field->slot);
                    wrn_temp_ref(g, vt);
                    mb_putc(g->out, ')');
                } else {
                    wrn_temp_ref(g, vt);
                }
                mb_putc(g->out, ')');
            }
            mb_putc(g->out, ')');
            break;
        }
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if (op == WB_AND || op == WB_OR) {
                int lt = wrn_new_temp_for(g, e->as.binary.left);
                int rt = wrn_new_temp_for(g, e->as.binary.right);
                mb_putc(g->out, '(');
                mb_printf(g->out, "wrn_t%d = ", lt);
                wrn_emit_expr(g, e->as.binary.left);
                if (op == WB_AND) {
                    mb_printf(g->out, ", wrn_truthy(wrn_t%d) ? ", lt);
                    mb_printf(g->out, "(wrn_t%d = ", rt);
                    wrn_emit_expr(g, e->as.binary.right);
                    mb_printf(g->out, ", wrn_t%d) : wrn_t%d)", rt, lt);
                } else {
                    mb_printf(g->out, ", wrn_truthy(wrn_t%d) ? wrn_t%d : ", lt, lt);
                    mb_printf(g->out, "(wrn_t%d = ", rt);
                    wrn_emit_expr(g, e->as.binary.right);
                    mb_printf(g->out, ", wrn_t%d))", rt);
                }
            } else {
                bool left_direct = !wrn_may_ref_g(g, e->as.binary.left) ||
                                   wrn_expr_safe_rhs(g, e->as.binary.right);
                mb_putc(g->out, '(');
                if (left_direct) {
                    mb_printf(g->out, "%s(", wrn_binop_fn(op));
                    wrn_emit_expr(g, e->as.binary.left);
                    mb_puts(g->out, ", ");
                    wrn_emit_expr(g, e->as.binary.right);
                    mb_putc(g->out, ')');
                } else {
                    int lt = wrn_new_temp_for(g, e->as.binary.left);
                    int rt = wrn_new_temp_for(g, e->as.binary.right);
                    mb_printf(g->out, "wrn_t%d = ", lt);
                    wrn_emit_expr(g, e->as.binary.left);
                    mb_printf(g->out, ", wrn_t%d = ", rt);
                    wrn_emit_expr(g, e->as.binary.right);
                    mb_printf(g->out, ", %s(wrn_t%d, wrn_t%d))",
                              wrn_binop_fn(op), lt, rt);
                }
                if (left_direct) mb_putc(g->out, ')');
            }
            break;
        }
        case WE_UNARY: {
            mb_putc(g->out, '(');
            int ot = wrn_emit_temp_assign(g, e->as.unary.operand);
            mb_puts(g->out, ", ");
            mb_puts(g->out, e->as.unary.op == WU_NEG ? "wrn_neg(" :
                             e->as.unary.op == WU_BITNOT ? "wrn_bitnot(" : "wrn_not(");
            wrn_temp_ref(g, ot);
            mb_puts(g->out, "))");
            break;
        }
        case WE_TERNARY: {
            mb_putc(g->out, '(');
            int ct = wrn_emit_temp_assign(g, e->as.ternary.cond);
            mb_printf(g->out, ", wrn_truthy(wrn_t%d) ? (", ct);
            wrn_emit_expr(g, e->as.ternary.then_e);
            mb_putc(g->out, ')');
            mb_puts(g->out, " : (");
            wrn_emit_expr(g, e->as.ternary.else_e);
            mb_puts(g->out, "))");
            break;
        }
        case WE_MEMBER: {
            if (e->call_kind == WCALL_SUPER && !e->method) {
                if (e->native_sym == g->info->tostring_sym) {
                    mb_puts(g->out, "wrn_default_tostring(self)");
                } else {
                    const char *pname = (g->current_class && g->current_class->parent)
                                            ? g->current_class->parent->name : "Object";
                    mb_puts(g->out, "wrn_missing_method_named(");
                    wrn_c_string(g, pname);
                    mb_printf(g->out, ", %d)", e->native_sym);
                }
                break;
            }
            if (wrn_direct_receiver(e->receiver)) {
                if (e->method) {
                    mb_puts(g->out, "(");
                    mb_printf(g->out, "%s(", wrn_fn_c(g, e->method));
                    wrn_emit_expr(g, e->receiver);
                    mb_puts(g->out, ", 0, 0))");
                } else {
                    int ic = wrn_next_ic(g, e->line, e->col);
                    mb_printf(g->out, "(wrn_call_ic(&wrn_ic_pool[%d], ", ic);
                    wrn_emit_expr(g, e->receiver);
                    mb_printf(g->out, ", %d, 0, 0))", e->native_sym);
                }
                break;
            }
            mb_putc(g->out, '(');
            int rt = wrn_emit_temp_assign(g, e->receiver);
            if (e->method) {
                mb_printf(g->out, ", %s(wrn_t%d, 0, 0))",
                          wrn_fn_c(g, e->method), rt);
            } else {
                int ic = wrn_next_ic(g, e->line, e->col);
                mb_printf(g->out, ", wrn_call_ic(&wrn_ic_pool[%d], wrn_t%d, %d, 0, 0))",
                          ic, rt, e->native_sym);
            }
            break;
        }
        case WE_CALL:
            if (e->call_kind == WCALL_FN_NEW) {
                mb_puts(g->out, "wrn_fn_as(");
                wrn_emit_expr(g, e->as.call.args[0]);
                mb_putc(g->out, ')');
                break;
            }
            if (e->call_kind == WCALL_FIBER_NEW) {
                mb_putc(g->out, '(');
                int at = wrn_new_temp_for(g, e->as.call.args[0]);
                mb_printf(g->out, "wrn_t%d = ", at);
                wrn_emit_expr(g, e->as.call.args[0]);
                mb_printf(g->out, ", wrn_fiber_new(wrn_t%d))", at);
                break;
            }
            if (e->call_kind == WCALL_FIBER_YIELD) {
                if (e->as.call.nargs == 0) {
                    mb_puts(g->out, "wrn_fiber_yield(wrn_null())");
                } else {
                    mb_putc(g->out, '(');
                    int at = wrn_emit_temp_assign(g, e->as.call.args[0]);
                    mb_printf(g->out, ", wrn_fiber_yield(wrn_t%d))", at);
                }
                break;
            }
            if (e->call_kind == WCALL_FIBER_ABORT) {
                mb_putc(g->out, '(');
                int at = wrn_emit_temp_assign(g, e->as.call.args[0]);
                mb_printf(g->out, ", wrn_fiber_abort(wrn_t%d))", at);
                break;
            }
            if (e->call_kind == WCALL_GC) {
                mb_puts(g->out, "wrn_gc_run()");
                break;
            }
            if (e->call_kind == WCALL_PRINTALL || e->call_kind == WCALL_WRITEALL) {
                int nl = e->call_kind == WCALL_PRINTALL ? 1 : 0;
                mb_putc(g->out, '(');
                int at = wrn_emit_temp_assign(g, e->as.call.args[0]);
                mb_printf(g->out, ", wrn_print_all(wrn_t%d, %d))", at, nl);
                break;
            }
            if (e->call_kind == WCALL_PRINT || e->call_kind == WCALL_WRITE) {
                int nl = e->call_kind == WCALL_PRINT ? 1 : 0;
                if (e->as.call.nargs == 0) {
                    mb_printf(g->out, "wrn_print0(%d)", nl);
                } else {
                    mb_putc(g->out, '(');
                    int at = wrn_emit_temp_assign(g, e->as.call.args[0]);
                    mb_printf(g->out, ", wrn_print(wrn_t%d, %d))", at, nl);
                }
                break;
            }
            if (e->call_kind == WCALL_SUPER && e->method &&
                e->method->kind == WM_CTOR) {
                if (e->as.call.nargs == 0) {
                    mb_printf(g->out, "%s(self, 0, 0)", wrn_init_c(g, e->method));
                } else {
                    int at[64];
                    mb_putc(g->out, '(');
                    for (int i = 0; i < e->as.call.nargs; i++) {
                        if (i) mb_puts(g->out, ", ");
                        at[i] = wrn_new_temp_for(g, e->as.call.args[i]);
                        mb_printf(g->out, "wrn_t%d = ", at[i]);
                        wrn_emit_expr(g, e->as.call.args[i]);
                    }
                    mb_puts(g->out, ", ");
                    mb_printf(g->out, "%s(self, %d, (WrnVal[]){",
                              wrn_init_c(g, e->method), e->as.call.nargs);
                    for (int i = 0; i < e->as.call.nargs; i++) {
                        if (i) mb_puts(g->out, ", ");
                        wrn_temp_ref(g, at[i]);
                    }
                    mb_puts(g->out, "}))");
                }
                break;
            }
            if (e->call_kind == WCALL_SUPER && !e->method) {
                const char *pname = (g->current_class && g->current_class->parent)
                                        ? g->current_class->parent->name : "Object";
                if (e->as.call.nargs == 0) {
                    mb_puts(g->out, "wrn_missing_method_named(");
                    wrn_c_string(g, pname);
                    mb_printf(g->out, ", %d)", e->native_sym);
                } else {
                    mb_putc(g->out, '(');
                    for (int i = 0; i < e->as.call.nargs; i++) {
                        int at = wrn_new_temp_for(g, e->as.call.args[i]);
                        mb_printf(g->out, "wrn_t%d = ", at);
                        wrn_emit_expr(g, e->as.call.args[i]);
                        mb_puts(g->out, ", ");
                    }
                    mb_puts(g->out, "wrn_missing_method_named(");
                    wrn_c_string(g, pname);
                    mb_printf(g->out, ", %d))", e->native_sym);
                }
                break;
            }
            {
                int ic = wrn_next_ic(g, e->line, e->col);
                int rt = -1;
                int at[64];
                bool direct_recv = e->as.call.nargs == 0 &&
                                   wrn_direct_receiver(e->receiver);
                mb_putc(g->out, '(');
                bool any = false;
                if (e->receiver && !direct_recv) {
                    rt = wrn_new_temp_for(g, e->receiver);
                    mb_printf(g->out, "wrn_t%d = ", rt);
                    wrn_emit_expr(g, e->receiver);
                    any = true;
                }
                for (int i = 0; i < e->as.call.nargs; i++) {
                    if (any) mb_puts(g->out, ", ");
                    at[i] = wrn_new_temp_for(g, e->as.call.args[i]);
                    mb_printf(g->out, "wrn_t%d = ", at[i]);
                    wrn_emit_expr(g, e->as.call.args[i]);
                    any = true;
                }
                if (any) mb_puts(g->out, ", ");
                if (e->method) {
                    mb_printf(g->out, "%s(", wrn_fn_c(g, e->method));
                } else {
                    mb_printf(g->out, "wrn_call_ic(&wrn_ic_pool[%d], ", ic);
                }
                if (rt >= 0) mb_printf(g->out, "wrn_t%d", rt);
                else if (direct_recv) wrn_emit_expr(g, e->receiver);
                else mb_puts(g->out, "self");
                if (e->method)
                    mb_printf(g->out, ", %d, ", e->as.call.nargs);
                else
                    mb_printf(g->out, ", %d, %d, ", e->native_sym, e->as.call.nargs);
                if (e->as.call.nargs == 0) {
                    mb_puts(g->out, "0");
                } else {
                    mb_puts(g->out, "(WrnVal[]){");
                    for (int i = 0; i < e->as.call.nargs; i++) {
                        if (i) mb_puts(g->out, ", ");
                        wrn_temp_ref(g, at[i]);
                    }
                    mb_putc(g->out, '}');
                }
                mb_puts(g->out, "))");
            }
            break;
    }
}

static bool wrn_optional_module(WrnCodegen *g) {
    return g->current_module && g->current_module->name &&
           (strcmp(g->current_module->name, "random") == 0 ||
            strcmp(g->current_module->name, "meta") == 0);
}

static bool wrn_expr_is_pure_literal(WExpr *e) {
    if (!e) return false;
    return e->kind == WE_INT || e->kind == WE_FLOAT || e->kind == WE_BOOL ||
           e->kind == WE_NULL || e->kind == WE_STRING;
}

static void wrn_emit_stmt(WrnCodegen *g, WStmt *st, int indent) {
    if (st->kind == WS_EXPR && wrn_expr_is_pure_literal(st->as.expr.expr))
        return;
    if (st->line > 0 && st->kind != WS_BLOCK && !wrn_optional_module(g)) {
        wrn_indent(g, indent);
        mb_printf(g->out, "wrn_err_line = %d;\n", st->line);
    }
    switch (st->kind) {
        case WS_CLASS: {
            WClass *c = st->as.cls;
            if (g->current_module && c && (c->native_export || c->native_local)) {
                char msg[512];
                if (c->native_parent_nonclass) {
                    snprintf(msg, sizeof(msg),
                             "Class '%s' cannot inherit from a non-class object.", c->name);
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_fail(");
                    wrn_c_string(g, msg);
                    mb_puts(g->out, ");\n");
                    return;
                }
                if (c->native_parent_builtin) {
                    snprintf(msg, sizeof(msg),
                             "Class '%s' cannot inherit from built-in class '%s'.",
                             c->name, c->parent_name ? c->parent_name : "Object");
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_fail(");
                    wrn_c_string(g, msg);
                    mb_puts(g->out, ");\n");
                    return;
                }
                if (c->native_parent_slot) {
                    const char *slot = wrn_local_c(g, c->native_parent_slot);
                    wrn_indent(g, indent);
                    mb_printf(g->out, "wrn_check_super(%s, ", slot);
                    wrn_c_string(g, c->name);
                    if (c->parent)
                        mb_printf(g->out, ", &%s);\n", wrn_class_c(g, c->parent));
                    else
                        mb_puts(g->out, ", 0);\n");
                }
                if (c->native_kind == 0 && c->parent && c->native_total_fields > 255) {
                    snprintf(msg, sizeof(msg),
                             "Class '%s' may not have more than 255 fields, including inherited ones.",
                             c->name);
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_fail(");
                    wrn_c_string(g, msg);
                    mb_puts(g->out, ");\n");
                    return;
                }
                if (c->is_foreign && c->parent && c->parent->native_total_fields > 0) {
                    snprintf(msg, sizeof(msg),
                             "Foreign class '%s' may not inherit from a class with fields.",
                             c->name);
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_fail(");
                    wrn_c_string(g, msg);
                    mb_puts(g->out, ");\n");
                    return;
                }
                if (c->native_kind == 0) {
                    for (int mi = 0; mi < c->nmethods; mi++) {
                        WMethod *m = &c->methods[mi];
                        if (!m->is_foreign) continue;
                        snprintf(msg, sizeof(msg),
                                 "Could not find foreign method '%s' for class %s in module '%s'.",
                                 m->name, c->name,
                                 g->current_module->name ? g->current_module->name : "");
                        wrn_indent(g, indent);
                        mb_puts(g->out, "wrn_fail_at(");
                        wrn_c_string(g, msg);
                        mb_printf(g->out, ", %d);\n", m->line);
                        return;
                    }
                }
                if (c->native_attrs_local) {
                    int st = -1, mt = -1;
                    if (c->native_attrs_self)
                        st = wrn_new_temp_for(g, c->native_attrs_self);
                    if (c->native_attrs_methods)
                        mt = wrn_new_temp_for(g, c->native_attrs_methods);
                    wrn_indent(g, indent);
                    mb_printf(g->out, "%s = (",
                              wrn_local_c(g, c->native_attrs_local));
                    if (st >= 0) {
                        mb_printf(g->out, "wrn_t%d = ", st);
                        wrn_emit_expr(g, c->native_attrs_self);
                        mb_puts(g->out, ", ");
                    }
                    if (mt >= 0) {
                        mb_printf(g->out, "wrn_t%d = ", mt);
                        wrn_emit_expr(g, c->native_attrs_methods);
                        mb_puts(g->out, ", ");
                    }
                    mb_puts(g->out, "wrn_attrs_new(");
                    if (st >= 0) mb_printf(g->out, "wrn_t%d", st);
                    else mb_puts(g->out, "wrn_null()");
                    mb_puts(g->out, ", ");
                    if (mt >= 0) mb_printf(g->out, "wrn_t%d", mt);
                    else mb_puts(g->out, "wrn_null()");
                    mb_puts(g->out, "));\n");
                }
                if (c->native_local) {
                    wrn_add_func_local(g, c->native_local);
                    if (c->native_local->native_captured) {
                        int vt = wrn_new_temp_kind(g, 1);
                        wrn_indent(g, indent);
                        mb_printf(g->out, "wrn_t%d = wrn_class_val(&%s);\n",
                                  vt, wrn_class_c(g, c));
                        wrn_indent(g, indent);
                        mb_printf(g->out, "%s = wrn_cell_new(wrn_t%d);\n",
                                  wrn_local_c(g, c->native_local), vt);
                    } else {
                        wrn_indent(g, indent);
                        mb_printf(g->out, "%s = wrn_class_val(&%s);\n",
                                  wrn_local_c(g, c->native_local), wrn_class_c(g, c));
                    }
                } else {
                    wrn_indent(g, indent);
                    mb_printf(g->out, "%s = wrn_class_val(&%s);\n",
                              wrn_local_c(g, c->native_export), wrn_class_c(g, c));
                }
            }
            return;
        }
        case WS_IMPORT: {
            if (!g->current_module || !st->as.import.native_dep) return;
            WModule *dep = st->as.import.native_dep;
            if (dep->native_load_failed || dep->native_compile_failed) {
                char msg[512];
                snprintf(msg, sizeof(msg),
                         dep->native_load_failed ? "Could not load module '%s'."
                                                 : "Could not compile module '%s'.",
                         dep->name ? dep->name : "");
                wrn_indent(g, indent);
                mb_puts(g->out, "wrn_fail(");
                wrn_c_string(g, msg);
                mb_puts(g->out, ");\n");
                return;
            }
            int id = dep->native_id;
            wrn_indent(g, indent);
            mb_printf(g->out, "if (wrn_mod_state_%d == 0) {\n", id);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "wrn_mod_state_%d = 1;\n", id);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "wrn_mod_init_%d();\n", id);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "wrn_mod_state_%d = 2;\n", id);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            if (st->as.import.nested) {
                for (int k = 0; k < st->as.import.nnames; k++) {
                    WImportName *nm = &st->as.import.names[k];
                    if (!nm->local) continue;
                    wrn_add_func_local(g, nm->local);
                    if (nm->source_local) {
                        if (nm->local->native_captured) {
                            int vt = wrn_new_temp_kind(g, 1);
                            wrn_indent(g, indent);
                            mb_printf(g->out, "wrn_t%d = %s;\n", vt,
                                      wrn_local_c(g, nm->source_local));
                            wrn_indent(g, indent);
                            mb_printf(g->out, "%s = wrn_cell_new(wrn_t%d);\n",
                                      wrn_local_c(g, nm->local), vt);
                        } else {
                            wrn_indent(g, indent);
                            mb_printf(g->out, "%s = %s;\n",
                                      wrn_local_c(g, nm->local),
                                      wrn_local_c(g, nm->source_local));
                        }
                    } else {
                        char msg[512];
                        snprintf(msg, sizeof(msg),
                                 "Could not find a variable named '%s' in module '%s'.",
                                 nm->source_name ? nm->source_name : "",
                                 dep->name ? dep->name : "");
                        wrn_indent(g, indent);
                        mb_puts(g->out, "wrn_fail(");
                        wrn_c_string(g, msg);
                        mb_puts(g->out, ");\n");
                    }
                }
                return;
            }
            for (int k = 0; k < st->as.import.nnames; k++) {
                int idx = st->as.import.names[k].native_import_index;
                if (idx < 0 || idx >= g->current_module->nimports) continue;
                WImport *imp = &g->current_module->imports[idx];
                if (!imp->local) continue;
                wrn_indent(g, indent);
                if (imp->source_local) {
                    mb_printf(g->out, "%s = %s;\n",
                              wrn_local_c(g, imp->local),
                              wrn_local_c(g, imp->source_local));
                } else {
                    char msg[512];
                    snprintf(msg, sizeof(msg),
                             "Could not find a variable named '%s' in module '%s'.",
                             imp->source_name ? imp->source_name : "",
                             dep->name ? dep->name : "");
                    mb_puts(g->out, "wrn_fail(");
                    wrn_c_string(g, msg);
                    mb_puts(g->out, ");\n");
                }
            }
            return;
        }
        case WS_BLOCK:
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            for (int i = 0; i < st->as.block.n; i++)
                wrn_emit_scoped_stmt(g, st->as.block.items[i], indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            if (!l->is_global && l->native_captured) {
                wrn_add_func_local(g, l);
                int vt = wrn_new_temp_for(g, st->as.var.init);
                wrn_indent(g, indent);
                mb_printf(g->out, "wrn_t%d = ", vt);
                wrn_emit_expr(g, st->as.var.init);
                mb_puts(g->out, ";\n");
                wrn_indent(g, indent);
                mb_printf(g->out, "%s = wrn_cell_new(wrn_t%d);\n",
                          wrn_local_c(g, l), vt);
                return;
            }
            wrn_indent(g, indent);
            if (l->is_global) {
                mb_printf(g->out, "%s = ", wrn_local_c(g, l));
            } else {
                wrn_add_func_local(g, l);
                mb_printf(g->out, "%s = ", wrn_local_c(g, l));
            }
            wrn_emit_expr(g, st->as.var.init);
            mb_puts(g->out, ";\n");
            return;
        }
        case WS_EXPR:
            wrn_indent(g, indent);
            wrn_emit_expr(g, st->as.expr.expr);
            mb_puts(g->out, ";\n");
            return;
        case WS_IF:
            wrn_indent(g, indent);
            mb_puts(g->out, "if ((");
            {
                int ct = wrn_emit_temp_assign(g, st->as.ifs.cond);
                mb_printf(g->out, ", wrn_truthy(wrn_t%d))) {\n", ct);
            }
            wrn_emit_body_stmts(g, st->as.ifs.then_s, indent + 1);
            wrn_indent(g, indent);
            if (st->as.ifs.else_s) {
                mb_puts(g->out, "} else {\n");
                wrn_emit_body_stmts(g, st->as.ifs.else_s, indent + 1);
                wrn_indent(g, indent);
            }
            mb_puts(g->out, "}\n");
            return;
        case WS_WHILE:
            wrn_indent(g, indent);
            mb_puts(g->out, "while ((");
            {
                int ct = wrn_emit_temp_assign(g, st->as.whiles.cond);
                mb_printf(g->out, ", wrn_truthy(wrn_t%d))) {\n", ct);
            }
            wrn_emit_body_stmts(g, st->as.whiles.body, indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_FOR: {
            if (!g->current_method && !g->current_closure &&
                !g->suppress_top_fast &&
                wrn_try_emit_top_numeric_for(g, st, indent))
                return;
            int tid = g->tmp_next++;
            wrn_add_func_local(g, st->as.fors.local);
            if (st->as.fors.collection) {
                int it = wrn_new_temp_for(g, st->as.fors.iterable);
                wrn_indent(g, indent);
                mb_puts(g->out, "{\n");
                wrn_indent(g, indent + 1);
                mb_printf(g->out, "wrn_t%d = ", it);
                wrn_emit_expr(g, st->as.fors.iterable);
                mb_puts(g->out, ";\n");
                wrn_indent(g, indent + 1);
                mb_printf(g->out, "WrnVal wrn_it%d = wrn_null();\n", tid);
                wrn_indent(g, indent + 1);
                mb_puts(g->out, "for (;;) {\n");
                wrn_indent(g, indent + 2);
                mb_printf(g->out, "wrn_it%d = wrn_iterate_fast(wrn_t%d, wrn_it%d);\n", tid, it, tid);
                wrn_indent(g, indent + 2);
                mb_printf(g->out, "if (!wrn_truthy(wrn_it%d)) break;\n", tid);
                wrn_indent(g, indent + 2);
                if (st->as.fors.local->native_captured)
                    mb_printf(g->out, "%s = wrn_cell_new(wrn_iterator_value_fast(wrn_t%d, wrn_it%d));\n",
                              wrn_local_c(g, st->as.fors.local), it, tid);
                else
                    mb_printf(g->out, "%s = wrn_iterator_value_fast(wrn_t%d, wrn_it%d);\n",
                              wrn_local_c(g, st->as.fors.local), it, tid);
                wrn_emit_body_stmts(g, st->as.fors.body, indent + 2);
                wrn_indent(g, indent + 1);
                mb_puts(g->out, "}\n");
                wrn_indent(g, indent);
                mb_puts(g->out, "}\n");
                return;
            }
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_indent(g, indent + 1);
            int stt = wrn_new_temp_for(g, st->as.fors.start);
            mb_printf(g->out, "wrn_t%d = ", stt);
            wrn_emit_expr(g, st->as.fors.start);
            mb_puts(g->out, ";\n");
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "double wrn_fs");
            mb_printf(g->out, "%d = wrn_as_num(wrn_t%d);\n", tid, stt);
            wrn_indent(g, indent + 1);
            int ent = wrn_new_temp_for(g, st->as.fors.end);
            mb_printf(g->out, "wrn_t%d = ", ent);
            wrn_emit_expr(g, st->as.fors.end);
            mb_puts(g->out, ";\n");
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "double wrn_fe");
            mb_printf(g->out, "%d = wrn_as_num(wrn_t%d);\n", tid, ent);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fd%d = wrn_fs%d <= wrn_fe%d ? 1.0 : -1.0;\n",
                      tid, tid, tid);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "for (double wrn_fi%d = wrn_fs%d; (wrn_fd%d > 0.0 ? (wrn_fi%d %s wrn_fe%d) : (wrn_fi%d %s wrn_fe%d)); wrn_fi%d += wrn_fd%d) {\n",
                      tid, tid, tid, tid, st->as.fors.exclusive ? "<" : "<=", tid,
                      tid, st->as.fors.exclusive ? ">" : ">=", tid, tid, tid);
            wrn_indent(g, indent + 2);
            if (st->as.fors.local->native_captured)
                mb_printf(g->out, "%s = wrn_cell_new(wrn_num(wrn_fi%d));\n",
                          wrn_local_c(g, st->as.fors.local), tid);
            else
                mb_printf(g->out, "%s = wrn_num(wrn_fi%d);\n",
                          wrn_local_c(g, st->as.fors.local), tid);
            wrn_emit_body_stmts(g, st->as.fors.body, indent + 2);
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "}\n");
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_BREAK:
            wrn_indent(g, indent);
            mb_puts(g->out, "break;\n");
            return;
        case WS_CONTINUE:
            wrn_indent(g, indent);
            mb_puts(g->out, "continue;\n");
            return;
        case WS_RETURN:
            if (g->in_module_init) {
                if (st->as.ret) {
                    wrn_indent(g, indent);
                    mb_puts(g->out, "(void)(");
                    wrn_emit_expr(g, st->as.ret);
                    mb_puts(g->out, ");\n");
                }
                if (g->feat_vm && g->emit_vm_track) {
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_vm_mod_leave();\n");
                }
                if (g->current_needs_roots) {
                    wrn_indent(g, indent);
                    mb_puts(g->out, "wrn_root_pop_to(wrn_gc_base);\n");
                }
                wrn_indent(g, indent);
                mb_puts(g->out, "return;\n");
                return;
            }
            wrn_indent(g, indent);
            mb_puts(g->out, "wrn_ret = ");
            if (!g->current_closure && g->current_method &&
                g->current_method->kind == WM_CTOR)
                mb_puts(g->out, "self");
            else if (!st->as.ret)
                mb_puts(g->out, "wrn_null()");
            else
                wrn_emit_expr(g, st->as.ret);
            mb_puts(g->out, ";\n");
            if (g->feat_vm && g->emit_vm_track) {
                wrn_indent(g, indent);
                mb_puts(g->out, "wrn_vm_mod_leave();\n");
            }
            if (g->current_needs_roots) {
                wrn_indent(g, indent);
                mb_puts(g->out, "wrn_root_pop_to(wrn_gc_base);\n");
            }
            wrn_indent(g, indent);
            mb_puts(g->out, "return wrn_ret;\n");
            return;
    }
}

static int wrn_static_prim(WExpr *e);

static bool wrn_nongc_clean_expr(WExpr *e) {
    int p = wrn_static_prim(e);
    return p == 1 || p == 2 || p == 3;
}

static void wrn_nongc_expr(WExpr *e);
static void wrn_nongc_stmt(WStmt *st);

static void wrn_nongc_expr(WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_ASSIGN:
        case WE_COMPOUND: {
            WExpr *t = e->as.assign.target;
            if (t && t->kind == WE_VAR && t->local) {
                if (e->kind == WE_COMPOUND || !wrn_nongc_clean_expr(e->as.assign.value))
                    t->local->native_nongc = false;
            } else if (t) {
                wrn_nongc_expr(t);
            }
            wrn_nongc_expr(e->as.assign.value);
            return;
        }
        case WE_BINARY:
            wrn_nongc_expr(e->as.binary.left);
            wrn_nongc_expr(e->as.binary.right);
            return;
        case WE_UNARY:
            wrn_nongc_expr(e->as.unary.operand);
            return;
        case WE_TERNARY:
            wrn_nongc_expr(e->as.ternary.cond);
            wrn_nongc_expr(e->as.ternary.then_e);
            wrn_nongc_expr(e->as.ternary.else_e);
            return;
        case WE_MEMBER:
            wrn_nongc_expr(e->as.member.obj);
            return;
        case WE_CALL:
            wrn_nongc_expr(e->receiver);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrn_nongc_expr(e->as.call.args[i]);
            return;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrn_nongc_expr(e->as.list.items[i]);
            return;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrn_nongc_expr(e->as.map.keys[i]);
                wrn_nongc_expr(e->as.map.vals[i]);
            }
            return;
        case WE_INDEX:
            wrn_nongc_expr(e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrn_nongc_expr(e->as.index.indices[i]);
            return;
        default:
            return;
    }
}

static void wrn_nongc_stmt(WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_nongc_stmt(st->as.block.items[i]);
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            if (l && !l->native_captured && wrn_nongc_clean_expr(st->as.var.init))
                l->native_nongc = true;
            else if (l)
                l->native_nongc = false;
            wrn_nongc_expr(st->as.var.init);
            return;
        }
        case WS_EXPR:
            wrn_nongc_expr(st->as.expr.expr);
            return;
        case WS_IF:
            wrn_nongc_expr(st->as.ifs.cond);
            wrn_nongc_stmt(st->as.ifs.then_s);
            wrn_nongc_stmt(st->as.ifs.else_s);
            return;
        case WS_WHILE:
            wrn_nongc_expr(st->as.whiles.cond);
            wrn_nongc_stmt(st->as.whiles.body);
            return;
        case WS_FOR: {
            WLocal *l = st->as.fors.local;
            if (st->as.fors.collection) {
                wrn_nongc_expr(st->as.fors.iterable);
                if (l) l->native_nongc = false;
            } else {
                wrn_nongc_expr(st->as.fors.start);
                wrn_nongc_expr(st->as.fors.end);
                if (l && !l->native_captured) l->native_nongc = true;
                else if (l) l->native_nongc = false;
            }
            wrn_nongc_stmt(st->as.fors.body);
            return;
        }
        case WS_RETURN:
            wrn_nongc_expr(st->as.ret);
            return;
        default:
            return;
    }
}

static void wrn_emit_root_decls(WrnCodegen *g) {
    for (int i = 0; i < g->nfunc_locals; i++) {
        mb_printf(g->out, "    WrnVal %s = wrn_null();\n",
                  wrn_local_c(g, g->func_locals[i]));
    }
    for (int t = g->func_temp_start; t < g->func_temp_max; t++) {
        mb_printf(g->out, "    WrnVal wrn_t%d = wrn_null();\n", t);
    }
}

static void wrn_emit_root_pushes(WrnCodegen *g) {
    for (int i = 0; i < g->nfunc_locals; i++) {
        if (g->func_locals[i]->native_nongc) continue;
        mb_printf(g->out, "    wrn_root_push(&%s);\n",
                  wrn_local_c(g, g->func_locals[i]));
    }
    for (int t = g->func_temp_start; t < g->func_temp_max; t++) {
        if (g->temp_may_ref[t])
            mb_printf(g->out, "    wrn_root_push(&wrn_t%d);\n", t);
    }
}

static bool wrn_expr_may_gc(WExpr *e);
static bool wrn_stmt_may_gc(WStmt *st);

static bool wrn_expr_may_gc(WExpr *e) {
    if (!e) return false;
    switch (e->kind) {
        case WE_NULL:
        case WE_INT:
        case WE_FLOAT:
        case WE_BOOL:
        case WE_STRING:
        case WE_THIS:
        case WE_FIELD:
            return false;
        case WE_VAR:
            return !(e->local || e->upval_ref || e->class_ref ||
                     e->builtin_class);
        case WE_ASSIGN: {
            WExpr *t = e->as.assign.target;
            if (t->kind != WE_VAR && t->kind != WE_FIELD) return true;
            return wrn_expr_may_gc(e->as.assign.value);
        }
        case WE_TERNARY:
            return wrn_expr_may_gc(e->as.ternary.cond) ||
                   wrn_expr_may_gc(e->as.ternary.then_e) ||
                   wrn_expr_may_gc(e->as.ternary.else_e);
        default:
            return true;
    }
}

static bool wrn_stmt_may_gc(WStmt *st) {
    if (!st) return false;
    switch (st->kind) {
        case WS_CLASS:
        case WS_IMPORT:
        case WS_BREAK:
        case WS_CONTINUE:
            return false;
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (wrn_stmt_may_gc(st->as.block.items[i])) return true;
            return false;
        case WS_VAR:
            if (st->as.var.local->native_captured) return true;
            return wrn_expr_may_gc(st->as.var.init);
        case WS_EXPR:
            return wrn_expr_may_gc(st->as.expr.expr);
        case WS_IF:
            return wrn_expr_may_gc(st->as.ifs.cond) ||
                   wrn_stmt_may_gc(st->as.ifs.then_s) ||
                   wrn_stmt_may_gc(st->as.ifs.else_s);
        case WS_WHILE:
            return wrn_expr_may_gc(st->as.whiles.cond) ||
                   wrn_stmt_may_gc(st->as.whiles.body);
        case WS_FOR:
            if (st->as.fors.collection) return true;
            if (st->as.fors.local->native_captured) return true;
            return wrn_expr_may_gc(st->as.fors.start) ||
                   wrn_expr_may_gc(st->as.fors.end) ||
                   wrn_stmt_may_gc(st->as.fors.body);
        case WS_RETURN:
            return wrn_expr_may_gc(st->as.ret);
        default:
            return true;
    }
}

static bool wrn_method_needs_roots(WMethod *m) {
    if (m->kind == WM_GETTER && m->getter_expr)
        return wrn_expr_may_gc(m->getter_expr);
    for (int i = 0; i < m->nparams; i++)
        if (m->params[i].local->native_captured) return true;
    return wrn_stmt_may_gc(m->body);
}

static bool wrn_closure_needs_roots(WClosure *cl) {
    for (int i = 0; i < cl->nparams; i++)
        if (cl->params[i].local->native_captured) return true;
    return wrn_stmt_may_gc(cl->body);
}

static void wrn_emit_signature_named(WrnCodegen *g, const char *name) {
    mb_printf(g->out, "static WrnVal %s(WrnVal self, int argc, WrnVal *argv)", name);
}

static void wrn_emit_signature(WrnCodegen *g, WMethod *m) {
    wrn_emit_signature_named(g, wrn_fn_c(g, m));
}

/* ------------------------------------------- numeric fast-path codegen */

static void wrn_emit_fast_expr(WrnCodegen *g, WExpr *e);

static int wrn_fast_new_temp(WrnCodegen *g, int ty) {
    int id = g->fast_temp_next++;
    if (id >= g->fast_temp_cap) {
        int ncap = g->fast_temp_cap ? g->fast_temp_cap * 2 : 64;
        while (ncap <= id) ncap *= 2;
        int *p = (int *)realloc(g->fast_temp_ty, (size_t)ncap * sizeof(int));
        if (!p) cf_die(0, "wren-native: out of memory tracking numeric temporaries");
        g->fast_temp_ty = p;
        g->fast_temp_cap = ncap;
    }
    g->fast_temp_ty[id] = ty;
    return id;
}

static void wrn_fast_temp_ref(WrnCodegen *g, int id) {
    mb_printf(g->out, "wrn_ft%d", id);
}

static int wrn_fast_temp_assign(WrnCodegen *g, WExpr *e) {
    int id = wrn_fast_new_temp(g, e->native_ty);
    mb_printf(g->out, "wrn_ft%d = ", id);
    wrn_emit_fast_expr(g, e);
    return id;
}

static void wrn_fast_bin_expr(WrnCodegen *g, WBinOp op, int lt, int rt) {
    switch (op) {
        case WB_ADD: mb_printf(g->out, "(wrn_ft%d + wrn_ft%d)", lt, rt); break;
        case WB_SUB: mb_printf(g->out, "(wrn_ft%d - wrn_ft%d)", lt, rt); break;
        case WB_MUL: mb_printf(g->out, "(wrn_ft%d * wrn_ft%d)", lt, rt); break;
        case WB_DIV: mb_printf(g->out, "(wrn_ft%d / wrn_ft%d)", lt, rt); break;
        case WB_MOD:
            mb_printf(g->out, "((wrn_ft%d) - (double)(long long)((wrn_ft%d) / (wrn_ft%d)) * (wrn_ft%d))",
                      lt, lt, rt, rt);
            break;
        case WB_EQ: mb_printf(g->out, "(wrn_ft%d == wrn_ft%d)", lt, rt); break;
        case WB_NE: mb_printf(g->out, "(wrn_ft%d != wrn_ft%d)", lt, rt); break;
        case WB_LT: mb_printf(g->out, "(wrn_ft%d < wrn_ft%d)", lt, rt); break;
        case WB_LE: mb_printf(g->out, "(wrn_ft%d <= wrn_ft%d)", lt, rt); break;
        case WB_GT: mb_printf(g->out, "(wrn_ft%d > wrn_ft%d)", lt, rt); break;
        case WB_GE: mb_printf(g->out, "(wrn_ft%d >= wrn_ft%d)", lt, rt); break;
        case WB_BITAND:
            mb_printf(g->out, "((double)(wrn_bit_u32(wrn_ft%d) & wrn_bit_u32(wrn_ft%d)))", lt, rt);
            break;
        case WB_BITOR:
            mb_printf(g->out, "((double)(wrn_bit_u32(wrn_ft%d) | wrn_bit_u32(wrn_ft%d)))", lt, rt);
            break;
        case WB_BITXOR:
            mb_printf(g->out, "((double)(wrn_bit_u32(wrn_ft%d) ^ wrn_bit_u32(wrn_ft%d)))", lt, rt);
            break;
        case WB_SHL:
            mb_printf(g->out, "((double)(wrn_bit_u32(wrn_ft%d) << (wrn_bit_u32(wrn_ft%d) & 31u)))", lt, rt);
            break;
        case WB_SHR:
            mb_printf(g->out, "((double)(wrn_bit_u32(wrn_ft%d) >> (wrn_bit_u32(wrn_ft%d) & 31u)))", lt, rt);
            break;
        default: cf_die(0, "wren-native: internal numeric operator");
    }
}

static void wrn_emit_fast_read(WrnCodegen *g, WExpr *t);

static void wrn_emit_fast_expr(WrnCodegen *g, WExpr *e) {
    if (!e) cf_die(0, "wren-native: missing numeric expression");
    switch (e->kind) {
        case WE_INT:
            mb_printf(g->out, "((double)%lldLL)", e->as.ival);
            break;
        case WE_FLOAT: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) { buf[n++] = '.'; buf[n++] = '0'; buf[n] = '\0'; }
            }
            mb_printf(g->out, "((double)%s)", buf);
            break;
        }
        case WE_BOOL:
            mb_puts(g->out, e->as.bval ? "1" : "0");
            break;
        case WE_VAR:
            if (!e->local) cf_die(0, "wren-native: unresolved numeric variable");
            mb_puts(g->out, wrn_fast_var_c(g, e->local));
            break;
        case WE_FIELD:
            if (!e->field) cf_die(0, "wren-native: unresolved numeric field");
            mb_printf(g->out, "(wrn_v_dbl(wrn_self->fields[%d]))", e->field->slot);
            break;
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if (op == WB_AND || op == WB_OR) {
                mb_putc(g->out, '(');
                int lt = wrn_fast_temp_assign(g, e->as.binary.left);
                mb_printf(g->out, ", wrn_ft%d ? ", lt);
                if (op == WB_AND) {
                    mb_putc(g->out, '(');
                    int rt = wrn_fast_temp_assign(g, e->as.binary.right);
                    mb_printf(g->out, ", wrn_ft%d != 0) : 0)", rt);
                } else {
                    mb_puts(g->out, "1 : (");
                    int rt = wrn_fast_temp_assign(g, e->as.binary.right);
                    mb_printf(g->out, ", wrn_ft%d != 0))", rt);
                }
            } else {
                mb_putc(g->out, '(');
                int lt = wrn_fast_temp_assign(g, e->as.binary.left);
                mb_puts(g->out, ", ");
                int rt = wrn_fast_temp_assign(g, e->as.binary.right);
                mb_puts(g->out, ", ");
                wrn_fast_bin_expr(g, op, lt, rt);
                mb_putc(g->out, ')');
            }
            break;
        }
        case WE_UNARY:
            if (e->as.unary.op == WU_NEG) {
                mb_puts(g->out, "(-");
                wrn_emit_fast_expr(g, e->as.unary.operand);
                mb_putc(g->out, ')');
            } else if (e->as.unary.op == WU_BITNOT) {
                mb_puts(g->out, "((double)(~wrn_bit_u32(");
                wrn_emit_fast_expr(g, e->as.unary.operand);
                mb_puts(g->out, ")))");
            } else {
                mb_puts(g->out, "(!");
                wrn_emit_fast_expr(g, e->as.unary.operand);
                mb_putc(g->out, ')');
            }
            break;
        case WE_TERNARY:
            mb_puts(g->out, "((");
            wrn_emit_fast_expr(g, e->as.ternary.cond);
            mb_puts(g->out, ") ? (");
            wrn_emit_fast_expr(g, e->as.ternary.then_e);
            mb_puts(g->out, ") : (");
            wrn_emit_fast_expr(g, e->as.ternary.else_e);
            mb_puts(g->out, "))");
            break;
        case WE_ASSIGN:
            if (e->as.assign.target->kind == WE_FIELD &&
                e->as.assign.target->field) {
                int slot = e->as.assign.target->field->slot;
                mb_printf(g->out, "wrn_v_dbl(wrn_self->fields[%d] = wrn_num(", slot);
                wrn_emit_fast_expr(g, e->as.assign.value);
                mb_puts(g->out, "))");
            } else {
                mb_putc(g->out, '(');
                wrn_emit_fast_read(g, e->as.assign.target);
                mb_puts(g->out, " = ");
                wrn_emit_fast_expr(g, e->as.assign.value);
                mb_putc(g->out, ')');
            }
            break;
        case WE_COMPOUND: {
            mb_putc(g->out, '(');
            int old = wrn_fast_new_temp(g, 1);
            mb_printf(g->out, "wrn_ft%d = ", old);
            wrn_emit_fast_read(g, e->as.assign.target);
            mb_puts(g->out, ", ");
            int rt = wrn_fast_temp_assign(g, e->as.assign.value);
            mb_puts(g->out, ", ");
            if (e->as.assign.target->kind == WE_FIELD &&
                e->as.assign.target->field) {
                int slot = e->as.assign.target->field->slot;
                mb_printf(g->out, "wrn_v_dbl(wrn_self->fields[%d] = wrn_num(", slot);
                wrn_fast_bin_expr(g, e->as.assign.op, old, rt);
                mb_puts(g->out, ")))");
                break;
            } else {
                wrn_emit_fast_read(g, e->as.assign.target);
                mb_puts(g->out, " = ");
            }
            wrn_fast_bin_expr(g, e->as.assign.op, old, rt);
            mb_putc(g->out, ')');
            break;
        }
        case WE_CALL: {
            if (!e->method) cf_die(0, "wren-native: non-direct call in numeric method");
            const char *fn = wrn_fast_c(g, e->method);
            if (e->as.call.nargs == 0) {
                mb_printf(g->out, "%s()", fn);
            } else {
                int at[64];
                mb_putc(g->out, '(');
                for (int i = 0; i < e->as.call.nargs; i++) {
                    if (i) mb_puts(g->out, ", ");
                    at[i] = wrn_fast_temp_assign(g, e->as.call.args[i]);
                }
                mb_puts(g->out, ", ");
                mb_printf(g->out, "%s(", fn);
                for (int i = 0; i < e->as.call.nargs; i++) {
                    if (i) mb_puts(g->out, ", ");
                    wrn_fast_temp_ref(g, at[i]);
                }
                mb_puts(g->out, "))");
            }
            break;
        }
        default:
            cf_die(0, "wren-native: expression is not numeric despite specialization");
    }
}

static void wrn_emit_fast_stmt(WrnCodegen *g, WStmt *st, int indent);

static void wrn_emit_fast_body(WrnCodegen *g, WStmt *body, int indent) {
    if (!body) return;
    if (body->kind == WS_BLOCK) {
        for (int i = 0; i < body->as.block.n; i++)
            wrn_emit_fast_stmt(g, body->as.block.items[i], indent);
    } else {
        wrn_emit_fast_stmt(g, body, indent);
    }
}

static void wrn_emit_fast_stmt(WrnCodegen *g, WStmt *st, int indent) {
    switch (st->kind) {
        case WS_CLASS:
        case WS_IMPORT:
            return;
        case WS_BLOCK:
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_emit_fast_body(g, st, indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            wrn_add_func_local(g, l);
            wrn_indent(g, indent);
            mb_printf(g->out, "%s = ", wrn_fast_var_c(g, l));
            wrn_emit_fast_expr(g, st->as.var.init);
            mb_puts(g->out, ";\n");
            return;
        }
        case WS_EXPR:
            wrn_indent(g, indent);
            wrn_emit_fast_expr(g, st->as.expr.expr);
            mb_puts(g->out, ";\n");
            return;
        case WS_IF:
            wrn_indent(g, indent);
            mb_puts(g->out, "if (");
            wrn_emit_fast_expr(g, st->as.ifs.cond);
            mb_puts(g->out, ") {\n");
            wrn_emit_fast_body(g, st->as.ifs.then_s, indent + 1);
            wrn_indent(g, indent);
            if (st->as.ifs.else_s) {
                mb_puts(g->out, "} else {\n");
                wrn_emit_fast_body(g, st->as.ifs.else_s, indent + 1);
                wrn_indent(g, indent);
            }
            mb_puts(g->out, "}\n");
            return;
        case WS_WHILE:
            wrn_indent(g, indent);
            mb_puts(g->out, "while (");
            wrn_emit_fast_expr(g, st->as.whiles.cond);
            mb_puts(g->out, ") {\n");
            wrn_emit_fast_body(g, st->as.whiles.body, indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_FOR: {
            int tid = g->tmp_next++;
            wrn_add_func_local(g, st->as.fors.local);
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fs%d = ", tid);
            wrn_emit_fast_expr(g, st->as.fors.start);
            mb_puts(g->out, ";\n");
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fe%d = ", tid);
            wrn_emit_fast_expr(g, st->as.fors.end);
            mb_puts(g->out, ";\n");
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fd%d = wrn_fs%d <= wrn_fe%d ? 1.0 : -1.0;\n",
                      tid, tid, tid);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "for (double wrn_fi%d = wrn_fs%d; (wrn_fd%d > 0.0 ? (wrn_fi%d %s wrn_fe%d) : (wrn_fi%d %s wrn_fe%d)); wrn_fi%d += wrn_fd%d) {\n",
                      tid, tid, tid, tid, st->as.fors.exclusive ? "<" : "<=", tid,
                      tid, st->as.fors.exclusive ? ">" : ">=", tid, tid, tid);
            wrn_indent(g, indent + 2);
            mb_printf(g->out, "%s = wrn_fi%d;\n", wrn_fast_var_c(g, st->as.fors.local), tid);
            wrn_emit_fast_body(g, st->as.fors.body, indent + 2);
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "}\n");
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_BREAK:
            wrn_indent(g, indent);
            mb_puts(g->out, "break;\n");
            return;
        case WS_CONTINUE:
            wrn_indent(g, indent);
            mb_puts(g->out, "continue;\n");
            return;
        case WS_RETURN:
            wrn_indent(g, indent);
            mb_puts(g->out, "return ");
            wrn_emit_fast_expr(g, st->as.ret);
            mb_puts(g->out, ";\n");
            return;
    }
}


static void wrn_collect_globals_expr(WExpr *e, WLocal **out, int *n, int cap) {
    if (!e || *n >= cap) return;
    switch (e->kind) {
        case WE_VAR:
            if (e->local && e->local->is_global) {
                for (int i = 0; i < *n; i++)
                    if (out[i] == e->local) return;
                out[(*n)++] = e->local;
            }
            return;
        case WE_ASSIGN:
        case WE_COMPOUND:
            wrn_collect_globals_expr(e->as.assign.target, out, n, cap);
            wrn_collect_globals_expr(e->as.assign.value, out, n, cap);
            return;
        case WE_BINARY:
            wrn_collect_globals_expr(e->as.binary.left, out, n, cap);
            wrn_collect_globals_expr(e->as.binary.right, out, n, cap);
            return;
        case WE_UNARY:
            wrn_collect_globals_expr(e->as.unary.operand, out, n, cap);
            return;
        case WE_TERNARY:
            wrn_collect_globals_expr(e->as.ternary.cond, out, n, cap);
            wrn_collect_globals_expr(e->as.ternary.then_e, out, n, cap);
            wrn_collect_globals_expr(e->as.ternary.else_e, out, n, cap);
            return;
        case WE_CALL:
            wrn_collect_globals_expr(e->receiver, out, n, cap);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrn_collect_globals_expr(e->as.call.args[i], out, n, cap);
            return;
        case WE_MEMBER:
            wrn_collect_globals_expr(e->as.member.obj, out, n, cap);
            return;
        case WE_INDEX:
            wrn_collect_globals_expr(e->as.index.obj, out, n, cap);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrn_collect_globals_expr(e->as.index.indices[i], out, n, cap);
            return;
        default:
            return;
    }
}
static void wrn_collect_globals_stmt(WStmt *st, WLocal **out, int *n, int cap) {
    if (!st || *n >= cap) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_collect_globals_stmt(st->as.block.items[i], out, n, cap);
            return;
        case WS_VAR:
            wrn_collect_globals_expr(st->as.var.init, out, n, cap);
            return;
        case WS_EXPR:
            wrn_collect_globals_expr(st->as.expr.expr, out, n, cap);
            return;
        case WS_IF:
            wrn_collect_globals_expr(st->as.ifs.cond, out, n, cap);
            wrn_collect_globals_stmt(st->as.ifs.then_s, out, n, cap);
            wrn_collect_globals_stmt(st->as.ifs.else_s, out, n, cap);
            return;
        case WS_WHILE:
            wrn_collect_globals_expr(st->as.whiles.cond, out, n, cap);
            wrn_collect_globals_stmt(st->as.whiles.body, out, n, cap);
            return;
        case WS_FOR:
            if (!st->as.fors.collection) {
                wrn_collect_globals_expr(st->as.fors.start, out, n, cap);
                wrn_collect_globals_expr(st->as.fors.end, out, n, cap);
            } else {
                wrn_collect_globals_expr(st->as.fors.iterable, out, n, cap);
            }
            wrn_collect_globals_stmt(st->as.fors.body, out, n, cap);
            return;
        case WS_RETURN:
            wrn_collect_globals_expr(st->as.ret, out, n, cap);
            return;
        default:
            return;
    }
}
static bool wrn_try_emit_top_numeric_for(WrnCodegen *g, WStmt *st, int indent) {
    if (!st || st->kind != WS_FOR || st->as.fors.collection) return false;
    WLocal *globals[64];
    int nglobals = 0;
    wrn_collect_globals_stmt(st, globals, &nglobals, 64);
    if (nglobals >= 64) return false;
    int saved_ty[64];
    for (int i = 0; i < nglobals; i++) {
        saved_ty[i] = globals[i]->native_ty;
        if (globals[i]->native_captured) return false;
    }
    for (int i = 0; i < nglobals; i++) globals[i]->native_ty = 1;
    bool ok = wrns_num_check_stmt(st);
    for (int i = 0; i < nglobals; i++) globals[i]->native_ty = saved_ty[i];
    if (!ok) return false;

    int saved_alias = g->nfast_alias;
    WLocal *clones[64];
    for (int i = 0; i < nglobals; i++) {
        WLocal *c = (WLocal *)w_alloc(g->arena, sizeof(WLocal));
        *c = *globals[i];
        c->id = g->info->program->next_local_id++;
        c->is_global = false;
        c->native_ty = 1;
        c->native_captured = false;
        clones[i] = c;
        wrn_fast_alias_add(g, globals[i], c);
    }
    int local_start = g->nfunc_locals;
    int temp_start = g->fast_temp_next;
    MicroBuf fast;
    mb_init(&fast);
    MicroBuf *saved_out = g->out;
    g->out = &fast;
    wrn_emit_fast_stmt(g, st, indent + 1);
    WLocal **fl = g->func_locals + local_start;
    int nfl = g->nfunc_locals - local_start;
    g->out = saved_out;

    wrn_indent(g, indent);
    mb_puts(g->out, "if (");
    if (nglobals == 0) {
        mb_puts(g->out, "1");
    } else {
        for (int i = 0; i < nglobals; i++) {
            if (i) mb_puts(g->out, " && ");
            mb_printf(g->out, "wrn_v_tag(%s) == WRV_NUM",
                      wrn_local_c(g, globals[i]));
        }
    }
    mb_puts(g->out, ") {\n");
    for (int i = 0; i < nglobals; i++) {
        wrn_indent(g, indent + 1);
        mb_printf(g->out, "double %s = wrn_v_dbl(%s);\n",
                  wrn_local_c(g, clones[i]), wrn_local_c(g, globals[i]));
    }
    for (int i = 0; i < nfl; i++) {
        WLocal *l = fl[i];
        wrn_indent(g, indent + 1);
        if (l->native_ty == 1)
            mb_printf(g->out, "double %s = 0.0;\n", wrn_local_c(g, l));
        else
            mb_printf(g->out, "int %s = 0;\n", wrn_local_c(g, l));
    }
    for (int t = temp_start; t < g->fast_temp_next; t++) {
        wrn_indent(g, indent + 1);
        if (g->fast_temp_ty[t] == 1)
            mb_printf(g->out, "double wrn_ft%d = 0.0;\n", t);
        else
            mb_printf(g->out, "int wrn_ft%d = 0;\n", t);
    }
    if (fast.len) mb_puts(g->out, fast.data);
    mb_free(&fast);
    for (int i = 0; i < nglobals; i++) {
        wrn_indent(g, indent + 1);
        mb_printf(g->out, "%s = wrn_num(%s);\n",
                  wrn_local_c(g, globals[i]), wrn_local_c(g, clones[i]));
    }
    wrn_indent(g, indent);
    mb_puts(g->out, "} else {\n");
    g->nfast_alias = saved_alias;
    bool saved_suppress = g->suppress_top_fast;
    g->suppress_top_fast = true;
    wrn_emit_stmt(g, st, indent + 1);
    g->suppress_top_fast = saved_suppress;
    wrn_indent(g, indent);
    mb_puts(g->out, "}\n");

    return true;
}
static void wrn_emit_fast_signature(WrnCodegen *g, WMethod *m, bool names) {
    mb_printf(g->out, "static double %s(", wrn_fast_c(g, m));
    bool first = true;
    if (!m->is_static) {
        mb_puts(g->out, "WrnObj *");
        if (names) mb_puts(g->out, "wrn_self");
        first = false;
    }
    if (m->nparams == 0) {
        if (first) mb_puts(g->out, "void");
    } else {
        for (int i = 0; i < m->nparams; i++) {
            if (!first) mb_puts(g->out, ", ");
            first = false;
            mb_puts(g->out, "double");
            if (names) {
                mb_putc(g->out, ' ');
                mb_puts(g->out, wrn_local_c(g, m->params[i].local));
            }
        }
    }
    mb_putc(g->out, ')');
}

static void wrn_emit_fast_read(WrnCodegen *g, WExpr *t) {
    if (t->kind == WE_FIELD && t->field) {
        mb_printf(g->out, "(wrn_v_dbl(wrn_self->fields[%d]))", t->field->slot);
    } else if (t->kind == WE_VAR && t->local) {
        mb_puts(g->out, wrn_fast_var_c(g, t->local));
    } else {
        cf_die(0, "wren-native: invalid numeric lvalue");
    }
}

static void wrn_emit_fast_guard_cond(WrnCodegen *g, WMethod *m) {
    if (m->nparams == 0) {
        mb_puts(g->out, "argc == 0");
    } else {
        mb_printf(g->out, "argc == %d && argv != 0", m->nparams);
        for (int i = 0; i < m->nparams; i++)
            mb_printf(g->out, " && wrn_v_tag(argv[%d]) == WRV_NUM", i);
    }
    if (!m->is_static) {
        mb_printf(g->out,
                  " && wrn_v_tag(self) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(self)) != 0 && wrn_class_is_a(((WrnObj *)wrn_v_ptr(self))->cls, &%s)",
                  wrn_class_c(g, m->owner));
    }
}

static void wrn_emit_fast_call_args(WrnCodegen *g, WMethod *m) {
    bool first = true;
    if (!m->is_static) {
        mb_puts(g->out, "((WrnObj *)wrn_v_ptr(self))");
        first = false;
    }
    for (int i = 0; i < m->nparams; i++) {
        if (!first) mb_puts(g->out, ", ");
        first = false;
        mb_printf(g->out, "wrn_v_dbl(argv[%d])", i);
    }
}


/* Mid-frame deopt expression emitter.  Calls out to the numeric deopt
 * bytecode prototype at the site of a failed field guard, snapshotting the
 * current bytecode locals and operand stack so earlier side effects are not
 * replayed. */
static void wrn_fast_vpush(WrnCodegen *g, int temp) {
    if (g->fast_vsp >= g->fast_vcap) {
        int ncap = g->fast_vcap ? g->fast_vcap * 2 : 32;
        int *p = (int *)realloc(g->fast_vstack, sizeof(int) * (size_t)ncap);
        if (!p) cf_die(0, "wren-native: out of memory tracking bytecode stack");
        g->fast_vstack = p;
        g->fast_vcap = ncap;
    }
    g->fast_vstack[g->fast_vsp++] = temp;
}

static int wrn_fast_vpop(WrnCodegen *g) {
    if (g->fast_vsp <= 0) cf_die(0, "wren-native: empty fast bytecode stack");
    return g->fast_vstack[--g->fast_vsp];
}

static const char *wrn_fast_bc_var(WrnCodegen *g, WLocal *l) {
    (void)g;
    return wrn_local_c(g, l);
}

static void wrn_fast_emit_temp_assign(WrnCodegen *g, int indent, int t) {
    wrn_indent(g, indent);
    mb_printf(g->out, "wrn_ft%d = ", t);
}

static int wrn_fast_new_val_temp(WrnCodegen *g, int ty) {
    if (ty != 1 && ty != 2) ty = 1;
    return wrn_fast_new_temp(g, ty);
}

static void wrn_fast_emit_wrapped_temp(WrnCodegen *g, int indent, int slot,
                                       int temp, int ty) {
    wrn_indent(g, indent);
    if (ty == 1) mb_printf(g->out, "wrn_sv[%d] = wrn_num(wrn_ft%d);\n", slot, temp);
    else mb_printf(g->out, "wrn_sv[%d] = wrn_bool(wrn_ft%d != 0);\n", slot, temp);
}

static void wrn_emit_fast_resume(WrnCodegen *g, WExpr *site, int indent) {
    WrnBcGen *b = g->fast_bc;
    if (!b || !b->ins_depth || site->native_resume_pc < 0)
        cf_die(0, "wren-native: missing mid-frame deopt metadata");
    int pc = site->native_resume_pc;
    int depth = g->fast_vsp;
    if (pc >= b->nins || b->ins_depth[pc] != depth)
        cf_die(0, "wren-native: fast expression stack mismatch at resume point");
    int nlocals = b->next_temp_slot;
    int total = nlocals + depth;
    if (total <= 0) total = 1;
    wrn_indent(g, indent);
    mb_printf(g->out, "WrnVal wrn_sv[%d];\n", total);
    bool need_root = b->next_temp_slot > b->nlocals;
    if (need_root) {
        wrn_indent(g, indent);
        mb_puts(g->out, "size_t wrn_sr = wrn_root_top;\n");
        wrn_indent(g, indent);
        mb_printf(g->out,
                  "for (int wrn_si = 0; wrn_si < %d; wrn_si++) {\n", total);
        wrn_indent(g, indent + 1);
        mb_puts(g->out, "wrn_sv[wrn_si] = wrn_null();\n");
        wrn_indent(g, indent + 1);
        mb_puts(g->out, "wrn_root_push(&wrn_sv[wrn_si]);\n");
        wrn_indent(g, indent);
        mb_puts(g->out, "}\n");
    }
    for (int i = 0; i < nlocals; i++) {
        wrn_indent(g, indent);
        if (i < b->nlocals) {
            WLocal *l = b->locals[i];
            if (l && l->native_ty == 2)
                mb_printf(g->out, "wrn_sv[%d] = wrn_bool(%s != 0);\n",
                          i, wrn_fast_bc_var(g, l));
            else if (l)
                mb_printf(g->out, "wrn_sv[%d] = wrn_num(%s);\n",
                          i, wrn_fast_bc_var(g, l));
            else
                mb_printf(g->out, "wrn_sv[%d] = wrn_null();\n", i);
        } else {
            bool found = false;
            for (int li = g->fast_nloops - 1; li >= 0; li--) {
                WrnFastLoopCtx *lc = &g->fast_loops[li];
                if (i == lc->src_slot) {
                    mb_printf(g->out,
                              "wrn_sv[%d] = %s(wrn_num(wrn_fs%d), wrn_num(wrn_fe%d));\n",
                              i, lc->exclusive ? "wrn_range_excl" : "wrn_range_incl",
                              lc->tid, lc->tid);
                    found = true;
                    break;
                }
                if (i == lc->it_slot) {
                    mb_printf(g->out, "wrn_sv[%d] = wrn_num(wrn_fi%d);\n", i, lc->tid);
                    found = true;
                    break;
                }
            }
            if (!found)
                mb_printf(g->out, "wrn_sv[%d] = wrn_null();\n", i);
        }
    }
    for (int j = 0; j < depth; j++) {
        int t = g->fast_vstack[j];
        int ty = g->fast_temp_ty[t];
        wrn_fast_emit_wrapped_temp(g, indent, nlocals + j, t, ty);
    }
    wrn_indent(g, indent);
    if (g->fast_is_closure)
        mb_printf(g->out,
                  "WrnVal wrn_r = wrn_bc_resume_cl(&wrn_bc_cl_proto_%d, wrn_cl, wrn_cl->self, %d, wrn_sv, %d);\n",
                  g->fast_proto_id, pc, depth);
    else
        mb_printf(g->out,
                  "WrnVal wrn_r = wrn_bc_resume(&wrn_bc_proto_%d, wrn_obj_val(wrn_self), %d, wrn_sv, %d);\n",
                  g->fast_proto_id, pc, depth);
    if (need_root) {
        wrn_indent(g, indent);
        mb_puts(g->out, "wrn_root_pop_to(wrn_sr);\n");
    }
    wrn_indent(g, indent);
    mb_puts(g->out, "return wrn_fast_deopt_result(wrn_r);\n");
}

static bool wrn_fast_field_known(WrnCodegen *g, int slot) {
    return slot >= 0 && slot < 256 && g->fast_known_fields[slot] != 0;
}

static void wrn_fast_mark_field(WrnCodegen *g, int slot) {
    if (slot >= 0 && slot < 256) g->fast_known_fields[slot] = 1;
}

static void wrn_fast_known_save(WrnCodegen *g, unsigned char *out) {
    memcpy(out, g->fast_known_fields, sizeof(g->fast_known_fields));
}

static void wrn_fast_known_restore(WrnCodegen *g, const unsigned char *in) {
    memcpy(g->fast_known_fields, in, sizeof(g->fast_known_fields));
}

static void wrn_fast_known_merge(WrnCodegen *g, const unsigned char *a,
                                 const unsigned char *b) {
    for (int i = 0; i < 256; i++)
        g->fast_known_fields[i] = (unsigned char)(a[i] & b[i]);
}

static void wrn_emit_fast_field_guard(WrnCodegen *g, WExpr *e, int indent) {
    if (!e || e->kind != WE_FIELD || !e->field) return;
    if (!g->fast_bc) return;
    if (!g->fast_is_closure &&
        (!g->current_method || g->current_method->is_static)) return;
    g->fast_uses_self_fields = true;
    int slot = e->field->slot;
    if (wrn_fast_field_known(g, slot)) return;
    wrn_indent(g, indent);
    mb_printf(g->out, "if (wrn_v_tag(wrn_self->fields[%d]) != WRV_NUM) {\n", slot);
    wrn_emit_fast_resume(g, e, indent + 1);
    wrn_indent(g, indent);
    mb_puts(g->out, "}\n");
    g->fast_guard_count++;
    wrn_fast_mark_field(g, slot);
}

static int wrn_emit_fast_expr_new(WrnCodegen *g, WExpr *e, int indent);

static int wrn_emit_fast_field_load_new(WrnCodegen *g, WExpr *e, int indent) {
    if (!e || e->kind != WE_FIELD || !e->field)
        cf_die(0, "wren-native: invalid numeric field expression");
    wrn_emit_fast_field_guard(g, e, indent);
    int t = wrn_fast_new_val_temp(g, 1);
    wrn_fast_emit_temp_assign(g, indent, t);
    mb_printf(g->out, "wrn_v_dbl(wrn_self->fields[%d]);\n", e->field->slot);
    wrn_fast_vpush(g, t);
    return t;
}

static void wrn_emit_fast_upval_guard(WrnCodegen *g, WExpr *e, int indent) {
    if (!g->fast_bc || !g->fast_is_closure)
        cf_die(0, "wren-native: upvalue fast path outside closure");
    if (!e || e->kind != WE_VAR || !e->upval_ref)
        cf_die(0, "wren-native: invalid upvalue expression");
    int idx = e->upval_index;
    wrn_indent(g, indent);
    mb_printf(g->out, "if (wrn_v_tag(wrn_cl->upvals[%d]->value) != WRV_NUM) {\n", idx);
    wrn_emit_fast_resume(g, e, indent + 1);
    wrn_indent(g, indent);
    mb_puts(g->out, "}\n");
    g->fast_guard_count++;
}

static int wrn_emit_fast_expr_new(WrnCodegen *g, WExpr *e, int indent) {
    if (!e) cf_die(0, "wren-native: missing numeric expression");
    switch (e->kind) {
        case WE_INT: {
            int t = wrn_fast_new_val_temp(g, 1);
            wrn_fast_emit_temp_assign(g, indent, t);
            mb_printf(g->out, "((double)%lldLL);\n", e->as.ival);
            wrn_fast_vpush(g, t);
            return t;
        }
        case WE_FLOAT: {
            int t = wrn_fast_new_val_temp(g, 1);
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) { buf[n++] = '.'; buf[n++] = '0'; buf[n] = '\0'; }
            }
            wrn_fast_emit_temp_assign(g, indent, t);
            mb_printf(g->out, "((double)%s);\n", buf);
            wrn_fast_vpush(g, t);
            return t;
        }
        case WE_BOOL: {
            int t = wrn_fast_new_val_temp(g, 2);
            wrn_fast_emit_temp_assign(g, indent, t);
            mb_printf(g->out, "%d;\n", e->as.bval ? 1 : 0);
            wrn_fast_vpush(g, t);
            return t;
        }
        case WE_VAR: {
            if (e->upval_ref) {
                wrn_emit_fast_upval_guard(g, e, indent);
                int t = wrn_fast_new_val_temp(g, 1);
                wrn_fast_emit_temp_assign(g, indent, t);
                mb_printf(g->out, "wrn_v_dbl(wrn_cl->upvals[%d]->value);\n", e->upval_index);
                wrn_fast_vpush(g, t);
                return t;
            }
            if (!e->local) cf_die(0, "wren-native: unresolved numeric variable");
            int ty = e->native_ty == 2 ? 2 : 1;
            int t = wrn_fast_new_val_temp(g, ty);
            wrn_fast_emit_temp_assign(g, indent, t);
            mb_printf(g->out, "%s;\n", wrn_fast_var_c(g, e->local));
            wrn_fast_vpush(g, t);
            return t;
        }
        case WE_FIELD:
            return wrn_emit_fast_field_load_new(g, e, indent);
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if (op == WB_AND || op == WB_OR) {
                int l = wrn_emit_fast_expr_new(g, e->as.binary.left, indent);
                wrn_fast_vpop(g);
                int out = wrn_fast_new_val_temp(g, 2);
                wrn_fast_emit_temp_assign(g, indent, out);
                mb_printf(g->out, "wrn_ft%d ? 1 : 0;\n", l);
                wrn_indent(g, indent);
                mb_printf(g->out, "if (%swrn_ft%d) {\n",
                          op == WB_AND ? "" : "!", out);
                unsigned char after_left[256];
                wrn_fast_known_save(g, after_left);
                int r = wrn_emit_fast_expr_new(g, e->as.binary.right, indent + 1);
                wrn_fast_vpop(g);
                wrn_fast_emit_temp_assign(g, indent + 1, out);
                mb_printf(g->out, "wrn_ft%d ? 1 : 0;\n", r);
                wrn_indent(g, indent);
                mb_puts(g->out, "}\n");
                wrn_fast_known_restore(g, after_left);
                wrn_fast_vpush(g, out);
                return out;
            }
            int l = wrn_emit_fast_expr_new(g, e->as.binary.left, indent);
            int r = wrn_emit_fast_expr_new(g, e->as.binary.right, indent);
            wrn_fast_vpop(g);
            wrn_fast_vpop(g);
            int ty = e->native_ty == 2 ? 2 : 1;
            int out = wrn_fast_new_val_temp(g, ty);
            wrn_fast_emit_temp_assign(g, indent, out);
            wrn_fast_bin_expr(g, op, l, r);
            mb_puts(g->out, ";\n");
            wrn_fast_vpush(g, out);
            return out;
        }
        case WE_UNARY: {
            int op = wrn_emit_fast_expr_new(g, e->as.unary.operand, indent);
            wrn_fast_vpop(g);
            int ty = e->native_ty == 2 ? 2 : 1;
            int out = wrn_fast_new_val_temp(g, ty);
            wrn_fast_emit_temp_assign(g, indent, out);
            if (e->as.unary.op == WU_NEG)
                mb_printf(g->out, "(-wrn_ft%d);\n", op);
            else if (e->as.unary.op == WU_BITNOT)
                mb_printf(g->out, "((double)(~wrn_bit_u32(wrn_ft%d)));\n", op);
            else
                mb_printf(g->out, "(!wrn_ft%d);\n", op);
            wrn_fast_vpush(g, out);
            return out;
        }
        case WE_TERNARY: {
            int c = wrn_emit_fast_expr_new(g, e->as.ternary.cond, indent);
            wrn_fast_vpop(g);
            int ty = e->native_ty == 2 ? 2 : 1;
            int out = wrn_fast_new_val_temp(g, ty);
            unsigned char base[256], then_state[256], else_state[256];
            wrn_fast_known_save(g, base);
            wrn_indent(g, indent);
            mb_printf(g->out, "if (wrn_ft%d) {\n", c);
            int tt = wrn_emit_fast_expr_new(g, e->as.ternary.then_e, indent + 1);
            wrn_fast_vpop(g);
            wrn_fast_emit_temp_assign(g, indent + 1, out);
            mb_printf(g->out, "wrn_ft%d;\n", tt);
            wrn_fast_known_save(g, then_state);
            wrn_fast_known_restore(g, base);
            wrn_indent(g, indent);
            mb_puts(g->out, "} else {\n");
            int et = wrn_emit_fast_expr_new(g, e->as.ternary.else_e, indent + 1);
            wrn_fast_vpop(g);
            wrn_fast_emit_temp_assign(g, indent + 1, out);
            mb_printf(g->out, "wrn_ft%d;\n", et);
            wrn_fast_known_save(g, else_state);
            wrn_fast_known_merge(g, then_state, else_state);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            wrn_fast_vpush(g, out);
            return out;
        }
        case WE_ASSIGN: {
            WExpr *tgt = e->as.assign.target;
            int v = wrn_emit_fast_expr_new(g, e->as.assign.value, indent);
            if (tgt->kind == WE_FIELD && tgt->field) {
                wrn_indent(g, indent);
                mb_printf(g->out,
                          "wrn_self->fields[%d] = wrn_num(wrn_ft%d);\n",
                          tgt->field->slot, v);
                wrn_fast_mark_field(g, tgt->field->slot);
            } else if (tgt->kind == WE_VAR && tgt->upval_ref) {
                wrn_indent(g, indent);
                mb_printf(g->out,
                          "wrn_cl->upvals[%d]->value = wrn_num(wrn_ft%d);\n",
                          tgt->upval_index, v);
            } else if (tgt->kind == WE_VAR && tgt->local) {
                wrn_indent(g, indent);
                mb_printf(g->out, "%s = wrn_ft%d;\n",
                          wrn_fast_var_c(g, tgt->local), v);
            } else {
                cf_die(0, "wren-native: invalid numeric assignment target");
            }
            return v;
        }
        case WE_COMPOUND: {
            WExpr *tgt = e->as.assign.target;
            int v = wrn_emit_fast_expr_new(g, e->as.assign.value, indent);
            int old;
            if (tgt->kind == WE_FIELD && tgt->field) {
                wrn_emit_fast_field_guard(g, tgt, indent);
                old = wrn_fast_new_val_temp(g, 1);
                wrn_fast_emit_temp_assign(g, indent, old);
                mb_printf(g->out, "wrn_v_dbl(wrn_self->fields[%d]);\n", tgt->field->slot);
            } else if (tgt->kind == WE_VAR && tgt->upval_ref) {
                wrn_emit_fast_upval_guard(g, tgt, indent);
                old = wrn_fast_new_val_temp(g, 1);
                wrn_fast_emit_temp_assign(g, indent, old);
                mb_printf(g->out, "wrn_v_dbl(wrn_cl->upvals[%d]->value);\n", tgt->upval_index);
            } else if (tgt->kind == WE_VAR && tgt->local) {
                old = wrn_fast_new_val_temp(g, 1);
                wrn_fast_emit_temp_assign(g, indent, old);
                mb_printf(g->out, "%s;\n", wrn_fast_var_c(g, tgt->local));
            } else {
                cf_die(0, "wren-native: invalid numeric compound target");
            }
            wrn_fast_vpush(g, old);
            /* Bytecode SWAP: [..., V, T] -> [..., T, V]; BINOP pops both. */
            g->fast_vsp -= 2;
            int left = old;
            int right = v;
            int ty = e->native_ty == 2 ? 2 : 1;
            int out = wrn_fast_new_val_temp(g, ty);
            wrn_fast_emit_temp_assign(g, indent, out);
            wrn_fast_bin_expr(g, e->as.assign.op, left, right);
            mb_puts(g->out, ";\n");
            if (tgt->kind == WE_FIELD && tgt->field) {
                wrn_indent(g, indent);
                mb_printf(g->out,
                          "wrn_self->fields[%d] = wrn_num(wrn_ft%d);\n",
                          tgt->field->slot, out);
                wrn_fast_mark_field(g, tgt->field->slot);
            } else if (tgt->kind == WE_VAR && tgt->upval_ref) {
                wrn_indent(g, indent);
                mb_printf(g->out,
                          "wrn_cl->upvals[%d]->value = wrn_num(wrn_ft%d);\n",
                          tgt->upval_index, out);
            } else {
                wrn_indent(g, indent);
                mb_printf(g->out, "%s = wrn_ft%d;\n",
                          wrn_fast_var_c(g, tgt->local), out);
            }
            wrn_fast_vpush(g, out);
            return out;
        }
        case WE_CALL: {
            if (!e->method) cf_die(0, "wren-native: non-direct call in numeric method");
            int argc = e->as.call.nargs;
            int at[64];
            for (int i = 0; i < argc; i++)
                at[i] = wrn_emit_fast_expr_new(g, e->as.call.args[i], indent);
            g->fast_vsp -= argc;
            int out = wrn_fast_new_val_temp(g, 1);
            wrn_fast_emit_temp_assign(g, indent, out);
            mb_printf(g->out, "%s(", wrn_fast_c(g, e->method));
            for (int i = 0; i < argc; i++) {
                if (i) mb_puts(g->out, ", ");
                mb_printf(g->out, "wrn_ft%d", at[i]);
            }
            mb_puts(g->out, ");\n");
            wrn_fast_vpush(g, out);
            return out;
        }
        default:
            cf_die(0, "wren-native: expression is not numeric despite specialization");
    }
    return 0;
}

static void wrn_emit_fast_stmt_new(WrnCodegen *g, WStmt *st, int indent);

static void wrn_emit_fast_body_new(WrnCodegen *g, WStmt *body, int indent) {
    if (!body) return;
    if (body->kind == WS_BLOCK) {
        for (int i = 0; i < body->as.block.n; i++)
            wrn_emit_fast_stmt_new(g, body->as.block.items[i], indent);
    } else {
        wrn_emit_fast_stmt_new(g, body, indent);
    }
}

static void wrn_emit_fast_stmt_new(WrnCodegen *g, WStmt *st, int indent) {
    if (!st) return;
    switch (st->kind) {
        case WS_CLASS:
        case WS_IMPORT:
            return;
        case WS_BLOCK:
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_emit_fast_body_new(g, st, indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            wrn_add_func_local(g, l);
            int t = wrn_emit_fast_expr_new(g, st->as.var.init, indent);
            wrn_fast_vpop(g);
            wrn_indent(g, indent);
            mb_printf(g->out, "%s = wrn_ft%d;\n", wrn_fast_var_c(g, l), t);
            return;
        }
        case WS_EXPR: {
            int t = wrn_emit_fast_expr_new(g, st->as.expr.expr, indent);
            wrn_fast_vpop(g);
            (void)t;
            return;
        }
        case WS_IF: {
            int c = wrn_emit_fast_expr_new(g, st->as.ifs.cond, indent);
            wrn_fast_vpop(g);
            unsigned char base[256], then_state[256], else_state[256];
            wrn_fast_known_save(g, base);
            wrn_indent(g, indent);
            mb_printf(g->out, "if (wrn_ft%d) {\n", c);
            wrn_emit_fast_body_new(g, st->as.ifs.then_s, indent + 1);
            wrn_fast_known_save(g, then_state);
            wrn_fast_known_restore(g, base);
            wrn_indent(g, indent);
            if (st->as.ifs.else_s) {
                mb_puts(g->out, "} else {\n");
                wrn_emit_fast_body_new(g, st->as.ifs.else_s, indent + 1);
                wrn_fast_known_save(g, else_state);
                wrn_indent(g, indent);
            } else {
                wrn_fast_known_save(g, else_state);
            }
            wrn_fast_known_merge(g, then_state, else_state);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_WHILE: {
            wrn_indent(g, indent);
            mb_puts(g->out, "while (1) {\n");
            int c = wrn_emit_fast_expr_new(g, st->as.whiles.cond, indent + 1);
            wrn_fast_vpop(g);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "if (!wrn_ft%d) break;\n", c);
            unsigned char after_cond[256];
            wrn_fast_known_save(g, after_cond);
            wrn_emit_fast_body_new(g, st->as.whiles.body, indent + 1);
            wrn_fast_known_restore(g, after_cond);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_FOR: {
            int tid = g->tmp_next++;
            wrn_add_func_local(g, st->as.fors.local);
            int start = wrn_emit_fast_expr_new(g, st->as.fors.start, indent);
            int end = wrn_emit_fast_expr_new(g, st->as.fors.end, indent);
            wrn_fast_vpop(g);
            wrn_fast_vpop(g);
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fs%d = wrn_ft%d;\n", tid, start);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fe%d = wrn_ft%d;\n", tid, end);
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "double wrn_fd%d = wrn_fs%d <= wrn_fe%d ? 1.0 : -1.0;\n",
                      tid, tid, tid);
            wrn_indent(g, indent + 1);
            mb_printf(g->out,
                      "for (double wrn_fi%d = wrn_fs%d; (wrn_fd%d > 0.0 ? (wrn_fi%d %s wrn_fe%d) : (wrn_fi%d %s wrn_fe%d)); wrn_fi%d += wrn_fd%d) {\n",
                      tid, tid, tid, tid, st->as.fors.exclusive ? "<" : "<=", tid,
                      tid, st->as.fors.exclusive ? ">" : ">=", tid, tid, tid);
            wrn_indent(g, indent + 2);
            mb_printf(g->out, "%s = wrn_fi%d;\n",
                      wrn_fast_var_c(g, st->as.fors.local), tid);
            if (g->fast_nloops >= 32)
                cf_die(0, "wren-native: too many nested numeric for loops");
            WrnFastLoopCtx *lc = &g->fast_loops[g->fast_nloops++];
            lc->src_slot = st->native_src_slot;
            lc->it_slot = st->native_it_slot;
            lc->tid = tid;
            lc->exclusive = st->as.fors.exclusive ? 1 : 0;
            unsigned char after_bounds[256];
            wrn_fast_known_save(g, after_bounds);
            wrn_emit_fast_body_new(g, st->as.fors.body, indent + 2);
            wrn_fast_known_restore(g, after_bounds);
            g->fast_nloops--;
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "}\n");
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_BREAK:
            wrn_indent(g, indent);
            mb_puts(g->out, "break;\n");
            return;
        case WS_CONTINUE:
            wrn_indent(g, indent);
            mb_puts(g->out, "continue;\n");
            return;
        case WS_RETURN: {
            int t = wrn_emit_fast_expr_new(g, st->as.ret, indent);
            wrn_fast_vpop(g);
            wrn_indent(g, indent);
            mb_printf(g->out, "return wrn_ft%d;\n", t);
            return;
        }
        default:
            return;
    }
}

static void wrn_emit_fast_method(WrnCodegen *g, WMethod *m) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    g->current_class = m->owner;
    g->current_method = m;
    m->native_midframe_guard = false;

    g->nfunc_locals = 0;
    g->func_fast_temp_start = g->fast_temp_next;
    g->fast_bc = 0;
    g->fast_is_closure = false;
    g->fast_uses_self_fields = false;
    MicroBuf body;
    mb_init(&body);
    MicroBuf *saved_out = g->out;
    g->out = &body;
    if (!m->is_static && g->feat_deopt && m->native_bytecode) {
        g->fast_bc = (WrnBcGen *)m->native_bytecode;
        g->fast_proto_id = m->id;
        g->fast_vsp = 0;
        g->fast_nloops = 0;
        g->fast_guard_count = 0;
        memset(g->fast_known_fields, 0, sizeof(g->fast_known_fields));
        if (m->kind == WM_GETTER && m->getter_expr) {
            int t = wrn_emit_fast_expr_new(g, m->getter_expr, 1);
            wrn_fast_vpop(g);
            mb_printf(&body, "    return wrn_ft%d;\n", t);
        } else {
            wrn_emit_fast_stmt_new(g, m->body, 1);
        }
        m->native_midframe_guard = g->fast_guard_count > 0;
    } else if (m->kind == WM_GETTER && m->getter_expr) {
        mb_puts(&body, "    return ");
        wrn_emit_fast_expr(g, m->getter_expr);
        mb_puts(&body, ";\n");
    } else {
        wrn_emit_fast_stmt(g, m->body, 1);
    }
    g->out = saved_out;

    wrn_emit_fast_signature(g, m, true);
    mb_puts(g->out, " {\n");
    for (int i = 0; i < g->nfunc_locals; i++) {
        WLocal *l = g->func_locals[i];
        if (l->native_ty == 1)
            mb_printf(g->out, "    double %s = 0.0;\n", wrn_local_c(g, l));
        else
            mb_printf(g->out, "    int %s = 0;\n", wrn_local_c(g, l));
    }
    for (int t = g->func_fast_temp_start; t < g->fast_temp_next; t++) {
        if (g->fast_temp_ty[t] == 1)
            mb_printf(g->out, "    double wrn_ft%d = 0.0;\n", t);
        else
            mb_printf(g->out, "    int wrn_ft%d = 0;\n", t);
    }
    if (body.len) mb_puts(g->out, body.data);
    mb_puts(g->out, "    return 0.0;\n}\n\n");
    mb_free(&body);
    g->current_class = saved_c;
    g->current_method = saved_m;
}

static void wrn_emit_method(WrnCodegen *g, WMethod *m) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    WClosure *saved_closure = g->current_closure;
    int saved_mod_id = g->emit_mod_id;
    int saved_vm_track = g->emit_vm_track;
    g->current_class = m->owner;
    g->current_method = m;
    g->current_closure = NULL;
    g->emit_mod_id = (m->owner && m->owner->module) ? m->owner->module->native_id : -1;
    g->emit_vm_track = g->feat_vm && !m->is_foreign && g->emit_mod_id >= 0;

    if (m->is_foreign) {
        g->emit_vm_track = 0;
        wrn_emit_signature_named(g, wrn_fn_c(g, m));
        mb_puts(g->out, " {\n");
        if (m->owner && m->owner->native_kind == WRN_CLASS_NATIVE_META) {
            bool ok = true;
            if (strcmp(m->name, "compile_") == 0 && m->nparams == 3) {
                mb_puts(g->out, "    (void)argc; return wrn_meta_compile(argv[0], argv[1], argv[2]);\n");
            } else if (strcmp(m->name, "getModuleVariables_") == 0 && m->nparams == 1) {
                mb_puts(g->out, "    (void)argc; return wrn_meta_get_module_variables(argv[0]);\n");
            } else ok = false;
            if (!ok)
                w_error(m->line, m->col,
                        "unsupported foreign method '%s' on built-in Meta", m->name);
            mb_puts(g->out, "}\n\n");
            g->current_class = saved_c;
            g->current_method = saved_m;
            g->current_closure = saved_closure;
            g->emit_mod_id = saved_mod_id;
            g->emit_vm_track = saved_vm_track;
            return;
        }
        if (m->owner && m->owner->native_kind == WRN_CLASS_NATIVE_RANDOM) {
            bool ok = true;
            if (strcmp(m->name, "seed_") == 0) {
                if (m->nparams == 0)
                    mb_puts(g->out, "    (void)argc; (void)argv; return wrn_random_seed0(self);\n");
                else if (m->nparams == 1)
                    mb_puts(g->out, "    (void)argc; return wrn_random_seed1(self, argv[0]);\n");
                else if (m->nparams == 16)
                    mb_puts(g->out, "    (void)argc; return wrn_random_seed16(self, argv);\n");
                else ok = false;
            } else if (strcmp(m->name, "float") == 0 && m->nparams == 0) {
                mb_puts(g->out, "    (void)argc; (void)argv; return wrn_random_float(self);\n");
            } else if (strcmp(m->name, "int") == 0 && m->nparams == 0) {
                mb_puts(g->out, "    (void)argc; (void)argv; return wrn_random_int0(self);\n");
            } else {
                ok = false;
            }
            if (!ok)
                w_error(m->line, m->col,
                        "unsupported foreign method '%s' on built-in Random", m->name);
        } else {
            mb_puts(g->out, "    (void)self; (void)argc; (void)argv; return wrn_null();\n");
        }
        mb_puts(g->out, "}\n\n");
        g->current_class = saved_c;
        g->current_method = saved_m;
        g->current_closure = saved_closure;
        g->emit_mod_id = saved_mod_id;
        g->emit_vm_track = saved_vm_track;
        return;
    }

    if (m->native_numeric_fast && g->feat_deopt && m->native_bytecode) {
        const char *deopt_fn = m->kind == WM_CTOR ? wrn_init_c(g, m)
                                                   : wrn_fn_c(g, m);
        wrn_emit_signature_named(g, deopt_fn);
        mb_puts(g->out, " {\n");
        mb_puts(g->out, "    if (!wrn_deopt_forced() && (");
        wrn_emit_fast_guard_cond(g, m);
        mb_puts(g->out, ")) {\n");
        if (m->kind == WM_CTOR) {
            mb_puts(g->out, "        (void)wrn_num(");
            mb_printf(g->out, "%s(", wrn_fast_c(g, m));
            wrn_emit_fast_call_args(g, m);
            mb_puts(g->out, "));\n        return self;\n    }\n");
        } else if (m->native_midframe_guard) {
            mb_puts(g->out, "        wrn_deopt_box_set = 0;\n");
            mb_puts(g->out, "        double wrn_fres = ");
            mb_printf(g->out, "%s(", wrn_fast_c(g, m));
            wrn_emit_fast_call_args(g, m);
            mb_puts(g->out, ");\n");
            mb_puts(g->out, "        if (wrn_deopt_box_set) return wrn_deopt_take_box();\n");
            mb_puts(g->out, "        return wrn_num(wrn_fres);\n    }\n");
        } else {
            mb_puts(g->out, "        return wrn_num(");
            mb_printf(g->out, "%s(", wrn_fast_c(g, m));
            wrn_emit_fast_call_args(g, m);
            mb_puts(g->out, "));\n    }\n");
        }
        mb_printf(g->out, "    return wrn_deopt_call(&wrn_bc_proto_%d, self, argc, argv);\n",
                  m->id);
        mb_puts(g->out, "}\n\n");
        if (m->kind == WM_CTOR) {
            mb_printf(g->out, "static WrnVal %s(WrnVal self, int argc, WrnVal *argv) {\n",
                      wrn_fn_c(g, m));
            mb_puts(g->out, "    (void)self;\n");
            mb_printf(g->out, "    WrnVal wrn_obj = wrn_new_obj(&%s);\n",
                      wrn_class_c(g, m->owner));
            mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
            mb_puts(g->out, "    wrn_root_push(&wrn_obj);\n");
            mb_printf(g->out, "    (void)%s(wrn_obj, argc, argv);\n", wrn_init_c(g, m));
            mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n");
            mb_puts(g->out, "    return wrn_obj;\n");
            mb_puts(g->out, "}\n\n");
        }
        g->current_class = saved_c;
        g->current_method = saved_m;
        g->current_closure = saved_closure;
        g->emit_mod_id = saved_mod_id;
        g->emit_vm_track = saved_vm_track;
        return;
    }

    wrn_begin_function(g);
    for (int i = 0; i < m->nparams; i++)
        wrn_add_func_local(g, m->params[i].local);

    bool need_roots = wrn_method_needs_roots(m);
    bool saved_needs_roots = g->current_needs_roots;
    g->current_needs_roots = need_roots;
    MicroBuf body;
    mb_init(&body);
    MicroBuf *saved_out = g->out;
    g->out = &body;
    if (m->kind == WM_GETTER && m->getter_expr) {
        if (!wrn_optional_module(g))
            mb_printf(&body, "    wrn_err_line = %d;\n", m->line);
        mb_puts(&body, "    wrn_ret = ");
        wrn_emit_expr(g, m->getter_expr);
        mb_puts(&body, ";\n");
    } else {
        wrn_emit_stmt(g, m->body, 1);
    }
    g->out = saved_out;
    g->current_needs_roots = saved_needs_roots;

    const char *body_fn = m->kind == WM_CTOR ? wrn_init_c(g, m) : wrn_fn_c(g, m);
    wrn_emit_signature_named(g, body_fn);
    mb_puts(g->out, " {\n");
    if (m->native_numeric_fast) {
        mb_puts(g->out, "    if (");
        wrn_emit_fast_guard_cond(g, m);
        mb_puts(g->out, ") return wrn_num(");
        mb_printf(g->out, "%s(", wrn_fast_c(g, m));
        wrn_emit_fast_call_args(g, m);
        mb_puts(g->out, "));\n");
    }
    if (g->feat_vm && g->emit_vm_track)
        mb_printf(g->out, "    wrn_vm_mod_enter(%d);\n", g->emit_mod_id);
    if (need_roots) {
        mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
        if (!m->is_static) mb_puts(g->out, "    wrn_root_push(&self);\n");
    }
    mb_puts(g->out, "    WrnVal wrn_ret = wrn_null();\n");
    wrn_emit_root_decls(g);
    if (m->kind != WM_GETTER || !m->getter_expr) wrn_nongc_stmt(m->body);
    if (need_roots) wrn_emit_root_pushes(g);
    mb_puts(g->out, "    (void)self; (void)argc; (void)argv;\n");
    for (int i = 0; i < m->nparams; i++) {
        WLocal *pl = m->params[i].local;
        if (pl->native_captured)
            mb_printf(g->out,
                      "    %s = wrn_cell_new((argc > %d) ? argv[%d] : wrn_null());\n",
                      wrn_local_c(g, pl), i, i);
        else
            mb_printf(g->out,
                      "    %s = (argc > %d) ? argv[%d] : wrn_null();\n",
                      wrn_local_c(g, pl), i, i);
    }
    if (body.len) mb_puts(g->out, body.data);
    if (m->kind != WM_GETTER) {
        if (m->kind == WM_CTOR) mb_puts(g->out, "    wrn_ret = self;\n");
        else mb_puts(g->out, "    wrn_ret = wrn_null();\n");
    }
    if (g->feat_vm && g->emit_vm_track)
        mb_puts(g->out, "    wrn_vm_mod_leave();\n");
    if (need_roots) mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n");
    mb_puts(g->out, "    return wrn_ret;\n");
    mb_puts(g->out, "}\n\n");

    if (m->kind == WM_CTOR) {
        mb_printf(g->out, "static WrnVal %s(WrnVal self, int argc, WrnVal *argv) {\n",
                  wrn_fn_c(g, m));
        mb_puts(g->out, "    (void)self;\n");
        mb_printf(g->out, "    WrnVal wrn_obj = wrn_new_obj(&%s);\n", wrn_class_c(g, m->owner));
        mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
        mb_puts(g->out, "    wrn_root_push(&wrn_obj);\n");
        mb_printf(g->out, "    (void)%s(wrn_obj, argc, argv);\n", body_fn);
        mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n");
        mb_puts(g->out, "    return wrn_obj;\n");
        mb_puts(g->out, "}\n\n");
    }

    mb_free(&body);
    g->current_class = saved_c;
    g->current_method = saved_m;
    g->current_closure = saved_closure;
    g->emit_mod_id = saved_mod_id;
    g->emit_vm_track = saved_vm_track;
}

static void wrn_emit_fast_closure(WrnCodegen *g, WClosure *cl) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    WClosure *saved_cl = g->current_closure;
    g->current_class = cl->owner_class;
    g->current_method = cl->owner_method;
    g->current_closure = cl;
    g->nfunc_locals = 0;
    g->func_fast_temp_start = g->fast_temp_next;
    g->fast_bc = (WrnBcGen *)cl->native_bytecode;
    g->fast_proto_id = cl->id;
    g->fast_is_closure = true;
    g->fast_uses_self_fields = false;
    g->fast_vsp = 0;
    g->fast_nloops = 0;
    g->fast_guard_count = 0;
    memset(g->fast_known_fields, 0, sizeof(g->fast_known_fields));

    MicroBuf body;
    mb_init(&body);
    MicroBuf *saved_out = g->out;
    g->out = &body;
    wrn_emit_fast_stmt_new(g, cl->body, 1);
    g->out = saved_out;
    cl->native_midframe_guard = g->fast_guard_count > 0;
    cl->native_fast_uses_fields = g->fast_uses_self_fields;

    mb_printf(g->out, "static double wrn_fastcl_%d(WrnClosure *wrn_cl, WrnObj *wrn_self",
              cl->id);
    for (int i = 0; i < cl->nparams; i++) {
        mb_puts(g->out, ", double ");
        mb_puts(g->out, wrn_local_c(g, cl->params[i].local));
    }
    mb_puts(g->out, ") {\n");
    for (int i = 0; i < g->nfunc_locals; i++) {
        WLocal *l = g->func_locals[i];
        if (l->native_ty == 1)
            mb_printf(g->out, "    double %s = 0.0;\n", wrn_local_c(g, l));
        else
            mb_printf(g->out, "    int %s = 0;\n", wrn_local_c(g, l));
    }
    for (int t = g->func_fast_temp_start; t < g->fast_temp_next; t++) {
        if (g->fast_temp_ty[t] == 1)
            mb_printf(g->out, "    double wrn_ft%d = 0.0;\n", t);
        else
            mb_printf(g->out, "    int wrn_ft%d = 0;\n", t);
    }
    if (body.len) mb_puts(g->out, body.data);
    mb_puts(g->out, "    return 0.0;\n}\n\n");
    mb_free(&body);

    g->current_class = saved_c;
    g->current_method = saved_m;
    g->current_closure = saved_cl;
}


#define WRN_NATIVE_CHUNK_STMTS 512

static bool wrn_chunk_expr_ok(WExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT:
        case WE_BOOL:
        case WE_STRING:
        case WE_NULL:
            return true;
        case WE_VAR:
            if (e->upval_ref) return false;
            return e->local && e->local->is_global;
        case WE_MEMBER:
            return wrn_chunk_expr_ok(e->as.member.obj);
        case WE_BINARY:
            return wrn_chunk_expr_ok(e->as.binary.left) &&
                   wrn_chunk_expr_ok(e->as.binary.right);
        case WE_UNARY:
            return wrn_chunk_expr_ok(e->as.unary.operand);
        case WE_TERNARY:
            return wrn_chunk_expr_ok(e->as.ternary.cond) &&
                   wrn_chunk_expr_ok(e->as.ternary.then_e) &&
                   wrn_chunk_expr_ok(e->as.ternary.else_e);
        case WE_CALL:
            if (e->call_kind == WCALL_SUPER ||
                e->call_kind == WCALL_FIBER_NEW ||
                e->call_kind == WCALL_FIBER_YIELD ||
                e->call_kind == WCALL_FIBER_ABORT)
                return false;
            if (e->call_kind == WCALL_INSTANCE && e->receiver == NULL)
                return false;
            for (int i = 0; i < e->as.call.nargs; i++)
                if (!wrn_chunk_expr_ok(e->as.call.args[i])) return false;
            return wrn_chunk_expr_ok(e->as.call.callee);
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                if (!wrn_chunk_expr_ok(e->as.list.items[i])) return false;
            return true;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++)
                if (!wrn_chunk_expr_ok(e->as.map.keys[i]) ||
                    !wrn_chunk_expr_ok(e->as.map.vals[i])) return false;
            return true;
        case WE_INDEX:
            if (!wrn_chunk_expr_ok(e->as.index.obj)) return false;
            for (int i = 0; i < e->as.index.nindices; i++)
                if (!wrn_chunk_expr_ok(e->as.index.indices[i])) return false;
            return true;
        default:
            return false;
    }
}

static bool wrn_closure_chunkable(WClosure *cl) {
    if (!cl || cl->nparams != 0 || cl->nupvals != 0 ||
        cl->owner_class || cl->owner_method)
        return false;
    if (!cl->body || cl->body->kind != WS_BLOCK) return false;
    int effective = 0;
    for (int i = 0; i < cl->body->as.block.n; i++) {
        WStmt *st = cl->body->as.block.items[i];
        if (!st) return false;
        if (st->kind == WS_EXPR && wrn_expr_is_pure_literal(st->as.expr.expr))
            continue;
        if (st->kind != WS_EXPR) return false;
        if (!wrn_chunk_expr_ok(st->as.expr.expr)) return false;
        effective++;
    }
    return effective > WRN_NATIVE_CHUNK_STMTS;
}

static void wrn_emit_closure_chunked(WrnCodegen *g, WClosure *cl) {
    WStmt *body = cl->body;
    int n = body->as.block.n;
    int nchunks = 0;
    for (int start = 0; start < n; start += WRN_NATIVE_CHUNK_STMTS) {
        int end = start + WRN_NATIVE_CHUNK_STMTS;
        if (end > n) end = n;
        wrn_begin_function(g);
        MicroBuf cb;
        mb_init(&cb);
        MicroBuf *saved_out = g->out;
        g->out = &cb;
        for (int i = start; i < end; i++)
            wrn_emit_scoped_stmt(g, body->as.block.items[i], 1);
        g->out = saved_out;
        mb_printf(g->out, "static void wrn_clchunk_%d_%d(void) {\n",
                  cl->id, nchunks);
        mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
        wrn_emit_root_decls(g);
        wrn_emit_root_pushes(g);
        if (cb.len) mb_puts(g->out, cb.data);
        mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n}\n\n");
        mb_free(&cb);
        nchunks++;
    }
    mb_printf(g->out, "static WrnVal wrn_clfn_%d(WrnClosure *wrn_cl, int argc, WrnVal *argv) {\n",
              cl->id);
    if (g->feat_vm && g->emit_vm_track)
        mb_printf(g->out, "    wrn_vm_mod_enter(%d);\n", g->emit_mod_id);
    mb_puts(g->out, "    (void)wrn_cl; (void)argc; (void)argv;\n");
    for (int k = 0; k < nchunks; k++)
        mb_printf(g->out, "    wrn_clchunk_%d_%d();\n", cl->id, k);
    if (g->feat_vm && g->emit_vm_track)
        mb_puts(g->out, "    wrn_vm_mod_leave();\n");
    mb_puts(g->out, "    return wrn_null();\n}\n\n");
}

static void wrn_emit_closure(WrnCodegen *g, WClosure *cl) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    WClosure *saved_closure = g->current_closure;
    int saved_mod_id = g->emit_mod_id;
    int saved_vm_track = g->emit_vm_track;
    g->current_class = cl->owner_class;
    g->current_method = cl->owner_method;
    g->current_closure = cl;
    WModule *cl_mod = cl->native_module;
    if (!cl_mod && cl->owner_class) cl_mod = cl->owner_class->module;
    if (!cl_mod && cl->owner_method && cl->owner_method->owner)
        cl_mod = cl->owner_method->owner->module;
    g->emit_mod_id = cl_mod ? cl_mod->native_id : -1;
    g->emit_vm_track = g->feat_vm && g->emit_mod_id >= 0;

    if (cl->native_numeric_fast && g->feat_deopt && cl->native_bytecode) {
        wrn_emit_fast_closure(g, cl);
        mb_printf(g->out, "static WrnVal wrn_clfn_%d(WrnClosure *wrn_cl, int argc, WrnVal *argv) {\n",
                  cl->id);
        mb_printf(g->out, "    wrn_err_line = %d;\n", cl->line);
        mb_puts(g->out, "    if (!wrn_deopt_forced() && (wrn_cl != 0");
        if (cl->nparams == 0) {
            mb_puts(g->out, " && argc == 0");
        } else {
            mb_printf(g->out, " && argc == %d && argv != 0", cl->nparams);
            for (int i = 0; i < cl->nparams; i++)
                mb_printf(g->out, " && wrn_v_tag(argv[%d]) == WRV_NUM", i);
        }
        if (cl->native_fast_uses_fields && cl->owner_class)
            mb_printf(g->out,
                      " && wrn_v_tag(wrn_cl->self) == WRV_OBJ && ((WrnObj *)wrn_v_ptr(wrn_cl->self)) != 0 && wrn_class_is_a(((WrnObj *)wrn_v_ptr(wrn_cl->self))->cls, &%s)",
                      wrn_class_c(g, cl->owner_class));
        mb_puts(g->out, ")) {\n");
        if (cl->native_midframe_guard) {
            mb_puts(g->out, "        wrn_deopt_box_set = 0;\n");
            mb_printf(g->out, "        double wrn_fres = wrn_fastcl_%d(wrn_cl, %s",
                      cl->id, cl->native_fast_uses_fields ? "((WrnObj *)wrn_v_ptr(wrn_cl->self))" : "0");
            for (int i = 0; i < cl->nparams; i++)
                mb_printf(g->out, ", wrn_v_dbl(argv[%d])", i);
            mb_puts(g->out, ");\n");
            mb_puts(g->out, "        if (wrn_deopt_box_set) return wrn_deopt_take_box();\n");
            mb_puts(g->out, "        return wrn_num(wrn_fres);\n    }\n");
        } else {
            mb_printf(g->out, "        return wrn_num(wrn_fastcl_%d(wrn_cl, %s",
                      cl->id, cl->native_fast_uses_fields ? "((WrnObj *)wrn_v_ptr(wrn_cl->self))" : "0");
            for (int i = 0; i < cl->nparams; i++)
                mb_printf(g->out, ", wrn_v_dbl(argv[%d])", i);
            mb_puts(g->out, "));\n    }\n");
        }
        mb_puts(g->out, "    WrnVal self = wrn_cl ? wrn_cl->self : wrn_null();\n");
        mb_printf(g->out,
                  "    return wrn_deopt_call_cl(&wrn_bc_cl_proto_%d, wrn_cl, self, argc, argv);\n",
                  cl->id);
        mb_puts(g->out, "}\n\n");
        g->current_class = saved_c;
        g->current_method = saved_m;
        g->current_closure = saved_closure;
        g->emit_mod_id = saved_mod_id;
        g->emit_vm_track = saved_vm_track;
        return;
    }

    if (wrn_closure_chunkable(cl)) {
        wrn_emit_closure_chunked(g, cl);
        g->current_class = saved_c;
        g->current_method = saved_m;
        g->current_closure = saved_closure;
        g->emit_mod_id = saved_mod_id;
        g->emit_vm_track = saved_vm_track;
        return;
    }
    wrn_begin_function(g);
    for (int i = 0; i < cl->nparams; i++)
        wrn_add_func_local(g, cl->params[i].local);

    bool need_roots = wrn_closure_needs_roots(cl);
    bool saved_needs_roots = g->current_needs_roots;
    g->current_needs_roots = need_roots;
    MicroBuf body;
    mb_init(&body);
    MicroBuf *saved_out = g->out;
    g->out = &body;
    wrn_emit_stmt(g, cl->body, 1);
    g->out = saved_out;
    g->current_needs_roots = saved_needs_roots;

    mb_printf(g->out, "static WrnVal wrn_clfn_%d(WrnClosure *wrn_cl, int argc, WrnVal *argv) {\n",
              cl->id);
    if (g->feat_vm && g->emit_vm_track)
        mb_printf(g->out, "    wrn_vm_mod_enter(%d);\n", g->emit_mod_id);
    if (need_roots) mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
    mb_puts(g->out, "    WrnVal self = wrn_cl ? wrn_cl->self : wrn_null();\n");
    if (need_roots) mb_puts(g->out, "    wrn_root_push(&self);\n");
    mb_puts(g->out, "    WrnVal wrn_ret = wrn_null();\n");
    wrn_emit_root_decls(g);
    wrn_nongc_stmt(cl->body);
    if (need_roots) wrn_emit_root_pushes(g);
    mb_puts(g->out, "    (void)wrn_cl; (void)argc; (void)argv;\n");
    for (int i = 0; i < cl->nparams; i++) {
        WLocal *pl = cl->params[i].local;
        if (pl->native_captured)
            mb_printf(g->out,
                      "    %s = wrn_cell_new((argc > %d) ? argv[%d] : wrn_null());\n",
                      wrn_local_c(g, pl), i, i);
        else
            mb_printf(g->out,
                      "    %s = (argc > %d) ? argv[%d] : wrn_null();\n",
                      wrn_local_c(g, pl), i, i);
    }
    if (body.len) mb_puts(g->out, body.data);
    mb_puts(g->out, "    wrn_ret = wrn_null();\n");
    if (g->feat_vm && g->emit_vm_track)
        mb_puts(g->out, "    wrn_vm_mod_leave();\n");
    if (need_roots) mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n");
    mb_puts(g->out, "    return wrn_ret;\n");
    mb_puts(g->out, "}\n\n");
    mb_free(&body);
    g->current_class = saved_c;
    g->current_method = saved_m;
    g->current_closure = saved_closure;
    g->emit_mod_id = saved_mod_id;
    g->emit_vm_track = saved_vm_track;
}

static const char *wrn_kind_c(WMethod *m) {
    if (m->kind == WM_CTOR) return "WRN_CTOR";
    return m->is_static ? "WRN_STATIC" : "WRN_INSTANCE";
}



static int wrn_numeric_global_chunk(WModule *mod, int start, int end, int *base_out) {
    int base = 0;
    for (int i = start; i < end; i++) {
        WStmt *st = mod->top[i];
        if (!st || st->kind != WS_VAR || !st->as.var.local ||
            !st->as.var.local->is_global || st->as.var.local->native_captured)
            return 0;
        WExpr *e = st->as.var.init;
        if (!e || (e->kind != WE_INT && e->kind != WE_FLOAT)) return 0;
        int id = st->as.var.local->id;
        if (i == start) base = id;
        else if (id != base + (i - start)) return 0;
    }
    if (end - start < 32) return 0;
    *base_out = base;
    return 1;
}

static void wrn_emit_module_init_chunked(WrnCodegen *g, WModule *mod) {
    int n = mod->ntop;
    int nchunks = 0;
    for (int start = 0; start < n; start += WRN_NATIVE_CHUNK_STMTS) {
        int end = start + WRN_NATIVE_CHUNK_STMTS;
        if (end > n) end = n;
        int num_base = 0;
        int numeric = g->global_array_mode &&
                      wrn_numeric_global_chunk(mod, start, end, &num_base);
        if (numeric) {
            mb_printf(g->out, "static const double wrn_ginit_%d_%d[%d] = {\n",
                      mod->native_id, nchunks, end - start);
            for (int q = start; q < end; q++) {
                if ((q - start) % 8 == 0) mb_puts(g->out, "    ");
                WExpr *e = mod->top[q]->as.var.init;
                double d = e->kind == WE_INT ? (double)e->as.ival : e->as.fval;
                char buf[64];
                snprintf(buf, sizeof(buf), "%.17g", d);
                if (!strpbrk(buf, ".eE")) {
                    size_t bl = strlen(buf);
                    if (bl + 3 < sizeof(buf)) { buf[bl++] = '.'; buf[bl++] = '0'; buf[bl] = '\0'; }
                }
                mb_printf(g->out, "%s%s", buf, q + 1 == end ? "" : ",");
                if ((q - start) % 8 == 7 && q + 1 < end) mb_puts(g->out, "\n");
            }
            mb_puts(g->out, "\n};\n");
        }
        wrn_begin_function(g);
        MicroBuf cb;
        mb_init(&cb);
        MicroBuf *saved_out = g->out;
        g->out = &cb;
        if (numeric) {
            mb_printf(g->out,
                      "for (int wrn_gi = 0; wrn_gi < %d; wrn_gi++) wrn_gv[%d + wrn_gi] = wrn_num(wrn_ginit_%d_%d[wrn_gi]);\n",
                      end - start, num_base, mod->native_id, nchunks);
        } else {
            for (int i = start; i < end; i++)
                wrn_emit_scoped_stmt(g, mod->top[i], 1);
        }
        g->out = saved_out;
        mb_printf(g->out, "static void wrn_modchunk_%d_%d(void) {\n",
                  mod->native_id, nchunks);
        mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
        wrn_emit_root_decls(g);
        wrn_emit_root_pushes(g);
        if (cb.len) mb_puts(g->out, cb.data);
        mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n}\n\n");
        mb_free(&cb);
        nchunks++;
    }
    mb_printf(g->out, "static void wrn_mod_init_%d(void) {\n", mod->native_id);
    if (g->feat_vm && g->emit_vm_track)
        mb_printf(g->out, "    wrn_vm_mod_enter(%d);\n", mod->native_id);
    for (int k = 0; k < nchunks; k++)
        mb_printf(g->out, "    wrn_modchunk_%d_%d();\n", mod->native_id, k);
    if (g->feat_vm && g->emit_vm_track)
        mb_puts(g->out, "    wrn_vm_mod_leave();\n");
    mb_puts(g->out, "}\n\n");
}

static void wrn_emit_module_init(WrnCodegen *g, WModule *mod) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    WClosure *saved_cl = g->current_closure;
    WModule *saved_mod = g->current_module;
    int saved_mod_id = g->emit_mod_id;
    int saved_vm_track = g->emit_vm_track;
    g->current_class = NULL;
    g->current_method = NULL;
    g->current_closure = NULL;
    g->current_module = mod;
    g->emit_mod_id = mod->native_id;
    g->emit_vm_track = g->feat_vm;
    g->current_needs_roots = true;
    g->in_module_init = true;
    if (!mod->native_load_failed && !mod->native_compile_failed &&
        mod->ntop > WRN_NATIVE_CHUNK_STMTS) {
        wrn_emit_module_init_chunked(g, mod);
        g->in_module_init = false;
        g->current_class = saved_c;
        g->current_method = saved_m;
        g->current_closure = saved_cl;
        g->current_module = saved_mod;
        g->emit_mod_id = saved_mod_id;
        g->emit_vm_track = saved_vm_track;
        return;
    }
    wrn_begin_function(g);
    MicroBuf body;
    mb_init(&body);
    MicroBuf *saved_out = g->out;
    g->out = &body;
    if (!mod->native_load_failed && !mod->native_compile_failed) {
        for (int i = 0; i < mod->ntop; i++)
            wrn_emit_scoped_stmt(g, mod->top[i], 1);
    }
    g->out = saved_out;
    g->in_module_init = false;

    mb_printf(g->out, "static void wrn_mod_init_%d(void) {\n", mod->native_id);
    if (g->feat_vm && g->emit_vm_track)
        mb_printf(g->out, "    wrn_vm_mod_enter(%d);\n", mod->native_id);
    mb_puts(g->out, "    size_t wrn_gc_base = wrn_root_top;\n");
    wrn_emit_root_decls(g);
    wrn_emit_root_pushes(g);
    if (body.len) mb_puts(g->out, body.data);
    mb_free(&body);
    if (g->feat_vm && g->emit_vm_track)
        mb_puts(g->out, "    wrn_vm_mod_leave();\n");
    mb_puts(g->out, "    wrn_root_pop_to(wrn_gc_base);\n}\n\n");
    g->current_class = saved_c;
    g->current_method = saved_m;
    g->current_closure = saved_cl;
    g->current_module = saved_mod;
    g->emit_mod_id = saved_mod_id;
    g->emit_vm_track = saved_vm_track;
}

static void wrn_emit_vm_module_metadata(WrnCodegen *g, WProgram *program,
                                         WrnInfo *info) {
    MicroBuf *out = g->out;
    for (int mi = 0; mi < program->nmodules; mi++) {
        WModule *mod = program->modules[mi];
        WLocal **ordered = NULL;
        int nordered = 0, capordered = 0;
        for (int i = 0; i < mod->ntop; i++) {
            WStmt *st = mod->top[i];
            if (st->kind == WS_VAR && st->as.var.local &&
                st->as.var.local->is_global) {
                if (nordered == capordered) {
                    capordered = capordered ? capordered * 2 : 8;
                    ordered = (WLocal **)realloc(ordered,
                                                 (size_t)capordered * sizeof(WLocal *));
                }
                ordered[nordered++] = st->as.var.local;
            } else if (st->kind == WS_CLASS && st->as.cls &&
                       st->as.cls->native_export) {
                if (nordered == capordered) {
                    capordered = capordered ? capordered * 2 : 8;
                    ordered = (WLocal **)realloc(ordered,
                                                 (size_t)capordered * sizeof(WLocal *));
                }
                ordered[nordered++] = st->as.cls->native_export;
            } else if (st->kind == WS_IMPORT) {
                for (int k = 0; k < st->as.import.nnames; k++) {
                    int idx = st->as.import.names[k].native_import_index;
                    if (idx < 0 || idx >= mod->nimports) continue;
                    WLocal *l = mod->imports[idx].local;
                    if (!l) continue;
                    if (nordered == capordered) {
                        capordered = capordered ? capordered * 2 : 8;
                        ordered = (WLocal **)realloc(ordered,
                                                     (size_t)capordered * sizeof(WLocal *));
                    }
                    ordered[nordered++] = l;
                }
            }
        }
        if (nordered > 0) {
            mb_printf(out, "static const WrnModVar wrn_modvars_%d[] = {\n", mi);
            for (int j = 0; j < nordered; j++) {
                mb_puts(out, "    {");
                wrn_c_string(g, ordered[j]->name);
                mb_printf(out, ", &%s},\n", wrn_local_c(g, ordered[j]));
            }
            mb_puts(out, "};\n");
        }
        mb_printf(out, "static WrnModuleRt wrn_vm_mod_%d = {", mi);
        wrn_c_string(g, mod->name);
        if (nordered > 0)
            mb_printf(out, ", wrn_modvars_%d, %d, 0, 0, 0};\n", mi, nordered);
        else
            mb_puts(out, ", 0, 0, 0, 0, 0};\n");
        free(ordered);
    }
    mb_puts(out, "static WrnModuleRt *wrn_vm_modules[] = {");
    for (int mi = 0; mi < program->nmodules; mi++) {
        if (mi) mb_puts(out, ", ");
        mb_printf(out, "&wrn_vm_mod_%d", mi);
    }
    mb_puts(out, "};\n");
    mb_puts(out, "\n");
}

static void wrn_emit_bc_proto_data(WrnCodegen *g, const char *prefix, int id,
                                   WrnBcGen *b) {
    mb_printf(g->out, "static const WrnBcInsn wrn_bc_%sins_%d[] = {\n", prefix, id);
    if (b->nins == 0)
        mb_puts(g->out, "    { WRN_OP_NOP, 0, 0, 0, 0, 0, 0 },\n");
    for (int i = 0; i < b->nins; i++) {
        WrnBcInsnGen *in = &b->ins[i];
        mb_printf(g->out, "    { %s, %d, %d, %d, %.17g, 0, 0 },\n",
                  wrn_bc_op_names[in->op], in->a, in->b, in->c, in->d);
    }
    mb_puts(g->out, "};\n");
    if (b->nfns > 0) {
        mb_printf(g->out, "static const WrnFn wrn_bc_%sfns_%d[] = {", prefix, id);
        for (int i = 0; i < b->nfns; i++) {
            if (i) mb_puts(g->out, ", ");
            mb_printf(g->out, "wrn_fn_%d", b->fns[i]->id);
        }
        mb_puts(g->out, "};\n");
    }
    mb_printf(g->out, "static const WrnBcProto wrn_bc_%sproto_%d = { ", prefix, id);
    if (b->nfns > 0)
        mb_printf(g->out, "wrn_bc_%sfns_%d, %d, ", prefix, id, b->nfns);
    else
        mb_puts(g->out, "0, 0, ");
    mb_printf(g->out, "%d, %d, %d, wrn_bc_%sins_%d, %d, 0, 1 };\n",
              b->next_temp_slot, b->nparams, b->is_instance, prefix, id, b->nins);
}

static void wrn_emit_bytecode_data(WrnCodegen *g, WProgram *program) {
    for (int ci = 0; ci < program->nclasses; ci++) {
        WClass *c = program->classes[ci];
        for (int mi = 0; mi < c->nmethods; mi++) {
            WMethod *m = &c->methods[mi];
            WrnBcGen *b = (WrnBcGen *)m->native_bytecode;
            if (!b || !m->native_numeric_fast) continue;
            wrn_emit_bc_proto_data(g, "", m->id, b);
        }
    }
    for (int i = 0; i < program->nclosures; i++) {
        WClosure *cl = program->closures[i];
        WrnBcGen *b = (WrnBcGen *)cl->native_bytecode;
        if (!b || !cl->native_numeric_fast) continue;
        wrn_emit_bc_proto_data(g, "cl_", cl->id, b);
    }
    mb_puts(g->out, "\n");
}

static void wren_native_emit(WProgram *program, WrnInfo *info, WArena *arena,
                              MicroBuf *out) {
    WrnCodegen g;
    memset(&g, 0, sizeof(g));
    g.arena = arena;
    g.info = info;
    g.out = out;
    g.global_array_mode = info->nglobals > 1024;
    g.current_needs_roots = true;

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (c->native_attrs_self)
            wrn_collect_lits_expr(&g, c->native_attrs_self);
        if (c->native_attrs_methods)
            wrn_collect_lits_expr(&g, c->native_attrs_methods);
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->native_attrs_map)
                wrn_collect_lits_expr(&g, m->native_attrs_map);
            if (m->kind == WM_GETTER && m->getter_expr)
                wrn_collect_lits_expr(&g, m->getter_expr);
            else
                wrn_collect_lits_stmt(&g, m->body);
        }
    }
    for (int mi = 0; mi < program->nmodules; mi++) {
        WModule *mod = program->modules[mi];
        for (int i = 0; i < mod->ntop; i++)
            wrn_collect_lits_stmt(&g, mod->top[i]);
    }
    for (int i = 0; i < program->nclasses; i++) {
        if (program->classes[i]->native_kind == WRN_CLASS_NATIVE_RANDOM)
            g.feat_random = 1;
        if (program->classes[i]->native_kind == WRN_CLASS_NATIVE_META)
            g.feat_vm = 1;
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++)
            if (c->methods[j].native_numeric_fast) g.feat_deopt = 1;
    }
    for (int i = 0; i < program->nclosures; i++)
        if (program->closures[i]->native_numeric_fast) g.feat_deopt = 1;
    WExpr **const_getters = NULL;
    int nconst_getters = 0, capconst_getters = 0;
    for (int ci = 0; ci < program->nclasses; ci++) {
        WClass *c = program->classes[ci];
        for (int mi = 0; mi < c->nmethods; mi++) {
            WMethod *m = &c->methods[mi];
            if (m->kind != WM_GETTER || m->is_foreign || !m->getter_expr)
                continue;
            WExpr *e = m->getter_expr;
            if (e->kind != WE_INT && e->kind != WE_FLOAT &&
                e->kind != WE_BOOL && e->kind != WE_NULL)
                continue;
            int found = -1;
            for (int k = 0; k < nconst_getters; k++) {
                WExpr *o = const_getters[k];
                if (o->kind != e->kind) continue;
                if (e->kind == WE_INT && o->as.ival == e->as.ival) { found = k; break; }
                if (e->kind == WE_FLOAT &&
                    memcmp(&o->as.fval, &e->as.fval, sizeof(double)) == 0) { found = k; break; }
                if (e->kind == WE_BOOL && o->as.bval == e->as.bval) { found = k; break; }
                if (e->kind == WE_NULL) { found = k; break; }
            }
            if (found < 0) {
                if (nconst_getters == capconst_getters) {
                    int ncap = capconst_getters ? capconst_getters * 2 : 8;
                    const_getters = (WExpr **)realloc(const_getters,
                        (size_t)ncap * sizeof(WExpr *));
                    if (!const_getters)
                        cf_die(0, "wren-native: out of memory collecting constant getters");
                    capconst_getters = ncap;
                }
                found = nconst_getters;
                const_getters[nconst_getters++] = e;
            }
            m->native_const_getter = found + 1;
            m->native_numeric_fast = false;
        }
    }
    if (info->nsymbols > 0) {
        g.sym_nongc = (int *)malloc(sizeof(int) * (size_t)info->nsymbols);
        if (!g.sym_nongc) cf_die(0, "wren-native: out of memory classifying symbols");
        for (int i = 0; i < info->nsymbols; i++) g.sym_nongc[i] = -1;
        g.nsym_nongc = info->nsymbols;
        for (int ci = 0; ci < program->nclasses; ci++) {
            WClass *c = program->classes[ci];
            for (int mi = 0; mi < c->nmethods; mi++) {
                WMethod *m = &c->methods[mi];
                if (m->native_sym < 0 || m->native_sym >= info->nsymbols) continue;
                bool ok = m->native_const_getter > 0;
                if (g.sym_nongc[m->native_sym] == -1)
                    g.sym_nongc[m->native_sym] = ok ? 1 : 0;
                else if (!ok)
                    g.sym_nongc[m->native_sym] = 0;
            }
        }
        for (int i = 0; i < info->nsymbols; i++)
            if (g.sym_nongc[i] < 0) g.sym_nongc[i] = 0;
    }
    if (g.feat_deopt) {
        for (int i = 0; i < program->nclasses; i++) {
            WClass *c = program->classes[i];
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                if (m->native_numeric_fast)
                    m->native_bytecode = wrn_bc_build_method(m);
            }
        }
        for (int i = 0; i < program->nclosures; i++) {
            WClosure *cl = program->closures[i];
            if (cl->native_numeric_fast)
                cl->native_bytecode = wrn_bc_build_closure(cl);
        }
        for (int i = 0; i < program->nclasses; i++) {
            WClass *c = program->classes[i];
            for (int j = 0; j < c->nmethods; j++) {
                WrnBcGen *b = (WrnBcGen *)c->methods[j].native_bytecode;
                if (!b) continue;
                for (int k = 0; k < b->nins; k++) {
                    WrnBcInsnGen *in = &b->ins[k];
                    if (in->op < 0 || in->op >= 64) continue;
                    g.bc_op_mask |= 1ULL << (unsigned)in->op;
                    if (in->op == WRN_OP_BINOP) g.bc_rop_mask |= 1u << (unsigned)in->a;
                    else if (in->op == WRN_OP_UNARY) g.bc_uop_mask |= 1u << (unsigned)in->a;
                    else if (in->op == WRN_OP_RANGE_INCL) g.bc_rop_mask |= 1u << WB_RANGE;
                    else if (in->op == WRN_OP_RANGE_EXCL) g.bc_rop_mask |= 1u << WB_RANGE_EXCL;
                }
            }
        }
        for (int i = 0; i < program->nclosures; i++) {
            WrnBcGen *b = (WrnBcGen *)program->closures[i]->native_bytecode;
            if (!b) continue;
            for (int k = 0; k < b->nins; k++) {
                WrnBcInsnGen *in = &b->ins[k];
                if (in->op < 0 || in->op >= 64) continue;
                g.bc_op_mask |= 1ULL << (unsigned)in->op;
                if (in->op == WRN_OP_BINOP) g.bc_rop_mask |= 1u << (unsigned)in->a;
                else if (in->op == WRN_OP_UNARY) g.bc_uop_mask |= 1u << (unsigned)in->a;
                else if (in->op == WRN_OP_RANGE_INCL) g.bc_rop_mask |= 1u << WB_RANGE;
                else if (in->op == WRN_OP_RANGE_EXCL) g.bc_rop_mask |= 1u << WB_RANGE_EXCL;
            }
        }
    }
    if (g.feat_vm) {
        g.bc_op_mask = ~0ULL;
        g.bc_rop_mask = (1u << 21) - 1u;
        g.bc_uop_mask = 7u;
    }

    for (int i = 0; i < program->nclasses; i++)
        if (program->classes[i]->native_parent_sequence) g.feat_seq = 1;
    if (g.feat_vm) {
        g.feat_fiber = 1; g.feat_seq = 1; g.feat_str_ops = 1;
        g.feat_coll_mut = 1; g.feat_random = 1;
        g.feat_map = 1; g.feat_str_core = 1; g.feat_ic = 1;
        g.feat_list = 1; g.feat_printall = 1; g.feat_same = 1;
        g.feat_num_ops = 1; g.feat_range = 1; g.feat_entry = 1;
        g.feat_closure = 1;
    }
    if (g.feat_fiber) g.feat_str_core = 1;
    if (g.feat_str_ops) { g.feat_str_core = 1; g.feat_list = 1; }
    if (g.feat_random) { g.feat_str_core = 1; g.feat_ic = 1; g.feat_map = 1; }
    if (g.feat_seq) { g.feat_str_core = 1; g.feat_ic = 1; g.feat_list = 1; }
    if (g.feat_map) { g.feat_str_core = 1; g.feat_ic = 1; }
    wrn_emit_runtime(&g);

    for (int k = 0; k < nconst_getters; k++) {
        WExpr *e = const_getters[k];
        mb_printf(out, "static WrnVal wrn_const_getter_%d(WrnVal self, int argc, WrnVal *argv) {\n", k);
        mb_puts(out, "    (void)self; (void)argc; (void)argv;\n    return ");
        if (e->kind == WE_INT)
            mb_printf(out, "wrn_num((double)%lldLL)", e->as.ival);
        else if (e->kind == WE_FLOAT) {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) { buf[n++] = '.'; buf[n++] = '0'; buf[n] = '\0'; }
            }
            mb_printf(out, "wrn_num((double)%s)", buf);
        } else if (e->kind == WE_BOOL)
            mb_printf(out, "wrn_bool(%d)", e->as.bval ? 1 : 0);
        else
            mb_puts(out, "wrn_null()");
        mb_puts(out, ";\n}\n\n");
    }
    free(const_getters);

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->native_const_getter > 0) continue;
            wrn_emit_signature(&g, m);
            mb_puts(out, ";\n");
            if (m->kind == WM_CTOR) {
                wrn_emit_signature_named(&g, wrn_init_c(&g, m));
                mb_puts(out, ";\n");
            }
        }
        for (int j = 0; j < c->nmethods; j++) {
            if (c->methods[j].native_numeric_fast) {
                wrn_emit_fast_signature(&g, &c->methods[j], false);
                mb_puts(out, ";\n");
            }
        }
    }
    for (int i = 0; i < program->nclosures; i++) {
        mb_printf(out, "static WrnVal wrn_clfn_%d(WrnClosure *wrn_cl, int argc, WrnVal *argv);\n",
                  program->closures[i]->id);
    }
    for (int i = 0; i < program->nmodules; i++)
        mb_printf(out, "static void wrn_mod_init_%d(void);\n",
                  program->modules[i]->native_id);
    mb_puts(out, "\n");
    if (g.feat_deopt) wrn_emit_bytecode_data(&g, program);

    for (int i = 0; i < program->nclasses; i++) {
        mb_printf(out, "static WrnClass %s;\n", wrn_class_c(&g, program->classes[i]));
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        bool runtime_methods = c->nmethods > 64;
        if (runtime_methods) {
            char **tab = NULL;
            int ntab = 0, captab = 0;
            int *fidx = (int *)malloc(sizeof(int) * (size_t)c->nmethods);
            int *iidx = (int *)malloc(sizeof(int) * (size_t)c->nmethods);
            if (!fidx || !iidx) cf_die(0, "wren-native: out of memory building method table");
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                const char *fn = wrn_fn_c(&g, m);
                int found = -1;
                for (int k = 0; k < ntab; k++)
                    if (strcmp(tab[k], fn) == 0) { found = k; break; }
                if (found < 0) {
                    if (ntab == captab) {
                        captab = captab ? captab * 2 : 8;
                        tab = (char **)realloc(tab, sizeof(char *) * (size_t)captab);
                        if (!tab) cf_die(0, "wren-native: out of memory building method table");
                    }
                    found = ntab;
                    tab[ntab++] = (char *)fn;
                }
                fidx[j] = found;
                iidx[j] = -1;
                if (m->kind == WM_CTOR) {
                    const char *in = wrn_init_c(&g, m);
                    found = -1;
                    for (int k = 0; k < ntab; k++)
                        if (strcmp(tab[k], in) == 0) { found = k; break; }
                    if (found < 0) {
                        if (ntab == captab) {
                            captab = captab ? captab * 2 : 8;
                            tab = (char **)realloc(tab, sizeof(char *) * (size_t)captab);
                            if (!tab) cf_die(0, "wren-native: out of memory building method table");
                        }
                        found = ntab;
                        tab[ntab++] = (char *)in;
                    }
                    iidx[j] = found;
                }
            }
            mb_printf(out, "static WrnMethod wrn_methods_%d[%d];\n", c->id, c->nmethods);
            mb_printf(out, "static WrnFn wrn_mfn_tab_%d[%d] = {", c->id, ntab);
            for (int k = 0; k < ntab; k++)
                mb_printf(out, "%s%s", k ? ", " : "", tab[k]);
            mb_puts(out, "};\n");
            mb_printf(out, "static const int wrn_m_meta_%d[%d] = {\n",
                      c->id, c->nmethods * 5);
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                int kind = m->kind == WM_CTOR ? 2 : (m->is_static ? 1 : 0);
                int fast_slot = 0;
                if (m->kind == WM_GETTER && m->native_numeric_fast &&
                    !m->is_static && m->getter_expr &&
                    m->getter_expr->kind == WE_FIELD && m->getter_expr->field)
                    fast_slot = m->getter_expr->field->slot + 1;
                mb_printf(out, "    %d, %d, %d, %d, %d,\n",
                          m->native_sym, kind, fidx[j], iidx[j], fast_slot);
            }
            mb_puts(out, "};\n");
            mb_printf(out, "static void wrn_init_methods_%d(void) {\n", c->id);
            mb_printf(out, "    for (int i = 0; i < %d; i++) {\n", c->nmethods);
            mb_printf(out, "        WrnMethod *m = &wrn_methods_%d[i];\n", c->id);
            mb_printf(out, "        const int *e = &wrn_m_meta_%d[i * 5];\n", c->id);
            mb_puts(out, "        m->sym = e[0];\n");
            mb_puts(out, "        m->kind = e[1];\n");
            mb_printf(out, "        m->fn = wrn_mfn_tab_%d[e[2]];\n", c->id);
            mb_puts(out, "        m->proto = 0;\n");
            mb_printf(out, "        m->owner = &%s;\n", wrn_class_c(&g, c));
            mb_printf(out, "        if (e[3] >= 0) m->init_fn = wrn_mfn_tab_%d[e[3]];\n", c->id);
            mb_puts(out, "        else m->init_fn = 0;\n");
            mb_puts(out, "        m->fast_slot = e[4];\n");
            mb_puts(out, "    }\n}\n");
            free(fidx); free(iidx); free(tab);
        } else if (c->nmethods > 0) {
            mb_printf(out, "static const WrnMethod wrn_methods_%d[] = {\n", c->id);
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                mb_printf(out, "    {%d, %s, %s, 0, &%s, ", m->native_sym,
                          wrn_kind_c(m), wrn_fn_c(&g, m), wrn_class_c(&g, c));
                if (m->kind == WM_CTOR) mb_puts(out, wrn_init_c(&g, m));
                else mb_puts(out, "0");
                int fast_slot = 0;
                if (m->kind == WM_GETTER && m->native_numeric_fast &&
                    !m->is_static && m->getter_expr &&
                    m->getter_expr->kind == WE_FIELD && m->getter_expr->field)
                    fast_slot = m->getter_expr->field->slot + 1;
                mb_printf(out, ", %d},\n", fast_slot);
            }
            mb_puts(out, "};\n");
        }
        char metabuf[512];
        snprintf(metabuf, sizeof(metabuf), "%s metaclass", c->name);
        mb_printf(out, "static WrnClass wrn_meta_%d = {", c->id);
        wrn_c_string(&g, metabuf);
        mb_puts(out, ", &wrn_builtin_class, 0, 0, 0};\n");
        mb_printf(out, "static WrnClass %s = {", wrn_class_c(&g, c));
        wrn_c_string(&g, c->name);
        if (c->parent) mb_printf(out, ", &%s", wrn_class_c(&g, c->parent));
        else if (c->native_parent_sequence) mb_puts(out, ", &wrn_builtin_sequence");
        else mb_puts(out, ", &wrn_builtin_object");
        mb_printf(out, ", %d, ", c->native_total_fields);
        if (c->nmethods > 0) mb_printf(out, "wrn_methods_%d, %d", c->id, c->nmethods);
        else mb_puts(out, "0, 0");
        mb_printf(out, ", %d", c->native_kind);
        mb_printf(out, ", 0, 0, &wrn_meta_%d};\n", c->id);
    }
    mb_puts(out, "\n");

    int wrn_max_gid = 0;
    for (int i = 0; i < info->nglobals; i++) {
        if (info->globals[i]->id > wrn_max_gid) wrn_max_gid = info->globals[i]->id;
    }
    if (g.global_array_mode) {
        mb_printf(out, "static WrnVal wrn_gv[%d];\n", wrn_max_gid + 1);
    } else {
        for (int i = 0; i < info->nglobals; i++) {
            mb_printf(out, "static WrnVal %s;\n", wrn_local_c(&g, info->globals[i]));
        }
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int k = 0; k < c->nsfields; k++)
            mb_printf(out, "static WrnVal %s;\n", wrn_sfield_c(&g, c, k));
    }
    for (int i = 0; i < g.nlits; i++) {
        mb_printf(out, "static WrnVal wrn_lit%d;\n", i);
    }
    for (int i = 0; i < program->nmodules; i++)
        mb_printf(out, "static int wrn_mod_state_%d;\n",
                  program->modules[i]->native_id);
    int wrn_nsfields = 0;
    for (int i = 0; i < program->nclasses; i++)
        wrn_nsfields += program->classes[i]->nsfields;
    int wrn_nroots = (g.global_array_mode ? 0 : info->nglobals) + g.nlits + wrn_nsfields;
    if (wrn_nroots > 0) {
        mb_puts(out, "static WrnVal *wrn_global_roots[] = {");
        int wrn_rn = 0;
        if (!g.global_array_mode) {
            for (int i = 0; i < info->nglobals; i++) {
                if (wrn_rn++) mb_puts(out, ", ");
                mb_printf(out, "&%s", wrn_local_c(&g, info->globals[i]));
            }
        }
        for (int i = 0; i < g.nlits; i++) {
            if (wrn_rn++) mb_puts(out, ", ");
            mb_printf(out, "&wrn_lit%d", i);
        }
        for (int i = 0; i < program->nclasses; i++) {
            WClass *c = program->classes[i];
            for (int k = 0; k < c->nsfields; k++) {
                if (wrn_rn++) mb_puts(out, ", ");
                mb_printf(out, "&%s", wrn_sfield_c(&g, c, k));
            }
        }
        mb_puts(out, "};\n");
    }
    mb_puts(out, "static WrnVal wrn_class_attributes(WrnClass *cls) {\n");
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (!c->native_attrs_local) continue;
        mb_printf(out, "    if (cls == &%s) return %s;\n",
                  wrn_class_c(&g, c), wrn_local_c(&g, c->native_attrs_local));
    }
    mb_puts(out, "    return wrn_null();\n}\n\n");
    if (g.feat_vm)
        wrn_emit_vm_module_metadata(&g, program, info);
    if (info->nsymbols > 0) {
        size_t blob_len = 0;
        for (int i = 0; i < info->nsymbols; i++)
            blob_len += strlen(info->symbols[i]) + 1;
        char *blob = (char *)w_alloc(arena, blob_len + 1);
        size_t boff = 0;
        for (int i = 0; i < info->nsymbols; i++) {
            size_t sl = strlen(info->symbols[i]) + 1;
            memcpy(blob + boff, info->symbols[i], sl);
            boff += sl;
        }
        mb_puts(out, "static const char *wrn_symbol_blob = ");
        wrn_c_string_len(&g, blob, blob_len);
        mb_puts(out, ";\n");
        mb_printf(out, "static const char *wrn_all_symbols[%d];\n", info->nsymbols);
        mb_puts(out, "static void wrn_init_symbols(void) {\n");
        mb_puts(out, "    const char *p = wrn_symbol_blob;\n");
        mb_printf(out, "    for (int i = 0; i < %d; i++) {\n", info->nsymbols);
        mb_puts(out, "        wrn_all_symbols[i] = p;\n");
        mb_puts(out, "        while (*p) p++;\n");
        mb_puts(out, "        p++;\n");
        mb_puts(out, "    }\n}\n");
    }
    mb_puts(out, "#define WRN_MAX_IC 4096\n");
    mb_puts(out, "static WrnIC wrn_ic_pool[WRN_MAX_IC];\n\n");

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            if (c->methods[j].native_numeric_fast)
                wrn_emit_fast_method(&g, &c->methods[j]);
        }
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            if (c->methods[j].native_const_getter > 0) continue;
            g.current_module = c->module;
            wrn_emit_method(&g, &c->methods[j]);
        }
    }
    for (int i = 0; i < program->nclosures; i++) {
        WClosure *cl = program->closures[i];
        g.current_module = cl->native_module;
        if (!g.current_module && cl->owner_class)
            g.current_module = cl->owner_class->module;
        if (!g.current_module && cl->owner_method && cl->owner_method->owner)
            g.current_module = cl->owner_method->owner->module;
        wrn_emit_closure(&g, cl);
    }

    g.current_class = NULL;
    g.current_method = NULL;
    g.current_closure = NULL;
    g.current_module = NULL;
    for (int mi = 0; mi < program->nmodules; mi++)
        wrn_emit_module_init(&g, program->modules[mi]);

    mb_puts(out, "int main(void) {\n");
    mb_puts(out, "    size_t wrn_gc_base = wrn_root_top;\n");
    mb_puts(out, "    wrn_gc_begin();\n");
    if (g.feat_fiber) mb_puts(out, "    wrn_fiber_init_root();\n");
    mb_puts(out, "    wrn_init_metaclasses();\n");
    if (info->nsymbols > 0)
        mb_puts(out, "    wrn_init_symbols();\n");
    mb_puts(out, "    WrnRtConfig wrn_cfg;\n");
    mb_puts(out, "    memset(&wrn_cfg, 0, sizeof(wrn_cfg));\n");
    if (wrn_nroots > 0) {
        mb_puts(out, "    wrn_cfg.gc_globals = wrn_global_roots;\n");
        mb_printf(out, "    wrn_cfg.gc_nglobals = %d;\n", wrn_nroots);
    }
    if (g.global_array_mode) {
        mb_puts(out, "    wrn_cfg.prog_globals = wrn_gv;\n");
        mb_printf(out, "    wrn_cfg.prog_nglobals = %d;\n", wrn_max_gid + 1);
    }
    if (info->nsymbols > 0) {
        mb_puts(out, "    wrn_cfg.sym_names = wrn_all_symbols;\n");
        mb_printf(out, "    wrn_cfg.nsymbols = %d;\n", info->nsymbols);
    }
    mb_puts(out, "    wrn_cfg.err_file = ");
    wrn_c_string(&g, (program->root && program->root->name)
                         ? program->root->name : "<unknown>");
    mb_puts(out, ";\n");
    mb_printf(out, "    wrn_cfg.tostring_sym = %d;\n", info->tostring_sym);
    mb_puts(out, "    wrn_rt_configure(&wrn_cfg);\n");
    if (wrn_nroots > 0) {
        mb_printf(out, "    for (int i = 0; i < %d; i++) *wrn_global_roots[i] = wrn_null();\n", wrn_nroots);
    }
    if (g.global_array_mode) {
        mb_printf(out, "    for (int i = 0; i < %d; i++) wrn_gv[i] = wrn_null();\n", wrn_max_gid + 1);
    }
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (c->nmethods > 64)
            mb_printf(out, "    wrn_init_methods_%d();\n", c->id);
    }
    if (g.feat_vm) {
        mb_printf(out, "    wrn_vm_register_modules(wrn_vm_modules, %d);\n",
                  program->nmodules);
        if (info->nsymbols > 0)
            mb_printf(out, "    wrn_vm_sym_init(wrn_all_symbols, %d);\n",
                      info->nsymbols);
    }
    for (int i = 0; i < g.nlits; i++) {
        mb_printf(out, "    wrn_lit%d = wrn_str_n(", i);
        wrn_c_string_len(&g, g.lits[i], g.lit_lens[i]);
        mb_printf(out, ", %zu);\n", g.lit_lens[i]);
    }
    int root_id = program->root ? program->root->native_id : 0;
    mb_printf(out, "    wrn_mod_state_%d = 1;\n", root_id);
    mb_printf(out, "    wrn_mod_init_%d();\n", root_id);
    mb_printf(out, "    wrn_mod_state_%d = 2;\n", root_id);
    mb_puts(out, "    wrn_root_pop_to(wrn_gc_base);\n");
    mb_puts(out, "    return 0;\n}\n");
    free(g.temp_may_ref);
    free(g.fast_temp_ty);
    free(g.fast_vstack);
    free(g.sym_nongc);
}
