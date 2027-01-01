#include "internal.h"
#include "cfabric_ir.h"
#include "range_update.h"
#include "diag.h"
#include "driver.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

/* Bindings use the lexical indices assigned in check.c. Immutable scalars
 * stay on wires. Mutable scalars and control-flow joins use flip-flops.
 * Slices and wide integers have two components. Records and fixed arrays
 * live in addressable storage owned by the caller or current frame. */
typedef uint16_t Wire;
typedef struct {
    RsTypeKind kind;
    int id;
    RsTypeKind elem;
    int elem_id;
    size_t len;
} Type;

typedef struct {
    Type type;
    Wire w, hi; /* hi also caches a packed word for immutable byte arrays */
} Value;


typedef struct {
    Value value;
    bool slots;
    bool memory; /* value.w is the address of a frame slot holding the value */
    Wire live;
    int drop;
    Type drop_ty;      /* when has_drop_ty: drop as this type instead
                          of value.type (transferred array temp bound
                          as a slice) */
    bool has_drop_ty;
    int live_idx;      /* >=0: live_base cell index; <0: temp cell
                          -(idx+1); valid when has_live_idx. The cell
                          address is recomputed at drop time because
                          wires created after setjmp may not survive
                          longjmp in registers/spill slots. */
    bool has_live_idx;
    int fn_id; /* 1-based function index when bound to a function item */
    int addr_spill_idx; /* jmp_buf-slack cell holding value.w for
                           post-longjmp drops; valid if has_addr_spill */
    bool has_addr_spill;
} Binding;

typedef struct Loop {
    struct Loop *parent;
    const RsStmt *stmt;
    const char *label;
    size_t label_len;
    unsigned base, next, end;
    Binding result;
    bool has_result;
    Type result_type;
} Loop;

typedef struct {
    uint32_t size, align;
    uint32_t *offsets;
    bool busy;
} Layout;

typedef struct {
    RsModule *mod;
    const RsFn *fn;
    IPCore *core;
    Layout *records, *tuples, *enums;
    int *drops;
    int *fn_core; /* fn index -> core id, -1 for external functions */
    int *fn_ext;  /* fn index -> extern id, -1 until registered */    bool *evaluating;
    uint32_t *static_offs; /* const index -> global data offset + 1 (0 = none) */
    Binding locals[256];
    const char *local_names[256];
    size_t local_name_lens[256];
    unsigned count;
    /* Expression temporaries with drops (array-literal backing
     * frames): registered at creation, dropped at statement end
     * unless transferred to a binding by bind(), and dropped
     * during panic unwinding. Live flags live in a heap cell
     * stack (temp_live_base) allocated per function. */
    struct TempReg { Wire addr; Type type; int drop; Wire live; unsigned live_idx; unsigned addr_idx; } temps[64];
    unsigned temp_count;
    /* Append-only snapshot of every temp registered in the current
     * fn: the live registry is popped at statement end during
     * lowering, so panic cleanup (emitted at fn end) needs this
     * separate list to drop temps still owned at panic time. */
    struct TempReg all_temps[512];
    unsigned all_temp_count;
    Wire temp_spill_base; /* addr spill cells in jmp_buf slack */
    Wire bind_spill_base; /* binding frame-addr spill cells after temp spills */
    unsigned bind_spill_count;
    Wire temp_live_base;
    bool in_cleanup; /* emitting unwind-cleanup drops: no nested
                        setjmp guards in drop glue */
    Wire panic_jb; /* active panic handler jmp_buf frame, or WIRE_NONE */
    int *enum_drops; /* enum id -> __drop fn index or -1 */
    Wire live_base; /* pre-zeroed live-flag cells past panic_jb, or
                       WIRE_NONE for flop-based flags (Verilog) */
    unsigned live_cap; /* number of cells in the live_base block */
    Loop *loop;
    Wire result;
    unsigned unroll;
    RsSpan span;
    /* Deferred thread spawns staged in the current function:
     * (JoinHandle outer wire, result type) per spawn site, so a
     * recv() on an empty channel can replay them before failing.
     * Reset at each function lowering. */
    Wire pending_spawn_wires[16];
    Type pending_spawn_types[16];
    Type pending_spawn_rets[16];
    unsigned pending_spawn_count;
    /* Per-closure-fn env blocks for env-converted move captures
     * (fn index -> env wire), allocated lazily at first direct
     * call in a host fn and reset between host fns. */
    Wire *closure_envs;
    int closure_env_created[64];
    unsigned closure_env_created_count;
    /* When lowering the initializer of `let x = expr;`, points at expr
     * so temporaries can tell whether they escape into the binding. */
    const RsExpr *let_root_init;
} Lower;

static Value expression(Lower *l, const RsExpr *e);
static Wire literal(const char *s, size_t n);
static int runtime(const char *name, bool print);
static void tag_store_ed(Lower *l, Wire dest, const RsEnumDef *ed, Wire v);
static void tag_store(Lower *l, Wire dest, Type et, Wire v);
static Wire tag(Lower *l, Value v);
static Wire vec_data_of(Lower *l, Wire h);
static Value block(Lower *l, const RsBlock *b, Type expected);
static void statement(Lower *l, const RsStmt *s);
static void return_value(Lower *l, Value v);

static const char *s_cur_fn = "";
static int s_rust_part_index = 0;
static int s_rust_part_count = 1;

void rs_set_part(int index, int count) {
    s_rust_part_index = index >= 0 ? index : 0;
    s_rust_part_count = count > 0 ? count : 1;
    if (s_rust_part_index >= s_rust_part_count) s_rust_part_index = 0;
}

/* Functions that are partitioned across objects. Generic copies and closures
 * stay in every object that reaches them: they are emitted as local symbols,
 * so duplicates across objects are harmless and keep each object
 * self-contained. */
static bool is_compiler_synthetic_fn(const RsFn *fn) {
    return fn && fn->name && fn->name_len == 22 &&
           memcmp(fn->name, "__cf_path_is_separator", 22) == 0;
}
static int *s_part_owner = NULL;
static uint64_t *s_part_est = NULL;
static size_t s_part_owner_count = 0;
static const RsModule *s_part_mod = NULL;
static unsigned char *s_part_struct_drop = NULL;
static unsigned char *s_part_enum_drop = NULL;
static size_t s_part_struct_drop_n = 0;
static size_t s_part_enum_drop_n = 0;
static uint64_t *s_part_struct_cost = NULL;
static uint64_t *s_part_enum_cost = NULL;
static size_t s_part_cost_struct_n = 0;
static size_t s_part_cost_enum_n = 0;
static size_t s_part_dispatch_cands = 0;
static char s_part_sym_prefix[40];
static bool s_part_sym_prefix_ok = false;

static void crate_symbol_prefix(int crate_index, char out[40]) {
    out[0] = '\0';
    if (crate_index < 0) return;
    size_t nl = 0;
    const char *cn = rs_module_crate_name(crate_index, &nl);
    if (!cn || nl == 0) return;
    uint64_t h = 1469598103934665603ULL;
    for (size_t k = 0; k < nl; k++) {
        h ^= (unsigned char)cn[k];
        h *= 1099511628211ULL;
    }
    snprintf(out, 40, "__cfc%016llx__", (unsigned long long)h);
}
/* Non-public Rust definitions are given a crate-qualified global symbol.
 * This keeps separate crates' copies of generated/primitive impls distinct
 * while still allowing cross-crate references to resolve to the defining
 * crate's object. Public items and user-facing main keep their source name. */
static bool part_symbol_needs_prefix(const RsModule *mod, const RsFn *fn) {
    (void)mod;
    if (!fn || fn->extern_name) return false;
    if (fn->is_public) return false;
    if (fn->name_len == 4 && memcmp(fn->name, "main", 4) == 0) return false;
    return true;
}
static void function_symbol_prefix(const RsModule *mod, const RsFn *fn,
                                   char out[40]) {
    out[0] = '\0';
    int ci = (fn && fn->module_id >= 0)
                 ? rs_module_crate_index(fn->module_id) : -1;
    if (ci >= 0) crate_symbol_prefix(ci, out);
    if (!out[0]) {
        for (size_t i = 0; mod && i < mod->fn_count; i++) {
            if (!rs_module_crate_active(mod->fns[i].module_id)) continue;
            int aci = rs_module_crate_index(mod->fns[i].module_id);
            if (aci >= 0) { crate_symbol_prefix(aci, out); break; }
        }
    }
    if (!out[0]) memcpy(out, s_part_sym_prefix, 40);
}
static void prepare_part_symbol_prefix(const RsModule *mod) {
    s_part_sym_prefix_ok = false;
    s_part_sym_prefix[0] = '\0';
    if (!mod) return;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        int ci = rs_module_crate_index(fn->module_id);
        crate_symbol_prefix(ci, s_part_sym_prefix);
        if (s_part_sym_prefix[0]) { s_part_sym_prefix_ok = true; return; }
    }
}

static uint64_t part_est_sat_add(uint64_t a, uint64_t b) {
    if (a >= UINT64_MAX - b) return UINT64_MAX;
    return a + b;
}
static uint64_t part_est_sat_mul(uint64_t a, uint64_t b) {
    if (!a || !b) return 0;
    if (a > UINT64_MAX / b) return UINT64_MAX;
    return a * b;
}
static bool part_name_starts(const char *name, size_t len,
                             const char *prefix) {
    if (!name) return false;
    size_t start = 0;
    if (len > 5 && !memcmp(name, "_rs_m", 5)) {
        for (size_t i = 5; i + 1 < len; i++)
            if (name[i] == '_' && name[i + 1] == '_') {
                start = i + 2;
                break;
            }
    }
    size_t end = len;
    for (size_t i = start; i + 1 < len; i++)
        if (name[i] == '_' && name[i + 1] == '_') {
            end = i;
            break;
        }
    size_t pl = strlen(prefix);
    return pl > 0 && end > start && end - start == pl &&
           memcmp(name + start, prefix, pl) == 0;
}

static uint64_t part_est_expr(const RsExpr *e, int depth);
static uint64_t part_est_block(const RsBlock *b, int depth);

static uint64_t part_est_type(const RsModule *mod, RsTypeKind ty, int sid,
                              RsTypeKind elem, int elem_id, size_t len,
                              int depth);
static uint64_t part_est_type_id(const RsModule *mod, RsTypeKind ty, int sid,
                                 int depth) {
    return part_est_type(mod, ty, sid, RS_TY_INFER, -1, 0, depth);
}
static uint64_t part_est_struct_cost(const RsModule *mod, int sid, int depth) {
    if (!mod || sid < 0 || (size_t)sid >= mod->struct_count) return 12;
    if ((size_t)sid >= s_part_cost_struct_n) return 48;
    uint64_t cached = s_part_struct_cost[sid];
    if (cached != UINT64_MAX) {
        if (cached == UINT64_MAX - 1) return 256;
        return cached;
    }
    if (depth > 7) return 64;
    s_part_struct_cost[sid] = UINT64_MAX - 1;
    const RsStructDef *sd = &mod->structs[sid];
    uint64_t c = 10;
    bool is_vec = part_name_starts(sd->name, sd->name_len, "Vec") ||
                  part_name_starts(sd->name, sd->name_len, "VecDeque");
    bool is_box = part_name_starts(sd->name, sd->name_len, "Box");
    bool is_wrap = is_box ||
                   part_name_starts(sd->name, sd->name_len, "Arc") ||
                   part_name_starts(sd->name, sd->name_len, "Rc") ||
                   part_name_starts(sd->name, sd->name_len, "RefCell") ||
                   part_name_starts(sd->name, sd->name_len, "Mutex") ||
                   part_name_starts(sd->name, sd->name_len, "Lazy") ||
                   part_name_starts(sd->name, sd->name_len, "OnceLock");
    if (is_vec || is_wrap) {
        if (sd->template_arg_count >= 1) {
            uint64_t inner = part_est_type_id(mod, sd->template_args[0],
                                              sd->template_arg_sids[0],
                                              depth + 1);
            c = part_est_sat_add(c, is_vec ? part_est_sat_mul(inner, 2) : inner);
        }
    }
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsStructField *f = &sd->fields[i];
        uint64_t fc = part_est_type(mod, f->type, f->struct_id,
                                    f->elem_type, f->elem_struct_id,
                                    f->array_len, depth + 1);
        c = part_est_sat_add(c, fc);
    }
    bool has_drop = (size_t)sid < s_part_struct_drop_n &&
                    s_part_struct_drop[sid];
    if (has_drop)
        c = part_est_sat_add(220, part_est_sat_mul(c, 3));
    if (c > 12000) c = 12000;
    s_part_struct_cost[sid] = c;
    return c;
}
static uint64_t part_est_enum_cost(const RsModule *mod, int sid, int depth) {
    if (!mod || sid < 0 || (size_t)sid >= mod->enum_count) return 12;
    if ((size_t)sid >= s_part_cost_enum_n) return 48;
    uint64_t cached = s_part_enum_cost[sid];
    if (cached != UINT64_MAX) {
        if (cached == UINT64_MAX - 1) return 256;
        return cached;
    }
    if (depth > 7) return 64;
    s_part_enum_cost[sid] = UINT64_MAX - 1;
    const RsEnumDef *ed = &mod->enums[sid];
    uint64_t c = 14;
    for (size_t i = 0; i < ed->variant_count; i++) {
        const RsEnumVariant *ev = &ed->variants[i];
        if (!ev->has_payload) continue;
        uint64_t vc = part_est_type(mod, ev->payload_type,
                                    ev->payload_struct_id,
                                    ev->payload_elem_type,
                                    ev->payload_elem_struct_id,
                                    ev->payload_array_len, depth + 1);
        c = part_est_sat_add(c, 6);
        c = part_est_sat_add(c, vc);
        for (size_t fi = 0; fi < ev->field_count; fi++) {
            uint64_t fc = part_est_type(mod, ev->fields[fi].type,
                                        ev->fields[fi].struct_id,
                                        ev->fields[fi].elem_type,
                                        ev->fields[fi].elem_struct_id,
                                        ev->fields[fi].array_len, depth + 1);
            c = part_est_sat_add(c, fc);
        }
    }
    bool has_drop = (size_t)sid < s_part_enum_drop_n &&
                    s_part_enum_drop[sid];
    if (has_drop) c = part_est_sat_add(180, part_est_sat_mul(c, 2));
    if (c > 12000) c = 12000;
    s_part_enum_cost[sid] = c;
    return c;
}
static uint64_t part_est_type(const RsModule *mod, RsTypeKind ty, int sid,
                              RsTypeKind elem, int elem_id, size_t len,
                              int depth) {
    if (!mod || depth > 8) return 16;
    switch (ty) {
    case RS_TY_ARRAY: {
        uint64_t ec = part_est_type_id(mod, elem, elem_id, depth + 1);
        uint64_t n = len ? (len > 8 ? 8 : len) : 1;
        return part_est_sat_add(24, part_est_sat_mul(ec, n));
    }
    case RS_TY_TUPLE:
        if (sid >= 0 && (size_t)sid < mod->tuple_count) {
            const RsTupleDef *td = &mod->tuples[sid];
            uint64_t c = 8;
            for (size_t i = 0; i < td->count && i < 8; i++) {
                uint64_t ec = part_est_type(mod, td->types[i],
                                            td->struct_ids[i],
                                            td->elem_types[i],
                                            td->elem_struct_ids[i],
                                            td->array_lens[i], depth + 1);
                c = part_est_sat_add(c, ec);
            }
            return c;
        }
        return 12;
    case RS_TY_STRUCT:
        return part_est_struct_cost(mod, sid, depth);
    case RS_TY_ENUM:
        return part_est_enum_cost(mod, sid, depth);
    case RS_TY_SLICE:
    case RS_TY_DYN:
    case RS_TY_PTR:
        return 4;
    default:
        return 2;
    }
}

static void part_collect_drop_types(const RsModule *mod, const RsBlock *b,
                                    uint64_t *sum, int depth);
static void part_collect_drop_expr_types(const RsModule *mod, const RsExpr *e,
                                         uint64_t *sum, int depth) {
    if (!e || !mod || depth > 64) return;
    switch (e->kind) {
    case RS_EXPR_CALL:
        part_collect_drop_expr_types(mod, e->u.call.callee_expr, sum, depth + 1);
        for (size_t i = 0; i < e->u.call.args.count; i++)
            part_collect_drop_expr_types(mod, e->u.call.args.items[i], sum, depth + 1);
        break;
    case RS_EXPR_METHOD_CALL:
        part_collect_drop_expr_types(mod, e->u.method_call.receiver, sum, depth + 1);
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            part_collect_drop_expr_types(mod, e->u.method_call.args.items[i], sum, depth + 1);
        break;
    case RS_EXPR_BINARY:
        part_collect_drop_expr_types(mod, e->u.binary.lhs, sum, depth + 1);
        part_collect_drop_expr_types(mod, e->u.binary.rhs, sum, depth + 1);
        break;
    case RS_EXPR_IF:
        part_collect_drop_expr_types(mod, e->u.if_expr.cond, sum, depth + 1);
        part_collect_drop_types(mod, &e->u.if_expr.then_blk, sum, depth + 1);
        if (e->u.if_expr.has_else)
            part_collect_drop_types(mod, &e->u.if_expr.else_blk, sum, depth + 1);
        break;
    case RS_EXPR_MATCH:
        part_collect_drop_expr_types(mod, e->u.match_expr.subject, sum, depth + 1);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            part_collect_drop_expr_types(mod, e->u.match_expr.arms[i].guard,
                                         sum, depth + 1);
            part_collect_drop_expr_types(mod, e->u.match_expr.arms[i].body,
                                         sum, depth + 1);
        }
        break;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            part_collect_drop_expr_types(mod, e->u.struct_lit.fields[i].value,
                                         sum, depth + 1);
        break;
    default:
        break;
    }
}
static void part_collect_drop_stmt_types(const RsModule *mod, const RsStmt *s,
                                         uint64_t *sum, int depth) {
    if (!s || !mod || depth > 64) return;
    switch (s->kind) {
    case RS_STMT_LET: {
        uint64_t tc = part_est_type(mod, s->u.let_s.type,
                                    s->u.let_s.struct_id,
                                    s->u.let_s.elem_type,
                                    s->u.let_s.elem_struct_id,
                                    s->u.let_s.array_len, 0);
        if (tc > 24) *sum = part_est_sat_add(*sum, tc);
        part_collect_drop_expr_types(mod, s->u.let_s.init, sum, depth + 1);
        break;
    }
    case RS_STMT_EXPR:
        part_collect_drop_expr_types(mod, s->u.expr, sum, depth + 1);
        break;
    case RS_STMT_IF:
        part_collect_drop_expr_types(mod, s->u.if_s.cond, sum, depth + 1);
        part_collect_drop_types(mod, &s->u.if_s.then_blk, sum, depth + 1);
        if (s->u.if_s.has_else)
            part_collect_drop_types(mod, &s->u.if_s.else_blk, sum, depth + 1);
        break;
    case RS_STMT_WHILE:
        part_collect_drop_expr_types(mod, s->u.while_s.cond, sum, depth + 1);
        part_collect_drop_types(mod, &s->u.while_s.body, sum, depth + 1);
        break;
    case RS_STMT_FOR:
        part_collect_drop_types(mod, &s->u.for_s.body, sum, depth + 1);
        break;
    case RS_STMT_LOOP:
        part_collect_drop_types(mod, &s->u.loop_s.body, sum, depth + 1);
        break;
    case RS_STMT_BLOCK:
        part_collect_drop_types(mod, &s->u.block_s, sum, depth + 1);
        break;
    default:
        break;
    }
}
static void part_collect_drop_types(const RsModule *mod, const RsBlock *b,
                                    uint64_t *sum, int depth) {
    if (!b || !mod || depth > 64) return;
    for (size_t i = 0; i < b->count; i++)
        part_collect_drop_stmt_types(mod, b->items[i], sum, depth + 1);
    part_collect_drop_expr_types(mod, b->tail, sum, depth + 1);
}

static uint64_t part_est_expr_list(const RsExprList *list, int depth) {
    if (!list) return 0;
    uint64_t w = 0;
    for (size_t i = 0; i < list->count; i++)
        w = part_est_sat_add(w, part_est_expr(list->items[i], depth + 1));
    return w;
}
static bool part_is_joinhandle_join(const RsExpr *e) {
    if (!e || e->kind != RS_EXPR_METHOD_CALL) return false;
    if (!e->u.method_call.name ||
        !RS_STR_EQ(e->u.method_call.name, e->u.method_call.name_len, "join"))
        return false;
    const RsExpr *r = e->u.method_call.receiver;
    if (!r) return false;
    RsTypeKind rk = r->type;
    int rside = r->struct_id;
    if (!s_part_mod) return false;
    for (int i = 0; i < 4 && rk == RS_TY_PTR && rside >= 0 &&
                    (size_t)rside < s_part_mod->ptr_count; i++) {
        rk = s_part_mod->ptrs[rside].elem_type;
        rside = s_part_mod->ptrs[rside].elem_struct_id;
    }
    return rk == RS_TY_STRUCT && rside >= 0 &&
           (size_t)rside < s_part_mod->struct_count &&
           part_name_starts(s_part_mod->structs[rside].name,
                                       s_part_mod->structs[rside].name_len,
                                       "JoinHandle");
}
static uint64_t part_est_block(const RsBlock *b, int depth) {
    if (!b || depth > 64) return 1;
    uint64_t w = 2;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *s = b->items[i];
        if (!s) continue;
        uint64_t sw = 4;
        switch (s->kind) {
        case RS_STMT_LET:
            sw = part_est_sat_add(sw, part_est_expr(s->u.let_s.init, depth + 1));
            break;
        case RS_STMT_ASSIGN:
            sw = part_est_sat_add(sw, part_est_expr(s->u.assign_s.target, depth + 1));
            sw = part_est_sat_add(sw, part_est_expr(s->u.assign_s.index, depth + 1));
            sw = part_est_sat_add(sw, part_est_expr(s->u.assign_s.deref_target, depth + 1));
            sw = part_est_sat_add(sw, part_est_expr(s->u.assign_s.value, depth + 1));
            break;
        case RS_STMT_EXPR:
            sw = part_est_sat_add(sw, part_est_expr(s->u.expr, depth + 1));
            break;
        case RS_STMT_RETURN:
        case RS_STMT_BREAK:
        case RS_STMT_CONTINUE:
            sw = part_est_sat_add(sw, part_est_expr(s->u.ret_expr, depth + 1));
            break;
        case RS_STMT_IF:
            sw = part_est_sat_add(sw + 4, part_est_expr(s->u.if_s.cond, depth + 1));
            sw = part_est_sat_add(sw, part_est_block(&s->u.if_s.then_blk, depth + 1));
            if (s->u.if_s.has_else)
                sw = part_est_sat_add(sw, part_est_block(&s->u.if_s.else_blk, depth + 1));
            break;
        case RS_STMT_WHILE:
            sw = part_est_sat_add(sw + 3, part_est_expr(s->u.while_s.cond, depth + 1));
            sw = part_est_sat_add(sw, part_est_block(&s->u.while_s.body, depth + 1));
            break;
        case RS_STMT_FOR:
            sw = part_est_sat_add(sw + 4, part_est_expr(s->u.for_s.start, depth + 1));
            sw = part_est_sat_add(sw, part_est_expr(s->u.for_s.end, depth + 1));
            sw = part_est_sat_add(sw, part_est_block(&s->u.for_s.body, depth + 1));
            break;
        case RS_STMT_LOOP:
            sw = part_est_sat_add(sw + 3, part_est_block(&s->u.loop_s.body, depth + 1));
            break;
        case RS_STMT_BLOCK:
            sw = part_est_sat_add(sw, part_est_block(&s->u.block_s, depth + 1));
            break;
        }
        w = part_est_sat_add(w, sw);
    }
    w = part_est_sat_add(w, part_est_expr(b->tail, depth + 1));
    return w;
}
static uint64_t part_est_expr(const RsExpr *e, int depth) {
    if (!e || depth > 64) return 0;
    uint64_t w = 3;
    switch (e->kind) {
    case RS_EXPR_CALL:
        w = part_est_sat_add(w + 40, part_est_expr(e->u.call.callee_expr, depth + 1));
        w = part_est_sat_add(w, part_est_expr_list(&e->u.call.args, depth + 1));
        break;
    case RS_EXPR_METHOD_CALL:
        w = part_est_sat_add(w + 60, part_est_expr(e->u.method_call.receiver, depth + 1));
        w = part_est_sat_add(w, part_est_expr_list(&e->u.method_call.args, depth + 1));
        if (part_is_joinhandle_join(e) && s_part_dispatch_cands)
            w = part_est_sat_add(w, part_est_sat_mul(s_part_dispatch_cands, 12));
        break;
    case RS_EXPR_PRINTLN:
        w = part_est_sat_add(w + 60, part_est_expr_list(&e->u.println.args, depth + 1));
        break;
    case RS_EXPR_BINARY:
        w = part_est_sat_add(w + 2, part_est_expr(e->u.binary.lhs, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.binary.rhs, depth + 1));
        break;
    case RS_EXPR_UNARY:
        w = part_est_sat_add(w + 1, part_est_expr(e->u.unary.operand, depth + 1));
        break;
    case RS_EXPR_CAST:
        w = part_est_sat_add(w + 2, part_est_expr(e->u.cast.expr, depth + 1));
        break;
    case RS_EXPR_IF:
        w = part_est_sat_add(w + 12, part_est_expr(e->u.if_expr.cond, depth + 1));
        w = part_est_sat_add(w, part_est_block(&e->u.if_expr.then_blk, depth + 1));
        if (e->u.if_expr.has_else)
            w = part_est_sat_add(w, part_est_block(&e->u.if_expr.else_blk, depth + 1));
        break;
    case RS_EXPR_MATCH:
        w = part_est_sat_add(w + 10, part_est_expr(e->u.match_expr.subject, depth + 1));
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *a = &e->u.match_expr.arms[i];
            w = part_est_sat_add(w + 8, part_est_expr(a->guard, depth + 1));
            w = part_est_sat_add(w, part_est_expr(a->body, depth + 1));
        }
        break;
    case RS_EXPR_BORROW:
        w = part_est_sat_add(w + 1, part_est_expr(e->u.borrow.expr, depth + 1));
        break;
    case RS_EXPR_TRY:
        w = part_est_sat_add(w + 4, part_est_expr(e->u.try_expr.expr, depth + 1));
        break;
    case RS_EXPR_AWAIT:
        w = part_est_sat_add(w + 4, part_est_expr(e->u.await_expr.expr, depth + 1));
        break;
    case RS_EXPR_ASSERT:
        w = part_est_sat_add(w + 2, part_est_expr(e->u.assert_expr.cond, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.assert_expr.msg, depth + 1));
        break;
    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL:
        w = part_est_sat_add(w, part_est_expr(e->u.sizeof_val.expr, depth + 1));
        break;
    case RS_EXPR_INDEX:
        w = part_est_sat_add(w + 3, part_est_expr(e->u.index.base, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.index.index, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.index.hi, depth + 1));
        break;
    case RS_EXPR_FIELD:
        w = part_est_sat_add(w + 1, part_est_expr(e->u.field.base, depth + 1));
        break;
    case RS_EXPR_TUPLE_INDEX:
        w = part_est_sat_add(w + 1, part_est_expr(e->u.tuple_index.base, depth + 1));
        break;
    case RS_EXPR_ARRAY_LIT:
        w = part_est_sat_add(w + 2, part_est_expr_list(&e->u.array_lit.elems, depth + 1));
        break;
    case RS_EXPR_ARRAY_REPEAT:
        w = part_est_sat_add(w + 2, part_est_expr(e->u.array_repeat.val, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.array_repeat.count_expr, depth + 1));
        break;
    case RS_EXPR_VEC_LIT:
        w = part_est_sat_add(w + 3, part_est_expr_list(&e->u.vec_lit.elems, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.vec_lit.repeat_val, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.vec_lit.repeat_count, depth + 1));
        break;
    case RS_EXPR_TUPLE_LIT:
        w = part_est_sat_add(w + 1, part_est_expr_list(&e->u.tuple_lit.elems, depth + 1));
        break;
    case RS_EXPR_STRUCT_LIT:
        w = part_est_sat_add(w + 4, 0);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            w = part_est_sat_add(w + 1,
                                 part_est_expr(e->u.struct_lit.fields[i].value, depth + 1));
        break;
    case RS_EXPR_PATH:
        w = part_est_sat_add(w + 16, part_est_expr_list(&e->u.path.args, depth + 1));
        for (size_t i = 0; i < e->u.path.field_count; i++)
            w = part_est_sat_add(w + 1,
                                 part_est_expr(e->u.path.fields[i].value, depth + 1));
        break;
    case RS_EXPR_RANGE:
        w = part_est_sat_add(w + 1, part_est_expr(e->u.range_expr.lo, depth + 1));
        w = part_est_sat_add(w, part_est_expr(e->u.range_expr.hi, depth + 1));
        break;
    case RS_EXPR_AT_PATTERN:
        w = part_est_sat_add(w, part_est_expr(e->u.at_pattern.subpat, depth + 1));
        break;
    case RS_EXPR_STR:
    case RS_EXPR_BSTR:
        w = part_est_sat_add(w + 3, 0);
        break;
    default:
        break;
    }
    return w;
}

static size_t part_count_exits_expr(const RsExpr *e, int depth);
static size_t part_count_exits_block(const RsBlock *b, int depth) {
    if (!b || depth > 64) return 0;
    size_t n = 0;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *st = b->items[i];
        if (!st) continue;
        switch (st->kind) {
        case RS_STMT_RETURN:
            n++;
            break;
        case RS_STMT_EXPR:
            n += part_count_exits_expr(st->u.expr, depth + 1);
            break;
        case RS_STMT_IF:
            n += part_count_exits_expr(st->u.if_s.cond, depth + 1);
            n += part_count_exits_block(&st->u.if_s.then_blk, depth + 1);
            if (st->u.if_s.has_else)
                n += part_count_exits_block(&st->u.if_s.else_blk, depth + 1);
            break;
        case RS_STMT_WHILE:
            n += part_count_exits_block(&st->u.while_s.body, depth + 1);
            break;
        case RS_STMT_FOR:
            n += part_count_exits_block(&st->u.for_s.body, depth + 1);
            break;
        case RS_STMT_LOOP:
            n += part_count_exits_block(&st->u.loop_s.body, depth + 1);
            break;
        case RS_STMT_BLOCK:
            n += part_count_exits_block(&st->u.block_s, depth + 1);
            break;
        case RS_STMT_LET:
            n += part_count_exits_expr(st->u.let_s.init, depth + 1);
            break;
        default:
            break;
        }
    }
    n += part_count_exits_expr(b->tail, depth + 1);
    return n;
}
static size_t part_count_exits_expr(const RsExpr *e, int depth) {
    if (!e || depth > 64) return 0;
    size_t n = 0;
    switch (e->kind) {
    case RS_EXPR_IF:
        n += part_count_exits_expr(e->u.if_expr.cond, depth + 1);
        n += part_count_exits_block(&e->u.if_expr.then_blk, depth + 1);
        if (e->u.if_expr.has_else)
            n += part_count_exits_block(&e->u.if_expr.else_blk, depth + 1);
        break;
    case RS_EXPR_MATCH:
        n += part_count_exits_expr(e->u.match_expr.subject, depth + 1);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            n += part_count_exits_expr(e->u.match_expr.arms[i].guard, depth + 1);
            n += part_count_exits_expr(e->u.match_expr.arms[i].body, depth + 1);
        }
        break;
    case RS_EXPR_BINARY:
        n += part_count_exits_expr(e->u.binary.lhs, depth + 1);
        n += part_count_exits_expr(e->u.binary.rhs, depth + 1);
        break;
    case RS_EXPR_CALL:
        n += part_count_exits_expr(e->u.call.callee_expr, depth + 1);
        for (size_t i = 0; i < e->u.call.args.count; i++)
            n += part_count_exits_expr(e->u.call.args.items[i], depth + 1);
        break;
    case RS_EXPR_METHOD_CALL:
        n += part_count_exits_expr(e->u.method_call.receiver, depth + 1);
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            n += part_count_exits_expr(e->u.method_call.args.items[i], depth + 1);
        break;
    case RS_EXPR_TRY:
        n += part_count_exits_expr(e->u.try_expr.expr, depth + 1);
        break;
    case RS_EXPR_BORROW:
        n += part_count_exits_expr(e->u.borrow.expr, depth + 1);
        break;
    case RS_EXPR_UNARY:
        n += part_count_exits_expr(e->u.unary.operand, depth + 1);
        break;
    case RS_EXPR_CAST:
        n += part_count_exits_expr(e->u.cast.expr, depth + 1);
        break;
    default:
        break;
    }
    return n;
}

/* Deterministic per-function partition cost. This models the checked AST plus
 * lowering amplifiers that are visible in the module (module-wide thread
 * replay dispatch and structural drop-cleanup obligations). */
static uint64_t part_est_fn(const RsFn *fn) {
    uint64_t ast = part_est_block(&fn->body, 0);
    uint64_t cleanup = 0;
    for (size_t i = 0; i < fn->param_count; i++) {
        const RsParam *p = &fn->params[i];
        uint64_t tc = part_est_type(s_part_mod, p->type, p->struct_id,
                                    p->elem_type, p->elem_struct_id,
                                    p->array_len, 0);
        if (tc > 24) cleanup = part_est_sat_add(cleanup, tc);
    }
    if (s_part_mod)
        part_collect_drop_types(s_part_mod, &fn->body, &cleanup, 0);
    cleanup >>= 3;
    size_t exits = part_count_exits_block(&fn->body, 0);
    if (exits > 12) exits = 12;
    cleanup = part_est_sat_mul(cleanup, 1 + (uint64_t)exits);
    uint64_t w = 16;
    w = part_est_sat_add(w, part_est_sat_mul(ast, 3));
    w = part_est_sat_add(w, cleanup);
    return w > 1 ? w : 1;
}

typedef struct {
    size_t idx;
    uint64_t weight;
} PartCand;

static int part_cand_cmp(const void *a, const void *b) {
    const PartCand *x = (const PartCand *)a;
    const PartCand *y = (const PartCand *)b;
    if (x->weight != y->weight) return x->weight > y->weight ? -1 : 1;
    if (x->idx != y->idx) return x->idx < y->idx ? -1 : 1;
    return 0;
}
static void assign_partition_owners(const RsModule *mod) {
    if (s_rust_part_count <= 1) return;
    s_part_mod = mod;
    if (s_part_owner_count < mod->fn_count) {
        int *n = (int *)realloc(s_part_owner, mod->fn_count * sizeof(int));
        uint64_t *e = (uint64_t *)realloc(s_part_est,
                                           mod->fn_count * sizeof(uint64_t));
        if (!n || !e) cf_die(0, "rust: out of memory for partition map");
        s_part_owner = n;
        s_part_est = e;
        s_part_owner_count = mod->fn_count;
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        s_part_owner[i] = -1;
        s_part_est[i] = 0;
    }
    if (s_part_struct_drop_n < mod->struct_count) {
        unsigned char *p = (unsigned char *)realloc(
            s_part_struct_drop, mod->struct_count * sizeof(unsigned char));
        uint64_t *cp = (uint64_t *)realloc(
            s_part_struct_cost, mod->struct_count * sizeof(uint64_t));
        if (!p || !cp) cf_die(0, "rust: out of memory for partition map");
        s_part_struct_drop = p;
        s_part_struct_cost = cp;
        s_part_struct_drop_n = mod->struct_count;
        s_part_cost_struct_n = mod->struct_count;
    }
    if (s_part_enum_drop_n < mod->enum_count) {
        unsigned char *p = (unsigned char *)realloc(
            s_part_enum_drop, mod->enum_count * sizeof(unsigned char));
        uint64_t *cp = (uint64_t *)realloc(
            s_part_enum_cost, mod->enum_count * sizeof(uint64_t));
        if (!p || !cp) cf_die(0, "rust: out of memory for partition map");
        s_part_enum_drop = p;
        s_part_enum_cost = cp;
        s_part_enum_drop_n = mod->enum_count;
        s_part_cost_enum_n = mod->enum_count;
    }
    if (s_part_struct_drop)
        memset(s_part_struct_drop, 0, s_part_struct_drop_n);
    if (s_part_enum_drop)
        memset(s_part_enum_drop, 0, s_part_enum_drop_n);
    if (s_part_struct_cost)
        for (size_t i = 0; i < s_part_cost_struct_n; i++)
            s_part_struct_cost[i] = UINT64_MAX;
    if (s_part_enum_cost)
        for (size_t i = 0; i < s_part_cost_enum_n; i++)
            s_part_enum_cost[i] = UINT64_MAX;
    s_part_dispatch_cands = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_") ||
            fn->param_count == 0) {
            if (!(fn->type_param_count > 0 && !fn->mono_instantiated))
                s_part_dispatch_cands++;
        }
        if (fn->name_len > 6 &&
            memcmp(fn->name + fn->name_len - 6, "__drop", 6) == 0 &&
            fn->param_count == 1 && fn->params[0].is_ref) {
            if (fn->params[0].type == RS_TY_STRUCT &&
                fn->params[0].struct_id >= 0 &&
                (size_t)fn->params[0].struct_id < s_part_struct_drop_n)
                s_part_struct_drop[fn->params[0].struct_id] = 1;
            else if (fn->params[0].type == RS_TY_ENUM &&
                     fn->params[0].struct_id >= 0 &&
                     (size_t)fn->params[0].struct_id < s_part_enum_drop_n)
                s_part_enum_drop[fn->params[0].struct_id] = 1;
        }
    }
    PartCand *cands = (PartCand *)malloc(
        (mod->fn_count ? mod->fn_count : 1) * sizeof(PartCand));
    if (!cands) cf_die(0, "rust: out of memory for partition map");
    size_t ncand = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (fn->type_param_count > 0) continue;
        if (fn->is_test && !mod->test_mode) continue;
        uint64_t w = part_est_fn(fn);
        s_part_est[i] = w;
        cands[ncand++] = (PartCand){.idx = i, .weight = w};
    }
    qsort(cands, ncand, sizeof(PartCand), part_cand_cmp);
    size_t np = (size_t)s_rust_part_count;
    uint64_t *loads = (uint64_t *)calloc(np, sizeof(uint64_t));
    if (!loads) cf_die(0, "rust: out of memory for partition map");
    for (size_t i = 0; i < ncand; i++) {
        size_t best = 0;
        for (size_t k = 1; k < np; k++)
            if (loads[k] < loads[best]) best = k;
        s_part_owner[cands[i].idx] = (int)best;
        loads[best] = part_est_sat_add(loads[best], cands[i].weight);
    }
    if (getenv("CF_RUST_PART_STATS")) {
        for (size_t i = 0; i < ncand; i++) {
            size_t idx = cands[i].idx;
            if (s_part_owner[idx] != s_rust_part_index) continue;
            const RsFn *fn = &mod->fns[idx];
            fprintf(stderr,
                    "rust-part-plan part=%d idx=%zu est=%llu fn=%.*s\n",
                    s_rust_part_index, idx,
                    (unsigned long long)s_part_est[idx],
                    (int)(fn->name_len < 160 ? fn->name_len : 160),
                    fn->name);
        }
        fprintf(stderr, "rust-part-plan-total part=%d est=%llu funcs=%zu\n",
                s_rust_part_index,
                (unsigned long long)loads[s_rust_part_index], ncand);
    }
    free(loads);
    free(cands);
}
static bool part_owned_fn(const RsFn *fn, size_t index) {
    if (s_rust_part_count <= 1) return false;
    if (fn->type_param_count > 0) return false;
    if (s_part_owner && index < s_part_owner_count)
        return s_part_owner[index] == s_rust_part_index;
    return (int)(index % (size_t)s_rust_part_count) == s_rust_part_index;
}
static int s_cur_line = 0;
static bool named(const char *s, size_t n, const char *name) {
    return n == strlen(name) && !memcmp(s, name, n);
}
/* Suffix match at a name boundary (exact or preceded by '_'),
 * for mangled names like _rs_m0__stdout. */
static bool named_suffix(const char *s, size_t n, const char *name) {
    size_t nl = strlen(name);
    if (!s || n < nl) return false;
    if (memcmp(s + n - nl, name, nl) != 0) return false;
    return n == nl || s[n - nl - 1] == '_';
}
static bool lower_name_base_is(const char *name, size_t len,
                               const char *prefix) {
    if (!name) return false;
    size_t start = 0;
    if (RS_STR_PREFIX_GT(name, len, "_rs_m")) {
        for (size_t i = 5; i + 1 < len; i++) {
            if (name[i] == '_' && name[i + 1] == '_') {
                start = i + 2;
                break;
            }
        }
    }
    size_t end = len;
    for (size_t i = start; i + 1 < len; i++) {
        if (name[i] == '_' && name[i + 1] == '_') {
            end = i;
            break;
        }
    }
    size_t pl = strlen(prefix);
    return pl > 0 && end > start && end - start == pl &&
           memcmp(name + start, prefix, pl) == 0;
}
/* String-like values share the (data pointer, byte length) layout. */
static bool lower_name_is_string_like(const char *name, size_t len) {
    return lower_name_base_is(name, len, "String") ||
           lower_name_base_is(name, len, "OsString") ||
           lower_name_base_is(name, len, "PathBuf") ||
           lower_name_base_is(name, len, "CString");
}
static bool lower_struct_is_string_like(const RsStructDef *sd) {
    return sd && lower_name_is_string_like(sd->name, sd->name_len);
}
static bool lower_is_synthetic_ref_guard(const char *name, size_t len) {
    if (!name || len < 3) return false;
    if (RS_STR_PREFIX(name, len, "_rs_m")) return false;
    return lower_name_base_is(name, len, "Ref") ||
           lower_name_base_is(name, len, "RefMut");
}

static Type type(RsTypeKind kind, int id) { return (Type){.kind = kind, .id = id}; }

/* Return type of a function with array length/element restored from
 * the fn record (type() alone drops them, which made frame() size
 * array results as 0 bytes). */
static Type fn_ret_type(const RsFn *fn) {
    Type t = type(fn->ret_type, fn->ret_struct_id);
    if (t.kind == RS_TY_ARRAY) {
        t.len = fn->ret_array_len;
        t.elem = fn->ret_elem_type;
        t.elem_id = fn->ret_elem_struct_id;
    }
    return t;
}
static Type tuple_elem_type(const RsTupleDef *td, size_t i) {
    return (Type){td->types[i], td->struct_ids[i], td->elem_types[i],
                  td->elem_struct_ids[i], td->array_lens[i]};
}
static Type scalar(RsTypeKind kind) { return type(kind, -1); }
static Type expr_type(const RsExpr *e) {
    return (Type){e->type, e->struct_id, e->elem_type, e->elem_struct_id, e->array_len};
}
static Type field_type(const RsStructField *f) {
    return (Type){f->type, f->struct_id, f->elem_type, f->elem_struct_id, f->array_len};
}
static Type param_type(const RsParam *p) {
    return (Type){p->type, p->struct_id, p->elem_type, p->elem_struct_id, p->array_len};
}
static Type variant_type(const RsEnumVariant *v) {
    return (Type){v->payload_type, v->payload_struct_id, v->payload_elem_type,
                  v->payload_elem_struct_id, v->payload_array_len};
}
static Type element(Lower *l, Type t) {
    if (t.kind == RS_TY_SLICE) {
        const RsSliceDef *s = &l->mod->slices[t.id];
        Type et = type(s->elem_type, s->elem_struct_id);
        if (s->elem_type == RS_TY_ARRAY) {
            et.elem = s->arr_elem_type;
            et.elem_id = s->arr_elem_sid;
            et.len = s->arr_len;
        }
        return et;
    }
    if (t.kind == RS_TY_PTR) {
        const RsPtrDef *p = &l->mod->ptrs[t.id];
        Type et = type(p->elem_type, p->elem_struct_id);
        if (p->elem_type == RS_TY_ARRAY) {
            et.len = p->arr_len ? p->arr_len : t.len;
            et.elem = p->arr_elem_type;
            et.elem_id = p->arr_elem_sid;
        }
        return et;
    }
    return type(t.elem, t.elem_id);
}
static Value value(Type t, Wire w) { return (Value){t, w, WIRE_NONE}; }
static Value unit(void) { return value(scalar(RS_TY_VOID), WIRE_NONE); }
static bool wide(Type t) { return t.kind == RS_TY_I128 || t.kind == RS_TY_U128; }
/* Fat pointers (raw pointers to slices, str, or dyn) carry two words just
 * like slices themselves. The module is needed to see what a pointer points
 * at; it is set for the duration of rs_lower_module(). */
static const RsModule *s_pair_mod;
static bool struct_has_unsized_tail(const RsModule *mod, int sid) {
    if (!mod || sid < 0 || (size_t)sid >= mod->struct_count) return false;
    const RsStructDef *sd = &mod->structs[sid];
    if (!sd->field_count) return false;
    const RsStructField *lf = &sd->fields[sd->field_count - 1];
    return lf->type == RS_TY_SLICE || lf->type == RS_TY_DYN;
}
static bool is_fat_ptr(Type t) {
    if (t.kind != RS_TY_PTR) return false;
    /* Types reconstructed from field/param records carry the pointee
     * kind inline in elem; trust it when present (the ptr-def id can
     * be a stale template pointer, e.g. Box<T>'s *u8 field). */
    if (t.elem == RS_TY_SLICE || t.elem == RS_TY_DYN) return true;
    if (t.elem == RS_TY_STRUCT &&
        struct_has_unsized_tail(s_pair_mod, t.elem_id)) return true;
    if (!s_pair_mod || t.id < 0 ||
        (size_t)t.id >= s_pair_mod->ptr_count)
        return false;
    RsTypeKind et = s_pair_mod->ptrs[t.id].elem_type;
    if (et == RS_TY_SLICE || et == RS_TY_DYN) return true;
    return et == RS_TY_STRUCT &&
           struct_has_unsized_tail(s_pair_mod,
                                   s_pair_mod->ptrs[t.id].elem_struct_id);
}
static bool pair(Type t) {
    return wide(t) || t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN ||
           is_fat_ptr(t);
}
static bool fp(Type t) { return t.kind == RS_TY_F32 || t.kind == RS_TY_F64; }
static bool uns(Type t) {
    return (t.kind >= RS_TY_U8 && t.kind <= RS_TY_USIZE) || t.kind == RS_TY_U128 ||
           t.kind == RS_TY_BOOL || t.kind == RS_TY_PTR;
}
static bool record(Lower *l, Type t) {
    return t.kind == RS_TY_STRUCT || t.kind == RS_TY_TUPLE || t.kind == RS_TY_ARRAY ||
           (t.kind == RS_TY_ENUM && l->mod->enums[t.id].has_any_payload);
}
static CType abi_type_impl(const char *file, int line, Type t) {
    static const uint8_t bases[] = {
        [RS_TY_VOID] = TY_VOID, [RS_TY_BOOL] = TY_BOOL, [RS_TY_I8] = TY_I8,
        [RS_TY_I16] = TY_I16, [RS_TY_I32] = TY_I32, [RS_TY_I64] = TY_I64,
        [RS_TY_U8] = TY_U8, [RS_TY_U16] = TY_U16, [RS_TY_U32] = TY_U32,
        [RS_TY_CHAR] = TY_U32,
        [RS_TY_U64] = TY_U64, [RS_TY_F32] = TY_F32, [RS_TY_F64] = TY_F64,
        [RS_TY_ENUM] = TY_I32
    };
    if (t.kind == RS_TY_UNKNOWN || t.kind == RS_TY_INFER)
        return (CType){.base = TY_U64};
    if (t.kind == RS_TY_PTR) return (CType){.base = TY_U8, .ptr_depth = 1};
    if (t.kind == RS_TY_USIZE || t.kind == RS_TY_ISIZE) {
        int base = cf_ptr_size() == 8 ? TY_I64 : cf_ptr_size() == 4 ? TY_I32 : TY_I16;
        return (CType){.base = base + (t.kind == RS_TY_USIZE)};
    }
    if (t.kind >= sizeof(bases) / sizeof(bases[0]) || (t.kind != RS_TY_VOID && !bases[t.kind]))
        cf_die(0, "rust: expected a scalar ABI type (kind=%d id=%d fn=%s line=%d at %s:%d)",
               (int)t.kind, t.id, s_cur_fn ? s_cur_fn : "", s_cur_line, file, line);
    return (CType){.base = bases[t.kind]};
}
#define abi_type(t) abi_type_impl(__FILE__, __LINE__, (t))
static unsigned width_impl(const char *file, int line, Type t) {
    if (t.kind == RS_TY_BOOL) return 1;
    if (t.kind == RS_TY_VOID) return 0;
    if (t.kind == RS_TY_I128 || t.kind == RS_TY_U128) return 128;
    return cf_type_size(abi_type_impl(file, line, t)) * 8;
}
#define width(t) width_impl(__FILE__, __LINE__, (t))
static Type part(Type t, int i) {
    if (wide(t)) return scalar(RS_TY_U64);
    if (t.kind == RS_TY_SLICE || t.kind == RS_TY_DYN || is_fat_ptr(t))
        return scalar(i ? RS_TY_USIZE : RS_TY_PTR);
    return t;
}

/* Niche layout detection: a two-variant enum with one payload-free
 * variant and one non-null-pointer payload (reference, fat pointer,
 * fn pointer) encodes the discriminant in the pointer word itself
 * (null = payload-free variant). Reports variant indices and the
 * payload type when applicable. */
/* Whether values of this type always have a non-null first word
 * (references, fat pointers, fn pointers, or structs whose first
 * field does), enabling niche discriminant encoding. */
static bool type_has_niche(const RsModule *mod, Type t, int depth) {
    if (depth > 4) return false;
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < mod->ptr_count)
        return !mod->ptrs[t.id].is_raw;
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[t.id];
        if (sd->field_count < 1) return false;
        return type_has_niche(mod, field_type(&sd->fields[0]), depth + 1);
    }
    return false;
}

static bool enum_niche_info(const RsModule *mod, const RsEnumDef *ed,
                            int *none_idx, int *some_idx, Type *payload_t) {
    if (!ed || ed->variant_count != 2) return false;
    int ni = -1, si = -1;
    Type pt = scalar(RS_TY_INFER);
    for (size_t i = 0; i < ed->variant_count; i++) {
        const RsEnumVariant *v = &ed->variants[i];
        if (!v->has_payload) {
            if (ni >= 0) return false;
            ni = (int)i;
        } else {
            if (si >= 0) return false;
            si = (int)i;
            pt = variant_type(v);
        }
    }
    if (ni < 0 || si < 0) return false;
    if (!type_has_niche(mod, pt, 0)) return false;
    if (none_idx) *none_idx = ni;
    if (some_idx) *some_idx = si;
    if (payload_t) *payload_t = pt;
    return true;
}

static uint32_t aligned(Lower *l, uint64_t n, unsigned a) {
    if (n > INT32_MAX - a)
        cf_micro_diag_error_at(l->span.line, l->span.col, "object too large");
    return (n + a - 1) & ~(a - 1);
}

/* Compute each concrete record layout once. A tagged enum has a 32-bit
 * discriminant followed by space for its largest aligned payload. */
static Layout layout(Lower *l, Type t) {
    if (t.kind == RS_TY_STRUCT && t.id >= 0 && l->mod->structs[t.id].is_opaque)
        cf_micro_diag_error_at(l->span.line, l->span.col, "opaque foreign type has no known layout");
    RsModule *m = l->mod;
    if (t.kind == RS_TY_VOID) return (Layout){.size = 0, .align = 1};
    if (t.kind == RS_TY_ARRAY) {
        if (t.len == 0) return (Layout){.size = 0, .align = 1};
        Type et = element(l, t);
        Layout el = layout(l, et);
        if (el.size && t.len > INT32_MAX / el.size)
            cf_micro_diag_error_at(l->span.line, l->span.col, "array too large");
        return (Layout){.size = el.size * t.len, .align = el.align};
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < m->enum_count && !m->enums[t.id].has_any_payload) {
        /* Payload-free enums are sized by their discriminant type:
         * the #[repr(int)] type if given, else the smallest integer
         * type fitting every discriminant. */
        const RsEnumDef *ed = &m->enums[t.id];
        uint32_t sz = 4;
        if (!rs_type_is_unresolved(ed->repr_int_type)) {
            sz = cf_type_size(abi_type(scalar(ed->repr_int_type)));
        } else if (ed->variant_count) {
            int64_t mn = ed->variants[0].discr, mx = mn;
            for (size_t i = 1; i < ed->variant_count; i++) {
                int64_t d = ed->variants[i].discr;
                if (d < mn) mn = d;
                if (d > mx) mx = d;
            }
            if (mn < 0)
                sz = mn >= -128 && mx <= 127 ? 1 :
                     mn >= -32768 && mx <= 32767 ? 2 :
                     mn >= INT64_C(-2147483648) && mx <= 2147483647 ? 4 : 8;
            else
                sz = mx <= 255 ? 1 : mx <= 65535 ? 2 :
                     mx <= INT64_C(4294967295) ? 4 : 8;
        }
        return (Layout){.size = sz, .align = sz ? sz : 1};
    }
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < m->ptr_count && m->ptrs[t.id].is_fn) {
        /* Closure fn-pointer types size by their captured env
         * layout (signature already distinguishes capture types). */
        const RsPtrDef *pd9 = &m->ptrs[t.id];
        for (size_t fi9 = 0; fi9 < m->fn_count; fi9++) {
            const RsFn *cf9 = &m->fns[fi9];
            if (!RS_STR_PREFIX(cf9->name, cf9->name_len, "_rs_closure_"))
                continue;
            if (!cf9->closure_cap_count ||
                cf9->closure_cap_count > cf9->param_count)
                continue;
            if (cf9->param_count != pd9->fn_arg_count ||
                cf9->ret_type != pd9->fn_ret_type ||
                cf9->ret_struct_id != pd9->fn_ret_sid)
                continue;
            bool sig_ok9 = true;
            for (size_t pi9 = 0; pi9 < cf9->param_count; pi9++)
                if (cf9->params[pi9].type != pd9->fn_arg_types[pi9] ||
                    cf9->params[pi9].struct_id != pd9->fn_arg_sids[pi9])
                    sig_ok9 = false;
            if (!sig_ok9) continue;
            uint32_t off9 = 0;
            unsigned align9 = 1;
            size_t arity9 = cf9->param_count - cf9->closure_cap_count;
            for (size_t pi9 = arity9; pi9 < cf9->param_count; pi9++) {
                const RsParam *cp9 = &cf9->params[pi9];
                Type ft9;
                if (!cf9->closure_is_move) {
                    /* Non-move closures store references. */
                    int pid9 = rs_intern_ptr(m, cp9->type,
                                             cp9->struct_id, cp9->is_mut);
                    ft9 = type(RS_TY_PTR, pid9);
                } else {
                    ft9 = type(cp9->type, cp9->struct_id);
                    ft9.elem = cp9->elem_type;
                    ft9.elem_id = cp9->elem_struct_id;
                    ft9.len = cp9->array_len;
                }
                Layout fl9 = layout(l, ft9);
                if (fl9.align > align9) align9 = fl9.align;
                off9 = aligned(l, off9, fl9.align) + fl9.size;
            }
            return (Layout){.size = aligned(l, off9, align9),
                            .align = align9};
        }
    }
    if (!record(l, t)) {
        uint32_t n = cf_type_size(abi_type(part(t, 0)));
        return (Layout){.size = pair(t) ? 2 * n : n, .align = n};
    }
    Layout *r = t.kind == RS_TY_STRUCT ? &l->records[t.id] :
                t.kind == RS_TY_ENUM ? &l->enums[t.id] : &l->tuples[t.id];
    if (r->busy) cf_micro_diag_error_at(l->span.line, l->span.col, "recursive value type");
    if (r->align) return *r;
    r->busy = true;
    r->align = 1;
    if (t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &m->enums[t.id];
        if ((ed->repr_flags & RS_REPR_TRANSPARENT) && ed->variant_count == 1) {
            const RsEnumVariant *v = &ed->variants[0];
            Type vt = v->has_payload ? variant_type(v) : scalar(RS_TY_VOID);
            Layout pl = layout(l, vt);
            r->size = pl.size;
            r->align = pl.align;
            r->offsets = rs_alloc(&l->mod->arena, sizeof(uint32_t));
            r->offsets[0] = 0;
            r->busy = false;
            return *r;
        }
        {
            int ni9 = -1, si9 = -1;
            Type pt9;
            if (enum_niche_info(m, ed, &ni9, &si9, &pt9)) {
                Layout pl = layout(l, pt9);
                r->size = pl.size;
                r->align = pl.align;
                r->offsets = rs_alloc(&l->mod->arena, sizeof(uint32_t));
                r->offsets[0] = 0;
                r->busy = false;
                return *r;
            }
        }
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *v = &ed->variants[i];
            if (!v->has_payload) continue;
            Type vt = variant_type(v);
            if (rs_type_is_unresolved(vt.kind)) vt = scalar(RS_TY_UNKNOWN);
            Layout item = layout(l, vt);
            if (item.align > r->align) r->align = item.align;
            if (item.size > r->size) r->size = item.size;
        }
        /* Discriminant width: repr type if given, else the smallest
         * unsigned type fitting the variant count (tags store the
         * variant index). Payload follows at its alignment. */
        uint32_t discr_sz = 4;
        if (!rs_type_is_unresolved(ed->repr_int_type)) {
            discr_sz = cf_type_size(abi_type(scalar(ed->repr_int_type)));
        } else {
            size_t vc9 = ed->variant_count;
            discr_sz = vc9 <= 256 ? 1 : vc9 <= 65536 ? 2 : 4;
        }
        r->offsets = rs_alloc(&l->mod->arena, sizeof(uint32_t));
        r->offsets[0] = aligned(l, discr_sz, r->align);
        if (r->align < discr_sz) r->align = discr_sz;
        r->size = aligned(l, r->offsets[0] + (uint64_t)r->size, r->align);
    } else if (t.kind == RS_TY_STRUCT && m->structs[t.id].is_union) {
        const RsStructDef *sd = &m->structs[t.id];
        bool packed = (sd->repr_flags & RS_REPR_PACKED) != 0;
        size_t n = sd->field_count;
        r->offsets = rs_alloc(&l->mod->arena, n * sizeof(uint32_t));
        uint64_t max_size = 0;
        for (size_t i = 0; i < n; i++) {
            Type ft = field_type(&sd->fields[i]);
            if (rs_type_is_unresolved(ft.kind)) ft = scalar(RS_TY_UNKNOWN);
            Layout item = layout(l, ft);
            if (!packed && item.align > r->align) r->align = item.align;
            if (item.size > max_size) max_size = item.size;
            r->offsets[i] = 0;
        }
        r->size = aligned(l, max_size ? max_size : 1, r->align);
    } else {
        const RsTupleDef *td = t.kind == RS_TY_TUPLE ? &m->tuples[t.id] : NULL;
        bool packed = t.kind == RS_TY_STRUCT &&
                      (m->structs[t.id].repr_flags & RS_REPR_PACKED);
        size_t n = td ? td->count : m->structs[t.id].field_count;
        r->offsets = rs_alloc(&l->mod->arena, n * sizeof(uint32_t));
        for (size_t i = 0; i < n; i++) {
            Type ft = td ? tuple_elem_type(td, i) :
                           field_type(&m->structs[t.id].fields[i]);
            if (rs_type_is_unresolved(ft.kind)) ft = scalar(RS_TY_UNKNOWN);
            Layout item = layout(l, ft);
            unsigned falign = packed ? 1 : item.align;
            if (!packed && item.align > r->align) r->align = item.align;
            r->offsets[i] = aligned(l, r->size, falign);
            r->size = aligned(l, r->offsets[i] + (uint64_t)item.size, 1);        }
        r->size = aligned(l, r->size, r->align);
    }
    if (t.kind == RS_TY_STRUCT) {
        const RsStructDef *sd = &m->structs[t.id];
        if ((sd->repr_flags & RS_REPR_ALIGN) && sd->repr_align) {
            if (r->align < sd->repr_align) r->align = sd->repr_align;
            r->size = aligned(l, r->size, r->align);
        }
    } else if (t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &m->enums[t.id];
        if ((ed->repr_flags & RS_REPR_ALIGN) && ed->repr_align) {
            if (r->align < ed->repr_align) r->align = ed->repr_align;
            r->size = aligned(l, r->size, r->align);
        }
    }
    r->busy = false;
    return *r;
}

static unsigned long s_op_counts[256];
typedef struct { int64_t val; Wire w; bool valid; } ConstCacheEnt;
static ConstCacheEnt s_const_cache[64];
static unsigned s_const_cache_next = 0;
static void const_cache_reset(void) {
    for (unsigned i = 0; i < 64; i++) s_const_cache[i].valid = false;
    s_const_cache_next = 0;
}
static Wire node(uint8_t op, uint8_t flags, uint8_t aux, Wire a, Wire b, Wire c, int32_t imm) {
    s_op_counts[op & 255]++;
    if (g_cf.node_count >= MAX_NODES) {
        cf_die(0, "rust: netlist node limit exceeded in '%s'",
               s_cur_fn ? s_cur_fn : "?");
    }
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}
static Wire num(int64_t x) {
    for (unsigned i = 0; i < s_const_cache_next; i++)
        if (s_const_cache[i].valid && s_const_cache[i].val == x)
            return s_const_cache[i].w;
    Wire w = node(OP_CONST, FLAG_PURE | (x >= 0 ? FLAG_NONNEG : 0), 0,
                  WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(x));
    if (s_const_cache_next < 64) {
        s_const_cache[s_const_cache_next++] = (ConstCacheEnt){x, w, true};
    } else {
        /* Cache is full; replace the oldest entry in a simple ring. */
        static unsigned ring = 0;
        s_const_cache[ring++ & 63] = (ConstCacheEnt){x, w, true};
    }
    return w;
}
static uint8_t flags(Type t) {
    if (fp(t)) return FLAG_FLOAT | (t.kind == RS_TY_F32 ? FLAG_F32 : 0);
    if (t.kind == RS_TY_BOOL) return FLAG_BOOL | FLAG_NONNEG;
    return uns(t) && width(t) < 64 ? FLAG_NONNEG : 0;
}
static Wire op2(uint8_t op, Wire a, Wire b) {
    return node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}
static Wire op1(uint8_t op, Wire a) { return op2(op, a, WIRE_NONE); }
static Wire shift(uint8_t op, Wire w, unsigned n) {
    return n ? node(op, FLAG_PURE, n, w, WIRE_NONE, WIRE_NONE, 0) : w;
}
static Wire cmp(uint8_t cc, Wire a, Wire b) {
    return node(OP_CMP, FLAG_PURE | FLAG_BOOL | FLAG_NONNEG, cc, a, b, WIRE_NONE, 0);
}
static Wire mux(Wire cond, Wire a, Wire b) {
    return node(OP_MUX, FLAG_PURE | (g_cf.nodes[a].flags & (FLAG_FLOAT | FLAG_F32)),
                0, a, b, cond, 0);
}
static unsigned label(void) { return cf_new_label(0); }
static void branch(uint8_t op, Wire cond, unsigned dest) {
    const_cache_reset();
    node(op, 0, 0, cond, WIRE_NONE, WIRE_NONE, dest);
}
static void jump(unsigned dest) { branch(OP_JMP, WIRE_NONE, dest); }
static void mark(unsigned dest) { branch(OP_LABEL, WIRE_NONE, dest); }

static Wire new_slot(Lower *l, Type t) {
    if (l->core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(l->span.line, l->span.col, "too many local slots");
    cf_flop_count(l->core, fp(t));
    return cf_add_core_slot(l->core, (FlopSlot){.is_fp = fp(t), .is_f32 = t.kind == RS_TY_F32});
}
static Wire read_slot(Type t, Wire slot) {
    Wire w = node(OP_FFLOP_RD, FLAG_PURE | flags(t), 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void write_slot(Wire slot, Wire w) {
    node(OP_FFLOP_WR, g_cf.nodes[w].flags & (FLAG_FLOAT | FLAG_F32), 0, w, WIRE_NONE, WIRE_NONE, slot);
}
static Wire stack_bytes(Lower *l, uint32_t size, uint32_t align) {
    if (!align) align = 1;
    uint32_t off = aligned(l, l->core->local_mem_bytes, align);
    uint32_t n = size ? size : 1;
    l->core->local_mem_bytes = aligned(l, off + (uint64_t)n, 1);
    cf_record_local_object(l->core, off, n);
    return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}
static Wire frame(Lower *l, Type t) {
    Layout r = layout(l, t);
    if (!record(l, t)) {
        /* Scalar values are stored through their ABI type (e.g. a
         * payload-free enum's tag as i32) even when their logical
         * layout is narrower (discriminant-width sizing). */
        uint32_t abi = cf_type_size(abi_type(part(t, 0)));
        if (r.size < abi) r.size = abi;
        if (r.align < abi) r.align = abi;
    }
    return stack_bytes(l, r.size, r.align);
}
static Wire offset(Wire base, unsigned off) {
    if (!off) return base;
    if (g_cf.nodes[base].op == OP_STACK_ADDR)
        return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    g_cf.nodes[base].imm + off);
    return op2(OP_ADD, base, num(off));
}
static Wire indexed(Lower *l, Wire base, Type t, Wire i) {
    unsigned size = layout(l, t).size;
    if (!size) return base;
    if (g_cf.nodes[i].op == OP_CONST) {
        uint64_t index = g_cf.consts[g_cf.nodes[i].imm];
        if (index <= INT32_MAX / size) return offset(base, index * size);
    }
    return op2(OP_ADD, base, size == 1 ? i : op2(OP_MUL, i, num(size)));
}
static uint8_t mem_kind(Type t) {
    if (fp(t)) return t.kind == RS_TY_F32 ? MEM_F32 : MEM_F64;
    unsigned bits = width(t);
    return bits <= 8 ? MEM_I8 + uns(t) : bits == 16 ? MEM_I16 + uns(t) :
           bits == 32 ? MEM_I32 + uns(t) : MEM_I64;
}
static Wire load(Type t, Wire addr, int off) {
    Wire w = node(OP_MEM_LD, FLAG_PURE | flags(t), mem_kind(t), addr, WIRE_NONE, WIRE_NONE, off);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void store(Type t, Wire addr, int off, Wire w) {
    node(OP_MEM_ST, flags(t) & (FLAG_FLOAT | FLAG_F32), mem_kind(t), addr, WIRE_NONE, w, off);
}
/* Scalar load/store width for a payload-free enum value: its
 * layout size (discriminant range), not the ABI part width. */
static Type enum_size_scalar(unsigned sz) {
    return scalar(sz >= 8 ? RS_TY_U64 : sz >= 4 ? RS_TY_U32 :
                  sz >= 2 ? RS_TY_U16 : RS_TY_U8);
}

static Value fetch(Lower *l, Type t, Wire addr, int off) {
    if (t.kind == RS_TY_VOID) return unit();
    if (record(l, t)) return value(t, offset(addr, off));
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count &&
        !l->mod->enums[t.id].has_any_payload)
        return value(t, load(enum_size_scalar(layout(l, t).size), addr, off));
    Type low = part(t, 0);
    Value v = value(t, load(low, addr, off));
    if (pair(t)) v.hi = load(part(t, 1), addr, off + width(low) / 8);
    return v;
}
/* Live-flag access: memory cells (hosted) survive longjmp and are
 * pre-zeroed at fn entry, unlike flop slots which may be coalesced
 * or restored to setjmp-time register values on unwind. */
static void live_write(Lower *l, Wire live, int64_t v) {
    if (l->live_base != WIRE_NONE) store(scalar(RS_TY_U64), live, 0, num(v));
    else write_slot(live, num(v));
}
static Wire live_read(Lower *l, Wire live) {
    if (l->live_base != WIRE_NONE) return load(scalar(RS_TY_U64), live, 0);
    return read_slot(scalar(RS_TY_BOOL), live);
}
static void copy_bytes(Wire dest, Wire src, unsigned n) {
    cf_ir_copy_bytes(dest, src, n, 8, 32, 0, 0);
}
static void temp_unregister(Lower *l, Wire addr);
static void put(Lower *l, Wire addr, int off, Value v) {
    if (v.type.kind == RS_TY_VOID) return;
    if (record(l, v.type)) {
        Layout r = layout(l, v.type);
        if (v.type.kind == RS_TY_ENUM && r.size == 8) {
            /* Keep tag and payload accesses disjoint, even through returns.
             * The scalar replacement pass can then promote both fields. */
            Type word = scalar(RS_TY_U32);
            store(word, addr, off, load(word, v.w, 0));
            store(word, addr, off + 4, load(word, v.w, 4));
        } else copy_bytes(offset(addr, off), v.w, r.size);
        /* Copying a registered temporary's bytes into another record
         * value transfers ownership: the destination now drops those
         * bytes, so the source temp must not drop them again during
         * panic cleanup (array elements, struct fields, enum payloads,
         * conversions, assignments of fresh aggregates). Self-copies
         * keep ownership with the source. */
        if (!(off == 0 && addr == v.w))
            temp_unregister(l, v.w);
    } else {
        Type low = part(v.type, 0);
        if (v.type.kind == RS_TY_ENUM && v.type.id >= 0 &&
            (size_t)v.type.id < l->mod->enum_count &&
            !l->mod->enums[v.type.id].has_any_payload)
            low = enum_size_scalar(layout(l, v.type).size);
        store(low, addr, off, v.w);
        if (pair(v.type)) store(part(v.type, 1), addr, off + width(low) / 8, v.hi);
    }
}
static Binding temporary(Lower *l, Type t) {
    Binding b = {.value = value(t, WIRE_NONE), .live = WIRE_NONE, .drop = -1};
    if (record(l, t)) b.value.w = frame(l, t);
    else if (t.kind != RS_TY_VOID) {
        b.slots = true;
        b.value.w = new_slot(l, part(t, 0));
        if (pair(t)) b.value.hi = new_slot(l, part(t, 1));
    }
    return b;
}
static Value get(Lower *l, Binding b) {
    Value v = b.value;
    if (b.memory) return fetch(l, v.type, v.w, 0);
    if (b.slots) {
        v.w = read_slot(part(v.type, 0), v.w);
        if (pair(v.type)) v.hi = read_slot(part(v.type, 1), v.hi);
    }
    return v;
}
static void set(Lower *l, Binding b, Value v) {
    if (b.memory) {
        put(l, b.value.w, 0, v);
        if (b.live != WIRE_NONE) live_write(l, b.live, 1);
        return;
    }
    if (b.slots) {
        write_slot(b.value.w, v.w);
        if (pair(v.type)) write_slot(b.value.hi, v.hi);
    } else if (v.type.kind != RS_TY_VOID) put(l, b.value.w, 0, v);
    if (b.live != WIRE_NONE) live_write(l, b.live, 1);
}

static Wire constant_array(Lower *l, Type t, const RsExpr *e);
static Wire constant_literal(Lower *l, Type t, const RsExpr *e, size_t *out_count);
static Value zero_value(Lower *l, Type t);

/* Compiler-internal iterator chains are stack-resident state frames. */
#define ITER_OFF_PTR 0
#define ITER_OFF_LEN 8
#define ITER_OFF_POS 16
#define ITER_OFF_FLAGS 24
#define ITER_OFF_SECOND 32
#define ITER_OFF_DESC 40
#define ITER_OFF_STEP 48
#define ITER_OFF_LIMIT 56
#define ITER_OFF_STATE 64
#define ITER_OFF_MBASE 80
#define ITER_OFF_MEND 88
#define ITER_OFF_CAPS 128
#define ITER_CAP_STRIDE 16
#define ITER_FLAG_REV 1
#define ITER_FLAG_DONE 2
#define ITER_FLAG_INCL 4
#define ITER_FLAG_BACKINIT 8
#define ITER_FLAG_OPEN 16
#define ITER_FLAG_TERMINATOR 32
#define ITER_FLAG_INCLUSIVE 64
#define ITER_FLAG_LINES 128
#define ITER_FLAG_INNER 256
#define ITER_FLAG_STARTED 512

static void lower_fn_diag_scope_enter(CfDiagScope *scope, const RsFn *fn,
                                      const char *fallback_path) {
    char unit[160];
    char sym[512];
    unit[0] = '\0';
    sym[0] = '\0';
    int ci = fn->module_id >= 0 ? rs_module_crate_index(fn->module_id) : -1;
    if (ci >= 0) {
        size_t cl = 0;
        const char *cn = rs_module_crate_name(ci, &cl);
        if (cn) {
            size_t n = cl < sizeof(unit) - 1 ? cl : sizeof(unit) - 1;
            memcpy(unit, cn, n);
            unit[n] = '\0';
        }
    }
    size_t sl = fn->name_len < sizeof(sym) - 1 ? fn->name_len : sizeof(sym) - 1;
    if (sl && fn->name) memcpy(sym, fn->name, sl);
    sym[sl] = '\0';
    const char *path = fn->source_path ? fn->source_path : fallback_path;
    cf_diag_scope_enter(scope, "rust", path,
                        fn->source ? fn->source : NULL,
                        "lower", unit[0] ? unit : NULL,
                        sym[0] ? sym : NULL);
}

#include "lower_numeric.inc"
#include "lower_calls.inc"
#include "lower_iter.inc"
#include "lower_vec.inc"
#include "lower_cmp.inc"
static void lower_trace_type_desc(const RsModule *mod, Type ty,
                                  char *buf, size_t cap) {
    if (!buf || !cap) return;
    if (ty.kind == RS_TY_PTR && ty.id >= 0 && (size_t)ty.id < mod->ptr_count) {
        const RsPtrDef *pd = &mod->ptrs[ty.id];
        char inner[160];
        Type it = { pd->elem_type, pd->elem_struct_id, 0, 0, 0 };
        lower_trace_type_desc(mod, it, inner, sizeof(inner));
        snprintf(buf, cap, "%s%s", pd->is_mut ? "&mut " : "&", inner);
    } else if (ty.kind == RS_TY_STRUCT && ty.id >= 0 &&
               (size_t)ty.id < mod->struct_count) {
        snprintf(buf, cap, "%.*s",
                 (int)(mod->structs[ty.id].name_len < cap - 1 ? mod->structs[ty.id].name_len : cap - 1),
                 mod->structs[ty.id].name);
    } else if (ty.kind == RS_TY_ENUM && ty.id >= 0 &&
               (size_t)ty.id < mod->enum_count) {
        snprintf(buf, cap, "%.*s",
                 (int)(mod->enums[ty.id].name_len < cap - 1 ? mod->enums[ty.id].name_len : cap - 1),
                 mod->enums[ty.id].name);
    } else {
        snprintf(buf, cap, "%s", rs_type_name(ty.kind));
    }
}

#include "lower_expr.inc"

/* Stage all RHS reads before replacing any fields, including swaps such as
 * p = Point { x: p.y, y: p.x }. This keeps the stores visible to SROA. */
static bool replace_fields(Lower *l, Binding b, const RsExpr *e) {
    Type t = b.value.type;
    if (e->kind != RS_EXPR_STRUCT_LIT || t.kind != RS_TY_STRUCT ||
        t.id != e->struct_id || b.drop >= 0) return false;
    const RsStructDef *sd = &l->mod->structs[t.id];
    if (sd->field_count != e->u.struct_lit.field_count) return false;
    for (size_t i = 0; i < sd->field_count; i++)
        if (record(l, field_type(&sd->fields[i]))) return false;
    Value *items = rs_alloc(&l->mod->arena, sizeof(Value) * sd->field_count);
    Layout r = layout(l, t);
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsFieldInit *f = &e->u.struct_lit.fields[i];
        items[i] = typed_expr(l, f->value, field_type(&sd->fields[f->index]));
    }
    for (size_t i = 0; i < sd->field_count; i++)
        put(l, b.value.w, r.offsets[e->u.struct_lit.fields[i].index], items[i]);
    return true;
}

static void lvalue_addr(Lower *l, const RsExpr *e, Wire *out_addr,
                        unsigned *out_off, Type *out_type) {
    if (!e) cf_micro_diag_error_at(l->span.line, l->span.col, "invalid assignment target");
    if (e->constant && l->static_offs &&
        (e->constant - 1) < l->mod->const_count &&
        l->static_offs[e->constant - 1]) {
        unsigned ci = e->constant - 1;
        const RsConstDef *cd = &l->mod->consts[ci];
        *out_addr = node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                         WIRE_NONE, l->static_offs[ci] - 1);
        *out_off = 0;
        *out_type = (Type){cd->type, cd->struct_id, cd->elem_type,
                           cd->elem_struct_id, cd->array_len};
        return;
    }
    if (e->kind == RS_EXPR_VAR && e->constant &&
        l->static_offs && (e->constant - 1) < l->mod->const_count &&
        l->static_offs[e->constant - 1]) {
        unsigned ci = e->constant - 1;
        const RsConstDef *cd = &l->mod->consts[ci];
        *out_addr = node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                         WIRE_NONE, l->static_offs[ci] - 1);
        *out_off = 0;
        *out_type = (Type){cd->type, cd->struct_id, cd->elem_type,
                           cd->elem_struct_id, cd->array_len};
        return;
    }
    if (e->kind == RS_EXPR_VAR) {
        bool bound = e->binding < l->count &&
                     rs_slice_eq(l->local_names[e->binding],
                                 l->local_name_lens[e->binding],
                                 e->u.var.name, e->u.var.len);
        if (bound) {
            Binding b = l->locals[e->binding];
            *out_addr = b.value.w;
            *out_off = 0;
            *out_type = b.value.type;
            return;
        }
        /* Unbound const/static/function variable: materialize its value
         * (or storage address) instead of indexing l->locals[-1]. */
        Value v = expression(l, e);
        if (v.type.kind == RS_TY_PTR && v.w != WIRE_NONE) {
            *out_addr = v.w;
            *out_off = 0;
            *out_type = expr_type(e);
            if (v.type.id >= 0 && (size_t)v.type.id < l->mod->ptr_count) {
                const RsPtrDef *pd = &l->mod->ptrs[v.type.id];
                *out_type = (Type){pd->elem_type, pd->elem_struct_id,
                                   RS_TY_INFER, -1, pd->arr_len};
            }
            return;
        }
        if (record(l, v.type) || pair(v.type)) {
            *out_addr = v.w;
            *out_off = 0;
            *out_type = v.type;
            return;
        }
        Wire tmp = frame(l, v.type);
        put(l, tmp, 0, v);
        *out_addr = tmp;
        *out_off = 0;
        *out_type = v.type;
        return;
    }
    if (e->kind == RS_EXPR_CALL && e->callee) {
        Type rt = type(e->callee->ret_type, e->callee->ret_struct_id);
        if (rt.kind == RS_TY_PTR) {
            Value p = invoke(l, e->callee, NULL, &e->u.call.args);
            *out_addr = p.w;
            *out_off = 0;
            *out_type = expr_type(e);
            return;
        }
    }
    if (e->kind == RS_EXPR_METHOD_CALL && e->callee) {
        Type rt = type(e->callee->ret_type, e->callee->ret_struct_id);
        if (rt.kind == RS_TY_PTR) {
            Value p = invoke(l, e->callee, e->u.method_call.receiver,
                             &e->u.method_call.args);
            *out_addr = p.w;
            *out_off = 0;
            *out_type = expr_type(e);
            return;
        }
    }
    if (e->kind == RS_EXPR_METHOD_CALL || e->kind == RS_EXPR_CALL) {
        Value p = expression(l, e);
        if (p.type.kind == RS_TY_PTR) {
            *out_addr = p.w;
            *out_off = 0;
            *out_type = expr_type(e);
            return;
        }
        if (p.type.kind == RS_TY_STRUCT || p.type.kind == RS_TY_ENUM) {
            *out_addr = p.w;
            *out_off = 0;
            *out_type = p.type;
            return;
        }
        if (p.type.kind == RS_TY_SLICE) {
            Wire tmp = frame(l, p.type);
            put(l, tmp, 0, p);
            *out_addr = tmp;
            *out_off = 0;
            *out_type = p.type;
            return;
        }
        if (rs_type_is_unresolved(p.type.kind) && p.w != WIRE_NONE) {
            /* The call produced an address whose type is still unknown; the
             * address itself is a usable place. */
            *out_addr = p.w;
            *out_off = 0;
            *out_type = p.type;
            return;
        }
    }
    if (e->kind == RS_EXPR_FIELD) {
        lvalue_addr(l, e->u.field.base, out_addr, out_off, out_type);
        for (int fd = 0; fd < 8 && out_type->kind == RS_TY_PTR &&
                            out_type->id >= 0 &&
                            (size_t)out_type->id < l->mod->ptr_count &&
                            l->mod->ptrs[out_type->id].elem_type == RS_TY_PTR &&
                            l->mod->ptrs[out_type->id].elem_struct_id >= 0; fd++) {
            *out_addr = load(scalar(RS_TY_PTR), offset(*out_addr, *out_off), 0);
            *out_off = 0;
            *out_type = type(RS_TY_PTR,
                             l->mod->ptrs[out_type->id].elem_struct_id);
        }
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT)
            *out_type = type(RS_TY_STRUCT, l->mod->ptrs[out_type->id].elem_struct_id);
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[out_type->id];
            if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                bsd->field_count >= 1 &&
                bsd->fields[0].elem_type == RS_TY_STRUCT &&
                bsd->fields[0].elem_struct_id >= 0 &&
                (size_t)bsd->fields[0].elem_struct_id < l->mod->struct_count) {
                *out_addr = load(scalar(RS_TY_PTR),
                                 offset(*out_addr, *out_off), 0);
                *out_off = 0;
                *out_type = type(RS_TY_STRUCT,
                                 bsd->fields[0].elem_struct_id);
            }
        }
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            rs_type_is_unresolved(l->mod->ptrs[out_type->id].elem_type)) {
            /* The pointee type was never resolved; keep the place address
             * with an explicit unknown type instead of rejecting it. */
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            *out_type = type(l->mod->ptrs[out_type->id].elem_type,
                             l->mod->ptrs[out_type->id].elem_struct_id);
            return;
        }
        if (rs_type_is_unresolved(out_type->kind)) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
            return;
        }
        if (out_type->kind != RS_TY_STRUCT || out_type->id < 0 ||
            (size_t)out_type->id >= l->mod->struct_count)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "field assignment on non-struct value "
                                   "(type=%d/%d field=%.*s base=%d/%d fn=%s)",
                                   (int)out_type->kind, out_type->id,
                                   (int)e->u.field.name_len, e->u.field.name,
                                   (int)e->u.field.base->type,
                                   e->u.field.base->struct_id,
                                   s_cur_fn ? s_cur_fn : "-");
        unsigned idx = e->u.field.index;
        *out_off += layout(l, *out_type).offsets[idx];
        const RsStructField *sf = &l->mod->structs[out_type->id].fields[idx];
        *out_type = field_type(sf);
        return;
    }
    if (e->kind == RS_EXPR_TUPLE_INDEX) {
        lvalue_addr(l, e->u.tuple_index.base, out_addr, out_off, out_type);
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            (l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT ||
             l->mod->ptrs[out_type->id].elem_type == RS_TY_TUPLE))
            *out_type = type(l->mod->ptrs[out_type->id].elem_type,
                             l->mod->ptrs[out_type->id].elem_struct_id);
        unsigned idx = (unsigned)e->u.tuple_index.index;
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            *out_off += layout(l, *out_type).offsets[idx];
            const RsStructField *sf = &l->mod->structs[out_type->id].fields[idx];
            *out_type = field_type(sf);
        } else if (out_type->kind == RS_TY_TUPLE && out_type->id >= 0 &&
                   (size_t)out_type->id < l->mod->tuple_count) {
            *out_off += layout(l, *out_type).offsets[idx];
            const RsTupleDef *td = &l->mod->tuples[out_type->id];
            *out_type = tuple_elem_type(td, idx);
        } else {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple indexing on non-tuple value");
        }
        return;
    }
    if (e->kind == RS_EXPR_INDEX) {
        const RsExpr *ibase0 = e->u.index.base;
        if (!e->u.index.is_range && ibase0 && ibase0->kind == RS_EXPR_VAR &&
            ibase0->binding < l->count) {
            Binding sb0 = l->locals[ibase0->binding];
            if (sb0.value.type.kind == RS_TY_SLICE) {
                Wire idx0 = lower_index_wire(l, expression(l, e->u.index.index));
                Type el0 = element(l, sb0.value.type);
                Wire data0;
                if (sb0.memory)
                    data0 = load(scalar(RS_TY_PTR), sb0.value.w, 0);
                else if (sb0.slots)
                    data0 = read_slot(scalar(RS_TY_PTR), sb0.value.w);
                else
                    data0 = sb0.value.w;
                *out_addr = indexed(l, data0, el0, idx0);
                *out_off = 0;
                *out_type = el0;
                return;
            }
        }
        lvalue_addr(l, e->u.index.base, out_addr, out_off, out_type);
        Wire idx = lower_index_wire(l, expression(l, e->u.index.index));
        if (out_type->kind == RS_TY_SLICE) {
            /* A slice variable/parameter holds a (data, len) descriptor;
             * index its data pointer, not the descriptor itself. */
            Type el = element(l, *out_type);
            Wire data = load(scalar(RS_TY_PTR), offset(*out_addr, *out_off), 0);
            *out_addr = indexed(l, data, el, idx);
            *out_off = 0;
            *out_type = el;
            return;
        }
        if (out_type->kind == RS_TY_PTR && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->ptr_count &&
            l->mod->ptrs[out_type->id].elem_type == RS_TY_STRUCT &&
            l->mod->ptrs[out_type->id].elem_struct_id >= 0 &&
            (size_t)l->mod->ptrs[out_type->id].elem_struct_id < l->mod->struct_count)
            *out_type = type(RS_TY_STRUCT, l->mod->ptrs[out_type->id].elem_struct_id);
        if (out_type->kind == RS_TY_STRUCT && out_type->id >= 0 &&
            (size_t)out_type->id < l->mod->struct_count) {
            const RsStructDef *csd = &l->mod->structs[out_type->id];
            bool vec_like =
                lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
                lower_container_name_starts(csd->name, csd->name_len, "VecDeque");
            if (vec_like && csd->template_arg_count >= 1 &&
                !rs_type_is_unresolved(csd->template_args[0])) {
                Type el = type(csd->template_args[0], csd->template_arg_sids[0]);
                Wire vh9 = load(scalar(RS_TY_PTR),
                                     offset(*out_addr, *out_off), 0);
                Wire base_ptr = vec_data_of(l, vh9);
                *out_addr = indexed(l, base_ptr, el, idx);
                *out_off = 0;
                *out_type = el;
                return;
            }
            bool wrapper =
                lower_container_name_starts(csd->name, csd->name_len, "Box") ||
                lower_container_name_starts(csd->name, csd->name_len, "Arc") ||
                lower_container_name_starts(csd->name, csd->name_len, "Rc") ||
                lower_container_name_starts(csd->name, csd->name_len, "RefCell") ||
                lower_container_name_starts(csd->name, csd->name_len, "Mutex");
            if (wrapper && csd->template_arg_count >= 1) {
                RsTypeKind ity = csd->template_args[0];
                if (ity == RS_TY_ARRAY) {
                    Type el = type(csd->template_arg_elem_types[0],
                                   csd->template_arg_elem_sids[0]);
                    Wire base_ptr = load(scalar(RS_TY_PTR),
                                         offset(*out_addr, *out_off), 0);
                    *out_addr = indexed(l, base_ptr, el, idx);
                    *out_off = 0;
                    *out_type = el;
                    return;
                } else if (ity == RS_TY_SLICE) {
                    int ssid = csd->template_arg_sids[0];
                    if (ssid >= 0 && (size_t)ssid < l->mod->slice_count) {
                        const RsSliceDef *sl = &l->mod->slices[ssid];
                        Type el = type(sl->elem_type, sl->elem_struct_id);
                        Wire base_ptr = load(scalar(RS_TY_PTR),
                                             offset(*out_addr, *out_off), 0);
                        *out_addr = indexed(l, base_ptr, el, idx);
                        *out_off = 0;
                        *out_type = el;
                        return;
                    }
                }
            }
        }
        {
            const RsExpr *ibase = e->u.index.base;
            bool storage_base = ibase && ibase->kind == RS_EXPR_VAR &&
                                ibase->constant && l->static_offs &&
                                (ibase->constant - 1) < l->mod->const_count &&
                                l->static_offs[ibase->constant - 1];
            if (storage_base && out_type->kind == RS_TY_PTR &&
                out_type->id >= 0 &&
                (size_t)out_type->id < l->mod->ptr_count) {
                const RsPtrDef *ipd = &l->mod->ptrs[out_type->id];
                Type iel = {RS_TY_INFER, -1, RS_TY_INFER, -1, 0};
                if (ipd->elem_type == RS_TY_SLICE && ipd->elem_struct_id >= 0 &&
                    (size_t)ipd->elem_struct_id < l->mod->slice_count) {
                    const RsSliceDef *isl = &l->mod->slices[ipd->elem_struct_id];
                    iel = type(isl->elem_type, isl->elem_struct_id);
                } else if (ipd->elem_type == RS_TY_ARRAY &&
                           ipd->arr_elem_type != RS_TY_INFER &&
                           ipd->arr_elem_type != RS_TY_VOID) {
                    iel = type(ipd->arr_elem_type, ipd->arr_elem_sid);
                }
                if (iel.kind != RS_TY_INFER) {
                    *out_addr = indexed(l, offset(*out_addr, *out_off), iel, idx);
                    *out_off = 0;
                    *out_type = iel;
                    return;
                }
            }
        }
        Type el = element(l, *out_type);
        *out_addr = indexed(l, offset(*out_addr, *out_off), el, idx);
        *out_off = 0;
        *out_type = el;
        return;
    }
    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_DEREF) {
        const RsExpr *op = e->u.unary.operand;
        if (op && op->kind == RS_EXPR_METHOD_CALL &&
            op->u.method_call.args.count == 0 &&
            ((RS_STR_EQ(op->u.method_call.name, op->u.method_call.name_len, "get")) ||
             (RS_STR_EQ(op->u.method_call.name, op->u.method_call.name_len, "get_mut"))) &&
            op->u.method_call.receiver &&
            op->u.method_call.receiver->type >= RS_TY_BOOL &&
            op->u.method_call.receiver->type <= RS_TY_F64) {
            lvalue_addr(l, op->u.method_call.receiver, out_addr, out_off,
                        out_type);
            return;
        }
        /* Assignment through a user Deref/DerefMut impl: call
         * deref_mut (or deref) on the place and write through the
         * returned pointer. */
        if (op && op->type == RS_TY_STRUCT && op->struct_id >= 0 &&
            (size_t)op->struct_id < l->mod->struct_count &&
            !lower_container_name_starts(
                l->mod->structs[op->struct_id].name,
                l->mod->structs[op->struct_id].name_len, "Box")) {
            lvalue_addr(l, op, out_addr, out_off, out_type);
            const RsStructDef *sd9 = &l->mod->structs[op->struct_id];
            bool done9 = false;

            for (int pass9 = 0; pass9 < 2 && !done9; pass9++) {
                const char *mn9 = pass9 == 0 ? "deref_mut" : "deref";
                size_t ml9 = strlen(mn9);

                for (size_t fi9 = 0; fi9 < l->mod->fn_count && !done9; fi9++) {
                    const RsFn *cf9 = &l->mod->fns[fi9];

                    if (cf9->param_count != 1 || cf9->type_param_count > 0)
                        continue;
                    bool nm9 = cf9->name_len == sd9->name_len + 2 + ml9 &&
                               memcmp(cf9->name, sd9->name, sd9->name_len) == 0 &&
                               memcmp(cf9->name + sd9->name_len + 2, mn9, ml9) == 0;

                    if (!nm9 && cf9->name_len > sd9->name_len + 4 &&
                        memcmp(cf9->name, sd9->name, sd9->name_len) == 0 &&
                        memcmp(cf9->name + sd9->name_len, "__ov", 4) == 0 &&
                        cf9->name_len >= ml9 + 2 &&
                        memcmp(cf9->name + cf9->name_len - ml9, mn9, ml9) == 0)
                        nm9 = true;
                    if (!nm9) continue;
                    Type rt9 = type(cf9->ret_type, cf9->ret_struct_id);

                    /* lvalue_addr cannot carry fat-pointer halves; only
                     * thin-pointer deref returns are resolved here. */
                    if (rt9.kind != RS_TY_PTR) continue;

                    Wire larg9 = offset(*out_addr, *out_off);

                    if (rt9.kind == RS_TY_SLICE || rt9.kind == RS_TY_DYN) {
                        Wire dst9 = frame(l, rt9);
                        Wire args9[2] = { dst9, larg9 };
                        call_resolved(l, (int)fi9, scalar(RS_TY_VOID), args9, 2);
                        Value sl9 = fetch(l, rt9, dst9, 0);

                        *out_addr = sl9.w;
                        *out_off = 0;
                        *out_type = rt9;
                    } else if (rt9.kind == RS_TY_PTR) {
                        Wire rw92 = call_resolved(l, (int)fi9, rt9, &larg9, 1);

                        *out_addr = rw92;
                        *out_off = 0;
                        *out_type = element(l, rt9);
                    } else {
                        Wire rw92 = call_resolved(l, (int)fi9, rt9, &larg9, 1);

                        *out_addr = rw92;
                        *out_off = 0;
                        *out_type = rt9;
                    }
                    done9 = true;
                }
            }
            if (done9) return;
        }

        if (op && op->type != RS_TY_PTR && op->type != RS_TY_TUPLE &&
            !(op->type == RS_TY_STRUCT && op->struct_id >= 0 &&
              (size_t)op->struct_id < l->mod->struct_count &&
              lower_container_name_starts(l->mod->structs[op->struct_id].name,
                                         l->mod->structs[op->struct_id].name_len,
                                         "Box"))) {
            lvalue_addr(l, op, out_addr, out_off, out_type);
            return;
        }
        Value ptr = expression(l, op);
        if (ptr.type.kind == RS_TY_TUPLE) {
            *out_addr = ptr.w;
            *out_off = 0;
            *out_type = ptr.type;
            return;
        }
        if (ptr.type.kind == RS_TY_STRUCT && ptr.type.id >= 0 &&
            (size_t)ptr.type.id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[ptr.type.id];
            if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                bsd->field_count >= 1) {
                RsTypeKind ity = bsd->template_arg_count >= 1
                    ? bsd->template_args[0] : bsd->fields[0].elem_type;
                int isid = bsd->template_arg_count >= 1
                    ? bsd->template_arg_sids[0] : bsd->fields[0].elem_struct_id;
                if (bsd->fields[0].type == RS_TY_DYN) {
                    *out_addr = ptr.w;
                    *out_off = 0;
                    *out_type = type(RS_TY_DYN, bsd->fields[0].struct_id);
                } else {
                    *out_addr = load(scalar(RS_TY_PTR), ptr.w, 0);
                    *out_off = 0;
                    *out_type = type(ity, isid);
                }
                return;
            }
        }
        if (ptr.type.kind != RS_TY_PTR)
            cf_micro_diag_error_at(e->span.line, e->span.col, "expected pointer");
        *out_addr = ptr.w;
        *out_off = 0;
        *out_type = element(l, ptr.type);
        return;
    }
    cf_micro_diag_error_at(e->span.line, e->span.col,
                           "invalid assignment target (kind=%d type=%d/%d fn=%s)",
                           (int)e->kind, (int)e->type, e->struct_id,
                           s_cur_fn ? s_cur_fn : "-");
}

static bool guard_struct_target(Lower *l, Type st, Type *out_t,
                                unsigned *out_off) {
    *out_off = 0;
    for (int depth = 0; depth < 8; depth++) {
        if (st.kind != RS_TY_STRUCT || st.id < 0 ||
            (size_t)st.id >= l->mod->struct_count)
            return false;
        const RsStructDef *sd = &l->mod->structs[st.id];
        bool is_guard =
            lower_container_name_starts(sd->name, sd->name_len, "GenerationalRef") ||
            lower_container_name_starts(sd->name, sd->name_len, "GenerationalRefMut") ||
            lower_container_name_starts(sd->name, sd->name_len, "RwLockReadGuard") ||
            lower_container_name_starts(sd->name, sd->name_len, "RwLockWriteGuard") ||
            lower_container_name_starts(sd->name, sd->name_len, "MutexGuard") ||
            lower_container_name_starts(sd->name, sd->name_len, "MappedRwLockReadGuard") ||
            lower_container_name_starts(sd->name, sd->name_len, "MappedRwLockWriteGuard") ||
            lower_container_name_starts(sd->name, sd->name_len, "MappedMutexGuard") ||
            lower_is_synthetic_ref_guard(sd->name, sd->name_len);
        if (!is_guard) return false;
        if (sd->field_count >= 1) {
            const RsStructField *f = &sd->fields[0];
            Type ft = field_type(f);
            if (ft.kind == RS_TY_PTR) {
                if (sd->template_arg_count >= 1) {
                    size_t ai = sd->template_arg_count - 1;
                    RsTypeKind at = sd->template_args[ai];
                    int asid = sd->template_arg_sids[ai];
                    if (rs_type_is_unresolved(at) &&
                        f->elem_type != RS_TY_INFER) {
                        at = f->elem_type;
                        asid = f->elem_struct_id;
                    }
                    if (!rs_type_is_unresolved(at)) {
                        *out_t = type(at, asid);
                        return true;
                    }
                }
                return false;
            }
            if (ft.kind == RS_TY_STRUCT) {
                *out_off += layout(l, st).offsets[0];
                st = ft;
                continue;
            }
        }
        if (sd->template_arg_count >= 1 &&
            sd->template_args[0] == RS_TY_STRUCT &&
            sd->template_arg_sids[0] >= 0) {
            st = type(sd->template_args[0], sd->template_arg_sids[0]);
            continue;
        }
        return false;
    }
    return false;
}

static void assignment(Lower *l, const RsStmt *s) {
    if (s->u.assign_s.global_assign &&
        (s->u.assign_s.index || s->u.assign_s.field || s->u.assign_s.is_deref) &&
        l->static_offs && s->binding < l->mod->const_count &&
        l->static_offs[s->binding]) {
        /* Index/field assignment into a storage static's inline array. */
        unsigned ci = s->binding;
        const RsConstDef *cd = &l->mod->consts[ci];
        Type ct = {cd->type, cd->struct_id, cd->elem_type,
                   cd->elem_struct_id, cd->array_len};
        Wire addr = node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                         WIRE_NONE, l->static_offs[ci] - 1);
        unsigned off = 0;
        Type lt = {RS_TY_INFER, -1, RS_TY_INFER, -1, 0};
        if (s->u.assign_s.index) {
            if (ct.kind == RS_TY_ARRAY) {
                lt = element(l, ct);
            } else if (ct.kind == RS_TY_SLICE && ct.id >= 0 &&
                       (size_t)ct.id < l->mod->slice_count) {
                const RsSliceDef *sd3 = &l->mod->slices[ct.id];
                lt = type(sd3->elem_type, sd3->elem_struct_id);
            } else if (ct.kind == RS_TY_PTR && ct.id >= 0 &&
                       (size_t)ct.id < l->mod->ptr_count) {
                const RsPtrDef *pd3 = &l->mod->ptrs[ct.id];
                if (pd3->elem_type == RS_TY_SLICE && pd3->elem_struct_id >= 0 &&
                    (size_t)pd3->elem_struct_id < l->mod->slice_count) {
                    const RsSliceDef *sd3 = &l->mod->slices[pd3->elem_struct_id];
                    lt = type(sd3->elem_type, sd3->elem_struct_id);
                } else if (pd3->elem_type == RS_TY_ARRAY &&
                           pd3->arr_elem_type != RS_TY_INFER &&
                           pd3->arr_elem_type != RS_TY_VOID) {
                    lt = type(pd3->arr_elem_type, pd3->arr_elem_sid);
                }
            }
            if (lt.kind != RS_TY_INFER) {
                Wire idx3 = lower_index_wire(l, expression(l, s->u.assign_s.index));
                addr = indexed(l, addr, lt, idx3);
            }
        }
        if (lt.kind == RS_TY_INFER) {
            (void)expression(l, s->u.assign_s.value);
            return;
        }
        Value v;
        if (s->u.assign_s.op == RS_ASSIGN_EQ) {
            v = typed_expr(l, s->u.assign_s.value, lt);
        } else {
            Value rhs = expression(l, s->u.assign_s.value);
            Value lhs = fetch(l, lt, addr, off);
            RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
            v = convert(l, lt, binary(l, op, lhs, rhs));
        }
        put(l, addr, off, v);
        return;
    }
    if (s->u.assign_s.global_assign) {
        unsigned ci = s->binding;
        if (l->static_offs && ci < l->mod->const_count && l->static_offs[ci]) {
            const RsConstDef *cd = &l->mod->consts[ci];
            Type ct = {cd->type, cd->struct_id, cd->elem_type,
                       cd->elem_struct_id, cd->array_len};
            Wire addr = node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, l->static_offs[ci] - 1);
            Value nv;
            if (s->u.assign_s.op == RS_ASSIGN_EQ) {
                nv = typed_expr(l, s->u.assign_s.value, ct);
            } else {
                Value cur = fetch(l, ct, addr, 0);
                Value rhs = expression(l, s->u.assign_s.value);
                RsBinaryOp bop = s->u.assign_s.op - RS_ASSIGN_ADD;
                nv = convert(l, ct, binary(l, bop, cur, rhs));
            }
            put(l, addr, 0, nv);
            return;
        }
        (void)expression(l, s->u.assign_s.value);
        return;
    }
    unsigned abi9 = s->binding;
    if (abi9 >= l->count ||
        !rs_slice_eq(l->local_names[abi9], l->local_name_lens[abi9],
                     s->u.assign_s.name, s->u.assign_s.name_len)) {
        int found9 = -1;
        for (unsigned li9 = l->count; li9 > 0; li9--)
            if (rs_slice_eq(l->local_names[li9 - 1], l->local_name_lens[li9 - 1],
                            s->u.assign_s.name, s->u.assign_s.name_len)) {
                found9 = (int)(li9 - 1);
                break;
            }
        if (found9 >= 0) abi9 = (unsigned)found9;
    }
    Binding b = l->locals[abi9];
    Type t = b.value.type;
    if (s->u.assign_s.generic_target) {
        Wire addr = WIRE_NONE;
        unsigned off = 0;
        Type lt = t;
        lvalue_addr(l, s->u.assign_s.target, &addr, &off, &lt);
        Value v;
        if (s->u.assign_s.op == RS_ASSIGN_EQ) {
            v = typed_expr(l, s->u.assign_s.value, lt);
        } else {
            Value rhs = expression(l, s->u.assign_s.value);
            Value lhs = fetch(l, lt, addr, off);
            RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
            v = convert(l, lt, binary(l, op, lhs, rhs));
        }
        put(l, addr, off, v);
        return;
    }
    bool indirect = s->u.assign_s.is_deref || s->u.assign_s.field || s->u.assign_s.index;
    Wire addr = WIRE_NONE;
    unsigned off = 0;
    if (s->u.assign_s.is_deref) {
        const RsExpr *dt = s->u.assign_s.deref_target;
        bool atomic_place_deref = false;
        /* User Deref/DerefMut impl on a struct place: resolve
         * through lvalue_addr (which calls deref_mut). */
        bool user_deref9 = false;
        int dcid9 = -1;

        if (dt && dt->type == RS_TY_STRUCT && dt->struct_id >= 0 &&
            (size_t)dt->struct_id < l->mod->struct_count &&
            !lower_container_name_starts(
                l->mod->structs[dt->struct_id].name,
                l->mod->structs[dt->struct_id].name_len, "Box")) {
            const RsStructDef *sd9 = &l->mod->structs[dt->struct_id];

            for (int pass9 = 0; pass9 < 2 && !user_deref9; pass9++) {
                const char *mn9 = pass9 == 0 ? "deref_mut" : "deref";
                size_t ml9 = strlen(mn9);

                for (size_t fi9 = 0; fi9 < l->mod->fn_count && !user_deref9; fi9++) {
                    const RsFn *cf9 = &l->mod->fns[fi9];

                    if (cf9->param_count != 1 || cf9->type_param_count > 0)
                        continue;
                    user_deref9 =
                        (cf9->name_len == sd9->name_len + 2 + ml9 &&
                         memcmp(cf9->name, sd9->name, sd9->name_len) == 0 &&
                         memcmp(cf9->name + sd9->name_len + 2, mn9, ml9) == 0) ||
                        (cf9->name_len > sd9->name_len + 4 &&
                         memcmp(cf9->name, sd9->name, sd9->name_len) == 0 &&
                         memcmp(cf9->name + sd9->name_len, "__ov", 4) == 0 &&
                         cf9->name_len >= ml9 + 2 &&
                         memcmp(cf9->name + cf9->name_len - ml9, mn9, ml9) == 0);
                                     if (user_deref9) dcid9 = (int)fi9;
                }
            }
        }
        if (user_deref9 && dcid9 >= 0 &&
            l->mod->fns[dcid9].ret_type != RS_TY_PTR)
            user_deref9 = false;

        if (user_deref9) {
            unsigned doff9 = 0;
            Type lt9 = t;

            lvalue_addr(l, dt, &addr, &doff9, &lt9);
            Wire larg9 = offset(addr, doff9);
            const RsFn *dfn9 = &l->mod->fns[dcid9];
            Type rt9 = type(dfn9->ret_type, dfn9->ret_struct_id);
            if (rt9.kind == RS_TY_SLICE || rt9.kind == RS_TY_DYN) {
                Wire dst9 = frame(l, rt9);
                Wire args9[2] = { dst9, larg9 };
                call_resolved(l, dcid9, scalar(RS_TY_VOID), args9, 2);
                Value sl9 = fetch(l, rt9, dst9, 0);

                addr = sl9.w;
                off = 0;
                t = rt9;
            } else {
                Wire rw92 = call_resolved(l, dcid9, rt9, &larg9, 1);

                addr = rw92;
                off = 0;
                t = rt9.kind == RS_TY_PTR ? element(l, rt9) : rt9;
            }
            atomic_place_deref = true;
        }

        if (dt && dt->kind == RS_EXPR_METHOD_CALL &&
            dt->u.method_call.args.count == 0 &&
            ((RS_STR_EQ(dt->u.method_call.name, dt->u.method_call.name_len, "get")) ||
             (RS_STR_EQ(dt->u.method_call.name, dt->u.method_call.name_len, "get_mut"))) &&
            dt->u.method_call.receiver &&
            dt->u.method_call.receiver->type >= RS_TY_BOOL &&
            dt->u.method_call.receiver->type <= RS_TY_F64) {
            unsigned doff = 0;
            Type lt = t;
            lvalue_addr(l, dt->u.method_call.receiver, &addr, &doff, &lt);
            t = lt;
            off = doff;
            atomic_place_deref = true;
        }
        if (atomic_place_deref) {
        } else if (dt && dt->type != RS_TY_PTR && dt->kind == RS_EXPR_VAR) {
            Binding tb = l->locals[dt->binding];
            if (tb.slots) {
                Value v;
                if (s->u.assign_s.op == RS_ASSIGN_EQ) {
                    v = typed_expr(l, s->u.assign_s.value, t);
                } else {
                    Value rhs = expression(l, s->u.assign_s.value);
                    RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
                    v = convert(l, t, binary(l, op, get(l, tb), rhs));
                }
                set(l, tb, v);
                return;
            }
        }
        if (atomic_place_deref) {
        } else if (dt && dt->type != RS_TY_PTR) {
            unsigned doff = 0;
            Type lt = t;
            Type gtarget;
            unsigned goff = 0;
            if (guard_struct_target(l, type(dt->type, dt->struct_id),
                                    &gtarget, &goff)) {
                Value gv = expression(l, dt);
                addr = load(scalar(RS_TY_PTR), offset(gv.w, goff), 0);
                off = 0;
                t = gtarget;
            } else if ((dt->type == RS_TY_STRUCT || dt->type == RS_TY_ENUM) &&
                       (dt->kind == RS_EXPR_METHOD_CALL ||
                        dt->kind == RS_EXPR_CALL)) {
                Value dv = expression(l, dt);
                addr = dv.w;
                off = 0;
                t = type(dt->type, dt->struct_id);
            } else {
                lvalue_addr(l, dt, &addr, &doff, &lt);
                if (lt.kind == RS_TY_STRUCT && lt.id >= 0 &&
                    (size_t)lt.id < l->mod->struct_count) {
                    const RsStructDef *bsd = &l->mod->structs[lt.id];
                    if (lower_container_name_starts(bsd->name, bsd->name_len, "Box") &&
                        bsd->field_count >= 1) {
                        if (bsd->fields[0].type == RS_TY_DYN) {
                            t = type(RS_TY_DYN, bsd->fields[0].struct_id);
                            off = doff;
                        } else {
                            addr = load(scalar(RS_TY_PTR), offset(addr, doff), 0);
                            RsTypeKind ity = bsd->template_arg_count >= 1
                                ? bsd->template_args[0] : bsd->fields[0].elem_type;
                            int isid = bsd->template_arg_count >= 1
                                ? bsd->template_arg_sids[0] : bsd->fields[0].elem_struct_id;
                            t = type(ity, isid);
                            off = 0;
                        }
                    } else {
                        t = lt;
                        off = doff;
                    }
                } else {
                    t = lt;
                    off = doff;
                }
            }
        } else {
            Value ptr = expression(l, dt);
            if (ptr.type.kind == RS_TY_PTR)
                t = element(l, ptr.type);
            else
                t = ptr.type;
            addr = ptr.w;
            off = 0;
        }
    } else if (indirect) {
        addr = get(l, b).w;
        if (s->u.assign_s.field) {
            if (rs_type_is_unresolved(t.kind) ||
                (t.kind == RS_TY_PTR && t.id >= 0 &&
                 (size_t)t.id < l->mod->ptr_count &&
                 rs_type_is_unresolved(l->mod->ptrs[t.id].elem_type))) {
                (void)expression(l, s->u.assign_s.value);
                return;
            }
            if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
                (size_t)t.id < l->mod->tuple_count) {
                unsigned index = s->u.assign_s.field_index;
                off += layout(l, t).offsets[index];
                t = tuple_elem_type(&l->mod->tuples[t.id], index);
            } else {
                for (int fd = 0; fd < 8 && t.kind == RS_TY_PTR &&
                                    t.id >= 0 &&
                                    (size_t)t.id < l->mod->ptr_count &&
                                    l->mod->ptrs[t.id].elem_type == RS_TY_PTR &&
                                    l->mod->ptrs[t.id].elem_struct_id >= 0; fd++) {
                    addr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                    off = 0;
                    t = type(RS_TY_PTR, l->mod->ptrs[t.id].elem_struct_id);
                }
                if (t.kind == RS_TY_PTR && t.id >= 0 &&
                    (size_t)t.id < l->mod->ptr_count &&
                    l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT)
                    t = type(RS_TY_STRUCT, l->mod->ptrs[t.id].elem_struct_id);
                for (int gd = 0; gd < 8; gd++) {
                    if (t.kind != RS_TY_STRUCT || t.id < 0 ||
                        (size_t)t.id >= l->mod->struct_count)
                        break;
                    const RsStructDef *bsd = &l->mod->structs[t.id];
                    bool guard_wrapper =
                        lower_container_name_starts(bsd->name, bsd->name_len, "RwLockReadGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "RwLockWriteGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "MutexGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "MappedRwLockReadGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "MappedRwLockWriteGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "MappedMutexGuard") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "GenerationalRef") ||
                        lower_container_name_starts(bsd->name, bsd->name_len, "GenerationalRefMut") ||
                        lower_is_synthetic_ref_guard(bsd->name, bsd->name_len);
                    size_t gta = bsd->template_arg_count ? bsd->template_arg_count - 1 : 0;
                    if (guard_wrapper && bsd->template_arg_count >= 1 &&
                        bsd->template_args[gta] == RS_TY_STRUCT &&
                        bsd->template_arg_sids[gta] >= 0 &&
                        (size_t)bsd->template_arg_sids[gta] < l->mod->struct_count) {
                        t = type(RS_TY_STRUCT, bsd->template_arg_sids[gta]);
                        off = 0;
                        continue;
                    }
                    if (RS_STR_PREFIX(bsd->name, bsd->name_len, "Box") &&
                        bsd->field_count >= 1 &&
                        bsd->fields[0].elem_type == RS_TY_STRUCT &&
                        bsd->fields[0].elem_struct_id >= 0 &&
                        (size_t)bsd->fields[0].elem_struct_id < l->mod->struct_count) {
                        addr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                        off = 0;
                        t = type(bsd->fields[0].elem_type, bsd->fields[0].elem_struct_id);
                        continue;
                    }
                    break;
                }
                unsigned index = s->u.assign_s.field_index;
                if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                    (size_t)t.id < l->mod->struct_count &&
                    s->u.assign_s.field && s->u.assign_s.field_len) {
                    const RsStructDef *fsd9 = &l->mod->structs[t.id];
                    for (size_t ffi9 = 0; ffi9 < fsd9->field_count; ffi9++) {
                        if (rs_slice_eq(fsd9->fields[ffi9].name,
                                        fsd9->fields[ffi9].name_len,
                                        s->u.assign_s.field,
                                        s->u.assign_s.field_len)) {
                            index = (unsigned)ffi9;
                            break;
                        }
                    }
                }
                if (t.kind != RS_TY_STRUCT || t.id < 0 ||
                    (size_t)t.id >= l->mod->struct_count ||
                    index >= l->mod->structs[t.id].field_count) {
                    (void)expression(l, s->u.assign_s.value);
                    return;
                }
                off += layout(l, t).offsets[index];
                t = field_type(&l->mod->structs[t.id].fields[index]);
            }
        }
        if (s->u.assign_s.index) {
            bool container_index = false;
            if (t.kind == RS_TY_PTR && t.id >= 0 &&
                (size_t)t.id < l->mod->ptr_count &&
                l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT &&
                l->mod->ptrs[t.id].elem_struct_id >= 0 &&
                (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->struct_count)
                t = type(RS_TY_STRUCT, l->mod->ptrs[t.id].elem_struct_id);
            if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count) {
                const RsStructDef *csd = &l->mod->structs[t.id];
                bool container =
                    lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
                    lower_container_name_starts(csd->name, csd->name_len, "VecDeque") ||
                    lower_struct_is_string_like(csd);
                bool wrapper =
                    lower_container_name_starts(csd->name, csd->name_len, "Box") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Arc") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Rc") ||
                    lower_container_name_starts(csd->name, csd->name_len, "RefCell") ||
                    lower_container_name_starts(csd->name, csd->name_len, "Mutex");
                if (container && csd->template_arg_count >= 1 &&
                    !rs_type_is_unresolved(csd->template_args[0])) {
                    Wire vh8 = load(scalar(RS_TY_PTR), offset(addr, off), 0);

                    Wire base_ptr = vec_data_of(l, vh8);
                    t = type(csd->template_args[0], csd->template_arg_sids[0]);
                    addr = indexed(l, base_ptr, t,
                                   lower_index_wire(l, expression(l, s->u.assign_s.index)));
                    off = 0;
                    container_index = true;
                } else if (wrapper && csd->template_arg_count >= 1) {
                    RsTypeKind ity = csd->template_args[0];
                    if (ity == RS_TY_ARRAY) {
                        Wire base_ptr = num(0);
                        if (csd->field_count >= 1 && csd->fields[0].type == RS_TY_PTR)
                            base_ptr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                        t = type(csd->template_arg_elem_types[0],
                                 csd->template_arg_elem_sids[0]);
                        addr = indexed(l, base_ptr, t,
                                       lower_index_wire(l, expression(l, s->u.assign_s.index)));
                        off = 0;
                        container_index = true;
                    } else if (ity == RS_TY_SLICE) {
                        int ssid = csd->template_arg_sids[0];
                        if (ssid >= 0 && (size_t)ssid < l->mod->slice_count) {
                            const RsSliceDef *sl = &l->mod->slices[ssid];
                            Wire base_ptr = num(0);
                            if (csd->field_count >= 1 && csd->fields[0].type == RS_TY_PTR)
                                base_ptr = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                            t = type(sl->elem_type, sl->elem_struct_id);
                            addr = indexed(l, base_ptr, t,
                                           lower_index_wire(l, expression(l, s->u.assign_s.index)));                            off = 0;
                            container_index = true;
                        }
                    }
                }
            }
            if (!container_index && t.kind == RS_TY_STRUCT && t.id >= 0 &&
                (size_t)t.id < l->mod->struct_count) {
                const RsStructDef *csd = &l->mod->structs[t.id];
                int fid = -1;
                static const char *const suffixes[2] = { "__index_mut", "__index" };
                for (int pass = 0; pass < 2 && fid < 0; pass++) {
                    size_t sl = strlen(suffixes[pass]);
                    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                        const RsFn *f = &l->mod->fns[fi];
                        if (f->type_param_count > 0 || f->param_count != 2 ||
                            f->name_len < csd->name_len + sl)
                            continue;
                        if (memcmp(f->name, csd->name, csd->name_len) != 0 ||
                            f->name[csd->name_len] != '_' ||
                            f->name[csd->name_len + 1] != '_')
                            continue;
                        if (memcmp(f->name + f->name_len - sl, suffixes[pass], sl) != 0)
                            continue;
                        fid = (int)fi;
                        break;
                    }
                }
                if (fid >= 0) {
                    const RsFn *f = &l->mod->fns[fid];
                    Type kt = param_type(&f->params[1]);
                    Value kv = typed_expr(l, s->u.assign_s.index, kt);
                    Wire argv[4];
                    unsigned n = 0;
                    argv[n++] = offset(addr, off);
                    argv[n++] = kv.w;
                    if (pair(kt)) argv[n++] = kv.hi;
                    Type rt = type(f->ret_type, f->ret_struct_id);
                    Wire rw = call_resolved(l, fid, rt, argv, n);
                    if (rt.kind == RS_TY_PTR) {
                        t = element(l, rt);
                        addr = rw;
                        off = 0;
                        container_index = true;
                    }
                }
            }
            if (!container_index) {
                if (t.kind == RS_TY_STRUCT && t.id >= 0 && (size_t)t.id < l->mod->struct_count) {
                    const RsStructDef *sd = &l->mod->structs[t.id];
                    char dm[192];
                    size_t ctl = sd->name_len < 80 ? sd->name_len : 80;
                    static const char *const k_deref[2] = { "deref_mut", "deref" };
                    for (int di = 0; di < 2; di++) {
                        size_t dnl = strlen(k_deref[di]);
                        memcpy(dm, sd->name, ctl);
                        dm[ctl] = '_';
                        dm[ctl + 1] = '_';
                        memcpy(dm + ctl + 2, k_deref[di], dnl);
                        int dcid = -1;
                        for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                            if (l->mod->fns[fi].name_len == ctl + 2 + dnl &&
                                !memcmp(l->mod->fns[fi].name, dm, ctl + 2 + dnl)) {
                                dcid = (int)fi;
                                break;
                            }
                        }
                        if (dcid >= 0) {
                            const RsFn *dfn = &l->mod->fns[dcid];
                            Type dret = type(dfn->ret_type, dfn->ret_struct_id);
                            if (dret.kind == RS_TY_SLICE) {
                                Wire dst = frame(l, dret);
                                Wire args[2] = { dst, offset(addr, off) };
                                call_resolved(l, dcid, scalar(RS_TY_VOID), args, 2);
                                Value sl = fetch(l, dret, dst, 0);
                                addr = sl.w;
                                off = 0;
                                t = dret;
                                break;
                            }
                        }
                    }
                }
                bool slice_elem_ok = false;
                if (s->u.assign_s.field &&
                    (t.kind == RS_TY_SLICE ||
                    (t.kind == RS_TY_PTR && t.id >= 0 &&
                     (size_t)t.id < l->mod->ptr_count &&
                     l->mod->ptrs[t.id].elem_type == RS_TY_SLICE))) {
                    Type slt2 = t.kind == RS_TY_SLICE
                                    ? t
                                    : type(RS_TY_SLICE,
                                           l->mod->ptrs[t.id].elem_struct_id);
                    Type el2 = element(l, slt2);
                    if (!rs_type_is_unresolved(el2.kind)) {
                        Wire base2 = load(scalar(RS_TY_PTR), offset(addr, off), 0);
                        addr = indexed(l, base2, el2,
                                       lower_index_wire(l, expression(l, s->u.assign_s.index)));
                        off = 0;
                        t = el2;
                        slice_elem_ok = true;
                    }
                }
                if (!slice_elem_ok) {
                    t = element(l, t);
                    addr = indexed(l, offset(addr, off), t,
                                   lower_index_wire(l, expression(l, s->u.assign_s.index)));
                    off = 0;
                }
            }
        }
    }
    Value v;
    if (s->u.assign_s.op == RS_ASSIGN_EQ) {
        if (!indirect && replace_fields(l, b, s->u.assign_s.value)) return;
        const RsExpr *av = s->u.assign_s.value;
        if (av && av->kind == RS_EXPR_INT && av->u.int_lit.val == 0 &&
            (t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM))
            v = default_value(l, t);
        else
            v = typed_expr(l, av, t);
        if (!indirect) drop_one(l, b);
    } else {
        Value rhs = expression(l, s->u.assign_s.value);
        Value lhs = indirect ? fetch(l, t, addr, off) : get(l, b);
        RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
        v = convert(l, t, binary(l, op, lhs, rhs));
    }
    if (indirect) put(l, addr, off, v);
    else set(l, b, v);
}

static bool flatten_int_items(const RsExpr *e, unsigned bytes, bool big_endian,
                              char *buf, size_t *index, size_t limit) {
    if (e->kind == RS_EXPR_INT) {
        if (*index >= limit) return false;
        uint64_t x = e->u.int_lit.val;
        char *dst = buf + (*index) * bytes;
        for (unsigned j = 0; j < bytes; j++) {
            unsigned k = big_endian ? bytes - j - 1 : j;
            dst[j] = (char)(x >> (8 * k));
        }
        (*index)++;
        return true;
    }
    if (e->kind != RS_EXPR_ARRAY_LIT) return false;
    for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
        if (!flatten_int_items(e->u.array_lit.elems.items[i], bytes, big_endian,
                               buf, index, limit))
            return false;
    return true;
}

static bool const_scalar_value(Lower *l, Type t, const RsExpr *e, uint64_t *out) {
    if (!e) return false;
    if (e->kind == RS_EXPR_FLOAT) {
        RsTypeKind fty = fp(t) && t.kind != RS_TY_UNKNOWN
                             ? t.kind
                             : (e->u.float_lit.suffix != RS_TY_INFER
                                    ? e->u.float_lit.suffix : t.kind);
        if (fty == RS_TY_F32) {
            float fv = (float)e->u.float_lit.val;
            uint32_t bits;
            memcpy(&bits, &fv, sizeof(bits));
            *out = bits;
        } else {
            double dv = e->u.float_lit.val;
            memcpy(out, &dv, sizeof(dv));
        }
        return true;
    }
    if (e->kind == RS_EXPR_INT) { *out = e->u.int_lit.val; return true; }
    if (e->kind == RS_EXPR_BOOL) { *out = e->u.bool_val ? 1 : 0; return true; }
    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_NEG) {
        uint64_t v = 0;
        if (!const_scalar_value(l, t, e->u.unary.operand, &v)) return false;
        if (fp(t)) {
            if (t.kind == RS_TY_F32) {
                uint32_t bits = (uint32_t)v;
                float fv;
                memcpy(&fv, &bits, sizeof(fv));
                fv = -fv;
                memcpy(&bits, &fv, sizeof(bits));
                *out = bits;
            } else {
                double dv;
                memcpy(&dv, &v, sizeof(dv));
                dv = -dv;
                memcpy(out, &dv, sizeof(dv));
            }
            return true;
        }
        *out = (uint64_t)(-(int64_t)v);
        return true;
    }
    if (e->kind == RS_EXPR_PATH && t.kind == RS_TY_ENUM &&
        t.id >= 0 && (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int vid = rs_find_enum_variant(ed, e->u.path.member, e->u.path.member_len);
        if (vid >= 0) { *out = (uint64_t)(int64_t)vid; return true; }
    }
    if (e->kind == RS_EXPR_VAR && e->constant) {
        unsigned ci = e->constant - 1;
        if (ci < l->mod->const_count && !l->evaluating[ci]) {
            l->evaluating[ci] = true;
            bool ok = const_scalar_value(l, t, l->mod->consts[ci].value, out);
            l->evaluating[ci] = false;
            if (ok) return true;
        }
    }
    if (e->kind == RS_EXPR_IF && e->u.if_expr.cond &&
        e->u.if_expr.cond->kind == RS_EXPR_BOOL) {
        /* Block expression with a literal-true condition (make_block_expr). */
        if (e->u.if_expr.cond->u.bool_val)
            return const_scalar_value(l, t, e->u.if_expr.then_blk.tail, out);
        if (e->u.if_expr.has_else)
            return const_scalar_value(l, t, e->u.if_expr.else_blk.tail, out);
        return false;
    }
    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_DEREF) {
        const RsExpr *inner = e->u.unary.operand;
        unsigned followed2[16];
        int nfollowed2 = 0;
        for (int depth = 0; depth < 16 && inner; depth++) {
            if (inner->kind == RS_EXPR_BORROW) {
                inner = inner->u.borrow.expr;
                continue;
            }
            if (inner->kind == RS_EXPR_VAR && inner->constant) {
                unsigned ci = inner->constant - 1;
                if (ci >= l->mod->const_count || l->evaluating[ci]) {
                    inner = NULL;
                    break;
                }
                l->evaluating[ci] = true;
                if (nfollowed2 < 16) followed2[nfollowed2++] = ci;
                inner = l->mod->consts[ci].value;
                continue;
            }
            break;
        }
        bool ok = inner && const_scalar_value(l, t, inner, out);
        for (int fi2 = 0; fi2 < nfollowed2; fi2++)
            l->evaluating[followed2[fi2]] = false;
        return ok;
    }
    if (e->kind == RS_EXPR_FIELD) {
        /* Collect the field chain, resolve the innermost base through
         * borrows/const references to a struct literal, then walk in. */
        unsigned fidx[16];
        int nf = 0;
        const RsExpr *base = e;
        while (base && base->kind == RS_EXPR_FIELD && nf < 16) {
            fidx[nf++] = base->u.field.index;
            base = base->u.field.base;
        }
        unsigned followed3[16];
        int nfollowed3 = 0;
        bool bad3 = false;
        for (int depth = 0; depth < 16 && base; depth++) {
            if (base->kind == RS_EXPR_BORROW) {
                base = base->u.borrow.expr;
                continue;
            }
            if (base->kind == RS_EXPR_UNARY &&
                base->u.unary.op == RS_UN_DEREF) {
                base = base->u.unary.operand;
                continue;
            }
            if (base->kind == RS_EXPR_VAR && base->constant) {
                unsigned ci = base->constant - 1;
                if (ci >= l->mod->const_count || l->evaluating[ci]) {
                    bad3 = true;
                    break;
                }
                l->evaluating[ci] = true;
                if (nfollowed3 < 16) followed3[nfollowed3++] = ci;
                base = l->mod->consts[ci].value;
                continue;
            }
            break;
        }
        const RsExpr *cur = base;
        bool ok3 = !bad3 && cur && cur->kind == RS_EXPR_STRUCT_LIT;
        for (int fi2 = nf - 1; ok3 && fi2 >= 0; fi2--) {
            const RsExpr *next = NULL;
            for (size_t fj = 0; fj < cur->u.struct_lit.field_count; fj++) {
                if (cur->u.struct_lit.fields[fj].index == fidx[fi2]) {
                    next = cur->u.struct_lit.fields[fj].value;
                    break;
                }
            }
            if (!next) { ok3 = false; break; }
            if (fi2 == 0) {
                ok3 = const_scalar_value(l, t, next, out);
                break;
            }
            /* Intermediate: resolve to the next struct literal. */
            cur = next;
            for (int depth = 0; depth < 16 && cur; depth++) {
                if (cur->kind == RS_EXPR_BORROW) {
                    cur = cur->u.borrow.expr;
                    continue;
                }
                if (cur->kind == RS_EXPR_VAR && cur->constant) {
                    unsigned ci = cur->constant - 1;
                    if (ci >= l->mod->const_count || l->evaluating[ci]) {
                        ok3 = false;
                        break;
                    }
                    l->evaluating[ci] = true;
                    if (nfollowed3 < 16) followed3[nfollowed3++] = ci;
                    cur = l->mod->consts[ci].value;
                    continue;
                }
                break;
            }
            if (!cur || cur->kind != RS_EXPR_STRUCT_LIT) ok3 = false;
        }
        for (int fi2 = 0; fi2 < nfollowed3; fi2++)
            l->evaluating[followed3[fi2]] = false;
        return ok3;
    }
    if (e->kind == RS_EXPR_TUPLE_INDEX &&
        e->u.tuple_index.base &&
        e->u.tuple_index.base->kind == RS_EXPR_TUPLE_LIT &&
        e->u.tuple_index.index < e->u.tuple_index.base->u.tuple_lit.elems.count)
        return const_scalar_value(
            l, t,
            e->u.tuple_index.base->u.tuple_lit.elems.items[e->u.tuple_index.index],
            out);
    if (e->kind == RS_EXPR_INDEX && e->u.index.index) {
        uint64_t idx = 0;
        if (!const_scalar_value(l, scalar(RS_TY_USIZE), e->u.index.index, &idx))
            return false;
        const RsExpr *base = e->u.index.base;
        unsigned followed[16];
        int nfollowed = 0;
        bool follow_bad = false;
        /* Follow borrows and const references to the underlying array. */
        for (int depth = 0; depth < 16 && base; depth++) {
            if (base->kind == RS_EXPR_BORROW) {
                base = base->u.borrow.expr;
                continue;
            }
            if (base->kind == RS_EXPR_VAR && base->constant) {
                unsigned ci = base->constant - 1;
                if (ci >= l->mod->const_count || l->evaluating[ci]) {
                    follow_bad = true;
                    break;
                }
                l->evaluating[ci] = true;
                if (nfollowed < 16) followed[nfollowed++] = ci;
                base = l->mod->consts[ci].value;
                continue;
            }
            break;
        }
        bool idx_ok = false;
        if (base && !follow_bad &&
            base->kind == RS_EXPR_ARRAY_LIT &&
            idx < base->u.array_lit.elems.count)
            idx_ok = const_scalar_value(l, t, base->u.array_lit.elems.items[idx], out);
        for (int fi2 = 0; fi2 < nfollowed; fi2++) l->evaluating[followed[fi2]] = false;
        if (idx_ok) return true;
        if (!base || follow_bad) return false;
        if (base->kind == RS_EXPR_ARRAY_REPEAT)
            return const_scalar_value(l, t, base->u.array_repeat.val, out);
        if (base->kind == RS_EXPR_STR && idx < base->u.str_lit.len) {
            *out = (unsigned char)base->u.str_lit.ptr[idx];
            return true;
        }
        if (base->kind == RS_EXPR_BSTR && idx < base->u.bstr_lit.len) {
            *out = (unsigned char)base->u.bstr_lit.ptr[idx];
            return true;
        }
        return false;
    }
    if (e->kind == RS_EXPR_CAST)
        return const_scalar_value(l, t, e->u.cast.expr, out);
    if (e->kind == RS_EXPR_BINARY) {
        uint64_t a = 0, b = 0;
        if (!const_scalar_value(l, t, e->u.binary.lhs, &a) ||
            !const_scalar_value(l, t, e->u.binary.rhs, &b))
            return false;
        if (fp(t)) {
            double da, db, dr = 0;
            if (t.kind == RS_TY_F32) {
                uint32_t ba = (uint32_t)a, bb = (uint32_t)b;
                float fa, fb;
                memcpy(&fa, &ba, sizeof(fa));
                memcpy(&fb, &bb, sizeof(fb));
                da = fa; db = fb;
                switch (e->u.binary.op) {
                case RS_BIN_EQ: *out = fa == fb; return true;
                case RS_BIN_NEQ: *out = fa != fb; return true;
                case RS_BIN_LT: *out = fa < fb; return true;
                case RS_BIN_LE: *out = fa <= fb; return true;
                case RS_BIN_GT: *out = fa > fb; return true;
                case RS_BIN_GE: *out = fa >= fb; return true;
                case RS_BIN_ADD: dr = (float)(fa + fb); break;
                case RS_BIN_SUB: dr = (float)(fa - fb); break;
                case RS_BIN_MUL: dr = (float)(fa * fb); break;
                case RS_BIN_DIV: if (!fb) return false; dr = (double)(fa / fb); break;
                default: return false;
                }
                float fr = (float)dr;
                uint32_t rb;
                memcpy(&rb, &fr, sizeof(rb));
                *out = rb;
                return true;
            }
            memcpy(&da, &a, sizeof(da));
            memcpy(&db, &b, sizeof(db));
            switch (e->u.binary.op) {
            case RS_BIN_ADD: dr = da + db; break;
            case RS_BIN_SUB: dr = da - db; break;
            case RS_BIN_MUL: dr = da * db; break;
            case RS_BIN_DIV: if (!db) return false; dr = da / db; break;
            case RS_BIN_EQ: *out = da == db; return true;
            case RS_BIN_NEQ: *out = da != db; return true;
            case RS_BIN_LT: *out = da < db; return true;
            case RS_BIN_LE: *out = da <= db; return true;
            case RS_BIN_GT: *out = da > db; return true;
            case RS_BIN_GE: *out = da >= db; return true;
            default: return false;
            }
            memcpy(out, &dr, sizeof(dr));
            return true;
        }
        switch (e->u.binary.op) {
        case RS_BIN_ADD: *out = a + b; return true;
        case RS_BIN_SUB: *out = a - b; return true;
        case RS_BIN_MUL: *out = a * b; return true;
        case RS_BIN_DIV: if (!b) return false; *out = a / b; return true;
        case RS_BIN_MOD: if (!b) return false; *out = a % b; return true;
        case RS_BIN_BITAND: *out = a & b; return true;
        case RS_BIN_BITOR: *out = a | b; return true;
        case RS_BIN_BITXOR: *out = a ^ b; return true;
        case RS_BIN_SHL: *out = a << (b & 63); return true;
        case RS_BIN_SHR: *out = a >> (b & 63); return true;
        case RS_BIN_AND: *out = (a && b) ? 1 : 0; return true;
        case RS_BIN_OR: *out = (a || b) ? 1 : 0; return true;
        case RS_BIN_EQ: case RS_BIN_NEQ:
        case RS_BIN_LT: case RS_BIN_LE: case RS_BIN_GT: case RS_BIN_GE: {
            RsTypeKind ot = e->u.binary.lhs->type;
            bool sgn = (ot >= RS_TY_I8 && ot <= RS_TY_ISIZE) ||
                       ot == RS_TY_F32 || ot == RS_TY_F64;
            int64_t sa = (int64_t)a, sb = (int64_t)b;
            switch (e->u.binary.op) {
            case RS_BIN_EQ: *out = a == b; break;
            case RS_BIN_NEQ: *out = a != b; break;
            case RS_BIN_LT: *out = sgn ? sa < sb : a < b; break;
            case RS_BIN_LE: *out = sgn ? sa <= sb : a <= b; break;
            case RS_BIN_GT: *out = sgn ? sa > sb : a > b; break;
            default: *out = sgn ? sa >= sb : a >= b; break;
            }
            return true;
        }
        default: return false;
        }
    }
    return false;
}

static bool const_encode(Lower *l, Type t, const RsExpr *e, char *buf) {
    if (!e) return false;
    if (t.kind == RS_TY_ARRAY) {
        Type el = element(l, t);
        unsigned size = layout(l, el).size;
        if (e->kind == RS_EXPR_ARRAY_REPEAT) {
            for (size_t i = 0; i < t.len; i++)
                if (!const_encode(l, el, e->u.array_repeat.val, buf + i * size))
                    return false;
            return true;
        }
        if (e->kind != RS_EXPR_ARRAY_LIT) return false;
        if (e->u.array_lit.elems.count != t.len) return false;
        for (size_t i = 0; i < t.len; i++)
            if (!const_encode(l, el, e->u.array_lit.elems.items[i], buf + i * size))
                return false;
        return true;
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        if (e->kind != RS_EXPR_TUPLE_LIT) return false;
        const RsTupleDef *td = &l->mod->tuples[t.id];
        if (e->u.tuple_lit.elems.count != td->count) return false;
        Layout r = layout(l, t);
        for (size_t i = 0; i < td->count; i++)
            if (!const_encode(l, tuple_elem_type(td, i),
                              e->u.tuple_lit.elems.items[i], buf + r.offsets[i]))
                return false;
        return true;
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        if (e->kind != RS_EXPR_STRUCT_LIT) return false;
        const RsStructDef *sd = &l->mod->structs[t.id];
        Layout r = layout(l, t);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *fi = &e->u.struct_lit.fields[i];
            unsigned idx = fi->index;
            if (idx >= sd->field_count) return false;
            if (!const_encode(l, field_type(&sd->fields[idx]), fi->value,
                              buf + r.offsets[idx]))
                return false;
        }
        return true;
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count &&
        l->mod->enums[t.id].has_any_payload)
        return false;
    uint64_t x = 0;
    if (!const_scalar_value(l, t, e, &x)) return false;
    unsigned bytes = layout(l, t).size;
    bool big = cf_target_big_endian();
    for (unsigned j = 0; j < bytes; j++) {
        unsigned k = big ? bytes - j - 1 : j;
        buf[j] = (char)(x >> (8 * k));
    }
    return true;
}

/* Constant arrays/slices of scalars or nested tuples/arrays can live directly
 * in the literal pool instead of emitting per-element netlist nodes. */
static Wire constant_literal(Lower *l, Type t, const RsExpr *e, size_t *out_count) {
    if ((g_cf.cli_flags & CLI_VERILOG) || !e) return WIRE_NONE;
    const RsExpr *arr = e;
    if (t.kind != RS_TY_SLICE && t.kind != RS_TY_ARRAY) {
        return WIRE_NONE;
    }
    /* Follow borrows (slice targets) and const references to the
     * underlying array literal: `const ac: &[T] = ab;` where ab is
     * itself a const array reference. */
    {
        unsigned followed4[16];
        int nfollowed4 = 0;
        for (int depth4 = 0; depth4 < 16 && arr; depth4++) {
            if (t.kind == RS_TY_SLICE && arr->kind == RS_EXPR_BORROW) {
                arr = arr->u.borrow.expr;
                continue;
            }
            if (arr->kind == RS_EXPR_VAR && arr->constant) {
                unsigned ci4 = arr->constant - 1;
                if (ci4 >= l->mod->const_count || l->evaluating[ci4]) {
                    arr = NULL;
                    break;
                }
                l->evaluating[ci4] = true;
                if (nfollowed4 < 16) followed4[nfollowed4++] = ci4;
                arr = l->mod->consts[ci4].value;
                continue;
            }
            break;
        }
        for (int fi4 = 0; fi4 < nfollowed4; fi4++)
            l->evaluating[followed4[fi4]] = false;
    }
    if (!arr) return WIRE_NONE;
    Type at = t;
    if (t.kind == RS_TY_SLICE) {
        if (t.id < 0 || (size_t)t.id >= l->mod->slice_count) return WIRE_NONE;
        const RsSliceDef *sd = &l->mod->slices[t.id];
        size_t count = 0;
        if (arr->kind == RS_EXPR_ARRAY_LIT) count = arr->u.array_lit.elems.count;
        else if (arr->kind == RS_EXPR_ARRAY_REPEAT) count = arr->u.array_repeat.count;
        else return WIRE_NONE;
        at = (Type){RS_TY_ARRAY, -1, sd->elem_type, sd->elem_struct_id, count};
    }
    if (at.len == 0) {
        if (out_count) *out_count = 0;
        return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    cf_reserve_literal(0));
    }
    Type el = element(l, at);
    Layout er = layout(l, el);
    if (!er.size) return WIRE_NONE;
    if (at.len > (size_t)INT32_MAX / er.size) return WIRE_NONE;
    size_t bytes = er.size * at.len;
    unsigned align = er.align ? er.align : 1;
    unsigned pad = (0u - g_cf.str_used) & (align - 1);
    uint32_t start = cf_reserve_literal(pad + bytes);
    char *buf = g_cf.str_pool + start;
    memset(buf, 0, pad + bytes);
    if (!const_encode(l, at, arr, buf + pad)) return WIRE_NONE;
    if (out_count) *out_count = at.len;
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                start + pad);
}

/* Immutable integer tables can be addressed directly in the literal pool.
 * Encode in target byte order and keep the backing storage naturally aligned. */
static Wire constant_array(Lower *l, Type t, const RsExpr *e) {
    if (e->kind != RS_EXPR_ARRAY_LIT || t.kind != RS_TY_ARRAY ||
        t.elem < RS_TY_I8 || t.elem > RS_TY_USIZE ||
        (g_cf.cli_flags & CLI_VERILOG)) return WIRE_NONE;
    bool nested = e->u.array_lit.elems.count > 0 &&
                  e->u.array_lit.elems.items[0]->kind == RS_EXPR_ARRAY_LIT;
    if (t.len < 8 && !nested) return WIRE_NONE;
    if (!nested && t.len != e->array_len) return WIRE_NONE;
    unsigned bytes = layout(l, element(l, t)).size;
    unsigned pad = (0u - g_cf.str_used) & (bytes - 1);
    uint32_t start = cf_reserve_literal(pad + (size_t)bytes * t.len);
    char *buf = g_cf.str_pool + start;
    memset(buf, 0, pad);
    size_t index = 0;
    if (!flatten_int_items(e, bytes, cf_target_big_endian(), buf + pad, &index, t.len) ||
        index != t.len)
        return WIRE_NONE;
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, start + pad);
}

static void let_statement(Lower *l, const RsStmt *s) {
    unsigned let_tb9 = l->temp_count;
    Type t = {s->u.let_s.type, s->u.let_s.struct_id, s->u.let_s.elem_type,

              s->u.let_s.elem_struct_id, s->u.let_s.array_len};

    const RsExpr *e = s->u.let_s.init;
    bool let_t_invalid = rs_type_is_unresolved(t.kind) ||
        ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM || t.kind == RS_TY_TUPLE ||
          t.kind == RS_TY_PTR || t.kind == RS_TY_SLICE) && t.id < 0);
    if (let_t_invalid && e && !rs_type_is_unresolved(e->type))
        t = expr_type(e);
    /* Annotation with placeholder template args (`Vec<_>`): adopt
     * the initializer's concrete instance of the same template. */
    if (e && !rs_type_is_unresolved(e->type) && e->type == t.kind &&
        (t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM)) {
        bool unresolved9 = false;
        int tsid9 = -1;
        if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
            (size_t)t.id < l->mod->struct_count &&
            l->mod->structs[t.id].is_instance) {
            const RsStructDef *tsd = &l->mod->structs[t.id];
            tsid9 = tsd->template_sid;
            for (size_t k9 = 0; k9 < tsd->template_arg_count; k9++)
                if (rs_type_is_unresolved(tsd->template_args[k9]))
                    unresolved9 = true;
        } else if (t.kind == RS_TY_ENUM && t.id >= 0 &&
                   (size_t)t.id < l->mod->enum_count &&
                   l->mod->enums[t.id].is_instance) {
            const RsEnumDef *ted = &l->mod->enums[t.id];
            tsid9 = ted->template_eid;
            for (size_t k9 = 0; k9 < ted->template_arg_count; k9++)
                if (rs_type_is_unresolved(ted->template_args[k9]))
                    unresolved9 = true;
        }
        if (unresolved9 && tsid9 >= 0) {
            Type it9 = expr_type(e);
            int isid9 = -1;
            if (it9.kind == RS_TY_STRUCT && it9.id >= 0 &&
                (size_t)it9.id < l->mod->struct_count)
                isid9 = l->mod->structs[it9.id].template_sid;
            else if (it9.kind == RS_TY_ENUM && it9.id >= 0 &&
                     (size_t)it9.id < l->mod->enum_count)
                isid9 = l->mod->enums[it9.id].template_eid;
            if (isid9 == tsid9) t = it9;
        }
    }
    Binding b;
    if (!e) {
        b = temporary(l, t);
        if (s->u.let_s.addr_taken && !record(l, t) && t.kind != RS_TY_VOID) {
            Wire mem = frame(l, t);
            put(l, mem, 0, default_value(l, t));
            b = (Binding){.value = value(t, mem), .memory = true,
                          .live = WIRE_NONE, .drop = -1};
        }
    } else if (e->type == RS_TY_VOID && named(s->u.let_s.name, s->u.let_s.name_len, "_")) {
        expression(l, e);
        b = direct(unit());
    } else {
        Wire table = s->u.let_s.is_mut ? WIRE_NONE : constant_array(l, t, e);
        Wire word = s->u.let_s.is_mut ? WIRE_NONE : contiguous_bytes(l, t, e);
        Value init;
        const RsExpr *saved_root9 = l->let_root_init;
        l->let_root_init = e;
        if (word != WIRE_NONE) {
            init = (Value){t, frame(l, t), word};
            store(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), init.w, 0, word);
        } else init = table == WIRE_NONE ? typed_expr(l, e, t) : value(t, table);
        l->let_root_init = saved_root9;
        /* `let mut it = v.into_iter()` binds a slice pair whose iterator
         * state would be recreated per method call; materialize the
         * iterator struct frame at bind time so progress persists. */
        if (init.type.kind == RS_TY_SLICE && e->kind == RS_EXPR_METHOD_CALL &&
            (named(e->u.method_call.name, e->u.method_call.name_len, "into_iter") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "iter") ||
             named(e->u.method_call.name, e->u.method_call.name_len, "iter_mut"))) {
            Value sv = iter_slice_from_value(l, init);
            if (sv.type.kind == RS_TY_STRUCT) {
                init = sv;
                t = sv.type;
            }
        }
        /* Fresh aggregate constructors already own their frame storage.
         * Copy an existing object so reinitialization cannot alias a move. */
        bool existing = e->kind == RS_EXPR_VAR || e->kind == RS_EXPR_FIELD ||
                        e->kind == RS_EXPR_TUPLE_INDEX || e->kind == RS_EXPR_INDEX ||
                        e->kind == RS_EXPR_TRY || e->kind == RS_EXPR_UNARY;
        if (record(l, t) ? existing : s->u.let_s.is_mut) {
            b = temporary(l, t);
            set(l, b, init);
        } else b = direct(init);
        /* Mutable locals live in a memory frame: flop-slot values do
         * not reliably survive loop back-edges across calls in the
         * current codegen liveness model. */
        if (!record(l, t) && (s->u.let_s.addr_taken || s->u.let_s.is_mut) &&
            t.kind != RS_TY_VOID) {
            Wire mem = frame(l, t);
            put(l, mem, 0, init);
            b = (Binding){.value = value(t, mem), .memory = true,
                          .live = WIRE_NONE, .drop = -1};
        }
    }
    if (e) {
        int fid = -1;
        if (e->kind == RS_EXPR_VAR) {
            int li = find_local_binding(l, e->u.var.name, e->u.var.len);
            if (li >= 0 && l->locals[li].fn_id > 0)
                fid = l->locals[li].fn_id - 1;
            else
                fid = find_fn_idx(l->mod, e);
        } else if (e->kind == RS_EXPR_PATH && !e->u.path.is_call &&
                   e->u.path.type_name && e->u.path.member) {
            /* Assoc-fn item used as a value (`let g = Foo::foo;`):
             * record the fn index so indirect calls through the
             * binding dispatch directly (trait declarations are
             * re-dispatched to the impl there). */
            if (e->u.path.type_len + 2 + e->u.path.member_len < 1024) {
                char mm9[1024];
                size_t mnn9 = e->u.path.type_len + 2 + e->u.path.member_len;
                memcpy(mm9, e->u.path.type_name, e->u.path.type_len);
                mm9[e->u.path.type_len] = '_';
                mm9[e->u.path.type_len + 1] = '_';
                memcpy(mm9 + e->u.path.type_len + 2, e->u.path.member,
                       e->u.path.member_len);
                for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
                    const RsFn *cf9 = &l->mod->fns[fi9];
                    if (rs_slice_eq(cf9->name, cf9->name_len, mm9, mnn9)) {
                        fid = (int)fi9;
                        break;
                    }
                }
                if (fid < 0 && rs_find_trait(l->mod, e->u.path.type_name,
                                             e->u.path.type_len) >= 0) {
                    /* Trait method item: no declaration fn exists.
                     * Bind any impl of the method as a marker; calls
                     * through the binding re-dispatch by argument
                     * type (see lower_indirect_call). */
                    size_t ml9 = e->u.path.member_len;
                    for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
                        const RsFn *cf9 = &l->mod->fns[fi9];
                        if (cf9->is_trait_impl && cf9->param_count >= 1 &&
                            cf9->name_len > ml9 + 2 &&
                            cf9->name[cf9->name_len - ml9 - 2] == '_' &&
                            cf9->name[cf9->name_len - ml9 - 1] == '_' &&
                            memcmp(cf9->name + cf9->name_len - ml9,
                                   e->u.path.member, ml9) == 0) {
                            fid = (int)fi9;
                            break;
                        }
                    }
                }
            }
        }
        if (fid >= 0) b.fn_id = fid + 1;
    }
    /* Synthetic pattern-let subjects (_rs_lp_/_rs_tup_) initialized
     * from a deref own only a snapshot copy of a borrowed place:
     * dropping it would drop the borrower's value a second time
     * (and recurse when the pattern-let runs inside Drop::drop on
     * `*self`). The real owner drops the place. */
    bool borrowed_subj = e && e->kind == RS_EXPR_UNARY &&
                         e->u.unary.op == RS_UN_DEREF &&
                         s->u.let_s.name_len >= 7 &&
                         (memcmp(s->u.let_s.name, "_rs_lp_", 7) == 0 ||
                          memcmp(s->u.let_s.name, "_rs_tup_", 8) == 0);
    bind(l, b, !borrowed_subj, e != NULL, s->u.let_s.name, s->u.let_s.name_len);
    /* `let _ = expr;` drops the value at statement end, not at
     * scope end. */
    if (s->u.let_s.name_len == 1 && s->u.let_s.name[0] == '_' &&
        l->count > 0)
        drop_one(l, l->locals[l->count - 1]);
    /* Temporaries created while evaluating the initializer that were
     * not transferred to this binding (nested rvalues) die here. */
    temp_drop_from(l, let_tb9);
}

static bool fold_integer_range(Lower *l, const RsBlock *body, uint32_t begin, Wire counter,
                               Wire first, Wire last) {
    if (body->count != 1 || body->tail || body->items[0]->kind != RS_STMT_ASSIGN) return false;
    if (g_cf.node_count < begin + 3 || g_cf.no_opt || g_cf.cli_no_opt ||
        (g_cf.cli_flags & (CLI_OVERFLOW | CLI_VERILOG | CLI_CHECKED)) ||
        g_cf.par_threads || cf_safe_getenv("CF_NO_OPT"))
        return false;
    Binding b = l->locals[body->items[0]->binding];
    if (b.value.type.kind != RS_TY_I64 && b.value.type.kind != RS_TY_U64)
        return false;
    int acc = cf_ir_range_accumulator(begin, counter);
    if (acc >= 0) {
        if (!b.slots || b.value.w != acc) return false;
        Wire result = cf_ir_fold_range_update(begin, acc, counter, first, last,
                                               OP_NOP, WIRE_NONE);
        if (result == WIRE_NONE) return false;
        write_slot(acc, result);
        return true;
    }
    /* Mutable Rust locals live in stack memory (OP_MEM_ST) rather than a
     * flop slot. Fold the same single-assignment loop shape when the
     * accumulator is stored through a constant address wire. */
    if (!b.memory || b.value.w == WIRE_NONE) return false;
    Wire addr = b.value.w;
    const Node *store = &g_cf.nodes[g_cf.node_count - 1];
    if (store->op != OP_MEM_ST || store->in0 != addr ||
        store->in1 != WIRE_NONE)
        return false;
    uint32_t update = (uint32_t)(g_cf.node_count - 2);
    if (store->in2 != update) return false;
    const Node *arith = &g_cf.nodes[update];
    if ((arith->op != OP_ADD && arith->op != OP_SUB) ||
        arith->in0 != update - 1 || arith->in1 >= arith->in0)
        return false;
    const Node *ld = &g_cf.nodes[update - 1];
    if (ld->op != OP_MEM_LD || ld->in0 != addr || ld->imm != store->imm)
        return false;
    bool series = false;
    for (uint32_t z = begin; z < arith->in0; z++) {
        const Node *n = &g_cf.nodes[z];
        if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) && n->in0 == addr)
            return false;
        if (n->op == OP_FFLOP_RD && n->imm == (int)counter) {
            if (z != arith->in1 ||
                (g_cf.target_arch != ARCH_ARM64 &&
                 g_cf.target_arch != ARCH_X64 &&
                 g_cf.target_arch != ARCH_RV64))
                return false;
            series = true;
        }
        if (n->flags & FLAG_PURE) continue;
        return false;
    }
    uint8_t aop = arith->op;
    uint16_t left = arith->in0;
    uint16_t term = arith->in1;
    uint8_t sflags = store->flags;
    uint8_t saux = store->aux;
    int32_t simm = store->imm;
    uint16_t sbase = store->in0;
    g_cf.node_count = update;
    uint16_t delta = cf_ir_integer_range_delta(first, last,
                                               series ? WIRE_NONE : term);
    if (g_cf.node_count >= MAX_NODES) cf_die(0, "netlist node limit exceeded");
    uint16_t newval = cf_ir_append(aop, FLAG_PURE, 0, left, delta,
                                    WIRE_NONE, 0);
    if (g_cf.node_count >= MAX_NODES) cf_die(0, "netlist node limit exceeded");
    (void)cf_ir_append(OP_MEM_ST, sflags, saux, sbase, WIRE_NONE, newval, simm);
    return true;
}

static void for_loop(Lower *l, const RsStmt *s, Loop *loop) {
    Type t = scalar(RS_TY_I64);
    Value start = typed_expr(l, s->u.for_s.start, t);
    Value end = typed_expr(l, s->u.for_s.end, t);
    Binding i = temporary(l, t);
    bool reverse = s->u.for_s.reverse;
    set(l, i, reverse ? end : start);
    bind(l, i, false, true, s->u.for_s.var, s->u.for_s.var_len);    unsigned head = label();
    unsigned lanes = l->unroll;
    l->unroll = 1;
    mark(head);
    for (unsigned lane = 0; lane < lanes; lane++) {
        Wire current_index = get(l, i).w;
        Wire stop = cmp(s->u.for_s.inclusive ? CC_GT : CC_GE,
                        reverse ? start.w : current_index, reverse ? current_index : end.w);        branch(OP_BRNZ, stop, loop->end);
        /* Decrement exclusive ranges only after establishing non-emptiness. */
        if (reverse && !s->u.for_s.inclusive)
            write_slot(i.value.w, op2(OP_SUB, current_index, num(1)));
        loop->next = label();
        uint32_t begin = g_cf.node_count;
        block(l, &s->u.for_s.body, scalar(RS_TY_VOID));
        if (!reverse && lanes == 1 && !s->u.for_s.inclusive &&
            fold_integer_range(l, &s->u.for_s.body, begin, i.value.w, start.w, end.w)) {
            l->count = loop->base;
            return;
        }
        mark(loop->next);
        Wire current = get(l, i).w;
        if (s->u.for_s.inclusive)
            branch(OP_BRNZ, cmp(CC_EQ, current, reverse ? start.w : end.w), loop->end);
        if (!reverse || s->u.for_s.inclusive)
            write_slot(i.value.w, op2(reverse ? OP_SUB : OP_ADD, current, num(1)));    }
    jump(head);
    l->count = loop->base;
}

static void statement(Lower *l, const RsStmt *s) {
    l->span = s->span;
    if (CF_DEBUG) CF_DEBUG->current.line = s->span.line;
    Type void_type = scalar(RS_TY_VOID);
    switch (s->kind) {
    case RS_STMT_LET: let_statement(l, s); break;
    case RS_STMT_ASSIGN: assignment(l, s); break;
    case RS_STMT_EXPR: {
                unsigned tb9 = l->temp_count;
        Value rv9 = expression(l, s->u.expr);
        /* Capture registration before temp_drop_from pops the entry
         * (checking after would misread it as unregistered and drop
         * the same value twice). */
        bool rv_registered9 = temp_is_registered(l, rv9.w);
        /* Unconsumed rvalue temporaries (bare `Foo{...};`) die at
         * statement end. Temps consumed by move (put/invoke/Box/
         * bindings) were unregistered or transferred by then. */
        temp_drop_from(l, tb9);
        /* Owned call/construction results that were discarded also
         * die here (bare `defer(x);`): their frames are not in the
         * temp registry, so drop them directly unless registered. */
        if (rv9.w != WIRE_NONE && !rv_registered9 &&
            rv9.type.kind != RS_TY_VOID &&
            lower_type_drop_fn(l, rv9.type) >= 0) {
            switch (s->u.expr->kind) {
            case RS_EXPR_CALL:
            case RS_EXPR_METHOD_CALL:
            case RS_EXPR_STRUCT_LIT:
            case RS_EXPR_ARRAY_LIT:
            case RS_EXPR_ARRAY_REPEAT:
            case RS_EXPR_TUPLE_LIT:
            case RS_EXPR_VEC_LIT:
                drop_value_at(l, rv9.type, rv9.w);
                break;
            case RS_EXPR_IF: {
                /* Block-tail variables were already dropped by block
                 * cleanup (or are outer bindings that must not drop):
                 * never drop the block result a second time. */
                const RsExpr *tt9 = s->u.expr->u.if_expr.then_blk.tail;
                const RsExpr *et9 = s->u.expr->u.if_expr.else_blk.tail;
                if (!((tt9 && tt9->kind == RS_EXPR_VAR) ||
                      (et9 && et9->kind == RS_EXPR_VAR)))
                    drop_value_at(l, rv9.type, rv9.w);
                break;
            }
            case RS_EXPR_MATCH: {
                bool tail_var9 = false;
                for (size_t ai9 = 0; ai9 < s->u.expr->u.match_expr.arm_count; ai9++) {
                    const RsExpr *ab9 = s->u.expr->u.match_expr.arms[ai9].body;
                    if (ab9 && ab9->kind == RS_EXPR_VAR)
                        tail_var9 = true;
                }
                if (!tail_var9)
                    drop_value_at(l, rv9.type, rv9.w);
                break;
            }
            case RS_EXPR_CAST:
            case RS_EXPR_BINARY:
            case RS_EXPR_TRY:
                drop_value_at(l, rv9.type, rv9.w);
                break;
            case RS_EXPR_PATH:
                if (s->u.expr->u.path.is_call)
                    drop_value_at(l, rv9.type, rv9.w);
                break;
            default:
                break;
            }
        }
        break;
    }
    case RS_STMT_RETURN: {
        Type ret = type(l->fn->ret_type, l->fn->ret_struct_id);
        return_value(l, s->u.ret_expr ? typed_expr(l, s->u.ret_expr, ret) : unit());
        break;
    }
    case RS_STMT_BLOCK: block(l, &s->u.block_s, void_type); break;
    case RS_STMT_IF: {
        unsigned otherwise = label();
        emit_cond_branch(l, s->u.if_s.cond, otherwise, false);
        block(l, &s->u.if_s.then_blk, void_type);
        if (s->u.if_s.has_else) {
            unsigned end = label();
            jump(end);
            mark(otherwise);
            block(l, &s->u.if_s.else_blk, void_type);
            mark(end);
        } else mark(otherwise);
        break;
    }
    case RS_STMT_FOR:
    case RS_STMT_WHILE:
    case RS_STMT_LOOP: {
        Loop loop = {.parent = l->loop, .stmt = s, .base = l->count, .end = label(),
                     .label = s->label, .label_len = s->label_len};
        l->loop = &loop;
        l->core->inline_hint = false;
        if (s->kind == RS_STMT_FOR) for_loop(l, s, &loop);
        else {
            loop.next = label();
            mark(loop.next);
            if (s->kind == RS_STMT_WHILE) {
                emit_cond_branch(l, s->u.while_s.cond, loop.end, false);
                block(l, &s->u.while_s.body, void_type);
            } else block(l, &s->u.loop_s.body, void_type);
            jump(loop.next);
        }
        mark(loop.end);
        l->loop = loop.parent;
        break;
    }
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE: {
        Loop *to = l->loop;
        while (to && s->label &&
               !(to->label && rs_slice_eq(to->label, to->label_len, s->label, s->label_len)))
            to = to->parent;
        if (!to)
            cf_micro_diag_error_at(s->span.line, s->span.col,
                                   "no matching loop for %s%s%.*s (fn=%s)",
                                   s->kind == RS_STMT_BREAK ? "break" : "continue",
                                   s->label ? " '" : "",
                                   (int)(s->label ? s->label_len : 0),
                                   s->label ? s->label : "",
                                   s_cur_fn ? s_cur_fn : "-");
        if (s->kind == RS_STMT_BREAK && s->u.ret_expr && to->has_result) {
            Value bv = typed_expr(l, s->u.ret_expr, to->result_type);
            set(l, to->result, bv);
        } else if (s->kind == RS_STMT_BREAK && s->u.ret_expr) {
            (void)expression(l, s->u.ret_expr);
        }
        cleanup(l, to->base);
        jump(s->kind == RS_STMT_BREAK ? to->end : to->next);
        break;
    }
    }
}

static Value zero_value(Lower *l, Type t) {
    if (t.kind == RS_TY_VOID) return unit();
    if (record(l, t)) {
        Wire dest = frame(l, t);
        copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        return value(t, dest);
    }
    if (pair(t)) return (Value){t, num(0), num(0)};
    return value(t, num(0));
}

/* Does this statement/expression diverge (never fall through)? Used to
 * type blocks ending in a diverging statement where a value is expected
 * (e.g. `if c { my_err(..); } else { return 42; }` with my_err -> !). */
static bool expr_diverges(Lower *l, const RsExpr *e);
static bool stmt_diverges(Lower *l, const RsStmt *s);
static bool stmt_breaks_to_block(const RsBlock *b, const char *label,
                                 size_t label_len, bool same_loop);
static bool stmt_breaks_to(const RsStmt *s, const char *label, size_t label_len,
                           bool same_loop) {
    if (!s) return false;
    switch (s->kind) {
    case RS_STMT_BREAK:
        if (s->label && s->label_len)
            return label && rs_slice_eq(s->label, s->label_len, label, label_len);
        return same_loop;
    case RS_STMT_BLOCK:
        for (size_t i = 0; i < s->u.block_s.count; i++)
            if (stmt_breaks_to(s->u.block_s.items[i], label, label_len, same_loop))
                return true;
        if (s->u.block_s.tail && s->u.block_s.tail->kind == RS_EXPR_IF) {
            /* Tail expressions only carry structured if/match bodies. */
            const RsExpr *te = s->u.block_s.tail;
            if (stmt_breaks_to_block(&te->u.if_expr.then_blk, label, label_len, same_loop))
                return true;
            if (te->u.if_expr.has_else &&
                stmt_breaks_to_block(&te->u.if_expr.else_blk, label, label_len, same_loop))
                return true;
        }
        return false;
    case RS_STMT_IF:
        if (stmt_breaks_to_block(&s->u.if_s.then_blk, label, label_len, same_loop))
            return true;
        return s->u.if_s.has_else &&
               stmt_breaks_to_block(&s->u.if_s.else_blk, label, label_len, same_loop);
    case RS_STMT_WHILE:
        return stmt_breaks_to_block(&s->u.while_s.body, label, label_len, false);
    case RS_STMT_FOR:
        return stmt_breaks_to_block(&s->u.for_s.body, label, label_len, false);
    case RS_STMT_LOOP:
        /* A break inside a nested loop only reaches this loop when it
         * carries this loop's label. */
        return stmt_breaks_to_block(&s->u.loop_s.body, label, label_len, false);
    case RS_STMT_EXPR:
        return s->u.expr && s->u.expr->kind == RS_EXPR_IF &&
               (stmt_breaks_to_block(&s->u.expr->u.if_expr.then_blk, label,
                                     label_len, same_loop) ||
                (s->u.expr->u.if_expr.has_else &&
                 stmt_breaks_to_block(&s->u.expr->u.if_expr.else_blk, label,
                                      label_len, same_loop)));
    default:
        return false;
    }
}
static bool stmt_breaks_to_block(const RsBlock *b, const char *label,
                                 size_t label_len, bool same_loop) {
    if (!b) return false;
    for (size_t i = 0; i < b->count; i++)
        if (stmt_breaks_to(b->items[i], label, label_len, same_loop))
            return true;
    return false;
}
static bool block_diverges(Lower *l, const RsBlock *b) {
    if (!b) return false;
    if (b->tail) return expr_diverges(l, b->tail);
    if (!b->count) return false;
    return stmt_diverges(l, b->items[b->count - 1]);
}
static bool expr_diverges(Lower *l, const RsExpr *e) {
    if (!e) return false;
    if (e->kind == RS_EXPR_ASSERT && e->u.assert_expr.cond) {
        const RsExpr *c = e->u.assert_expr.cond;
        if (c->kind == RS_EXPR_BOOL && !c->u.bool_val) return true;
        if (c->kind == RS_EXPR_INT && !c->u.int_lit.val) return true;
        return false;
    }
    if (e->kind == RS_EXPR_CALL && e->u.call.name) {
        for (size_t i = 0; i < l->mod->fn_count; i++) {
            const RsFn *f = &l->mod->fns[i];
            if (rs_slice_eq(f->name, f->name_len, e->u.call.name, e->u.call.name_len))
                return f->ret_never;
        }
        return false;
    }
    if (e->kind == RS_EXPR_IF) {
        if (!block_diverges(l, &e->u.if_expr.then_blk)) return false;
        if (!e->u.if_expr.has_else) return true;
        return block_diverges(l, &e->u.if_expr.else_blk);
    }
    if (e->kind == RS_EXPR_MATCH) {
        if (e->u.match_expr.arm_count == 0) return false;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
            if (!expr_diverges(l, e->u.match_expr.arms[i].body))
                return false;
        return true;
    }
    return false;
}
static bool stmt_diverges(Lower *l, const RsStmt *s) {
    if (!s) return false;
    if (s->kind == RS_STMT_RETURN || s->kind == RS_STMT_BREAK ||
        s->kind == RS_STMT_CONTINUE)
        return true;
    if (s->kind == RS_STMT_IF) {
        if (!block_diverges(l, &s->u.if_s.then_blk)) return false;
        if (!s->u.if_s.has_else) return false;
        return block_diverges(l, &s->u.if_s.else_blk);
    }
    if (s->kind == RS_STMT_BLOCK)
        return block_diverges(l, &s->u.block_s);
    if (s->kind == RS_STMT_LOOP) {
        /* `loop { ... }` only exits through a break targeting it. */
        return !stmt_breaks_to_block(&s->u.loop_s.body, s->label, s->label_len, true);
    }
    if (s->kind != RS_STMT_EXPR || !s->u.expr) return false;
    return expr_diverges(l, s->u.expr);
}

static Value block(Lower *l, const RsBlock *b, Type expected) {
    unsigned base = l->count;
    for (size_t i = 0; i < b->count; i++) statement(l, b->items[i]);
    Value result = unit();
    if (b->tail) result = typed_expr(l, b->tail, expected);
    RsStmtKind last = b->count ? b->items[b->count - 1]->kind : RS_STMT_BLOCK;
    bool last_diverges = !b->tail && b->count &&
        stmt_diverges(l, b->items[b->count - 1]);
    if (b->tail || (!last_diverges && last != RS_STMT_RETURN && last != RS_STMT_BREAK && last != RS_STMT_CONTINUE)) {
        if (!b->tail && expected.kind != RS_TY_VOID &&
            !rs_type_is_unresolved(expected.kind)) {
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected a value from block");
        }
        cleanup(l, base);
    } else {
        if (last_diverges &&
            last != RS_STMT_RETURN && last != RS_STMT_BREAK &&
            last != RS_STMT_CONTINUE)
            cleanup(l, base);
        if (expected.kind != RS_TY_VOID)
            result = zero_value(l, expected);
    }
    l->count = base;
    return result;
}

/* Prune dead nodes and compact a freshly lowered function so the global
 * 16-bit wire space is reclaimed before lowering the next function. */
static bool compact_is_root(uint8_t op) {
    if (cf_op_is_atomic(op)) return true;
    if (cf_op_is_opaque(op)) return true;
    switch (op) {
    case OP_MEM_ST: case OP_MEM_BLOCK: case OP_VSTORE: case OP_X87:
    case OP_LABEL: case OP_JMP: case OP_JMP_IND: case OP_SWITCH_TBL:
    case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
    case OP_BR_FCMP: case OP_ARG: case OP_CORE_CALL: case OP_CORE_TAIL:
    case OP_EXTERN_CALL: case OP_CALL_IND: case OP_RET:
    case OP_PEEK8: case OP_PEEK32: case OP_PEEK64:
    case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_INB: case OP_OUTB: case OP_OUTW:
    case OP_TIMER_TICKS: case OP_TIMER_FREQ:
    case OP_WFI: case OP_POWEROFF:
    case OP_TLS_ADDR: case OP_COMPILER_BARRIER: case OP_BREAKPOINT:
    case OP_ASM_FIXED:
        return true;
    default:
        return false;
    }
}

static void reclaim_core(IPCore *core, uint32_t old_start) {
    uint32_t cs = core->start_node, ce = core->end_node;
    if (cs == old_start) {
        g_cf.node_count = ce;
        return;
    }
    if (cs < old_start || ce > g_cf.node_count) return;
    uint32_t count = ce - cs;
    for (uint32_t k = 0; k < count; k++) {
        Node n = g_cf.nodes[cs + k];
        if (n.in0 != WIRE_NONE && n.in0 >= cs && n.in0 < ce)
            n.in0 = (uint16_t)(old_start + (n.in0 - cs));
        if (n.in1 != WIRE_NONE && n.in1 >= cs && n.in1 < ce)
            n.in1 = (uint16_t)(old_start + (n.in1 - cs));
        if (n.in2 != WIRE_NONE && n.in2 >= cs && n.in2 < ce)
            n.in2 = (uint16_t)(old_start + (n.in2 - cs));
        g_cf.nodes[old_start + k] = n;
        if (g_cf.cli_flags & (CLI_VERILOG | CLI_DEBUG))
            g_cf.node_bits[old_start + k] = g_cf.node_bits[cs + k];
        if (CF_DEBUG) CF_DEBUG->nodes[old_start + k] = CF_DEBUG->nodes[cs + k];
    }
    core->start_node = old_start;
    core->end_node = old_start + count;
    g_cf.node_count = core->end_node;
}

static void compact_core(IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start || end > g_cf.node_count) return;
    static uint8_t live[MAX_NODES];
    static uint16_t remap[MAX_NODES];
    static uint32_t wr_head[MAX_LOCALS];
    static uint32_t wr_next[MAX_NODES];
    static uint32_t stack[MAX_NODES];
    static uint8_t flop_live[MAX_LOCALS];
    memset(live, 0, (end - start) * sizeof(uint8_t));
    uint32_t nloc = core->num_locals;
    if (nloc > MAX_LOCALS) nloc = MAX_LOCALS;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->op == OP_FFLOP_WR || n->op == OP_FFLOP_RD) &&
            n->imm >= 0 && (uint32_t)n->imm < MAX_LOCALS &&
            (uint32_t)n->imm >= nloc)
            nloc = (uint32_t)n->imm + 1;
    }
    if (nloc > 0) {
        memset(flop_live, 0, nloc * sizeof(uint8_t));
        for (uint32_t k = 0; k < nloc; k++) wr_head[k] = WIRE_NONE;
    }
    uint32_t sp = 0;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        wr_next[i] = WIRE_NONE;
        if (n->op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS) {
            wr_next[i] = wr_head[n->imm];
            wr_head[n->imm] = i;
        }
        if (compact_is_root(n->op) || cf_mem_is_volatile(n)) {
            live[i - start] = 1;
            stack[sp++] = i;
        }
    }
    while (sp > 0) {
        uint32_t i = stack[--sp];
        Node *n = &g_cf.nodes[i];
        if (n->op == OP_FFLOP_RD && n->imm >= 0 && n->imm < MAX_LOCALS &&
            !flop_live[n->imm]) {
            flop_live[n->imm] = 1;
            for (uint32_t w = wr_head[n->imm]; w != WIRE_NONE; w = wr_next[w]) {
                if (!live[w - start]) {
                    live[w - start] = 1;
                    stack[sp++] = w;
                }
            }
        }
        uint16_t ins[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ins[k];
            if (w != WIRE_NONE && w >= start && w < end && !live[w - start]) {
                live[w - start] = 1;
                stack[sp++] = w;
            }
        }
    }
    uint32_t out = start;
    for (uint32_t i = start; i < end; i++) {
        if (!live[i - start]) {
            remap[i] = WIRE_NONE;
            continue;
        }
        remap[i] = (uint16_t)out;
        if (out != i) {
            g_cf.nodes[out] = g_cf.nodes[i];
            if (g_cf.cli_flags & (CLI_VERILOG | CLI_DEBUG))
                g_cf.node_bits[out] = g_cf.node_bits[i];
            if (CF_DEBUG) CF_DEBUG->nodes[out] = CF_DEBUG->nodes[i];
        }
        g_cf.nodes[out].flags &= (uint8_t)~(FLAG_LIVE | FLAG_DEAD);
        g_cf.nodes[out].reg = REG_NONE;
        out++;
    }
    for (uint32_t i = start; i < out; i++) {
        Node *n = &g_cf.nodes[i];
        uint16_t *ins[3] = { &n->in0, &n->in1, &n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = *ins[k];
            if (w != WIRE_NONE && w >= start && w < end) {
                uint16_t m = remap[w];
                *ins[k] = m != WIRE_NONE ? m : WIRE_NONE;
            }
        }
    }
    core->end_node = out;
    g_cf.node_count = out;
}

static bool expr_uses_iter_method_on(const RsExpr *e, const char *name,
                                     size_t name_len, int depth);
static bool block_uses_iter_method_on(const RsBlock *b, const char *name,
                                      size_t name_len, int depth);

static bool iter_consumer_name(const char *n, size_t len) {
    /* Only advancing operations need persistent state. In particular,
     * last() on a borrowed slice must leave the slice intact. */
    return RS_STR_EQ(n, len, "next") || RS_STR_EQ(n, len, "next_back") ||
           RS_STR_EQ(n, len, "nth");
}

static bool expr_uses_iter_method_on(const RsExpr *e, const char *name,
                                     size_t name_len, int depth) {
    if (!e || depth > 64) return false;
    switch (e->kind) {
    case RS_EXPR_METHOD_CALL: {
        const RsExpr *r = e->u.method_call.receiver;
        if (r && r->kind == RS_EXPR_VAR && rs_slice_eq(r->u.var.name, r->u.var.len, name, name_len) &&
            iter_consumer_name(e->u.method_call.name,
                               e->u.method_call.name_len))
            return true;
        if (expr_uses_iter_method_on(r, name, name_len, depth + 1)) return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            if (expr_uses_iter_method_on(e->u.method_call.args.items[i],
                                         name, name_len, depth + 1))
                return true;
        return false;
    }
    case RS_EXPR_CALL:
        if (expr_uses_iter_method_on(e->u.call.callee_expr, name, name_len,
                                     depth + 1))
            return true;
        for (size_t i = 0; i < e->u.call.args.count; i++)
            if (expr_uses_iter_method_on(e->u.call.args.items[i], name,
                                         name_len, depth + 1))
                return true;
        return false;
    case RS_EXPR_BINARY:
        return expr_uses_iter_method_on(e->u.binary.lhs, name, name_len, depth + 1) ||
               expr_uses_iter_method_on(e->u.binary.rhs, name, name_len, depth + 1);
    case RS_EXPR_UNARY:
        return expr_uses_iter_method_on(e->u.unary.operand, name, name_len, depth + 1);
    case RS_EXPR_BORROW:
        return expr_uses_iter_method_on(e->u.borrow.expr, name, name_len, depth + 1);
    case RS_EXPR_CAST:
        return expr_uses_iter_method_on(e->u.cast.expr, name, name_len, depth + 1);
    case RS_EXPR_INDEX:
        return expr_uses_iter_method_on(e->u.index.base, name, name_len, depth + 1) ||
               expr_uses_iter_method_on(e->u.index.index, name, name_len, depth + 1);
    case RS_EXPR_FIELD:
        return expr_uses_iter_method_on(e->u.field.base, name, name_len, depth + 1);
    case RS_EXPR_TUPLE_INDEX:
        return expr_uses_iter_method_on(e->u.tuple_index.base, name, name_len, depth + 1);
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            if (expr_uses_iter_method_on(e->u.tuple_lit.elems.items[i], name,
                                         name_len, depth + 1))
                return true;
        return false;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            if (expr_uses_iter_method_on(e->u.array_lit.elems.items[i], name,
                                         name_len, depth + 1))
                return true;
        return false;
    case RS_EXPR_VEC_LIT:
        for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
            if (expr_uses_iter_method_on(e->u.vec_lit.elems.items[i], name,
                                         name_len, depth + 1))
                return true;
        return expr_uses_iter_method_on(e->u.vec_lit.repeat_val, name, name_len,
                                        depth + 1);
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            if (expr_uses_iter_method_on(e->u.struct_lit.fields[i].value, name,
                                         name_len, depth + 1))
                return true;
        return false;
    case RS_EXPR_PATH:
        for (size_t i = 0; i < e->u.path.args.count; i++)
            if (expr_uses_iter_method_on(e->u.path.args.items[i], name, name_len,
                                         depth + 1))
                return true;
        return false;
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++)
            if (expr_uses_iter_method_on(e->u.println.args.items[i], name,
                                         name_len, depth + 1))
                return true;
        return false;
    case RS_EXPR_IF:
        return expr_uses_iter_method_on(e->u.if_expr.cond, name, name_len, depth + 1) ||
               block_uses_iter_method_on(&e->u.if_expr.then_blk, name, name_len, depth + 1) ||
               block_uses_iter_method_on(&e->u.if_expr.else_blk, name, name_len, depth + 1);
    case RS_EXPR_MATCH:
        if (expr_uses_iter_method_on(e->u.match_expr.subject, name, name_len, depth + 1))
            return true;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            if (expr_uses_iter_method_on(e->u.match_expr.arms[i].guard, name,
                                         name_len, depth + 1))
                return true;
            if (expr_uses_iter_method_on(e->u.match_expr.arms[i].body, name,
                                         name_len, depth + 1))
                return true;
        }
        return false;
    case RS_EXPR_RANGE:
        return expr_uses_iter_method_on(e->u.range_expr.lo, name, name_len, depth + 1) ||
               expr_uses_iter_method_on(e->u.range_expr.hi, name, name_len, depth + 1);
    case RS_EXPR_AT_PATTERN:
        return expr_uses_iter_method_on(e->u.at_pattern.subpat, name, name_len, depth + 1);
    case RS_EXPR_TRY:
        return expr_uses_iter_method_on(e->u.try_expr.expr, name, name_len, depth + 1);
    case RS_EXPR_AWAIT:
        return expr_uses_iter_method_on(e->u.await_expr.expr, name, name_len, depth + 1);
    case RS_EXPR_ASSERT:
        return expr_uses_iter_method_on(e->u.assert_expr.cond, name, name_len, depth + 1) ||
               expr_uses_iter_method_on(e->u.assert_expr.msg, name, name_len, depth + 1);
    case RS_EXPR_SIZEOF_VAL:
        return expr_uses_iter_method_on(e->u.sizeof_val.expr, name, name_len, depth + 1);
    default:
        return false;
    }
}

static bool block_uses_iter_method_on(const RsBlock *b, const char *name,
                                      size_t name_len, int depth) {
    if (!b || depth > 64) return false;
    if (expr_uses_iter_method_on(b->tail, name, name_len, depth + 1))
        return true;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *s = b->items[i];
        if (!s) continue;
        switch (s->kind) {
        case RS_STMT_LET:
            if (expr_uses_iter_method_on(s->u.let_s.init, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_ASSIGN:
            if (expr_uses_iter_method_on(s->u.assign_s.target, name, name_len, depth + 1) ||
                expr_uses_iter_method_on(s->u.assign_s.value, name, name_len, depth + 1) ||
                expr_uses_iter_method_on(s->u.assign_s.index, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_EXPR:
            if (expr_uses_iter_method_on(s->u.expr, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_RETURN:
            if (expr_uses_iter_method_on(s->u.ret_expr, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_BLOCK:
            if (block_uses_iter_method_on(&s->u.block_s, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_IF:
            if (expr_uses_iter_method_on(s->u.if_s.cond, name, name_len, depth + 1) ||
                block_uses_iter_method_on(&s->u.if_s.then_blk, name, name_len, depth + 1) ||
                block_uses_iter_method_on(&s->u.if_s.else_blk, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_FOR:
            if (block_uses_iter_method_on(&s->u.for_s.body, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_WHILE:
            if (expr_uses_iter_method_on(s->u.while_s.cond, name, name_len, depth + 1) ||
                block_uses_iter_method_on(&s->u.while_s.body, name, name_len, depth + 1))
                return true;
            break;
        case RS_STMT_LOOP:
            if (block_uses_iter_method_on(&s->u.loop_s.body, name, name_len, depth + 1))
                return true;
            break;
        default:
            break;
        }
    }
    return false;
}

/* Pre-count bindings a function body will create (lets, for
 * variables, match-pattern variables) so the live-flag block can
 * be sized to the function instead of a fixed 256 cells. The
 * count is approximate (x2 margin at allocation, flop fallback in
 * bind() if ever exceeded), so walkers only need to cover the
 * common shapes. Closure bodies are lowered as separate fns and
 * are not descended into. */
static unsigned count_bindings_expr(const RsExpr *e, bool in_pat);
static unsigned count_bindings_block(const RsBlock *b);
static unsigned count_bindings_list(const RsExprList *l, bool in_pat) {
    unsigned n = 0;
    if (!l) return 0;
    for (size_t i = 0; i < l->count; i++)
        n += count_bindings_expr(l->items[i], in_pat);
    return n;
}
static unsigned count_bindings_expr(const RsExpr *e, bool in_pat) {
    if (!e) return 0;
    switch (e->kind) {
    case RS_EXPR_VAR:
        return in_pat ? 1 : 0;
    case RS_EXPR_AT_PATTERN:
        return (e->u.at_pattern.name_len != 1 ||
                e->u.at_pattern.name[0] != '_')
                   ? 1 + count_bindings_expr(e->u.at_pattern.subpat, true)
                   : count_bindings_expr(e->u.at_pattern.subpat, true);
    case RS_EXPR_UNARY:
        return count_bindings_expr(e->u.unary.operand, in_pat);
    case RS_EXPR_BINARY:
        return count_bindings_expr(e->u.binary.lhs, in_pat) +
               count_bindings_expr(e->u.binary.rhs, in_pat);
    case RS_EXPR_CAST:
        return count_bindings_expr(e->u.cast.expr, in_pat);
    case RS_EXPR_TRY:
        return count_bindings_expr(e->u.try_expr.expr, in_pat);
    case RS_EXPR_AWAIT:
        return count_bindings_expr(e->u.await_expr.expr, in_pat);
    case RS_EXPR_RANGE:
        return count_bindings_expr(e->u.range_expr.lo, in_pat) +
               count_bindings_expr(e->u.range_expr.hi, in_pat);
    case RS_EXPR_CALL:
        return count_bindings_expr(e->u.call.callee_expr, in_pat) +
               count_bindings_list(&e->u.call.args, in_pat);
    case RS_EXPR_PRINTLN:
        return count_bindings_list(&e->u.println.args, in_pat);
    case RS_EXPR_ASSERT:
        return count_bindings_expr(e->u.assert_expr.cond, in_pat) +
               count_bindings_expr(e->u.assert_expr.msg, in_pat);
    case RS_EXPR_IF: {
        unsigned n = count_bindings_expr(e->u.if_expr.cond, in_pat);
        n += count_bindings_block(&e->u.if_expr.then_blk);
        if (e->u.if_expr.has_else)
            n += count_bindings_block(&e->u.if_expr.else_blk);
        return n;
    }
    case RS_EXPR_STRUCT_LIT: {
        unsigned n = 0;
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            n += count_bindings_expr(e->u.struct_lit.fields[i].value, in_pat);
        return n;
    }
    case RS_EXPR_FIELD:
        return count_bindings_expr(e->u.field.base, in_pat);
    case RS_EXPR_ARRAY_LIT:
        return count_bindings_list(&e->u.array_lit.elems, in_pat);
    case RS_EXPR_ARRAY_REPEAT:
        return count_bindings_expr(e->u.array_repeat.val, in_pat);
    case RS_EXPR_VEC_LIT:
        return count_bindings_list(&e->u.vec_lit.elems, in_pat) +
               count_bindings_expr(e->u.vec_lit.repeat_val, in_pat) +
               count_bindings_expr(e->u.vec_lit.repeat_count, in_pat);
    case RS_EXPR_INDEX:
        return count_bindings_expr(e->u.index.base, in_pat) +
               count_bindings_expr(e->u.index.index, in_pat) +
               count_bindings_expr(e->u.index.hi, in_pat);
    case RS_EXPR_TUPLE_LIT:
        return count_bindings_list(&e->u.tuple_lit.elems, in_pat);
    case RS_EXPR_TUPLE_INDEX:
        return count_bindings_expr(e->u.tuple_index.base, in_pat);
    case RS_EXPR_BORROW:
        return count_bindings_expr(e->u.borrow.expr, in_pat);
    case RS_EXPR_PATH: {
        unsigned n = count_bindings_list(&e->u.path.args, in_pat);
        for (size_t i = 0; i < e->u.path.field_count; i++)
            n += count_bindings_expr(e->u.path.fields[i].value, in_pat);
        return n;
    }
    case RS_EXPR_MATCH: {
        unsigned n = count_bindings_expr(e->u.match_expr.subject, in_pat);
        for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[ai];
            for (size_t pi = 0; pi < arm->pat_count; pi++) {
                const RsMatchPat *pat = &arm->pats[pi];
                if (pat->bind_name && pat->bind_len != 1)
                    n += 1;
                else if (pat->bind_name)
                    n += 1;
            }
            n += count_bindings_expr(arm->guard, in_pat);
            n += count_bindings_expr(arm->body, in_pat);
        }
        return n;
    }
    case RS_EXPR_METHOD_CALL:
        return count_bindings_expr(e->u.method_call.receiver, in_pat) +
               count_bindings_list(&e->u.method_call.args, in_pat);
    default:
        return 0;
    }
}
static unsigned count_bindings_stmt(const RsStmt *s) {
    if (!s) return 0;
    switch (s->kind) {
    case RS_STMT_LET:
        return 1 + count_bindings_expr(s->u.let_s.init, false);
    case RS_STMT_ASSIGN:
        return count_bindings_expr(s->u.assign_s.value, false);
    case RS_STMT_EXPR:
        return count_bindings_expr(s->u.expr, false);
    case RS_STMT_RETURN:
        return count_bindings_expr(s->u.ret_expr, false);
    case RS_STMT_IF: {
        unsigned n = count_bindings_expr(s->u.if_s.cond, false);
        n += count_bindings_block(&s->u.if_s.then_blk);
        if (s->u.if_s.has_else)
            n += count_bindings_block(&s->u.if_s.else_blk);
        return n;
    }
    case RS_STMT_WHILE:
        return count_bindings_expr(s->u.while_s.cond, false) +
               count_bindings_block(&s->u.while_s.body);
    case RS_STMT_FOR:
        return 1 + count_bindings_expr(s->u.for_s.start, false) +
               count_bindings_block(&s->u.for_s.body);
    case RS_STMT_LOOP:
        return count_bindings_block(&s->u.loop_s.body);
    case RS_STMT_BLOCK:
        return count_bindings_block(&s->u.block_s);
    default:
        return 0;
    }
}
static unsigned count_bindings_block(const RsBlock *b) {
    if (!b) return 0;
    unsigned n = 0;
    for (size_t i = 0; i < b->count; i++)
        n += count_bindings_stmt(b->items[i]);
    n += count_bindings_expr(b->tail, false);
    return n;
}

/* Conservative pre-scan: could this type own values with drop glue? */
static bool cleanup_type_may_drop(Lower *l, Type t, int depth) {
    if (depth > 16) return true;
    if (rs_type_is_unresolved(t.kind)) return true;
    switch (t.kind) {
    case RS_TY_ARRAY:
        return cleanup_type_may_drop(l, element(l, t), depth + 1);
    case RS_TY_TUPLE: {
        if (t.id < 0 || (size_t)t.id >= l->mod->tuple_count) return true;
        const RsTupleDef *td = &l->mod->tuples[t.id];
        for (size_t i = 0; i < td->count; i++)
            if (cleanup_type_may_drop(l, tuple_elem_type(td, i), depth + 1))
                return true;
        return false;
    }
    case RS_TY_ENUM: {
        if (t.id < 0 || (size_t)t.id >= l->mod->enum_count) return true;
        if (l->enum_drops && l->enum_drops[t.id] >= 0) return true;
        const RsEnumDef *ed = &l->mod->enums[t.id];
        for (size_t i = 0; i < ed->variant_count; i++)
            if (ed->variants[i].has_payload &&
                cleanup_type_may_drop(l, variant_type(&ed->variants[i]),
                                      depth + 1))
                return true;
        return false;
    }
    case RS_TY_STRUCT: {
        if (t.id < 0 || (size_t)t.id >= l->mod->struct_count) return true;
        const RsStructDef *sd = &l->mod->structs[t.id];
        if (l->drops[t.id] >= 0) return true;
        if (lower_container_name_starts(sd->name, sd->name_len, "Vec") ||
            lower_container_name_starts(sd->name, sd->name_len, "VecDeque") ||
            lower_struct_is_string_like(sd))
            return true;
        Type pt;
        if (lower_box_pointee(l, t, &pt)) return true;
        for (size_t i = 0; i < sd->field_count; i++)
            if (cleanup_type_may_drop(l, field_type(&sd->fields[i]),
                                      depth + 1))
                return true;
        return false;
    }
    default:
        return false;
    }
}
static bool cleanup_expr_list_may_drop(Lower *l, const RsExprList *list,
                                       int depth);
static bool cleanup_block_may_drop(Lower *l, const RsBlock *b, int depth);
static bool cleanup_expr_may_drop(Lower *l, const RsExpr *e, int depth) {
    if (!e) return false;
    if (depth > 256) return true;
    if (cleanup_type_may_drop(l, expr_type(e), depth)) return true;
    switch (e->kind) {
    case RS_EXPR_INT: case RS_EXPR_FLOAT: case RS_EXPR_BOOL:
    case RS_EXPR_STR: case RS_EXPR_VAR: case RS_EXPR_BSTR:
    case RS_EXPR_SIZEOF: case RS_EXPR_ALIGNOF: case RS_EXPR_OFFSETOF:
    case RS_EXPR_DEFAULT:
        return false;
    case RS_EXPR_UNARY:
        return cleanup_expr_may_drop(l, e->u.unary.operand, depth + 1);
    case RS_EXPR_BINARY:
        return cleanup_expr_may_drop(l, e->u.binary.lhs, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.binary.rhs, depth + 1);
    case RS_EXPR_CAST:
        return cleanup_expr_may_drop(l, e->u.cast.expr, depth + 1);
    case RS_EXPR_CALL:
        return cleanup_expr_may_drop(l, e->u.call.callee_expr, depth + 1) ||
               cleanup_expr_list_may_drop(l, &e->u.call.args, depth + 1);
    case RS_EXPR_PRINTLN:
        return cleanup_expr_list_may_drop(l, &e->u.println.args, depth + 1);
    case RS_EXPR_IF:
        return cleanup_expr_may_drop(l, e->u.if_expr.cond, depth + 1) ||
               cleanup_block_may_drop(l, &e->u.if_expr.then_blk, depth + 1) ||
               (e->u.if_expr.has_else &&
                cleanup_block_may_drop(l, &e->u.if_expr.else_blk, depth + 1));
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            if (cleanup_expr_may_drop(l, e->u.struct_lit.fields[i].value,
                                      depth + 1))
                return true;
        return false;
    case RS_EXPR_FIELD:
        return cleanup_expr_may_drop(l, e->u.field.base, depth + 1);
    case RS_EXPR_ARRAY_LIT:
        return cleanup_expr_list_may_drop(l, &e->u.array_lit.elems, depth + 1);
    case RS_EXPR_ARRAY_REPEAT:
        return cleanup_expr_may_drop(l, e->u.array_repeat.val, depth + 1);
    case RS_EXPR_VEC_LIT:
        return cleanup_expr_list_may_drop(l, &e->u.vec_lit.elems, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.vec_lit.repeat_val, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.vec_lit.repeat_count, depth + 1);
    case RS_EXPR_INDEX:
        return cleanup_expr_may_drop(l, e->u.index.base, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.index.index, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.index.hi, depth + 1);
    case RS_EXPR_PATH:
        if (cleanup_expr_list_may_drop(l, &e->u.path.args, depth + 1))
            return true;
        for (size_t i = 0; i < e->u.path.field_count; i++)
            if (cleanup_expr_may_drop(l, e->u.path.fields[i].value,
                                      depth + 1))
                return true;
        return false;
    case RS_EXPR_MATCH:
        if (cleanup_expr_may_drop(l, e->u.match_expr.subject, depth + 1))
            return true;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            if (cleanup_expr_may_drop(l, arm->guard, depth + 1) ||
                cleanup_expr_may_drop(l, arm->body, depth + 1))
                return true;
        }
        return false;
    case RS_EXPR_METHOD_CALL:
        return cleanup_expr_may_drop(l, e->u.method_call.receiver, depth + 1) ||
               cleanup_expr_list_may_drop(l, &e->u.method_call.args, depth + 1);
    case RS_EXPR_TUPLE_LIT:
        return cleanup_expr_list_may_drop(l, &e->u.tuple_lit.elems, depth + 1);
    case RS_EXPR_TUPLE_INDEX:
        return cleanup_expr_may_drop(l, e->u.tuple_index.base, depth + 1);
    case RS_EXPR_BORROW:
        return cleanup_expr_may_drop(l, e->u.borrow.expr, depth + 1);
    case RS_EXPR_AT_PATTERN:
        return cleanup_expr_may_drop(l, e->u.at_pattern.subpat, depth + 1);
    case RS_EXPR_TRY:
        return cleanup_expr_may_drop(l, e->u.try_expr.expr, depth + 1);
    case RS_EXPR_AWAIT:
        return cleanup_expr_may_drop(l, e->u.await_expr.expr, depth + 1);
    case RS_EXPR_ASSERT:
        return cleanup_expr_may_drop(l, e->u.assert_expr.cond, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.assert_expr.msg, depth + 1);
    case RS_EXPR_SIZEOF_VAL:
        return cleanup_expr_may_drop(l, e->u.sizeof_val.expr, depth + 1);
    case RS_EXPR_RANGE:
        return cleanup_expr_may_drop(l, e->u.range_expr.lo, depth + 1) ||
               cleanup_expr_may_drop(l, e->u.range_expr.hi, depth + 1);
    default:
        return true;
    }
}
static bool cleanup_expr_list_may_drop(Lower *l, const RsExprList *list,
                                       int depth) {
    if (!list) return false;
    for (size_t i = 0; i < list->count; i++)
        if (cleanup_expr_may_drop(l, list->items[i], depth + 1))
            return true;
    return false;
}
static bool cleanup_stmt_may_drop(Lower *l, const RsStmt *s, int depth) {
    if (!s) return false;
    if (depth > 256) return true;
    switch (s->kind) {
    case RS_STMT_LET: {
        Type lt = {s->u.let_s.type, s->u.let_s.struct_id,
                   s->u.let_s.elem_type, s->u.let_s.elem_struct_id,
                   s->u.let_s.array_len};
        if (cleanup_type_may_drop(l, lt, depth + 1)) return true;
        return cleanup_expr_may_drop(l, s->u.let_s.init, depth + 1);
    }
    case RS_STMT_ASSIGN:
        return cleanup_expr_may_drop(l, s->u.assign_s.target, depth + 1) ||
               cleanup_expr_may_drop(l, s->u.assign_s.index, depth + 1) ||
               cleanup_expr_may_drop(l, s->u.assign_s.deref_target, depth + 1) ||
               cleanup_expr_may_drop(l, s->u.assign_s.value, depth + 1);
    case RS_STMT_EXPR:
        return cleanup_expr_may_drop(l, s->u.expr, depth + 1);
    case RS_STMT_RETURN:
        return cleanup_expr_may_drop(l, s->u.ret_expr, depth + 1);
    case RS_STMT_IF:
        return cleanup_expr_may_drop(l, s->u.if_s.cond, depth + 1) ||
               cleanup_block_may_drop(l, &s->u.if_s.then_blk, depth + 1) ||
               (s->u.if_s.has_else &&
                cleanup_block_may_drop(l, &s->u.if_s.else_blk, depth + 1));
    case RS_STMT_WHILE:
        return cleanup_expr_may_drop(l, s->u.while_s.cond, depth + 1) ||
               cleanup_block_may_drop(l, &s->u.while_s.body, depth + 1);
    case RS_STMT_FOR:
        return cleanup_expr_may_drop(l, s->u.for_s.start, depth + 1) ||
               cleanup_expr_may_drop(l, s->u.for_s.end, depth + 1) ||
               cleanup_block_may_drop(l, &s->u.for_s.body, depth + 1);
    case RS_STMT_LOOP:
        return cleanup_block_may_drop(l, &s->u.loop_s.body, depth + 1);
    case RS_STMT_BLOCK:
        return cleanup_block_may_drop(l, &s->u.block_s, depth + 1);
    case RS_STMT_BREAK:
        return cleanup_expr_may_drop(l, s->u.ret_expr, depth + 1);
    case RS_STMT_CONTINUE:
        return false;
    default:
        return true;
    }
}
static bool cleanup_block_may_drop(Lower *l, const RsBlock *b, int depth) {
    if (!b) return false;
    if (depth > 256) return true;
    for (size_t i = 0; i < b->count; i++)
        if (cleanup_stmt_may_drop(l, b->items[i], depth + 1)) return true;
    return cleanup_expr_may_drop(l, b->tail, depth + 1);
}
static bool fn_needs_unwind_frame(Lower *l, const RsFn *fn) {
    for (size_t i = 0; i < fn->param_count; i++)
        if (!fn->params[i].is_ref &&
            cleanup_type_may_drop(l, param_type(&fn->params[i]), 0))
            return true;
    return cleanup_block_may_drop(l, &fn->body, 0);
}

/* Resolve a static initializer to a function item index, unwrapping block
 * expressions, pointer casts and AtomicPtr::new(...) wrappers. */
static int resolve_static_fn_init(Lower *l, const RsConstDef *cd9) {
    if (!cd9 || !cd9->value || cd9->type != RS_TY_PTR ||
        cd9->struct_id < 0 ||
        (size_t)cd9->struct_id >= l->mod->ptr_count)
        return -1;
    const RsExpr *init9 = cd9->value;
    for (int uw9 = 0; init9 && uw9 < 8; uw9++) {
        if (init9->kind == RS_EXPR_CAST) {
            init9 = init9->u.cast.expr;
            continue;
        }
        if (init9->kind == RS_EXPR_BORROW) {
            init9 = init9->u.borrow.expr;
            continue;
        }
        if (init9->kind == RS_EXPR_PATH && init9->u.path.is_call &&
            init9->u.path.args.count >= 1 &&
            (RS_STR_EQ(init9->u.path.member, init9->u.path.member_len, "new") ||
             RS_STR_EQ(init9->u.path.member, init9->u.path.member_len, "from")) &&
            lower_path_is_ident(init9->u.path.type_name,
                                 init9->u.path.type_len, "AtomicPtr")) {
            init9 = init9->u.path.args.items[0];
            continue;
        }
        break;
    }
    /* Unwrap block expressions ({ foo }) and prefer a
     * checker-resolved callee (turbofish instances). */
    while (init9 && init9->kind == RS_EXPR_IF &&
           init9->u.if_expr.cond &&
           init9->u.if_expr.cond->kind == RS_EXPR_BOOL &&
           init9->u.if_expr.cond->u.bool_val &&
           !init9->u.if_expr.then_blk.count &&
           init9->u.if_expr.then_blk.tail)
        init9 = init9->u.if_expr.then_blk.tail;
    int fid9 = -1;
    if (init9 && init9->callee)
        fid9 = (int)(init9->callee - l->mod->fns);
    if (fid9 < 0 && init9 && init9->kind == RS_EXPR_VAR) {
        fid9 = find_fn_idx(l->mod, init9);
    } else if (fid9 < 0 && init9 &&
               init9->kind == RS_EXPR_PATH &&
               init9->u.path.type_name &&
               init9->u.path.member &&
               init9->u.path.type_len + 2 +
                       init9->u.path.member_len < 1024) {
        char mm9[1024];
        size_t mnn9 = init9->u.path.type_len + 2 +
                      init9->u.path.member_len;
        memcpy(mm9, init9->u.path.type_name, init9->u.path.type_len);
        mm9[init9->u.path.type_len] = '_';
        mm9[init9->u.path.type_len + 1] = '_';
        memcpy(mm9 + init9->u.path.type_len + 2,
               init9->u.path.member, init9->u.path.member_len);
        for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
            const RsFn *cf9 = &l->mod->fns[fi9];
            if (rs_slice_eq(cf9->name, cf9->name_len, mm9, mnn9)) {
                fid9 = (int)fi9;
                break;
            }
        }
    }
    if (fid9 < 0 && init9 && init9->kind == RS_EXPR_PATH &&
        init9->u.path.member) {
        /* Turbofish/plain fn item whose instance name carries
         * type suffixes: match by member prefix + arity. */
        const RsPtrDef *pd9 = &l->mod->ptrs[cd9->struct_id];
        size_t ml9 = init9->u.path.member_len;
        for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
            const RsFn *cf9 = &l->mod->fns[fi9];
            if (cf9->name_len > ml9 + 2 &&
                memcmp(cf9->name, init9->u.path.member, ml9) == 0 &&
                cf9->name[ml9] == '_' && cf9->name[ml9 + 1] == '_' &&
                cf9->param_count == pd9->fn_arg_count &&
                cf9->type_param_count == 0) {
                fid9 = (int)fi9;
                break;
            }
        }
    }
    return fid9;
}

static void record_static_fn_inits(Lower *l) {
    for (size_t ci9 = 0; ci9 < l->mod->const_count; ci9++) {
        const RsConstDef *cd9 = &l->mod->consts[ci9];
        if (!l->static_offs[ci9] || !cd9->is_static)
            continue;
        int fid9 = resolve_static_fn_init(l, cd9);
        if (fid9 < 0) continue;
        uint32_t off9 = l->static_offs[ci9] - 1;
        uint8_t sym_kind9;
        uint32_t sym_id9;
        if (l->fn_core[fid9] >= 0) {
            sym_kind9 = INIT_CORE;
            sym_id9 = (uint32_t)l->fn_core[fid9];
        } else {
            sym_kind9 = INIT_EXTERN;
            sym_id9 = (uint32_t)extern_fn_id(l, &l->mod->fns[fid9]);
        }
        bool updated9 = false;
        for (uint32_t gi9 = 0; gi9 < g_cf.global_init_count; gi9++) {
            GlobalInit *ginit9 = &g_cf.global_inits[gi9];
            if (ginit9->data_off == off9 && ginit9->mem_kind == MEM_I64) {
                ginit9->sym_kind = sym_kind9;
                ginit9->sym_id = sym_id9;
                ginit9->val = 0;
                updated9 = true;
                break;
            }
        }
        if (!updated9)
            cf_record_global_initializer((GlobalInit){
                off9, MEM_I64, sym_kind9, sym_id9, 0, 0});
    }
}

/* Direct JIT / in-process execution does not apply symbolic global
 * initializers, so main entry also stores function addresses into the
 * static slots at runtime. */
static void emit_static_fn_init_stores(Lower *l) {
    for (size_t ci9 = 0; ci9 < l->mod->const_count; ci9++) {
        const RsConstDef *cd9 = &l->mod->consts[ci9];
        if (!l->static_offs[ci9] || !cd9->is_static) continue;
        int fid9 = resolve_static_fn_init(l, cd9);
        if (fid9 < 0) continue;
        Wire addr9 = node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE,
                          WIRE_NONE, WIRE_NONE, l->static_offs[ci9] - 1);
        Wire a9;
        if (l->fn_core[fid9] >= 0)
            a9 = node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                      WIRE_NONE, l->fn_core[fid9]);
        else {
            int eid9 = extern_fn_id(l, &l->mod->fns[fid9]);
            a9 = node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE,
                      WIRE_NONE, eid9);
        }
        store(scalar(RS_TY_PTR), addr9, 0, a9);
    }
}

static void lower_function(Lower *l, unsigned fn_idx) {
    const RsFn *fn = &l->mod->fns[fn_idx];
    s_cur_fn = fn->name;
    IPCore *c = &g_cf.cores[l->fn_core[fn_idx]];    l->fn = fn;
    l->core = c;
    l->span = fn->span;
    l->count = 0;
    l->unroll = 1;
    const_cache_reset();
    l->live_base = WIRE_NONE;
    l->temp_live_base = WIRE_NONE;
    l->temp_spill_base = WIRE_NONE;
    l->bind_spill_base = WIRE_NONE;
    l->bind_spill_count = 0;
    bool needs_unwind_frame = fn_needs_unwind_frame(l, fn);
    Wire panic_jb_pre = WIRE_NONE;
    for (const RsAttr *a = fn->attrs; a; a = a->next)
        if (a->kind == RS_ATTR_UNROLL && (g_cf.cli_flags & CLI_VERILOG))
            l->unroll = a->arg < 2 ? 2 : a->arg > 16 ? 16 : a->arg;
    if (CF_DEBUG) CF_DEBUG->current.line = fn->span.line;
    c->start_node = g_cf.node_count;
    if (l->core - g_cf.cores == g_cf.main_core_id && l->static_offs)
        emit_static_fn_init_stores(l);
    /* Pre-zeroed live-flag cells live past the panic jmp_buf in one
     * allocation (whose base escapes via setjmp). Allocated before
     * parameter binding so parameter flags are set after zeroing. */
    l->temp_count = 0;
    l->all_temp_count = 0;
    if (!(g_cf.cli_flags & CLI_VERILOG) && needs_unwind_frame) {
        /* Size the live-flag block to this function's bindings
         * (x2 margin, min 64 cells): a fixed 256-cell block cost
         * 2 KiB of stack in every frame (deep recursion overflow). */
        unsigned nbind9 = (unsigned)fn->param_count +
                          count_bindings_block(&fn->body);
        unsigned cells9 = nbind9 * 2 + 32;
        if (cells9 < 64) cells9 = 64;
        if (cells9 > 256) cells9 = 256;
        l->live_cap = cells9;
        panic_jb_pre = stack_bytes(l, 512 + cells9 * 8, 8);
        l->live_base = offset(panic_jb_pre, 512);
        for (unsigned li9 = 0; li9 < cells9; li9++)
            store(scalar(RS_TY_U64), offset(l->live_base, li9 * 8), 0,
                  num(0));
        /* Live-flag cells for expression temporaries, allocated
         * before setjmp like live_base so the address wire is
         * already valid at setjmp time and survives longjmp. They are
         * written (set/cleared) on registration and unregistration;
         * panic cleanup only reads them after the pre-zeroed spill
         * address proves the slot was registered. */
        l->temp_live_base = stack_bytes(l, 64 * 8, 8);
        /* Temp address spill cells live in the jmp_buf slack. They
         * gate panic cleanup, so they must be pre-zeroed. Bind spill
         * cells are only read after their binding's live flag is set,
         * which happens after the address is spilled. */
        l->temp_spill_base = offset(panic_jb_pre, 256);
        l->bind_spill_base = offset(panic_jb_pre, 256 + 15 * 8);
        l->bind_spill_count = 0;
        for (unsigned li9 = 0; li9 < 15; li9++)
            store(scalar(RS_TY_PTR),
                  offset(l->temp_spill_base, li9 * 8), 0, num(0));
    } else {
        l->live_cap = 0;
    }
    l->pending_spawn_count = 0;
    for (unsigned cei9 = 0; cei9 < l->closure_env_created_count; cei9++)
        l->closure_envs[l->closure_env_created[cei9]] = WIRE_NONE;
    l->closure_env_created_count = 0;
    Type ret = fn_ret_type(fn);
    /* Closures whose return type was never inferred (ret stays
     * UNKNOWN) would convert the tail value to a default zero;
     * fall back to the checked tail expression's type. */
    if (rs_type_is_unresolved(ret.kind) && fn->body.tail &&
        !rs_type_is_unresolved(fn->body.tail->type))
        ret = expr_type(fn->body.tail);
    unsigned slot = 0;
    bool lower_is_main = l->core - g_cf.cores == g_cf.main_core_id;
    l->result = (!lower_is_main && indirect_result(l, ret))
                    ? read_slot(scalar(RS_TY_PTR), slot++) : WIRE_NONE;
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        Type t = param_type(p);
        Binding b;
        if (record(l, t)) {
            Wire addr = read_slot(scalar(RS_TY_PTR), slot++);
            b = direct(fetch(l, t, addr, 0));
        } else if (p->is_ref && t.kind == RS_TY_SLICE && pair(t)) {
            /* Scalarized borrowed-slice ABI: two words arrive directly. */
            b = direct(value(t, slot++));
            b.value.hi = slot++;
            b.slots = true;
            if (!p->is_mut) b = direct(get(l, b));
            else {
                /* Mutable params live in a memory frame (see let spill). */
                Wire mem = frame(l, t);
                put(l, mem, 0, get(l, b));
                b = (Binding){.value = value(t, mem), .memory = true,
                              .live = WIRE_NONE, .drop = -1};
            }
        } else if (p->is_ref) {
            Wire addr = read_slot(scalar(RS_TY_PTR), slot++);
            b = (Binding){.value = value(t, addr), .memory = true,
                          .live = WIRE_NONE, .drop = -1};
        } else if (p->addr_taken && t.kind != RS_TY_VOID) {
            b = direct(value(t, slot++));
            if (pair(t)) b.value.hi = slot++;
            b.slots = true;
            Value pv = p->is_mut ? b.value : get(l, b);
            Wire mem = frame(l, t);
            put(l, mem, 0, pv);
            b = (Binding){.value = value(t, mem), .memory = true,
                          .live = WIRE_NONE, .drop = -1};
        } else {
            b = direct(value(t, slot++));
            if (pair(t)) b.value.hi = slot++;
            b.slots = true;
            if (!p->is_mut) b = direct(get(l, b));
            else {
                /* Mutable params live in a memory frame (see let spill). */
                Wire mem = frame(l, t);
                put(l, mem, 0, get(l, b));
                b = (Binding){.value = value(t, mem), .memory = true,
                              .live = WIRE_NONE, .drop = -1};
            }
        }
        if (t.kind == RS_TY_SLICE &&
            block_uses_iter_method_on(&fn->body, p->name, p->name_len, 0)) {
            Value it = iter_slice_from_value(l, get(l, b));
            if (it.type.kind == RS_TY_STRUCT) b = direct(it);
        }
        bind(l, b, !p->is_ref, true, p->name, p->name_len);
    }
    /* Panic handler for this frame: on unwind, drop live locals in
     * reverse order, then re-panic to the next enclosing handler. */
    l->panic_jb = WIRE_NONE;
    bool do_panic_handler = needs_unwind_frame &&
                            !(g_cf.cli_flags & CLI_VERILOG) &&
                            g_cf.target_arch != ARCH_WASM;
    unsigned panic_cleanup = do_panic_handler ? label() : 0;
    if (do_panic_handler) {
        Wire jb = panic_jb_pre != WIRE_NONE ? panic_jb_pre
                                            : stack_bytes(l, 512, 8);
        l->panic_jb = jb;
        Type parms[1] = { scalar(RS_TY_PTR) };
        int sjid = runtime_cfrt_fn(l, "_setjmp", scalar(RS_TY_I32), parms, 1);
        Wire sargs[1] = { jb };
        Wire sr = call(l, true, sjid, scalar(RS_TY_I32), sargs, 1);
        /* Branch before registering: longjmp resumes here with sr != 0
         * and must not register the handler a second time. */
        branch(OP_BRNZ, sr, panic_cleanup);
        int rgid = runtime_cfrt_fn(l, "cf_panic_register", scalar(RS_TY_VOID),
                                   parms, 1);
        call(l, true, rgid, scalar(RS_TY_VOID), sargs, 1);
    }
    for (size_t i = 0; i < fn->body.count; i++) statement(l, fn->body.items[i]);
    if (fn->body.tail) {
        Value v = typed_expr(l, fn->body.tail, ret);
        return_value(l, v);
    } else if (!fn->body.count || fn->body.items[fn->body.count - 1]->kind != RS_STMT_RETURN) {
        if (ret.kind == RS_TY_VOID) return_value(l, unit());
        else if (!indirect_result(l, ret))
            return_value(l, default_value(l, ret));
        else node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    if (do_panic_handler) {
        Type parms[1] = { scalar(RS_TY_PTR) };
        Wire uargs[1] = { l->panic_jb };
        int uid = runtime_cfrt_fn(l, "cf_panic_unregister", scalar(RS_TY_VOID),
                                  parms, 1);
        call(l, true, uid, scalar(RS_TY_VOID), uargs, 1);
        unsigned panic_end = label();
        jump(panic_end);
        mark(panic_cleanup);
        l->in_cleanup = true;
        cleanup(l, 0);
        temp_cleanup_all(l);
        l->in_cleanup = false;
        Wire zero = num(0);
        Type iparms[1] = { scalar(RS_TY_I32) };
        int pid = runtime_cfrt_fn(l, "cf_rust_panic", scalar(RS_TY_VOID),
                                  iparms, 1);
        call(l, true, pid, scalar(RS_TY_VOID), &zero, 1);
        mark(panic_end);
        l->panic_jb = WIRE_NONE;
    }
    c->end_node = g_cf.node_count;
    uint32_t opt_old_start = c->start_node;
    cf_opt_rust_core(c);
    reclaim_core(c, opt_old_start);
    compact_core(c);
}

/* ---- Reachability pruning -------------------------------------------------
 * A large Rust crate can easily emit more netlist nodes than the 16-bit wire
 * space allows if every private helper and unused monomorphization is lowered.
 * Compute the set of functions reachable from the crate's externally visible
 * surface (public fns, trait impl methods, tests, and name-resolved runtime
 * helpers) and skip lowering the rest. Cross-crate calls can only target
 * public or trait-impl functions. */
typedef struct {
    RsTypeKind ret;
    int ret_sid;
    size_t argc;
    size_t fn_argc;
    RsTypeKind args[8];
    int arg_sids[8];
} ReachDynSig;

typedef struct {
    RsModule *mod;
    int *slots; /* open-addressed hash: fn index + 1, 0 empty */
    size_t slot_count;
    bool *keep;
    int *queue;
    size_t queue_count;
    bool cross; /* scanning references from another crate */
    bool promote_helpers;
    int promote_module;
    ReachDynSig dyns[64];
    size_t dyn_count;
    uint64_t *method_seen; /* (receiver type, method) pairs already scanned */
    size_t method_seen_count, method_seen_cap;
} FnReach;

static uint64_t reach_hash(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void reach_build_map(FnReach *r) {
    size_t cap = 16;
    while (cap < r->mod->fn_count * 2 + 8) cap <<= 1;
    r->slot_count = cap;
    r->slots = (int *)rs_alloc(&r->mod->arena, cap * sizeof(int));
    /* rs_alloc is not guaranteed zeroed; clear explicitly. */
    memset((void *)r->slots, 0, cap * sizeof(int));
    for (size_t i = 0; i < r->mod->fn_count; i++) {
        const RsFn *fn = &r->mod->fns[i];
        size_t at = (size_t)reach_hash(fn->name, fn->name_len) & (cap - 1);
        while (r->slots[at] != 0) at = (at + 1) & (cap - 1);
        r->slots[at] = (int)i + 1;
    }
}

static int reach_find_name(const FnReach *r, const char *name, size_t len) {
    if (!name || r->slot_count == 0) return -1;
    size_t at = (size_t)reach_hash(name, len) & (r->slot_count - 1);
    for (size_t probe = 0; probe < r->slot_count; probe++) {
        int slot = r->slots[at];
        if (slot == 0) return -1;
        const RsFn *fn = &r->mod->fns[slot - 1];
        if (rs_slice_eq(fn->name, fn->name_len, name, len))
            return slot - 1;
        at = (at + 1) & (r->slot_count - 1);
    }
    return -1;
}

static bool promotable_dep_helper(const RsFn *fn) {
    /* These helpers get per-parse-instance names (sequence numbers) or are
     * synthesized wrappers, so a consumer crate cannot link to the owning
     * dependency object's copy by name. Emit a local copy instead.
     * __cf_iter_* method copies are instantiated for synthetic iterator
     * structs created during this compile; the dependency object cannot
     * contain them, so they must be emitted locally as well. */
    return RS_STR_PREFIX(fn->name, fn->name_len, "T__") ||
           RS_STR_PREFIX(fn->name, fn->name_len, "__cf_ctor_") ||
           RS_STR_PREFIX(fn->name, fn->name_len, "__cf_iter_") ||
           (fn->name_len > 9 && memmem(fn->name, fn->name_len, "__cf_iter_", 10) != NULL);
}
static void reach_mark(FnReach *r, int idx) {
    if (idx < 0 || (size_t)idx >= r->mod->fn_count) return;
    const RsFn *fn = &r->mod->fns[idx];
    if (!rs_module_crate_active(fn->module_id)) {
        if (!r->promote_helpers) return;
        if (fn->extern_name || fn->is_public || fn->export_symbol ||
            fn->type_param_count != 0 ||
            (fn->is_test && !r->mod->test_mode))
            return;
        if (!promotable_dep_helper(fn)) return;
        ((RsFn *)fn)->module_id = r->promote_module;
        ((RsFn *)fn)->promoted_helper = true;
    }
    if (rs_virtual_active() && fn->type_param_count == 0 && !fn->checked) return;
    if (r->cross && !fn->emitted_generic_copy && !fn->promoted_helper &&
        !(RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_")) &&
        !is_compiler_synthetic_fn(fn))
        ((RsFn *)fn)->export_symbol = true;
    if (r->keep[idx]) return;
    r->keep[idx] = true;
    r->queue[r->queue_count++] = idx;
}

static void reach_mark_name(FnReach *r, const char *name, size_t len) {
    int idx = reach_find_name(r, name, len);
    if (idx >= 0) reach_mark(r, idx);
}

static void reach_expr(FnReach *r, const RsExpr *e);
static void reach_block(FnReach *r, const RsBlock *b);
static bool lower_dyn_impl_matches(const Lower *l, const RsDynDef *dd,
                                   const RsTraitImpl *ti, int depth);

static void reach_iter_def(FnReach *r, int did, int depth) {
    if (did < 0 || (size_t)did >= r->mod->iter_count || depth > 8) return;
    const RsIterDef *d = &r->mod->iters[did];
    if (d->fn_idx >= 0) reach_mark(r, d->fn_idx);
    if (d->base1 >= 0) reach_iter_def(r, d->base1, depth + 1);
    if (d->base2 >= 0) reach_iter_def(r, d->base2, depth + 1);
}

static void reach_dyn_method(FnReach *r, const RsExpr *e) {
    const RsExpr *recv = e->u.method_call.receiver;
    if (!recv) return;
    RsTypeKind rt = recv->type;
    int sid = recv->struct_id;
    if (rt == RS_TY_PTR && sid >= 0 &&
        (size_t)sid < r->mod->ptr_count) {
        rt = r->mod->ptrs[sid].elem_type;
        sid = r->mod->ptrs[sid].elem_struct_id;
    }
    if (rt == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < r->mod->struct_count) {
        const RsStructDef *sd = &r->mod->structs[sid];
        if (sd->field_count == 1 && sd->fields[0].type == RS_TY_DYN) {
            rt = RS_TY_DYN;
            sid = sd->fields[0].struct_id;
        }
    }
    if (rt != RS_TY_DYN || sid < 0 ||
        (size_t)sid >= r->mod->dyn_count)
        return;
    const RsDynDef *dd = &r->mod->dyns[sid];
    const char *mname = e->u.method_call.name;
    size_t mlen = e->u.method_call.name_len;
    if (!mname || !mlen) return;
    Lower tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.mod = r->mod;
    for (size_t i = 0; i < r->mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &r->mod->trait_impls[i];
        if (!lower_dyn_impl_matches(&tmp, dd, ti, 0)) continue;
        size_t tlen = ti->type_len < 800 ? ti->type_len : 800;
        size_t nlen = mlen < 160 ? mlen : 160;
        if (tlen + 2 + nlen >= 1024) continue;
        char mangled[1024];
        memcpy(mangled, ti->type_name, tlen);
        mangled[tlen] = '_';
        mangled[tlen + 1] = '_';
        memcpy(mangled + tlen + 2, mname, nlen);
        reach_mark_name(r, mangled, tlen + 2 + nlen);
    }
}

/* The checker does not always resolve method calls through autoderef
 * (e.g. `arc_pool.get()` where the receiver is `Arc<Pool<..>>`): callee
 * stays NULL, so the generic callee marking above misses the edge, while
 * lowering later resolves the call through the deref and emits a call to
 * a function that was never marked reachable (undefined symbol in
 * single-object builds; partitioned builds masked this by rooting every
 * owned function). Mark `<candidate>__<method>` functions for the
 * receiver type and, recursively, its first struct template argument
 * (Arc/Rc/Box pointees and similar wrappers). Over-marking is safe here:
 * keeping an extra function only costs nodes, which are now batched. */
static void reach_method_autoderef_scan(FnReach *r, const RsStructDef *sd,
                                        const char *method, size_t mlen,
                                        int depth) {
    if (!sd || !sd->name || depth > 3) return;
    uint64_t h = reach_hash(sd->name, sd->name_len) * 1099511628211ULL ^
                 reach_hash(method, mlen);
    for (size_t i = 0; i < r->method_seen_count; i++)
        if (r->method_seen[i] == h) return;
    if (r->method_seen_count == r->method_seen_cap) {
        size_t cap = r->method_seen_cap ? r->method_seen_cap * 2 : 64;
        uint64_t *grown = (uint64_t *)realloc(r->method_seen, cap * sizeof(*grown));
        if (!grown) return;
        r->method_seen = grown;
        r->method_seen_cap = cap;
    }
    r->method_seen[r->method_seen_count++] = h;
    size_t nlen = sd->name_len + 2 + mlen;
    if (nlen < 1400) {
        char needle[1400];
        memcpy(needle, sd->name, sd->name_len);
        needle[sd->name_len] = '_';
        needle[sd->name_len + 1] = '_';
        memcpy(needle + sd->name_len + 2, method, mlen);
        for (size_t i = 0; i < r->mod->fn_count; i++) {
            const RsFn *fn = &r->mod->fns[i];
            if (fn->name_len < nlen) continue;
            if (memcmp(fn->name + fn->name_len - nlen, needle, nlen) == 0)
                reach_mark(r, (int)i);
        }
    }
    if (sd->is_instance && sd->template_arg_count > 0 &&
        sd->template_args[0] == RS_TY_STRUCT && sd->template_arg_sids[0] >= 0 &&
        (size_t)sd->template_arg_sids[0] < r->mod->struct_count)
        reach_method_autoderef_scan(
            r, &r->mod->structs[sd->template_arg_sids[0]], method, mlen, depth + 1);
}

static void reach_method_autoderef(FnReach *r, const RsExpr *e) {
    const RsExpr *recv = e->u.method_call.receiver;
    const char *mname = e->u.method_call.name;
    size_t mlen = e->u.method_call.name_len;
    if (!recv || !mname || !mlen) return;
    RsTypeKind rt = recv->type;
    int sid = recv->struct_id;
    for (int depth = 0; depth < 4 && rt == RS_TY_PTR && sid >= 0 &&
                        (size_t)sid < r->mod->ptr_count; depth++) {
        rt = r->mod->ptrs[sid].elem_type;
        sid = r->mod->ptrs[sid].elem_struct_id;
    }
    if (rt != RS_TY_STRUCT || sid < 0 ||
        (size_t)sid >= r->mod->struct_count)
        return;
    reach_method_autoderef_scan(r, &r->mod->structs[sid], mname, mlen, 0);
}

static void reach_expr_list(FnReach *r, const RsExprList *l) {
    for (size_t i = 0; i < l->count; i++) reach_expr(r, l->items[i]);
}

static void reach_expr(FnReach *r, const RsExpr *e) {
    if (!e) return;
    if (e->callee) {
        ptrdiff_t idx = e->callee - r->mod->fns;
        if (idx >= 0 && (size_t)idx < r->mod->fn_count)
            reach_mark(r, (int)idx);
    }
    if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
        (size_t)e->struct_id < r->mod->struct_count &&
        r->mod->structs[e->struct_id].iter_def > 0)
        reach_iter_def(r, r->mod->structs[e->struct_id].iter_def - 1, 0);
    switch (e->kind) {
    case RS_EXPR_VAR:
        reach_mark_name(r, e->u.var.name, e->u.var.len);
        break;
    case RS_EXPR_UNARY:
        reach_expr(r, e->u.unary.operand);
        break;
    case RS_EXPR_BINARY:
        reach_expr(r, e->u.binary.lhs);
        reach_expr(r, e->u.binary.rhs);
        break;
    case RS_EXPR_CAST:
        reach_expr(r, e->u.cast.expr);
        break;
    case RS_EXPR_CALL:
        if (e->u.call.name && e->u.call.name_len)
            reach_mark_name(r, e->u.call.name, e->u.call.name_len);
        if (e->u.call.callee_expr && !e->callee) {
            const RsExpr *ce = e->u.call.callee_expr;
            RsTypeKind rt = ce->type;
            int sid = ce->struct_id;
            if (rt == RS_TY_PTR && sid >= 0 &&
                (size_t)sid < r->mod->ptr_count) {
                rt = r->mod->ptrs[sid].elem_type;
                sid = r->mod->ptrs[sid].elem_struct_id;
            }
            if (rt == RS_TY_STRUCT && sid >= 0 &&
                (size_t)sid < r->mod->struct_count) {
                const RsStructDef *sd = &r->mod->structs[sid];
                if (sd->field_count == 1 &&
                    sd->fields[0].type == RS_TY_DYN) {
                    rt = RS_TY_DYN;
                    sid = sd->fields[0].struct_id;
                }
            }
            if (rt == RS_TY_DYN && sid >= 0 &&
                (size_t)sid < r->mod->dyn_count &&
                r->dyn_count < sizeof(r->dyns) / sizeof(r->dyns[0])) {
                const RsDynDef *dd = &r->mod->dyns[sid];
                const char *dn = dd->trait_name;
                size_t dl = dd->trait_len;
                const char *seg = dn;
                size_t sl = dl;
                for (size_t k = 0; k + 1 < dl; k++) {
                    if (dn[k] == '_' && dn[k + 1] == '_') {
                        seg = dn + k + 2;
                        sl = dl - k - 2;
                        k += 1;
                    }
                }
                bool fn_trait =
                    (RS_STR_EQ(seg, sl, "Fn")) ||
                    (RS_STR_EQ(seg, sl, "FnMut")) ||
                    (RS_STR_EQ(seg, sl, "FnOnce"));
                if (fn_trait) {
                    ReachDynSig *ds = &r->dyns[r->dyn_count++];
                    memset(ds, 0, sizeof(*ds));
                    ds->ret = dd->fn_ret_type;
                    ds->ret_sid = dd->fn_ret_sid;
                    ds->argc = e->u.call.args.count;
                    ds->fn_argc = dd->fn_arg_count;
                    for (size_t ai = 0; ai < dd->fn_arg_count && ai < 8; ai++) {
                        ds->args[ai] = dd->fn_arg_types[ai];
                        ds->arg_sids[ai] = dd->fn_arg_sids[ai];
                    }
                }
            }
        }
        reach_expr(r, e->u.call.callee_expr);
        reach_expr_list(r, &e->u.call.args);
        break;
    case RS_EXPR_PRINTLN:
        reach_expr_list(r, &e->u.println.args);
        break;
    case RS_EXPR_IF:
        reach_expr(r, e->u.if_expr.cond);
        reach_block(r, &e->u.if_expr.then_blk);
        if (e->u.if_expr.has_else) reach_block(r, &e->u.if_expr.else_blk);
        break;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            reach_expr(r, e->u.struct_lit.fields[i].value);
        break;
    case RS_EXPR_FIELD:
        reach_expr(r, e->u.field.base);
        break;
    case RS_EXPR_ARRAY_LIT:
        reach_expr_list(r, &e->u.array_lit.elems);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        reach_expr(r, e->u.array_repeat.val);
        break;
    case RS_EXPR_VEC_LIT:
        reach_expr_list(r, &e->u.vec_lit.elems);
        reach_expr(r, e->u.vec_lit.repeat_val);
        reach_expr(r, e->u.vec_lit.repeat_count);
        break;
    case RS_EXPR_INDEX:
        reach_expr(r, e->u.index.base);
        reach_expr(r, e->u.index.index);
        reach_expr(r, e->u.index.hi);
        break;
    case RS_EXPR_PATH:
        reach_expr_list(r, &e->u.path.args);
        for (size_t i = 0; i < e->u.path.field_count; i++)
            reach_expr(r, e->u.path.fields[i].value);
        if (e->u.path.type_name) {
            reach_mark_name(r, e->u.path.type_name, e->u.path.type_len);
            if (e->u.path.member && e->u.path.member_len > 0) {
                size_t nl = e->u.path.type_len + 2 + e->u.path.member_len;
                if (nl < 900) {
                    char nb[900];
                    memcpy(nb, e->u.path.type_name, e->u.path.type_len);
                    nb[e->u.path.type_len] = '_';
                    nb[e->u.path.type_len + 1] = '_';
                    memcpy(nb + e->u.path.type_len + 2,
                           e->u.path.member, e->u.path.member_len);
                    reach_mark_name(r, nb, nl);
                }
            }
        }
        if (e->u.path.member)
            reach_mark_name(r, e->u.path.member, e->u.path.member_len);
        break;
    case RS_EXPR_MATCH:
        reach_expr(r, e->u.match_expr.subject);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            for (size_t p = 0; p < arm->pat_count; p++) {
                reach_expr(r, arm->pats[p].lo);
                reach_expr(r, arm->pats[p].hi);
            }
            reach_expr(r, arm->guard);
            reach_expr(r, arm->body);
        }
        break;
    case RS_EXPR_METHOD_CALL:
        reach_expr(r, e->u.method_call.receiver);
        reach_expr_list(r, &e->u.method_call.args);
        reach_dyn_method(r, e);
        if (!e->callee) reach_method_autoderef(r, e);
        break;
    case RS_EXPR_TUPLE_LIT:
        reach_expr_list(r, &e->u.tuple_lit.elems);
        break;
    case RS_EXPR_TUPLE_INDEX:
        reach_expr(r, e->u.tuple_index.base);
        break;
    case RS_EXPR_BORROW:
        reach_expr(r, e->u.borrow.expr);
        break;
    case RS_EXPR_TRY:
        reach_expr(r, e->u.try_expr.expr);
        break;
    case RS_EXPR_AWAIT:
        reach_expr(r, e->u.await_expr.expr);
        break;
    case RS_EXPR_ASSERT:
        reach_expr(r, e->u.assert_expr.cond);
        reach_expr(r, e->u.assert_expr.msg);
        break;
    case RS_EXPR_RANGE:
        reach_expr(r, e->u.range_expr.lo);
        reach_expr(r, e->u.range_expr.hi);
        break;
    case RS_EXPR_AT_PATTERN:
        reach_expr(r, e->u.at_pattern.subpat);
        break;
    default:
        break;
    }
}

static void reach_block(FnReach *r, const RsBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *s = b->items[i];
        if (!s) continue;
        switch (s->kind) {
        case RS_STMT_LET:
            reach_expr(r, s->u.let_s.init);
            break;
        case RS_STMT_ASSIGN:
            if (s->u.assign_s.target &&
                s->u.assign_s.target->kind == RS_EXPR_INDEX &&
                s->u.assign_s.target->u.index.base) {
                const RsExpr *ib = s->u.assign_s.target->u.index.base;
                RsTypeKind bt = ib->type;
                int bsid = ib->struct_id;
                if (bt == RS_TY_PTR && bsid >= 0 &&
                    (size_t)bsid < r->mod->ptr_count) {
                    bt = r->mod->ptrs[bsid].elem_type;
                    bsid = r->mod->ptrs[bsid].elem_struct_id;
                }
                if (bt == RS_TY_STRUCT && bsid >= 0 &&
                    (size_t)bsid < r->mod->struct_count) {
                    const RsStructDef *csd = &r->mod->structs[bsid];
                    const char *sufs[2] = { "__index_mut", "__index" };
                    for (int si = 0; si < 2; si++) {
                        size_t sl = strlen(sufs[si]);
                        size_t nl = csd->name_len + sl;
                        if (nl >= 1000) continue;
                        char nm[1000];
                        memcpy(nm, csd->name, csd->name_len);
                        memcpy(nm + csd->name_len, sufs[si], sl);
                        reach_mark_name(r, nm, nl);
                    }
                }
            }
            if (s->u.assign_s.index && s->u.assign_s.index_struct_id >= 0 &&
                (size_t)s->u.assign_s.index_struct_id < r->mod->struct_count) {
                const RsStructDef *csd =
                    &r->mod->structs[s->u.assign_s.index_struct_id];
                const char *sufs[2] = { "__index_mut", "__index" };
                for (int si = 0; si < 2; si++) {
                    size_t sl = strlen(sufs[si]);
                    size_t nl = csd->name_len + sl;
                    if (nl >= 1000) continue;
                    char nm[1000];
                    memcpy(nm, csd->name, csd->name_len);
                    memcpy(nm + csd->name_len, sufs[si], sl);
                    reach_mark_name(r, nm, nl);
                }
            }
            reach_expr(r, s->u.assign_s.index);
            reach_expr(r, s->u.assign_s.deref_target);
            reach_expr(r, s->u.assign_s.target);
            reach_expr(r, s->u.assign_s.value);
            break;
        case RS_STMT_EXPR:
            reach_expr(r, s->u.expr);
            break;
        case RS_STMT_RETURN:
            reach_expr(r, s->u.ret_expr);
            break;
        case RS_STMT_IF:
            reach_expr(r, s->u.if_s.cond);
            reach_block(r, &s->u.if_s.then_blk);
            if (s->u.if_s.has_else) reach_block(r, &s->u.if_s.else_blk);
            break;
        case RS_STMT_WHILE:
            reach_expr(r, s->u.while_s.cond);
            reach_block(r, &s->u.while_s.body);
            break;
        case RS_STMT_FOR:
            reach_expr(r, s->u.for_s.start);
            reach_expr(r, s->u.for_s.end);
            reach_block(r, &s->u.for_s.body);
            break;
        case RS_STMT_LOOP:
            reach_block(r, &s->u.loop_s.body);
            break;
        case RS_STMT_BLOCK:
            reach_block(r, &s->u.block_s);
            break;
        default:
            break;
        }
    }
    reach_expr(r, b->tail);
}

static bool fn_name_ends(const RsFn *fn, const char *suffix) {
    size_t sl = strlen(suffix);
    return fn->name_len >= sl &&
           memcmp(fn->name + fn->name_len - sl, suffix, sl) == 0;
}

void rs_promote_consumed_helpers(RsModule *mod) {
    if (!mod) return;
    int active_module = -1;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (rs_module_crate_active(mod->fns[i].module_id)) {
            active_module = mod->fns[i].module_id;
            break;
        }
    }
    if (active_module < 0) return;
    FnReach r;
    memset(&r, 0, sizeof(r));
    r.mod = mod;
    r.keep = (bool *)rs_alloc(&mod->arena,
                              (mod->fn_count ? mod->fn_count : 1) *
                                  sizeof(bool));
    memset(r.keep, 0, (mod->fn_count ? mod->fn_count : 1) * sizeof(bool));
    r.queue = (int *)rs_alloc(&mod->arena,
                              (mod->fn_count ? mod->fn_count : 1) *
                                  sizeof(int));
    r.promote_helpers = true;
    r.promote_module = active_module;
    reach_build_map(&r);
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (fn->is_test && !mod->test_mode) continue;
        reach_mark(&r, (int)i);
    }
    for (size_t i = 0; i < mod->const_count; i++) {
        if (!rs_module_crate_active(mod->consts[i].module_id)) continue;
        reach_expr(&r, mod->consts[i].value);
    }
    while (r.queue_count > 0) {
        int qi = r.queue[--r.queue_count];
        reach_block(&r, &mod->fns[qi].body);
    }
    /* Synthetic iterator copies (__cf_iter_* receivers) are created
     * per-compile with sequence-numbered type names, so the dependency
     * object that nominally owns the trait impl can never contain the
     * copy this crate instantiated. Promote them unconditionally for
     * local emission (the scan above only promotes copies it can
     * reach by name/callee, which misses autoderef receivers). */
    for (size_t i = 0; i < mod->fn_count; i++) {
        RsFn *fn = &mod->fns[i];
        if (rs_module_crate_active(fn->module_id)) continue;
        if (fn->name_len > 10 &&
            memmem(fn->name, fn->name_len, "__cf_iter_", 10) != NULL) {
            /* Synthetic copies get trait-default visibility flags from
             * their templates; they still cannot exist in the dep
             * object, so promote regardless of public/export marks. */
            if (!fn->extern_name && fn->type_param_count == 0) {
                fn->module_id = active_module;
                fn->promoted_helper = true;
            }
            continue;
        }
        if (fn->extern_name || fn->is_public || fn->export_symbol ||
            fn->type_param_count != 0)
            continue;
    }
}

static bool s_rust_crate_batch_export = false;
void rs_set_crate_batch_export(bool enabled) {
    s_rust_crate_batch_export = enabled;
}

static void mark_reachable_fns(RsModule *mod, bool *keep) {
    /* Fast path: in single-part non-virtual mode, every active concrete
     * function is rooted and exported (matching the post-worklist pass),
     * so we can skip the cross-crate AST walk and BFS worklist completely. */
    if (s_rust_part_count <= 1 && !rs_virtual_active()) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            RsFn *fn = &mod->fns[i];
            if (!rs_module_crate_active(fn->module_id)) continue;
            if (fn->type_param_count > 0) continue;
            if (fn->is_test && !mod->test_mode) continue;
            keep[i] = true;
            if (!fn->promoted_helper &&
                (s_rust_crate_batch_export || !fn->emitted_generic_copy) &&
                !RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_") &&
                !is_compiler_synthetic_fn(fn))
                fn->export_symbol = true;
        }
        return;
    }
    FnReach r;
    memset(&r, 0, sizeof(r));
    r.mod = mod;
    r.keep = keep;
    r.queue = (int *)rs_alloc(&mod->arena, (mod->fn_count ? mod->fn_count : 1) * sizeof(int));
    reach_build_map(&r);
    if (rs_virtual_active()) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!rs_module_crate_active(fn->module_id)) continue;
            if (fn->type_param_count > 0) continue;
            if (!fn->virtual_reachable) continue;
            reach_mark(&r, (int)i);
        }
        goto reach_worklist;
    }
    /* Root any active-crate function referenced from another crate's code,
     * and from generic method templates that may be instantiated by a
     * consumer crate. Those referenced functions must be exported so the
     * consumer object can link against them. */
    r.cross = true;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (rs_module_crate_active(fn->module_id)) {
            if (fn->type_param_count > 0) reach_block(&r, &fn->body);
            continue;
        }
        reach_block(&r, &fn->body);
    }
    for (size_t i = 0; i < mod->const_count; i++) {
        if (mod->consts[i].value &&
            !rs_module_crate_active(mod->consts[i].module_id))
            reach_expr(&r, mod->consts[i].value);
    }
    r.cross = false;
    size_t active_total = 0, active_public = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!rs_module_crate_active(mod->fns[i].module_id)) continue;
        active_total++;
        if (mod->fns[i].is_public) active_public++;
    }
    bool small_crate = active_total <= 1500;
    bool root_public_api = small_crate || active_public <= 512;
    bool active_has_main = false;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (rs_module_crate_active(fn->module_id) &&
            RS_STR_EQ(fn->name, fn->name_len, "main")) {
            active_has_main = true;
            break;
        }
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        bool is_closure = RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_");
        bool root;
        if (small_crate) {
            root = !active_has_main || !fn->emitted_generic_copy ||
                   fn_name_ends(fn, "__from") || fn->is_trait_impl ||
                   part_owned_fn(fn, i);
            if (!fn->emitted_generic_copy && !fn->promoted_helper &&
                !is_closure && !is_compiler_synthetic_fn(fn))
                ((RsFn *)fn)->export_symbol = true;
        } else {
            bool any_trait_impl = fn->is_trait_impl;
            bool vec_index_overload =
                (fn_name_ends(fn, "__index") || fn_name_ends(fn, "__index_mut")) &&
                (RS_STR_PREFIX(fn->name, fn->name_len, "Vec__") ||
                 RS_STR_PREFIX(fn->name, fn->name_len, "VecDeque__"));
            /* Single-object builds used to rely on the narrow root set
             * below plus callee edges, but callee resolution misses some
             * edges (autoderef receivers, enum-associated calls), which
             * partitioned builds masked by rooting every owned function
             * in its part. With batched emission the node budget that
             * motivated pruning is gone, so root every active function
             * in single-part mode (virtual probing keeps pruning). */
            root = (s_rust_part_count <= 1 && !rs_virtual_active()) ||
                    (fn->is_public && root_public_api) ||
                    part_owned_fn(fn, i) ||
                    any_trait_impl ||
                    fn->is_test ||
                    (RS_STR_EQ(fn->name, fn->name_len, "main")) ||
                    fn_name_ends(fn, "__default") ||
                    fn_name_ends(fn, "__drop") ||
                    fn_name_ends(fn, "__from") ||
                    fn_name_ends(fn, "__cmp") ||
                    (!vec_index_overload &&
                     (fn_name_ends(fn, "__index") ||
                      fn_name_ends(fn, "__index_mut")));
        }
        if (root) reach_mark(&r, (int)i);
    }
    for (size_t i = 0; i < mod->const_count; i++) {
        if (mod->consts[i].value) reach_expr(&r, mod->consts[i].value);
    }
reach_worklist: ;
    bool closures_done = false;
    for (;;) {
        while (r.queue_count > 0) {
            int idx = r.queue[--r.queue_count];
            const RsFn *fn = &mod->fns[idx];
            reach_block(&r, &fn->body);
        }
        if (r.dyn_count > 0 && !closures_done) {
            closures_done = true;
            for (size_t i = 0; i < mod->fn_count; i++) {
                const RsFn *fn = &mod->fns[i];
                if (!rs_module_crate_active(fn->module_id)) continue;
                size_t call_arity = fn->param_count >= fn->closure_cap_count
                    ? fn->param_count - fn->closure_cap_count : 0;
                bool matches = false;
                for (size_t di = 0; di < r.dyn_count && !matches; di++) {
                    const ReachDynSig *ds = &r.dyns[di];
                    if (call_arity != ds->argc) continue;
                    if (fn->ret_type != ds->ret ||
                        fn->ret_struct_id != ds->ret_sid)
                        continue;
                    bool bad = false;
                    for (size_t pi = 0; pi < fn->param_count; pi++) {
                        RsTypeKind ptk = fn->params[pi].type;
                        if (ptk == RS_TY_UNKNOWN || ptk == RS_TY_INFER) {
                            bad = true;
                            break;
                        }
                        if (pi < ds->fn_argc) {
                            if (pi >= 8) { bad = true; break; }
                            Type ct = param_type(&fn->params[pi]);
                            Type dt = type(ds->args[pi], ds->arg_sids[pi]);
                            if (ct.kind != dt.kind) { bad = true; break; }
                            if ((ct.kind == RS_TY_STRUCT ||
                                 ct.kind == RS_TY_ENUM ||
                                 ct.kind == RS_TY_PTR ||
                                 ct.kind == RS_TY_SLICE) &&
                                ct.id != dt.id) { bad = true; break; }
                        }
                    }
                    if (!bad) matches = true;
                }
                if (matches) reach_mark(&r, (int)i);
            }
            continue;
        }
        break;
    }
    /* Any kept concrete function may be referenced by a consumer object
     * through a monomorphized generic copy. Export it unless it is itself a
     * private generic copy owned by this object. */
    for (size_t i = 0; i < mod->fn_count; i++) {
        RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (!keep[i] || fn->type_param_count > 0) continue;
        if (fn->promoted_helper) continue;
        if (fn->emitted_generic_copy) continue;
        if (RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_"))
            continue;
        if (is_compiler_synthetic_fn(fn)) continue;
        fn->export_symbol = true;
    }
    free(r.method_seen);
}

/* Mark closure templates (`_rs_closure_N`) that have at least one specialized
 * copy (`_rs_closure_N__sM`) in O(F) using a hash table of specialized base
 * names instead of an O(N_closures * F) scan. */
static bool skip_closure_template(const RsModule *mod, size_t i) {
    const RsFn *fn = &mod->fns[i];
    if (!RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_"))
        return false;
    for (size_t j = 0; j < mod->fn_count; j++) {
        const RsFn *g = &mod->fns[j];
        if (g != fn && g->name_len > fn->name_len + 3 &&
            memcmp(g->name, fn->name, fn->name_len) == 0 &&
            memcmp(g->name + fn->name_len, "__s", 3) == 0)
            return true;
    }
    return false;
}

static void filter_closure_templates(const RsModule *mod, bool *reachable) {
    size_t spec_count = 0;
    for (size_t j = 0; j < mod->fn_count; j++) {
        const RsFn *g = &mod->fns[j];
        if (!RS_STR_PREFIX(g->name, g->name_len, "_rs_closure_")) continue;
        const char *p = strstr(g->name, "__s");
        if (p && (size_t)(p - g->name) < g->name_len) spec_count++;
    }
    if (!spec_count) return;
    size_t cap = 16;
    while (cap < spec_count * 2 + 8) cap <<= 1;
    const char **keys = (const char **)calloc(cap, sizeof(*keys));
    size_t *klens = (size_t *)calloc(cap, sizeof(*klens));
    if (!keys || !klens) { free(keys); free(klens); return; }
    for (size_t j = 0; j < mod->fn_count; j++) {
        const RsFn *g = &mod->fns[j];
        if (!RS_STR_PREFIX(g->name, g->name_len, "_rs_closure_")) continue;
        const char *p = strstr(g->name, "__s");
        if (!p || (size_t)(p - g->name) >= g->name_len) continue;
        size_t blen = (size_t)(p - g->name);
        size_t slot = (size_t)reach_hash(g->name, blen) & (cap - 1);
        while (keys[slot]) {
            if (klens[slot] == blen && memcmp(keys[slot], g->name, blen) == 0)
                break;
            slot = (slot + 1) & (cap - 1);
        }
        keys[slot] = g->name;
        klens[slot] = blen;
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (!reachable[i]) continue;
        const RsFn *fn = &mod->fns[i];
        if (!RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_")) continue;
        size_t slot = (size_t)reach_hash(fn->name, fn->name_len) & (cap - 1);
        while (keys[slot]) {
            if (klens[slot] == fn->name_len &&
                memcmp(keys[slot], fn->name, fn->name_len) == 0) {
                reachable[i] = false;
                break;
            }
            slot = (slot + 1) & (cap - 1);
        }
    }
    free(keys);
    free(klens);
}

static bool lower_type_has_param_placeholder(const RsModule *mod,
                                              RsTypeKind ty, int sid,
                                              int depth) {
    if (depth > 8) return false;
    if (ty == RS_TY_INFER && rs_type_param_sid_index(sid) >= 0) return true;
    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        if (sd->is_instance)
            for (size_t k = 0; k < sd->template_arg_count && k < 8; k++)
                if (lower_type_has_param_placeholder(
                        mod, sd->template_args[k], sd->template_arg_sids[k],
                        depth + 1))
                    return true;
    } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        if (ed->is_instance)
            for (size_t k = 0; k < ed->template_arg_count && k < 8; k++)
                if (lower_type_has_param_placeholder(
                        mod, ed->template_args[k], ed->template_arg_sids[k],
                        depth + 1))
                    return true;
    } else if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count) {
        const RsPtrDef *pd = &mod->ptrs[sid];
        if (!pd->is_fn && lower_type_has_param_placeholder(
                              mod, pd->elem_type, pd->elem_struct_id,
                              depth + 1))
            return true;
    } else if (ty == RS_TY_SLICE && sid >= 0 &&
               (size_t)sid < mod->slice_count) {
        const RsSliceDef *sl = &mod->slices[sid];
        if (lower_type_has_param_placeholder(
                mod, sl->elem_type, sl->elem_struct_id, depth + 1))
            return true;
    } else if (ty == RS_TY_TUPLE && sid >= 0 &&
               (size_t)sid < mod->tuple_count) {
        const RsTupleDef *td = &mod->tuples[sid];
        for (size_t k = 0; k < td->count && k < RS_MAX_TUPLE; k++)
            if (lower_type_has_param_placeholder(
                    mod, td->types[k], td->struct_ids[k], depth + 1))
                return true;
    }
    return false;
}
static bool lower_fn_has_param_placeholder(const RsModule *mod,
                                           const RsFn *fn) {
    for (size_t i = 0; i < fn->param_count; i++) {
        const RsParam *p = &fn->params[i];
        if (lower_type_has_param_placeholder(mod, p->type, p->struct_id, 0))
            return true;
    }
    return lower_type_has_param_placeholder(mod, fn->ret_type,
                                            fn->ret_struct_id, 0);
}

/* Function-local wire namespaces: once the resident batch approaches the
 * 16-bit wire limit, save its nodes (cf_native_batches) and restart
 * node_count at 0 for the next functions. Externs, constants, labels, and
 * literals stay global, and emission replays the batches through the
 * normal per-core PnR/emitters, so a crate of any size lowers in one pass
 * without --rust-part partitioning. Opt out with
 * CF_RUST_NO_FUNCTION_BATCH=1 (e.g. to reproduce a partition failure). */
static bool rust_function_batch_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("CF_RUST_NO_FUNCTION_BATCH");
        enabled = !(env && *env && strcmp(env, "0") != 0);
    }
    return enabled != 0;
}

void rs_lower_module(RsModule *mod, const char *path) {
    prepare_part_symbol_prefix(mod);
    assign_partition_owners(mod);
    s_rs_unknown_converts = 0;
    s_rs_unknown_span_count = 0;
    s_pair_mod = mod;
    size_t lowered_count = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (rs_virtual_active() && !fn->virtual_reachable) continue;
        if (fn->is_test && !mod->test_mode) continue;
        lowered_count++;
    }
    if (lowered_count > MAX_CORES) cf_die(0, "rust: too many functions");
    bool *reachable = (bool *)rs_alloc(&mod->arena, (mod->fn_count ? mod->fn_count : 1) * sizeof(bool));
    memset(reachable, 0, (mod->fn_count ? mod->fn_count : 1) * sizeof(bool));
    mark_reachable_fns(mod, reachable);
    filter_closure_templates(mod, reachable);
    if (rs_virtual_active()) {
        for (size_t i = 0; i < mod->fn_count; i++)
            if (reachable[i] && lower_fn_has_param_placeholder(mod, &mod->fns[i]))
                reachable[i] = false;
    }
    if (s_rust_part_count > 1 && !rs_virtual_active()) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!rs_module_crate_active(fn->module_id)) continue;
            if (fn->type_param_count > 0) continue;
            if (!part_owned_fn(fn, i))
                reachable[i] = false;
        }
    }
    /* Pre-intern slice iterator defs for every slice type in the
     * module (both by-value and mut variants) before Lower layout
     * caches are sized: lowering materializes iter frames on
     * demand (into_iter, dyn Iterator boxes) and must find defs
     * without interning mid-lowering. */
    for (size_t si9 = 0; si9 < mod->slice_count; si9++) {
        const RsSliceDef *sl9 = &mod->slices[si9];
        (void)rs_intern_slice_iter(mod, sl9->elem_type,
                                   sl9->elem_struct_id, false);
        (void)rs_intern_slice_iter(mod, sl9->elem_type,
                                   sl9->elem_struct_id, true);
    }
    Lower l = {.mod = mod};
    l.records = rs_alloc(&mod->arena, mod->struct_count * sizeof(Layout));
    l.tuples = rs_alloc(&mod->arena, mod->tuple_count * sizeof(Layout));
    l.enums = rs_alloc(&mod->arena, mod->enum_count * sizeof(Layout));
    l.drops = rs_alloc(&mod->arena, mod->struct_count * sizeof(int));
    l.fn_core = rs_alloc(&mod->arena, mod->fn_count * sizeof(int));
    l.fn_ext = rs_alloc(&mod->arena, mod->fn_count * sizeof(int));
    l.closure_envs = rs_alloc(&mod->arena,
                              (mod->fn_count ? mod->fn_count : 1) * sizeof(Wire));
    for (size_t i = 0; i < mod->fn_count; i++)
        l.closure_envs[i] = WIRE_NONE;
    l.closure_env_created_count = 0;
    l.evaluating = rs_alloc(&mod->arena, mod->const_count * sizeof(bool));
    l.static_offs = rs_alloc(&mod->arena,
                             (mod->const_count ? mod->const_count : 1) *
                                 sizeof(uint32_t));
    for (size_t i = 0; i < mod->const_count; i++) {
        const RsConstDef *cd = &mod->consts[i];
        if (rs_virtual_active()) continue;
        if (!cd->is_static) continue;
        RsTypeKind k = cd->type;
        bool scalar_static = (k == RS_TY_BOOL || (k >= RS_TY_I8 && k <= RS_TY_USIZE) ||
                              k == RS_TY_F32 || k == RS_TY_F64 ||
                              k == RS_TY_I128 || k == RS_TY_U128 ||
                              /* fn-pointer statics are one word (the
                               * target's code address), initialized at
                               * main entry once cores exist. */
                              (k == RS_TY_PTR && cd->struct_id >= 0 &&
                               (size_t)cd->struct_id < mod->ptr_count &&
                               (mod->ptrs[cd->struct_id].is_fn ||
                                mod->ptrs[cd->struct_id].is_atomic)));
        if (!scalar_static) {
            /* Slice/array statics (and thin/fat pointers to them) get real
             * inline storage holding the initializer array, so writes
             * through `TEST[0] += 1` persist instead of re-evaluating a
             * fresh literal on every use. */
            Type ct2 = {cd->type, cd->struct_id, cd->elem_type,
                        cd->elem_struct_id, cd->array_len};
            Type el2 = {RS_TY_INFER, -1, RS_TY_INFER, -1, 0};
            bool slice_like = false;
            if (k == RS_TY_ARRAY) {
                el2 = element(&l, ct2);
                slice_like = !rs_type_is_unresolved(el2.kind);
            } else if (k == RS_TY_SLICE && ct2.id >= 0 &&
                       (size_t)ct2.id < mod->slice_count) {
                const RsSliceDef *sd2 = &mod->slices[ct2.id];
                el2 = type(sd2->elem_type, sd2->elem_struct_id);
                slice_like = true;
            } else if (k == RS_TY_PTR && ct2.id >= 0 &&
                       (size_t)ct2.id < mod->ptr_count) {
                const RsPtrDef *pd2 = &mod->ptrs[ct2.id];
                if (pd2->elem_type == RS_TY_SLICE && pd2->elem_struct_id >= 0 &&
                    (size_t)pd2->elem_struct_id < mod->slice_count) {
                    const RsSliceDef *sd2 = &mod->slices[pd2->elem_struct_id];
                    el2 = type(sd2->elem_type, sd2->elem_struct_id);
                    slice_like = true;
                } else if (pd2->elem_type == RS_TY_ARRAY &&
                           pd2->arr_elem_type != RS_TY_INFER &&
                           pd2->arr_elem_type != RS_TY_VOID) {
                    el2 = type(pd2->arr_elem_type, pd2->arr_elem_sid);
                    slice_like = true;
                }
            }
            if (!slice_like || !cd->value) continue;
            const RsExpr *arr2 = cd->value;
            unsigned followed5[16];
            int nfollowed5 = 0;
            bool bad5 = false;
            for (int depth5 = 0; depth5 < 16 && arr2; depth5++) {
                if (arr2->kind == RS_EXPR_BORROW) {
                    arr2 = arr2->u.borrow.expr;
                    continue;
                }
                if (arr2->kind == RS_EXPR_VAR && arr2->constant) {
                    unsigned ci5 = arr2->constant - 1;
                    if (ci5 >= mod->const_count || l.evaluating[ci5]) { bad5 = true; arr2 = NULL; break; }
                    l.evaluating[ci5] = true;
                    if (nfollowed5 < 16) followed5[nfollowed5++] = ci5;
                    arr2 = mod->consts[ci5].value;
                    continue;
                }
                break;
            }
            size_t count5 = 0;
            if (!bad5 && arr2 && arr2->kind == RS_EXPR_ARRAY_LIT)
                count5 = arr2->u.array_lit.elems.count;
            else if (!bad5 && arr2 && arr2->kind == RS_EXPR_ARRAY_REPEAT)
                count5 = arr2->u.array_repeat.count;
            for (int fi5 = 0; fi5 < nfollowed5; fi5++)
                l.evaluating[followed5[fi5]] = false;
            if (!count5 || bad5 || !arr2) continue;
            unsigned esz5 = layout(&l, el2).size;
            /* The initializer table grows dynamically and the data arena is
             * 64 MiB, so static arrays can be well above 8 KiB; capping at
             * 8 KiB silently dropped storage for larger tables (writes
             * disappeared and reads returned 0). Keep a 1 MiB sanity bound. */
            if (!esz5 || count5 > (1u << 20) / esz5) continue;
            size_t bytes5 = (size_t)esz5 * count5;
            size_t alloc5 = (bytes5 + 7) & ~(size_t)7;
            if (!alloc5) alloc5 = 8;
            char *buf5 = (char *)calloc(1, alloc5);
            if (!buf5) continue;
            Type at5 = {RS_TY_ARRAY, -1, el2.kind, el2.id, count5};
            bool enc5 = const_encode(&l, at5, arr2, buf5);
            if (!enc5) { free(buf5); continue; }
            if (g_cf.global_count >= MAX_GLOBALS) { free(buf5); continue; }
            uint32_t off5 = (g_cf.data_used + 7u) & ~7u;
            if (off5 + alloc5 > DATA_ARENA_SIZE) { free(buf5); continue; }
            GlobalVar *gv5 = &g_cf.globals[g_cf.global_count++];
            memset(gv5, 0, sizeof(*gv5));
            gv5->type = abi_type(scalar(RS_TY_I64));
            gv5->data_off = off5;
            gv5->byte_size = (uint32_t)alloc5;
            gv5->alignment = 8;
            gv5->has_init = 1;
            gv5->is_static = 1;
            snprintf(gv5->name, sizeof(gv5->name), "__cf_rs_static_%zu", i);
            g_cf.data_used = off5 + (uint32_t)alloc5;
            for (size_t w5 = 0; w5 < alloc5; w5 += 8) {
                uint64_t word5 = 0;
                memcpy(&word5, buf5 + w5, 8);
                cf_record_global_initializer((GlobalInit){
                    off5 + (uint32_t)w5, MEM_I64, INIT_VALUE, 0,
                    (int64_t)word5, 0});
            }
            free(buf5);
            l.static_offs[i] = off5 + 1;
            continue;
        }
        if (g_cf.global_count >= MAX_GLOBALS) continue;
        uint32_t off = (g_cf.data_used + 7u) & ~7u;
        if (off + 8 > DATA_ARENA_SIZE) continue;
        GlobalVar *gv = &g_cf.globals[g_cf.global_count++];
        memset(gv, 0, sizeof(*gv));
        gv->type = abi_type(scalar(RS_TY_I64));
        gv->data_off = off;
        gv->byte_size = 8;
        gv->alignment = 8;
        gv->has_init = 1;
        gv->is_static = 1;
        snprintf(gv->name, sizeof(gv->name), "__cf_rs_static_%zu", i);
        g_cf.data_used = off + 8;
        uint64_t ival = 0;
        Type ct = {cd->type, cd->struct_id, cd->elem_type,
                   cd->elem_struct_id, cd->array_len};
        if (cd->value && !l.evaluating[i]) {
            l.evaluating[i] = true;
            (void)const_scalar_value(&l, ct, cd->value, &ival);
            l.evaluating[i] = false;
        }
        cf_record_global_initializer((GlobalInit){
            off, k == RS_TY_F32 ? MEM_F32 : MEM_I64, INIT_VALUE, 0,
            (int64_t)ival, 0});
        l.static_offs[i] = off + 1;
    }
    for (size_t i = 0; i < mod->struct_count; i++) l.drops[i] = -1;
    l.enum_drops = rs_alloc(&mod->arena,
                            (mod->enum_count ? mod->enum_count : 1) *
                                sizeof(int));
    for (size_t i = 0; i < mod->enum_count; i++) l.enum_drops[i] = -1;
    for (size_t i = 0; i < mod->fn_count; i++) {
        l.fn_core[i] = -1;
        l.fn_ext[i] = -1;
    }
    if (CF_DEBUG) {
        CF_DEBUG->generated = false;
        cf_debug_location(path, 1);
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->name_len > 6 && !memcmp(fn->name + fn->name_len - 6, "__drop", 6) &&
            fn->param_count == 1 && fn->params[0].is_ref &&
            fn->params[0].type == RS_TY_STRUCT &&
            fn->params[0].struct_id >= 0 &&
            (size_t)fn->params[0].struct_id < mod->struct_count &&
            l.drops[fn->params[0].struct_id] < 0)
            l.drops[fn->params[0].struct_id] = (int)i;
        else if (fn->name_len > 6 &&
                 !memcmp(fn->name + fn->name_len - 6, "__drop", 6) &&
                 fn->param_count == 1 && fn->params[0].is_ref &&
                 fn->params[0].type == RS_TY_ENUM &&
                 fn->params[0].struct_id >= 0 &&
                 (size_t)fn->params[0].struct_id < mod->enum_count &&
                 l.enum_drops[fn->params[0].struct_id] < 0)
            l.enum_drops[fn->params[0].struct_id] = (int)i;
    }
    /* Env-convert mutable by-value closure captures: turn them
     * into by-ref params backed by an env block (direct calls:
     * per-host env allocated at first call in invoke forwarding;
     * dyn calls: the existing make_dyn_callable env, whose slots
     * indirect dispatch passes by address), so FnMut move
     * captures persist across calls. */
    for (size_t i = 0; i < mod->fn_count; i++) {
        RsFn *fn = &mod->fns[i];
        if (!RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_"))
            continue;
        if (!fn->closure_cap_count ||
            fn->closure_cap_count > fn->param_count)
            continue;
        for (size_t pi9 = fn->param_count - fn->closure_cap_count;
             pi9 < fn->param_count; pi9++) {
            RsParam *pp9 = &fn->params[pi9];
            if (!pp9->is_mut || pp9->is_ref) continue;
            if (pp9->type == RS_TY_SLICE || pp9->type == RS_TY_DYN)
                continue;
            pp9->env_capture = true;
            pp9->is_ref = true;
        }
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->extern_name) {
            l.fn_ext[i] = (int)declare_foreign(&l, fn);
            continue;
        }
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (fn->is_test && !mod->test_mode) continue;
        if (fn->type_param_count > 0) continue;
        if (!reachable[i]) continue;
        CfDiagScope dscope;
        lower_fn_diag_scope_enter(&dscope, fn, path);
        unsigned id = declare_function(&l, fn, path);
        cf_diag_scope_leave(&dscope);
        l.fn_core[i] = (int)id;
    }
    if (l.static_offs) record_static_fn_inits(&l);
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].extern_name) continue;
        if (!rs_module_crate_active(mod->fns[i].module_id)) continue;
        if (mod->fns[i].is_test && !mod->test_mode) continue;
        if (mod->fns[i].type_param_count > 0) continue;
        if (!reachable[i]) continue;
        CfDiagScope dscope;
        lower_fn_diag_scope_enter(&dscope, &mod->fns[i], path);
        uint32_t vnode_base = g_cf.node_count;
        lower_function(&l, (unsigned)i);
        if (getenv("CF_RUST_PART_STATS"))
            fprintf(stderr,
                    "rust-part-lower part=%d idx=%zu nodes=%u est=%llu fn=%.*s\n",
                    s_rust_part_index, i, g_cf.node_count - vnode_base,
                    (unsigned long long)(i < s_part_owner_count ? s_part_est[i] : 0),
                    (int)(mod->fns[i].name_len < 160 ? mod->fns[i].name_len : 160),
                    mod->fns[i].name);
        cf_diag_scope_leave(&dscope);
        if (rs_virtual_active()) {
            /* Validation-only lowering: discard the per-function netlist once
             * structural checks complete so large probes cannot hit the global
             * wire/node limit. */
            g_cf.node_count = vnode_base;
        } else if (rust_function_batch_enabled()) {
            cf_native_batch_save(MAX_NODES / 3);
        }
    }
    if (getenv("CF_RUST_PART_STATS") && s_rust_part_count > 1) {
        size_t nf = 0;
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!rs_module_crate_active(fn->module_id)) continue;
            if (fn->is_test && !mod->test_mode) continue;
            if (fn->type_param_count > 0) continue;
            if (!reachable[i]) continue;
            nf++;
        }
        fprintf(stderr, "rust-part-total part=%d nodes=%u funcs=%zu\n",
                s_rust_part_index, g_cf.node_count, nf);
    }
    /* In a partitioned build the harness (core `main`) is emitted only
     * in part 0; dispatch calls use call_resolved so test functions
     * owned by other partitions are reached as externals. */
    if (mod->test_mode && (s_rust_part_count <= 1 || s_rust_part_index == 0) &&
        rs_lower_crate_is_root()) {
        unsigned id = g_cf.core_count++;
        if (id >= MAX_CORES) cf_die(0, "rust: too many functions");
        IPCore *c = &g_cf.cores[id];
        cf_reset_core(c);
        strcpy(c->name, "main");
        cf_core_origin(c, path, 1, "main");
        g_cf.main_core_id = id;
        c->ret_type = abi_type(scalar(RS_TY_I32));
        c->is_defined = true;
        c->num_params = 2;
        c->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[c->param_offset] = abi_type(scalar(RS_TY_I32));
        g_cf.param_types[c->param_offset + 1] = abi_type(scalar(RS_TY_PTR));
        l.core = c;
        RsFn test_fn_meta;
        memset(&test_fn_meta, 0, sizeof(test_fn_meta));
        test_fn_meta.ret_type = RS_TY_I32;
        l.fn = &test_fn_meta;
        l.count = 0;
        l.result = WIRE_NONE;
        l.panic_jb = WIRE_NONE;
        l.unroll = 1;
        const_cache_reset();
        unsigned argc_slot = new_slot(&l, scalar(RS_TY_I32));
        unsigned argv_slot = new_slot(&l, scalar(RS_TY_PTR));
        unsigned name_slot = new_slot(&l, scalar(RS_TY_PTR));
        c->start_node = g_cf.node_count;
        if (l.static_offs) emit_static_fn_init_stores(&l);

        int strcmp_id = runtime_strcmp();
        int printf_id = runtime("printf", true);

        Wire argc_w = read_slot(scalar(RS_TY_I32), argc_slot);
        unsigned list_lbl = label();
        unsigned dispatch_lbl = label();

        /* if (argc < 2) goto list; */
        branch(OP_BRNZ, cmp(CC_LT, argc_w, num(2)), list_lbl);
        /* name = argv[1] */
        Wire argv_w = read_slot(scalar(RS_TY_PTR), argv_slot);
        Wire name_init = load(scalar(RS_TY_PTR), argv_w, 8);
        write_slot(name_slot, name_init);
        Wire list_flag = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              cf_store_literal("--list", 7));
        Wire cmp_args[2] = {read_slot(scalar(RS_TY_PTR), name_slot), list_flag};
        Wire is_list = call(&l, true, strcmp_id, scalar(RS_TY_I32), cmp_args, 2);
        branch(OP_BRZ, is_list, list_lbl);
        jump(dispatch_lbl);

        mark(list_lbl);
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test || !rs_module_crate_active(fn->module_id)) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            const char *tag_s = fn->is_should_panic ? " [should_panic]" : "";
            size_t tag_l = fn->is_should_panic ? 15 : 0;
            char *line = rs_alloc(&mod->arena, tl + tag_l + 2);
            memcpy(line, tn, tl);
            if (tag_l) memcpy(line + tl, tag_s, tag_l);
            line[tl + tag_l] = '\n';
            line[tl + tag_l + 1] = '\0';
            Wire str_w = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              cf_store_literal(line, tl + tag_l + 2));
            call(&l, true, printf_id, scalar(RS_TY_I32), &str_w, 1);
        }
        return_value(&l, value(scalar(RS_TY_I32), num(0)));

        mark(dispatch_lbl);
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test || !rs_module_crate_active(fn->module_id)) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            char *zname = rs_alloc(&mod->arena, tl + 1);
            memcpy(zname, tn, tl);
            zname[tl] = '\0';
            Wire tstr = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                             cf_store_literal(zname, tl + 1));
            Wire dargs[2] = {read_slot(scalar(RS_TY_PTR), name_slot), tstr};
            Wire eq = call(&l, true, strcmp_id, scalar(RS_TY_I32), dargs, 2);
            unsigned next_lbl = label();
            branch(OP_BRNZ, eq, next_lbl);
            call_resolved(&l, (int)i, scalar(RS_TY_VOID), NULL, 0);
            return_value(&l, value(scalar(RS_TY_I32), num(0)));
            mark(next_lbl);
        }
        Wire fmt = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                        cf_store_literal("unknown test: %s\n", 18));
        Wire uargs[2] = {fmt, read_slot(scalar(RS_TY_PTR), name_slot)};
        call(&l, true, printf_id, scalar(RS_TY_I32), uargs, 2);
        return_value(&l, value(scalar(RS_TY_I32), num(2)));
        c->end_node = g_cf.node_count;
        compact_core(c);
    }
    if (s_rs_unknown_converts > 0 && getenv("CF_RS_UNKNOWN_TRACE")) {
        fprintf(stderr, "cf-rs-unknown: %d unresolved converts in %s lines=",
                s_rs_unknown_converts, path ? path : "?");
        for (int ui = 0; ui < s_rs_unknown_span_count; ui++)
            fprintf(stderr, "%s%d", ui ? "," : "", s_rs_unknown_spans[ui]);
        fprintf(stderr, "\n");
    }
}
