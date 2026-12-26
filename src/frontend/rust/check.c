#include "internal.h"
#include "diag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    size_t len;
    bool is_mut;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
} RsSym;

typedef struct ConstScope {
    size_t head;
    const struct ConstScope *parent;
} ConstScope;

typedef struct {
    const ConstScope *constants;
    RsModule *mod;
    const RsFn *fn;
    bool unsafe_context;
    RsSym syms[256];
    size_t sym_count;
} RsCheckCtx;

static void push_sym_full(RsCheckCtx *ctx, const char *name, size_t len,
                          bool is_mut, RsTypeKind type, int struct_id,
                          RsTypeKind elem_type, int elem_struct_id,
                          size_t array_len, RsSpan span) {
    if (ctx->sym_count >= 256) {
        cf_micro_diag_error_at(span.line, span.col, "too many local bindings in scope");
    }
    ctx->syms[ctx->sym_count++] = (RsSym){
        name, len, is_mut, type, struct_id, elem_type, elem_struct_id, array_len
    };
}

static void push_sym(RsCheckCtx *ctx, const char *name, size_t len,
                     bool is_mut, RsTypeKind type, int struct_id, RsSpan span) {
    push_sym_full(ctx, name, len, is_mut, type, struct_id, RS_TY_INFER, -1, 0, span);
}

static const RsSym *find_sym(const RsCheckCtx *ctx, const char *name, size_t len) {
    for (size_t i = ctx->sym_count; i > 0; i--) {
        const RsSym *s = &ctx->syms[i - 1];
        if (s->len == len && memcmp(s->name, name, len) == 0) return s;
    }
    return NULL;
}

static const RsFn *find_fn(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->name_len == len && memcmp(fn->name, name, len) == 0) return fn;
    }
    return NULL;
}

static int find_field(const RsModule *mod, int struct_id,
                      const char *name, size_t len) {
    if (struct_id < 0 || (size_t)struct_id >= mod->struct_count) return -1;
    const RsStructDef *sd = &mod->structs[struct_id];
    for (size_t i = 0; i < sd->field_count; i++) {
        if (sd->fields[i].name_len == len &&
            memcmp(sd->fields[i].name, name, len) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool is_hls_helper(const char *name, size_t len) {
    return (len == 11 && !memcmp(name, "cf_q8_8_mul", 11)) ||
           (len == 13 && !memcmp(name, "cf_q16_16_mul", 13)) ||
           (len == 14 && !memcmp(name, "cf_q15_sat_add", 14));
}

static void check_block(RsCheckCtx *ctx, RsBlock *blk);
static void check_expr(RsCheckCtx *ctx, RsExpr *e);

static void check_index(RsCheckCtx *ctx, RsExpr *e) {
    if (!e) return;
    check_expr(ctx, e);
    if (e->type < RS_TY_I8 || e->type > RS_TY_USIZE)
        cf_micro_diag_error_at(e->span.line, e->span.col, "expected integer index");
}

static const RsFn *find_op_fn(RsCheckCtx *ctx, int struct_id,
                              const char *method_name, size_t expected_params) {
    if (struct_id < 0 || (size_t)struct_id >= ctx->mod->struct_count) return NULL;
    const RsStructDef *sd = &ctx->mod->structs[struct_id];
    char mangled[160];
    int n = snprintf(mangled, sizeof(mangled), "%.*s__%s",
                     (int)sd->name_len, sd->name, method_name);
    if (n <= 0 || (size_t)n >= sizeof(mangled)) return NULL;
    for (size_t i = 0; i < ctx->mod->fn_count; i++) {
        const RsFn *fn = &ctx->mod->fns[i];
        if (fn->name_len == (size_t)n &&
            memcmp(fn->name, mangled, (size_t)n) == 0 &&
            fn->param_count == expected_params)
            return fn;
    }
    return NULL;
}

static bool desugar_op_call(RsCheckCtx *ctx, RsExpr *e, const RsFn *fn,
                            RsExpr *a, RsExpr *b) {
    if (!fn) return false;
    e->kind = RS_EXPR_CALL;
    e->callee = fn;
    e->u.call.name = fn->name;
    e->u.call.name_len = fn->name_len;
    e->u.call.args.items = NULL;
    e->u.call.args.count = 0;
    e->u.call.args.cap = 0;
    if (fn->param_count > 0 && fn->params[0].is_ref && a->kind != RS_EXPR_BORROW) {
        RsExpr *br = rs_new_expr(&ctx->mod->arena, RS_EXPR_BORROW, a->span);
        br->type = a->type;
        br->struct_id = a->struct_id;
        br->u.borrow.is_mut = fn->params[0].is_mut;
        br->u.borrow.expr = a;
        a = br;
    }
    rs_expr_list_push(&ctx->mod->arena, &e->u.call.args, a);
    if (b) rs_expr_list_push(&ctx->mod->arena, &e->u.call.args, b);
    e->type = fn->ret_type;
    e->struct_id = fn->ret_struct_id;
    return true;
}

static void resolve_trait_call(RsCheckCtx *ctx, RsExpr *e) {
    RsModule *mod = ctx->mod;
    int tid = rs_find_trait(mod, e->u.call.trait_name, e->u.call.trait_len);
    const RsTraitDef *td = tid >= 0 ? &mod->traits[tid] : NULL;
    const RsTraitMethodSig *method = NULL;
    if (td && td->generic) {
        for (size_t i = 0; i < td->method_count; i++) {
            const RsTraitMethodSig *sig = &td->methods[i];
            if (sig->name_len == e->u.call.name_len &&
                !memcmp(sig->name, e->u.call.name, sig->name_len)) method = sig;
        }
    }
    if (!method || !method->has_receiver || !e->u.call.args.count)
        cf_micro_diag_error_at(e->span.line, e->span.col, "expected generic trait method with receiver");
    RsTypeKind arg = e->u.call.trait_arg;
    if (e->u.call.trait_param && ctx->fn)
        arg = ctx->fn->substitutions[e->u.call.trait_param - 1];
    if (arg < RS_TY_BOOL || arg > RS_TY_F128)
        cf_micro_diag_error_at(e->span.line, e->span.col, "expected scalar trait argument");
    const RsExpr *recv = e->u.call.args.items[0];
    const char *name = rs_type_name(recv->type);
    size_t len = strlen(name);
    if (recv->type == RS_TY_STRUCT && (size_t)recv->struct_id < mod->struct_count) {
        name = mod->structs[recv->struct_id].name;
        len = mod->structs[recv->struct_id].name_len;
    } else if (recv->type == RS_TY_ENUM && (size_t)recv->struct_id < mod->enum_count) {
        name = mod->enums[recv->struct_id].name;
        len = mod->enums[recv->struct_id].name_len;
    }
    for (size_t i = 0; i < mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &mod->trait_impls[i];
        if (ti->negative || ti->argument != arg || ti->trait_len != td->name_len ||
            memcmp(ti->trait_name, td->name, td->name_len) || ti->type_len != len ||
            memcmp(ti->type_name, name, len)) continue;
        size_t size = strlen(ti->method_prefix) + 2 + method->name_len;
        char *symbol = rs_alloc(&mod->arena, size + 1);
        snprintf(symbol, size + 1, "%s__%.*s", ti->method_prefix, (int)method->name_len, method->name);
        e->u.call.name = symbol;
        e->u.call.name_len = size;
        e->u.call.trait_name = NULL;
        return;
    }
    cf_micro_diag_error_at(e->span.line, e->span.col,
                           "no implementation of %.*s<%s> for %.*s",
                           (int)td->name_len, td->name, rs_type_name(arg), (int)len, name);
}

static void check_expr(RsCheckCtx *ctx, RsExpr *e) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
        if (e->type == RS_TY_INFER)
            e->type = e->u.int_lit.suffix ? e->u.int_lit.suffix : RS_TY_I64;
        break;
    case RS_EXPR_FLOAT:
        if (e->type == RS_TY_INFER)
            e->type = e->u.float_lit.suffix ? e->u.float_lit.suffix : RS_TY_F64;
        break;
    case RS_EXPR_BOOL:
        e->type = RS_TY_BOOL;
        break;
    case RS_EXPR_STR:
        break;
    case RS_EXPR_VAR: {
        const RsSym *s = find_sym(ctx, e->u.var.name, e->u.var.len);
        if (!s) {
            int cid = -1;
            for (const ConstScope *scope = ctx->constants; scope && cid < 0; scope = scope->parent) {
                for (size_t i = scope->head; i; i = ctx->mod->consts[i - 1].next_local) {
                    const RsConstDef *cd = &ctx->mod->consts[i - 1];
                    if (cd->name_len == e->u.var.len && !memcmp(cd->name, e->u.var.name, cd->name_len)) {
                        cid = (int)i - 1;
                        break;
                    }
                }
            }
            if (cid < 0) cid = rs_find_const(ctx->mod, e->u.var.name, e->u.var.len);
            if (cid >= 0) {
                e->constant = cid + 1;
                e->type = ctx->mod->consts[cid].type;
                e->struct_id = ctx->mod->consts[cid].struct_id;
                break;
            }
            if ((e->u.var.len == 15 &&
                 memcmp(e->u.var.name, "core::mem::take", 15) == 0) ||
                (e->u.var.len == 4 &&
                 memcmp(e->u.var.name, "drop", 4) == 0)) {
                e->type = RS_TY_PTR;
                e->struct_id = -1;
                break;
            }
            if (e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0 &&
                ctx->fn && ctx->fn->ret_type == RS_TY_ENUM &&
                ctx->fn->ret_struct_id >= 0 &&
                (size_t)ctx->fn->ret_struct_id < ctx->mod->enum_count) {
                const RsEnumDef *ed = &ctx->mod->enums[ctx->fn->ret_struct_id];
                if (rs_find_enum_variant(ed, "None", 4) >= 0) {
                    e->kind = RS_EXPR_PATH;
                    e->u.path.type_name = ed->name;
                    e->u.path.type_len = ed->name_len;
                    e->u.path.member = "None";
                    e->u.path.member_len = 4;
                    e->u.path.is_call = false;
                    e->type = RS_TY_ENUM;
                    e->struct_id = ctx->fn->ret_struct_id;
                    break;
                }
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "undefined variable '%.*s'",
                                   (int)e->u.var.len, e->u.var.name);
        }
        e->binding = s - ctx->syms;
        e->type = s->type;
        e->struct_id = s->struct_id;
        e->elem_type = s->elem_type;
        e->elem_struct_id = s->elem_struct_id;
        e->array_len = s->array_len;
        break;
    }
    case RS_EXPR_UNARY:
        check_expr(ctx, e->u.unary.operand);
        if (e->u.unary.op == RS_UN_DEREF &&
            e->u.unary.operand->type == RS_TY_PTR &&
            e->u.unary.operand->struct_id >= 0 &&
            (size_t)e->u.unary.operand->struct_id < ctx->mod->ptr_count) {
            const RsPtrDef *pd = &ctx->mod->ptrs[e->u.unary.operand->struct_id];
            e->type = pd->elem_type;
            e->struct_id = pd->elem_struct_id;
        } else if (e->u.unary.operand->type == RS_TY_STRUCT &&
                   (e->u.unary.op == RS_UN_NEG ||
                    e->u.unary.op == RS_UN_DEREF)) {
            const char *m = (e->u.unary.op == RS_UN_NEG) ? "neg" : "deref";
            const RsFn *fn = find_op_fn(ctx, e->u.unary.operand->struct_id, m, 1);
            if (!desugar_op_call(ctx, e, fn, e->u.unary.operand, NULL))
                e->type = e->u.unary.operand->type;
        } else {
            e->type = e->u.unary.operand->type;
        }
        break;
    case RS_EXPR_BINARY:
        check_expr(ctx, e->u.binary.lhs);
        check_expr(ctx, e->u.binary.rhs);
        if (e->u.binary.lhs->type == RS_TY_STRUCT) {
            const char *m = NULL;
            switch (e->u.binary.op) {
            case RS_BIN_ADD: m = "add"; break;
            case RS_BIN_SUB: m = "sub"; break;
            case RS_BIN_MUL: m = "mul"; break;
            case RS_BIN_DIV: m = "div"; break;
            case RS_BIN_MOD: m = "rem"; break;
            default: break;
            }
            if (m) {
                const RsFn *fn = find_op_fn(ctx, e->u.binary.lhs->struct_id, m, 2);
                if (desugar_op_call(ctx, e, fn, e->u.binary.lhs, e->u.binary.rhs))
                    break;
            }
        }
        switch (e->u.binary.op) {
        case RS_BIN_EQ: case RS_BIN_NEQ: case RS_BIN_LT: case RS_BIN_LE:
        case RS_BIN_GT: case RS_BIN_GE: case RS_BIN_AND: case RS_BIN_OR:
            e->type = RS_TY_BOOL;
            break;
        default:
            e->type = e->u.binary.lhs->type;
            break;
        }
        break;
    case RS_EXPR_CAST:
        check_expr(ctx, e->u.cast.expr);
        e->type = e->u.cast.target;
        e->struct_id = e->u.cast.target_struct_id;
        break;
    case RS_EXPR_SIZEOF:
        e->type = RS_TY_USIZE;
        break;
    case RS_EXPR_CALL: {
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            check_expr(ctx, e->u.call.args.items[i]);
        }
        if (e->u.call.trait_name) resolve_trait_call(ctx, e);
        const RsFn *fn = find_fn(ctx->mod, e->u.call.name, e->u.call.name_len);
        if (fn) {
            if (e->u.call.args.count != fn->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "function '%.*s' expects %zu argument(s), got %zu",
                                       (int)fn->name_len, fn->name,
                                       fn->param_count, e->u.call.args.count);
            }
            for (size_t i = 0; i < e->u.call.args.count; i++) {
                RsExpr *arg = e->u.call.args.items[i];
                if (arg->kind == RS_EXPR_TUPLE_LIT &&
                    fn->params[i].type == RS_TY_TUPLE &&
                    fn->params[i].struct_id >= 0) {
                    arg->struct_id = fn->params[i].struct_id;
                }
            }
            e->callee = fn;
            e->type = fn->ret_type;
            e->struct_id = fn->ret_struct_id;
        } else if (e->u.call.name_len == 16 &&
                   memcmp(e->u.call.name, "__cf_alloc_bytes", 16) == 0) {
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
        } else if (e->u.call.name_len == 18 &&
                   memcmp(e->u.call.name, "__cf_realloc_bytes", 18) == 0) {
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
        } else if (e->u.call.name_len == 18 &&
                   memcmp(e->u.call.name, "__cf_dealloc_bytes", 18) == 0) {
            e->type = RS_TY_VOID;
        } else if (!is_hls_helper(e->u.call.name, e->u.call.name_len)) {
            if (ctx->fn && ctx->fn->ret_type == RS_TY_ENUM &&
                ctx->fn->ret_struct_id >= 0 &&
                (size_t)ctx->fn->ret_struct_id < ctx->mod->enum_count &&
                ((e->u.call.name_len == 4 && memcmp(e->u.call.name, "Some", 4) == 0) ||
                 (e->u.call.name_len == 2 && memcmp(e->u.call.name, "Ok", 2) == 0) ||
                 (e->u.call.name_len == 3 && memcmp(e->u.call.name, "Err", 3) == 0))) {
                const RsEnumDef *ed = &ctx->mod->enums[ctx->fn->ret_struct_id];
                if (rs_find_enum_variant(ed, e->u.call.name, e->u.call.name_len) >= 0) {
                    const char *mname = e->u.call.name;
                    size_t mlen = e->u.call.name_len;
                    RsExprList args = e->u.call.args;
                    e->kind = RS_EXPR_PATH;
                    e->u.path.type_name = ed->name;
                    e->u.path.type_len = ed->name_len;
                    e->u.path.member = mname;
                    e->u.path.member_len = mlen;
                    e->u.path.is_call = true;
                    e->u.path.args = args;
                    e->type = RS_TY_ENUM;
                    e->struct_id = ctx->fn->ret_struct_id;
                    break;
                }
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "undefined function '%.*s'",
                                   (int)e->u.call.name_len, e->u.call.name);
        } else {
            if (e->u.call.args.count != 2)
                cf_micro_diag_error_at(e->span.line, e->span.col, "fixed-point helper expects 2 arguments");
            e->type = e->u.call.name_len == 13 ? RS_TY_I32 : RS_TY_I16;
        }
        break;
    }
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            check_expr(ctx, e->u.println.args.items[i]);
        }
        e->type = RS_TY_VOID;
        break;
    case RS_EXPR_IF: {
        check_expr(ctx, e->u.if_expr.cond);
        check_block(ctx, &e->u.if_expr.then_blk);
        if (e->u.if_expr.has_else) {
            check_block(ctx, &e->u.if_expr.else_blk);
        }
        const RsExpr *tail = e->u.if_expr.then_blk.tail;
        if (!tail) tail = e->u.if_expr.else_blk.tail;
        e->type = tail ? tail->type : RS_TY_VOID;
        if (tail) {
            e->struct_id = tail->struct_id;
            e->elem_type = tail->elem_type;
            e->elem_struct_id = tail->elem_struct_id;
            e->array_len = tail->array_len;
        }
        break;
    }
    case RS_EXPR_STRUCT_LIT: {
        int sid = e->u.struct_lit.struct_id;
        if (sid >= 0 && ctx->mod->structs[sid].is_union && e->u.struct_lit.field_count != 1)
            cf_micro_diag_error_at(e->span.line, e->span.col, "union requires exactly one field");
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            RsFieldInit *fi = &e->u.struct_lit.fields[i];
            int fid = find_field(ctx->mod, sid, fi->name, fi->name_len);
            if (fid < 0) {
                cf_micro_diag_error_at(fi->span.line, fi->span.col,
                                       "struct '%.*s' has no field '%.*s'",
                                       (int)e->u.struct_lit.name_len, e->u.struct_lit.name,
                                       (int)fi->name_len, fi->name);
            }
            fi->index = fid;
            check_expr(ctx, fi->value);
        }
        e->type = RS_TY_STRUCT;
        e->struct_id = sid;
        break;
    }
    case RS_EXPR_FIELD: {
        check_expr(ctx, e->u.field.base);
        if (e->u.field.base->type != RS_TY_STRUCT) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "field access on non-struct value");
        }
        int sid = e->u.field.base->struct_id;
        if (sid >= 0 && ctx->mod->structs[sid].is_union && !ctx->unsafe_context)
            cf_micro_diag_error_at(e->span.line, e->span.col, "union read requires unsafe block");
        int fid = find_field(ctx->mod, sid, e->u.field.name, e->u.field.name_len);
        if (fid < 0) {
            const RsStructDef *sd = &ctx->mod->structs[sid];
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "struct '%.*s' has no field '%.*s'",
                                   (int)sd->name_len, sd->name,
                                   (int)e->u.field.name_len, e->u.field.name);
        }
        e->u.field.index = fid;
        const RsStructField *sf = &ctx->mod->structs[sid].fields[fid];
        e->type = sf->type;
        e->struct_id = sf->struct_id;
        e->elem_type = sf->elem_type;
        e->elem_struct_id = sf->elem_struct_id;
        e->array_len = sf->array_len;
        break;
    }
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            check_expr(ctx, e->u.array_lit.elems.items[i]);
        }
        e->type = RS_TY_ARRAY;
        e->array_len = e->u.array_lit.elems.count;
        if (e->u.array_lit.elems.count > 0) {
            e->elem_type = e->u.array_lit.elems.items[0]->type;
            e->elem_struct_id = e->u.array_lit.elems.items[0]->struct_id;
        } else {
            e->elem_type = RS_TY_INFER;
            e->elem_struct_id = -1;
        }
        break;
    case RS_EXPR_ARRAY_REPEAT:
        check_expr(ctx, e->u.array_repeat.val);
        e->type = RS_TY_ARRAY;
        e->array_len = e->u.array_repeat.count;
        e->elem_type = e->u.array_repeat.val->type;
        e->elem_struct_id = e->u.array_repeat.val->struct_id;
        break;
    case RS_EXPR_INDEX:
        check_expr(ctx, e->u.index.base);
        check_index(ctx, e->u.index.index);
        check_index(ctx, e->u.index.hi);
        if (e->u.index.base->type == RS_TY_STRUCT && !e->u.index.is_range) {
            const RsFn *fn = find_op_fn(ctx, e->u.index.base->struct_id, "index", 2);
            if (desugar_op_call(ctx, e, fn, e->u.index.base, e->u.index.index))
                break;
        }
        RsTypeKind base_ty = e->u.index.base->type;
        int base_sid = e->u.index.base->struct_id;
        RsTypeKind base_ety = e->u.index.base->elem_type;
        int base_esid = e->u.index.base->elem_struct_id;
        if (base_ty == RS_TY_PTR && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->ptr_count &&
            ctx->mod->ptrs[base_sid].elem_type == RS_TY_SLICE) {
            int sid = ctx->mod->ptrs[base_sid].elem_struct_id;
            base_ty = RS_TY_SLICE;
            if (sid >= 0 && (size_t)sid < ctx->mod->slice_count) {
                base_ety = ctx->mod->slices[sid].elem_type;
                base_esid = ctx->mod->slices[sid].elem_struct_id;
            }
        } else if ((base_ty == RS_TY_STRUCT ||
                    (base_ty == RS_TY_PTR && base_sid >= 0 &&
                     (size_t)base_sid < ctx->mod->ptr_count &&
                     ctx->mod->ptrs[base_sid].elem_type == RS_TY_STRUCT))) {
            int stid = (base_ty == RS_TY_STRUCT) ? base_sid
                                                 : ctx->mod->ptrs[base_sid].elem_struct_id;
            if (stid >= 0 && (size_t)stid < ctx->mod->struct_count) {
                const char *tn = ctx->mod->structs[stid].name;
                size_t tl = ctx->mod->structs[stid].name_len;
                size_t ctl = tl < 80 ? tl : 80;
                static const char *const k_deref[2] = { "deref", "deref_mut" };
                for (int di = 0; di < 2; di++) {
                    size_t dnl = strlen(k_deref[di]);
                    char dm[192];
                    memcpy(dm, tn, ctl);
                    dm[ctl] = '_';
                    dm[ctl + 1] = '_';
                    memcpy(dm + ctl + 2, k_deref[di], dnl);
                    const RsFn *dfn = find_fn(ctx->mod, dm, ctl + 2 + dnl);
                    if (!dfn || dfn->param_count != 1) continue;
                    RsTypeKind dt = dfn->ret_type;
                    int dsid = dfn->ret_struct_id;
                    if (dt == RS_TY_PTR && dsid >= 0 && (size_t)dsid < ctx->mod->ptr_count) {
                        dt = ctx->mod->ptrs[dsid].elem_type;
                        dsid = ctx->mod->ptrs[dsid].elem_struct_id;
                    }
                    if (dt == RS_TY_SLICE && dsid >= 0 && (size_t)dsid < ctx->mod->slice_count) {
                        const RsSliceDef *sl = &ctx->mod->slices[dsid];
                        RsExpr *dcall = rs_new_expr(&ctx->mod->arena, RS_EXPR_METHOD_CALL, e->span);
                        dcall->u.method_call.receiver = e->u.index.base;
                        dcall->u.method_call.name = k_deref[di];
                        dcall->u.method_call.name_len = dnl;
                        dcall->u.method_call.recv_struct_id = stid;
                        dcall->u.method_call.recv_is_ref = dfn->params[0].is_ref;
                        dcall->callee = dfn;
                        dcall->type = dfn->ret_type;
                        dcall->struct_id = dfn->ret_struct_id;
                        e->u.index.base = dcall;
                        base_ty = RS_TY_SLICE;
                        base_ety = sl->elem_type;
                        base_esid = sl->elem_struct_id;
                        break;
                    }
                }
            }
        }
        if (base_ty != RS_TY_ARRAY && base_ty != RS_TY_SLICE) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "indexing non-array/slice value");
        }
        if (e->u.index.is_range) {
            e->type = RS_TY_SLICE;
            e->elem_type = base_ety;
            e->elem_struct_id = base_esid;
            e->struct_id = rs_intern_slice(ctx->mod, e->elem_type, e->elem_struct_id, false);
        } else {
            e->type = base_ety;
            e->struct_id = base_esid;
        }
        break;
    case RS_EXPR_PATH: {
        int eid = rs_find_enum(ctx->mod, e->u.path.type_name, e->u.path.type_len);
        if (e->u.path.is_call && eid >= 0) {
            int vid = rs_find_enum_variant(&ctx->mod->enums[eid],
                                           e->u.path.member, e->u.path.member_len);
            if (vid < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum '%.*s' has no variant '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            const RsEnumVariant *ev = &ctx->mod->enums[eid].variants[vid];
            if (!ev->has_payload) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum variant '%.*s::%.*s' takes no payload",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            if (e->u.path.args.count != 1) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum variant '%.*s::%.*s' expects 1 payload argument, got %zu",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member,
                                       e->u.path.args.count);
            }
            check_expr(ctx, e->u.path.args.items[0]);
            e->type = RS_TY_ENUM;
            e->struct_id = eid;
            break;
        }
        if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                check_expr(ctx, e->u.path.args.items[i]);
            }
            if (((e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u32", 3) == 0) ||
                 (e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u64", 3) == 0)) &&
                e->u.path.args.count == 1 &&
                ((e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_le_bytes", 13) == 0) ||
                 (e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_be_bytes", 13) == 0))) {
                e->type = (e->u.path.type_name[1] == '6') ? RS_TY_U64 : RS_TY_U32;
                e->struct_id = -1;
                break;
            }
            char mangled[192];
            size_t tlen = e->u.path.type_len < 80 ? e->u.path.type_len : 80;
            size_t mlen = e->u.path.member_len < 80 ? e->u.path.member_len : 80;
            memcpy(mangled, e->u.path.type_name, tlen);
            mangled[tlen] = '_';
            mangled[tlen + 1] = '_';
            memcpy(mangled + tlen + 2, e->u.path.member, mlen);
            size_t flen = tlen + 2 + mlen;
            const RsFn *fn = find_fn(ctx->mod, mangled, flen);
            if (!fn) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "undefined associated function '%.*s::%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            if (e->u.path.args.count != fn->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "function '%.*s::%.*s' expects %zu argument(s), got %zu",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member,
                                       fn->param_count, e->u.path.args.count);
            }
            e->callee = fn;
            e->type = fn->ret_type;
            e->struct_id = fn->ret_struct_id;
        } else {
            char cbuf[256];
            int cn = snprintf(cbuf, sizeof(cbuf), "%.*s__%.*s",
                              (int)e->u.path.type_len, e->u.path.type_name,
                              (int)e->u.path.member_len, e->u.path.member);
            int cid = (cn > 0) ? rs_find_const(ctx->mod, cbuf, (size_t)cn) : -1;
            if (cid >= 0) {
                e->constant = cid + 1;
                e->type = ctx->mod->consts[cid].type;
                e->struct_id = ctx->mod->consts[cid].struct_id;
                break;
            }
            if ((e->u.path.member_len == 3 && memcmp(e->u.path.member, "MIN", 3) == 0) ||
                (e->u.path.member_len == 3 && memcmp(e->u.path.member, "MAX", 3) == 0)) {
                bool is_max = (e->u.path.member[1] == 'A');
                const char *tn = e->u.path.type_name;
                size_t tl = e->u.path.type_len;
                RsTypeKind pty = RS_TY_INFER;
                int64_t val = 0;
                if (tl == 2 && !memcmp(tn, "u8", 2)) { pty = RS_TY_U8; val = is_max ? 255 : 0; }
                else if (tl == 3 && !memcmp(tn, "u16", 3)) { pty = RS_TY_U16; val = is_max ? 65535 : 0; }
                else if (tl == 3 && !memcmp(tn, "u32", 3)) { pty = RS_TY_U32; val = is_max ? 4294967295LL : 0; }
                else if (tl == 3 && !memcmp(tn, "u64", 3)) { pty = RS_TY_U64; val = is_max ? (int64_t)UINT64_MAX : 0; }
                else if (tl == 5 && !memcmp(tn, "usize", 5)) { pty = RS_TY_USIZE; val = is_max ? (int64_t)UINT64_MAX : 0; }
                else if (tl == 2 && !memcmp(tn, "i8", 2)) { pty = RS_TY_I8; val = is_max ? 127 : -128; }
                else if (tl == 3 && !memcmp(tn, "i16", 3)) { pty = RS_TY_I16; val = is_max ? 32767 : -32768; }
                else if (tl == 3 && !memcmp(tn, "i32", 3)) { pty = RS_TY_I32; val = is_max ? 2147483647LL : -2147483648LL; }
                else if (tl == 3 && !memcmp(tn, "i64", 3)) { pty = RS_TY_I64; val = is_max ? INT64_MAX : INT64_MIN; }
                else if (tl == 5 && !memcmp(tn, "isize", 5)) { pty = RS_TY_ISIZE; val = is_max ? INT64_MAX : INT64_MIN; }
                if (pty != RS_TY_INFER) {
                    e->kind = RS_EXPR_INT;
                    e->type = pty;
                    e->struct_id = -1;
                    e->u.int_lit.val = val;
                    e->u.int_lit.suffix = pty;
                    break;
                }
            }
            int eid = rs_find_enum(ctx->mod, e->u.path.type_name, e->u.path.type_len);
            if (eid < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown enum '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name);
            }
            if (rs_find_enum_variant(&ctx->mod->enums[eid],
                                     e->u.path.member, e->u.path.member_len) < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum '%.*s' has no variant '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            e->type = RS_TY_ENUM;
            e->struct_id = eid;
        }
        break;
    }
    case RS_EXPR_MATCH: {
        check_expr(ctx, e->u.match_expr.subject);
        RsTypeKind res_ty = RS_TY_INFER;
        int res_sid = -1;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            RsMatchArm *arm = &e->u.match_expr.arms[i];
            size_t saved = ctx->sym_count;
            for (size_t j = 0; j < arm->pat_count; j++) {
                RsMatchPat *pat = &arm->pats[j];
                if (!pat->is_wildcard) {
                    if (pat->lo && e->u.match_expr.subject->type == RS_TY_ENUM &&
                        e->u.match_expr.subject->struct_id >= 0 &&
                        (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
                        const RsEnumDef *sed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
                        if (pat->lo->kind == RS_EXPR_CALL &&
                            pat->lo->u.call.args.count == 1 &&
                            pat->lo->u.call.args.items[0]->kind == RS_EXPR_VAR &&
                            ((pat->lo->u.call.name_len == 4 && !memcmp(pat->lo->u.call.name, "Some", 4)) ||
                             (pat->lo->u.call.name_len == 2 && !memcmp(pat->lo->u.call.name, "Ok", 2)) ||
                             (pat->lo->u.call.name_len == 3 && !memcmp(pat->lo->u.call.name, "Err", 3)))) {
                            int vid = rs_find_enum_variant(sed, pat->lo->u.call.name, pat->lo->u.call.name_len);
                            if (vid >= 0) {
                                const char *mname = pat->lo->u.call.name;
                                size_t mlen = pat->lo->u.call.name_len;
                                RsExpr *bvar = pat->lo->u.call.args.items[0];
                                RsExprList args = pat->lo->u.call.args;
                                pat->lo->kind = RS_EXPR_PATH;
                                pat->lo->u.path.type_name = sed->name;
                                pat->lo->u.path.type_len = sed->name_len;
                                pat->lo->u.path.member = mname;
                                pat->lo->u.path.member_len = mlen;
                                pat->lo->u.path.is_call = true;
                                pat->lo->u.path.args = args;
                                pat->lo->type = RS_TY_ENUM;
                                pat->lo->struct_id = e->u.match_expr.subject->struct_id;
                                pat->bind_name = bvar->u.var.name;
                                pat->bind_len = bvar->u.var.len;
                            }
                        } else if (pat->lo->kind == RS_EXPR_VAR &&
                                   pat->lo->u.var.len == 4 &&
                                   !memcmp(pat->lo->u.var.name, "None", 4) &&
                                   rs_find_enum_variant(sed, "None", 4) >= 0) {
                            pat->lo->kind = RS_EXPR_PATH;
                            pat->lo->u.path.type_name = sed->name;
                            pat->lo->u.path.type_len = sed->name_len;
                            pat->lo->u.path.member = "None";
                            pat->lo->u.path.member_len = 4;
                            pat->lo->u.path.is_call = false;
                            pat->lo->type = RS_TY_ENUM;
                            pat->lo->struct_id = e->u.match_expr.subject->struct_id;
                        }
                    }
                    if (pat->bind_name && pat->lo && pat->lo->kind == RS_EXPR_PATH) {
                        int eid = rs_find_enum(ctx->mod, pat->lo->u.path.type_name, pat->lo->u.path.type_len);
                        if (eid < 0) {
                            cf_micro_diag_error_at(pat->lo->span.line, pat->lo->span.col,
                                                   "unknown enum '%.*s'",
                                                   (int)pat->lo->u.path.type_len, pat->lo->u.path.type_name);
                        }
                        int vid = rs_find_enum_variant(&ctx->mod->enums[eid],
                                                       pat->lo->u.path.member, pat->lo->u.path.member_len);
                        if (vid < 0) {
                            cf_micro_diag_error_at(pat->lo->span.line, pat->lo->span.col,
                                                   "enum '%.*s' has no variant '%.*s'",
                                                   (int)pat->lo->u.path.type_len, pat->lo->u.path.type_name,
                                                   (int)pat->lo->u.path.member_len, pat->lo->u.path.member);
                        }
                        const RsEnumVariant *ev = &ctx->mod->enums[eid].variants[vid];
                        if (!(pat->bind_len == 1 && pat->bind_name[0] == '_')) {
                            push_sym(ctx, pat->bind_name, pat->bind_len, false,
                                     ev->payload_type, ev->payload_struct_id, pat->lo->span);
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_ARRAY_LIT &&
                               (e->u.match_expr.subject->type == RS_TY_ARRAY ||
                                e->u.match_expr.subject->type == RS_TY_SLICE)) {
                        RsTypeKind ety = e->u.match_expr.subject->elem_type;
                        int esid = e->u.match_expr.subject->elem_struct_id;
                        if (e->u.match_expr.subject->type == RS_TY_SLICE &&
                            e->u.match_expr.subject->struct_id >= 0 &&
                            (size_t)e->u.match_expr.subject->struct_id < ctx->mod->slice_count) {
                            const RsSliceDef *sd = &ctx->mod->slices[e->u.match_expr.subject->struct_id];
                            ety = sd->elem_type;
                            esid = sd->elem_struct_id;
                        }
                        for (size_t k = 0; k < pat->lo->u.array_lit.elems.count; k++) {
                            RsExpr *el = pat->lo->u.array_lit.elems.items[k];
                            if (el->kind == RS_EXPR_VAR) {
                                if (!(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                                    push_sym(ctx, el->u.var.name, el->u.var.len, false,
                                             ety, esid, el->span);
                                }
                            } else {
                                check_expr(ctx, el);
                            }
                        }
                        if (pat->rest_name) {
                            pat->rest_type = rs_intern_slice(ctx->mod, ety, esid, false);
                            push_sym(ctx, pat->rest_name, pat->rest_len, false,
                                     RS_TY_SLICE, pat->rest_type, pat->lo->span);
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_TUPLE_LIT &&
                               e->u.match_expr.subject->type == RS_TY_TUPLE &&
                               e->u.match_expr.subject->struct_id >= 0 &&
                               (size_t)e->u.match_expr.subject->struct_id < ctx->mod->tuple_count) {
                        const RsTupleDef *td = &ctx->mod->tuples[e->u.match_expr.subject->struct_id];
                        for (size_t k = 0; k < pat->lo->u.tuple_lit.elems.count && k < td->count; k++) {
                            RsExpr *el = pat->lo->u.tuple_lit.elems.items[k];
                            if (el->kind == RS_EXPR_VAR) {
                                if (!(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                                    push_sym(ctx, el->u.var.name, el->u.var.len, false,
                                             td->types[k], td->struct_ids[k], el->span);
                                }
                            } else {
                                check_expr(ctx, el);
                            }
                        }
                    } else {
                        check_expr(ctx, pat->lo);
                        if (pat->is_range) check_expr(ctx, pat->hi);
                    }
                }
            }
            if (arm->guard) check_expr(ctx, arm->guard);
            check_expr(ctx, arm->body);
            ctx->sym_count = saved;
            if (res_ty == RS_TY_INFER ||
                (res_ty == RS_TY_VOID && arm->body->type != RS_TY_VOID &&
                 arm->body->type != RS_TY_INFER)) {
                res_ty = arm->body->type;
                res_sid = arm->body->struct_id;
            }
        }
        if (e->u.match_expr.subject->type == RS_TY_ENUM &&
            e->u.match_expr.subject->struct_id >= 0 &&
            (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
            const RsEnumDef *ed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
            bool has_wild = false;
            bool covered[64];
            memset(covered, 0, sizeof(covered));
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                const RsMatchArm *arm = &e->u.match_expr.arms[i];
                if (arm->guard) continue;
                for (size_t j = 0; j < arm->pat_count; j++) {
                    const RsMatchPat *pat = &arm->pats[j];
                    if (pat->is_wildcard) { has_wild = true; break; }
                    if (pat->lo && pat->lo->kind == RS_EXPR_PATH) {
                        int vid = rs_find_enum_variant(ed, pat->lo->u.path.member,
                                                       pat->lo->u.path.member_len);
                        if (vid >= 0 && vid < 64) covered[vid] = true;
                    }
                }
                if (has_wild) break;
            }
            if (!has_wild) {
                for (size_t vi = 0; vi < ed->variant_count && vi < 64; vi++) {
                    if (!covered[vi]) {
                        cf_micro_diag_error_at(e->span.line, e->span.col,
                                               "non-exhaustive match on enum '%.*s': missing variant '%.*s'",
                                               (int)ed->name_len, ed->name,
                                               (int)ed->variants[vi].name_len,
                                               ed->variants[vi].name);
                    }
                }
            }
        } else if (e->u.match_expr.subject->type == RS_TY_BOOL) {
            bool has_wild = false, has_true = false, has_false = false;
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                const RsMatchArm *arm = &e->u.match_expr.arms[i];
                if (arm->guard) continue;
                for (size_t j = 0; j < arm->pat_count; j++) {
                    const RsMatchPat *pat = &arm->pats[j];
                    if (pat->is_wildcard) { has_wild = true; break; }
                    if (pat->lo && pat->lo->kind == RS_EXPR_BOOL) {
                        if (pat->lo->u.bool_val) has_true = true;
                        else has_false = true;
                    }
                }
                if (has_wild) break;
            }
            if (!has_wild && (!has_true || !has_false)) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "non-exhaustive match on bool: missing '%s'",
                                       !has_true ? "true" : "false");
            }
        }
        e->type = res_ty == RS_TY_INFER ? RS_TY_VOID : res_ty;
        e->struct_id = res_sid;
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        check_expr(ctx, e->u.method_call.receiver);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            check_expr(ctx, e->u.method_call.args.items[i]);
        }
        const char *tname = NULL;
        size_t tlen = 0;
        RsExpr *recv = e->u.method_call.receiver;
        if (recv->type == RS_TY_SLICE && !ctx->mod->slices[recv->struct_id].is_mut &&
            ((e->u.method_call.name_len == 4 && !memcmp(e->u.method_call.name, "swap", 4)) ||
             (e->u.method_call.name_len == 10 && !memcmp(e->u.method_call.name, "as_mut_ptr", 10))))
            cf_micro_diag_error_at(e->span.line, e->span.col, "expected mutable slice");
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 0 &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->slice_count) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if (ml == 3 && memcmp(mn, "len", 3) == 0) {
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                break;
            }
            if (ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if ((ml == 5 && memcmp(mn, "first", 5) == 0) ||
                (ml == 4 && memcmp(mn, "last", 4) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                char obuf[64];
                int on = snprintf(obuf, sizeof(obuf), "Option__%s", rs_type_name(sl->elem_type));
                int oeid = (on > 0) ? rs_find_enum(ctx->mod, obuf, (size_t)on) : -1;
                if (oeid >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = oeid;
                } else {
                    e->type = sl->elem_type;
                    e->struct_id = sl->elem_struct_id;
                }
                break;
            }
            if ((ml == 6 && memcmp(mn, "as_ptr", 6) == 0) ||
                (ml == 10 && memcmp(mn, "as_mut_ptr", 10) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, sl->elem_type, sl->elem_struct_id, ml == 10);
                break;
            }
            if ((ml == 4 && memcmp(mn, "iter", 4) == 0) ||
                (ml == 8 && memcmp(mn, "iter_mut", 8) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                e->type = RS_TY_SLICE;
                e->elem_type = sl->elem_type;
                e->elem_struct_id = sl->elem_struct_id;
                e->struct_id = recv->struct_id;
                break;
            }
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->slice_count &&
            ((e->u.method_call.name_len == 3 &&
              memcmp(e->u.method_call.name, "map", 3) == 0) ||
             (e->u.method_call.name_len == 5 &&
              memcmp(e->u.method_call.name, "drain", 5) == 0))) {
            const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
            e->type = RS_TY_SLICE;
            e->elem_type = sl->elem_type;
            e->elem_struct_id = sl->elem_struct_id;
            e->struct_id = recv->struct_id;
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 8 &&
            memcmp(e->u.method_call.name, "for_each", 8) == 0) {
            e->type = RS_TY_VOID;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->slice_count &&
            ((e->u.method_call.name_len == 3 &&
              memcmp(e->u.method_call.name, "get", 3) == 0) ||
             (e->u.method_call.name_len == 7 &&
              memcmp(e->u.method_call.name, "get_mut", 7) == 0))) {
            const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
            bool is_mut = (e->u.method_call.name_len == 7);
            int pid = rs_intern_ptr(ctx->mod, sl->elem_type, sl->elem_struct_id, is_mut);
            char obuf[96];
            int on = snprintf(obuf, sizeof(obuf), "Option__%s__%d",
                              is_mut ? "ptr_mut" : "ptr", pid);
            int oeid = (on > 0) ? rs_find_enum(ctx->mod, obuf, (size_t)on) : -1;
            if (oeid < 0 && on > 0) {
                RsModule *mod = ctx->mod;
                if (mod->enum_count == mod->enum_cap) {
                    size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
                    mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
                    mod->enum_cap = ncap;
                }
                char *nm = (char *)rs_alloc(&mod->arena, (size_t)on + 1);
                memcpy(nm, obuf, (size_t)on + 1);
                RsEnumDef ed;
                memset(&ed, 0, sizeof(ed));
                ed.name = nm;
                ed.name_len = (size_t)on;
                ed.has_any_payload = true;
                ed.variant_count = 2;
                ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
                ed.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };
                ed.variants[1] = (RsEnumVariant){
                    .name = "Some", .name_len = 4, .has_payload = true,
                    .payload_type = RS_TY_PTR, .payload_struct_id = pid
                };
                oeid = (int)mod->enum_count;
                mod->enums[mod->enum_count++] = ed;
            }
            e->type = RS_TY_ENUM;
            e->struct_id = oeid;
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "split_at", 8) == 0) ||
             (e->u.method_call.name_len == 12 &&
              memcmp(e->u.method_call.name, "split_at_mut", 12) == 0))) {
            RsTypeKind tt[2] = { RS_TY_SLICE, RS_TY_SLICE };
            int ts[2] = { recv->struct_id, recv->struct_id };
            e->type = RS_TY_TUPLE;
            e->struct_id = rs_intern_tuple(ctx->mod, tt, ts, 2);
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 15 &&
              memcmp(e->u.method_call.name, "copy_from_slice", 15) == 0) ||
             (e->u.method_call.name_len == 15 &&
              memcmp(e->u.method_call.name, "swap_with_slice", 15) == 0) ||
             (e->u.method_call.name_len == 16 &&
              memcmp(e->u.method_call.name, "clone_from_slice", 16) == 0) ||
             (e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "rotate_left", 11) == 0) ||
             (e->u.method_call.name_len == 12 &&
              memcmp(e->u.method_call.name, "rotate_right", 12) == 0))) {
            e->type = RS_TY_VOID;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_ARRAY && !e->u.method_call.args.count &&
            e->u.method_call.name_len == 3 && !memcmp(e->u.method_call.name, "len", 3)) {
            e->type = RS_TY_USIZE;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_ARRAY &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "as_slice", 8) == 0) ||
             (e->u.method_call.name_len == 12 &&
              memcmp(e->u.method_call.name, "as_slice_mut", 12) == 0))) {
            bool is_mut = (e->u.method_call.name_len == 12);
            e->type = RS_TY_SLICE;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            e->struct_id = rs_intern_slice(ctx->mod, recv->elem_type,
                                           recv->elem_struct_id, is_mut);
            break;
        }
        if (recv->type == RS_TY_PTR &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 3 && memcmp(e->u.method_call.name, "add", 3) == 0) ||
             (e->u.method_call.name_len == 6 && memcmp(e->u.method_call.name, "offset", 6) == 0))) {
            e->type = RS_TY_PTR;
            e->struct_id = recv->struct_id;
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "swap", 4) == 0) {
            e->type = RS_TY_VOID;
            e->struct_id = -1;
            break;
        }
        if (recv->type >= RS_TY_I8 && recv->type <= RS_TY_USIZE &&
            e->u.method_call.args.count == 0) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if ((ml == 10 && memcmp(mn, "count_ones", 10) == 0) ||
                (ml == 13 && memcmp(mn, "leading_zeros", 13) == 0) ||
                (ml == 14 && memcmp(mn, "trailing_zeros", 14) == 0)) {
                e->type = RS_TY_U32;
                e->struct_id = -1;
                break;
            }
            if ((ml == 12 && memcmp(mn, "wrapping_neg", 12) == 0) ||
                (ml == 10 && memcmp(mn, "swap_bytes", 10) == 0) ||
                (ml == 5 && memcmp(mn, "clone", 5) == 0) ||
                (ml == 3 && memcmp(mn, "abs", 3) == 0)) {
                e->type = recv->type;
                e->struct_id = -1;
                break;
            }
            if (ml == 8 && memcmp(mn, "try_into", 8) == 0) {
                RsModule *mod = ctx->mod;
                char rbuf[64];
                int rn = snprintf(rbuf, sizeof(rbuf), "Result__%s", rs_type_name(recv->type));
                int reid = (rn > 0) ? rs_find_enum(mod, rbuf, (size_t)rn) : -1;
                if (reid < 0 && rn > 0) {
                    if (mod->enum_count == mod->enum_cap) {
                        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
                        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
                        mod->enum_cap = ncap;
                    }
                    char *nm = (char *)rs_alloc(&mod->arena, (size_t)rn + 1);
                    memcpy(nm, rbuf, (size_t)rn + 1);
                    RsEnumDef ed;
                    memset(&ed, 0, sizeof(ed));
                    ed.name = nm;
                    ed.name_len = (size_t)rn;
                    ed.has_any_payload = true;
                    ed.variant_count = 2;
                    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
                    ed.variants[0] = (RsEnumVariant){ .name = "Err", .name_len = 3 };
                    ed.variants[1] = (RsEnumVariant){
                        .name = "Ok", .name_len = 2, .has_payload = true,
                        .payload_type = recv->type, .payload_struct_id = -1
                    };
                    reid = (int)mod->enum_count;
                    mod->enums[mod->enum_count++] = ed;
                }
                e->type = RS_TY_ENUM;
                e->struct_id = reid;
                break;
            }
            if ((recv->type == RS_TY_U32 || recv->type == RS_TY_U64) &&
                ((ml == 11 && memcmp(mn, "to_le_bytes", 11) == 0) ||
                 (ml == 11 && memcmp(mn, "to_be_bytes", 11) == 0))) {
                e->type = RS_TY_ARRAY;
                e->elem_type = RS_TY_U8;
                e->elem_struct_id = -1;
                e->array_len = (recv->type == RS_TY_U64) ? 8 : 4;
                e->struct_id = -1;
                break;
            }
        }
        if (((recv->type >= RS_TY_I8 && recv->type <= RS_TY_USIZE) ||
             recv->type == RS_TY_F32 || recv->type == RS_TY_F64) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "clamp", 5) == 0) {
            e->type = recv->type;
            e->struct_id = -1;
            break;
        }
        if (((recv->type >= RS_TY_I8 && recv->type <= RS_TY_USIZE) ||
             recv->type == RS_TY_F32 || recv->type == RS_TY_F64) &&
            e->u.method_call.args.count == 1) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            bool is_int_only =
                (ml == 12 && memcmp(mn, "wrapping_add", 12) == 0) ||
                (ml == 12 && memcmp(mn, "wrapping_sub", 12) == 0) ||
                (ml == 12 && memcmp(mn, "wrapping_mul", 12) == 0) ||
                (ml == 14 && memcmp(mn, "saturating_add", 14) == 0) ||
                (ml == 14 && memcmp(mn, "saturating_sub", 14) == 0) ||
                (ml == 11 && memcmp(mn, "rotate_left", 11) == 0) ||
                (ml == 12 && memcmp(mn, "rotate_right", 12) == 0);
            bool is_minmax =
                (ml == 3 && memcmp(mn, "min", 3) == 0) ||
                (ml == 3 && memcmp(mn, "max", 3) == 0);
            if ((is_int_only && recv->type >= RS_TY_I8 && recv->type <= RS_TY_USIZE) ||
                is_minmax) {
                e->type = recv->type;
                e->struct_id = -1;
                break;
            }
            bool is_checked =
                recv->type >= RS_TY_I8 && recv->type <= RS_TY_USIZE &&
                ((ml == 11 && memcmp(mn, "checked_add", 11) == 0) ||
                 (ml == 11 && memcmp(mn, "checked_sub", 11) == 0) ||
                 (ml == 11 && memcmp(mn, "checked_mul", 11) == 0) ||
                 (ml == 11 && memcmp(mn, "checked_div", 11) == 0));
            if (is_checked) {
                RsModule *mod = ctx->mod;
                char obuf[64];
                int on = snprintf(obuf, sizeof(obuf), "Option__%s", rs_type_name(recv->type));
                int oeid = (on > 0) ? rs_find_enum(mod, obuf, (size_t)on) : -1;
                if (oeid < 0 && on > 0) {
                    if (mod->enum_count == mod->enum_cap) {
                        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
                        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
                        mod->enum_cap = ncap;
                    }
                    char *nm = (char *)rs_alloc(&mod->arena, (size_t)on + 1);
                    memcpy(nm, obuf, (size_t)on + 1);
                    RsEnumDef ed;
                    memset(&ed, 0, sizeof(ed));
                    ed.name = nm;
                    ed.name_len = (size_t)on;
                    ed.has_any_payload = true;
                    ed.variant_count = 2;
                    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
                    ed.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };
                    ed.variants[1] = (RsEnumVariant){
                        .name = "Some", .name_len = 4, .has_payload = true,
                        .payload_type = recv->type, .payload_struct_id = -1
                    };
                    oeid = (int)mod->enum_count;
                    mod->enums[mod->enum_count++] = ed;
                }
                e->type = RS_TY_ENUM;
                e->struct_id = oeid;
                break;
            }
        }
        if (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[recv->struct_id].has_any_payload) {
            const RsEnumDef *ed = &ctx->mod->enums[recv->struct_id];
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            char cm[192];
            size_t cl = ed->name_len < 80 ? ed->name_len : 80;
            size_t cml = ml < 80 ? ml : 80;
            memcpy(cm, ed->name, cl);
            cm[cl] = '_'; cm[cl + 1] = '_';
            memcpy(cm + cl + 2, mn, cml);
            if (!find_fn(ctx->mod, cm, cl + 2 + cml)) {
                size_t ac = e->u.method_call.args.count;
                int some_v = rs_find_enum_variant(ed, "Some", 4);
                int ok_v = rs_find_enum_variant(ed, "Ok", 2);
                int pv = (some_v >= 0) ? some_v : ok_v;
                if (ac == 0 && ((ml == 7 && memcmp(mn, "is_some", 7) == 0 && some_v >= 0) ||
                                (ml == 7 && memcmp(mn, "is_none", 7) == 0 && some_v >= 0) ||
                                (ml == 5 && memcmp(mn, "is_ok", 5) == 0 && ok_v >= 0) ||
                                (ml == 6 && memcmp(mn, "is_err", 6) == 0 && ok_v >= 0))) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (pv >= 0 && ((ml == 6 && memcmp(mn, "unwrap", 6) == 0 && ac == 0) ||
                                (ml == 6 && memcmp(mn, "expect", 6) == 0 && ac == 1) ||
                                (ml == 9 && memcmp(mn, "unwrap_or", 9) == 0 && ac == 1))) {
                    e->type = ed->variants[pv].payload_type;
                    e->struct_id = ed->variants[pv].payload_struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            tname = ctx->mod->structs[recv->struct_id].name;
            tlen = ctx->mod->structs[recv->struct_id].name_len;
        } else if (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->enum_count) {
            tname = ctx->mod->enums[recv->struct_id].name;
            tlen = ctx->mod->enums[recv->struct_id].name_len;
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT &&
                   ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
                   (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id < ctx->mod->struct_count) {
            int sid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            tname = ctx->mod->structs[sid].name;
            tlen = ctx->mod->structs[sid].name_len;
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_ENUM &&
                   ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
                   (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id < ctx->mod->enum_count) {
            int eid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            tname = ctx->mod->enums[eid].name;
            tlen = ctx->mod->enums[eid].name_len;
        } else if (ctx->mod->primitive_impls &&
                   recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) {
            tname = rs_type_name(recv->type);
            tlen = strlen(tname);
        } else {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "method call on non-struct/enum receiver");
        }
        char mangled[192];
        size_t ctlen = tlen < 80 ? tlen : 80;
        size_t mlen = e->u.method_call.name_len < 80 ? e->u.method_call.name_len : 80;
        memcpy(mangled, tname, ctlen);
        mangled[ctlen] = '_';
        mangled[ctlen + 1] = '_';
        memcpy(mangled + ctlen + 2, e->u.method_call.name, mlen);
        size_t flen = ctlen + 2 + mlen;
        const RsFn *fn = find_fn(ctx->mod, mangled, flen);
        if (!fn || fn->param_count == 0) {
            static const char *const k_deref[2] = { "deref_mut", "deref" };
            for (int di = 0; di < 2 && (!fn || fn->param_count == 0); di++) {
                size_t dnl = strlen(k_deref[di]);
                char dm[192];
                memcpy(dm, tname, ctlen);
                dm[ctlen] = '_';
                dm[ctlen + 1] = '_';
                memcpy(dm + ctlen + 2, k_deref[di], dnl);
                const RsFn *dfn = find_fn(ctx->mod, dm, ctlen + 2 + dnl);
                if (!dfn || dfn->param_count != 1) continue;
                RsTypeKind dt = dfn->ret_type;
                int dsid = dfn->ret_struct_id;
                if (dt == RS_TY_PTR && dsid >= 0 && (size_t)dsid < ctx->mod->ptr_count) {
                    dt = ctx->mod->ptrs[dsid].elem_type;
                    dsid = ctx->mod->ptrs[dsid].elem_struct_id;
                }
                if (dt == RS_TY_SLICE && dsid >= 0 && (size_t)dsid < ctx->mod->slice_count) {
                    const RsSliceDef *sl = &ctx->mod->slices[dsid];
                    size_t ac = e->u.method_call.args.count;
                    const char *mn = e->u.method_call.name;
                    size_t ml = e->u.method_call.name_len;
                    RsTypeKind rty = RS_TY_INFER;
                    int rsid = -1;
                    bool matched = false;
                    if (ac == 0 && ml == 3 && memcmp(mn, "len", 3) == 0) {
                        rty = RS_TY_USIZE; matched = true;
                    } else if (ac == 0 && ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                        rty = RS_TY_BOOL; matched = true;
                    } else if ((ac == 0 && ((ml == 4 && memcmp(mn, "iter", 4) == 0) ||
                                            (ml == 8 && memcmp(mn, "iter_mut", 8) == 0))) ||
                               (ac == 1 && ml == 5 && memcmp(mn, "drain", 5) == 0)) {
                        rty = RS_TY_SLICE; rsid = dsid; matched = true;
                    } else if (ac == 0 && ((ml == 6 && memcmp(mn, "as_ptr", 6) == 0) ||
                                           (ml == 10 && memcmp(mn, "as_mut_ptr", 10) == 0))) {
                        rty = RS_TY_PTR;
                        rsid = rs_intern_ptr(ctx->mod, sl->elem_type, sl->elem_struct_id, ml == 10);
                        matched = true;
                    }
                    if (matched) {
                        RsExpr *dcall = rs_new_expr(&ctx->mod->arena, RS_EXPR_METHOD_CALL, e->span);
                        dcall->u.method_call.receiver = recv;
                        dcall->u.method_call.name = k_deref[di];
                        dcall->u.method_call.name_len = dnl;
                        dcall->u.method_call.recv_struct_id = recv->struct_id;
                        dcall->u.method_call.recv_is_ref = dfn->params[0].is_ref;
                        dcall->callee = dfn;
                        dcall->type = dfn->ret_type;
                        dcall->struct_id = dfn->ret_struct_id;
                        e->u.method_call.receiver = dcall;
                        e->type = rty;
                        e->struct_id = rsid;
                        if (rty == RS_TY_SLICE) {
                            e->elem_type = sl->elem_type;
                            e->elem_struct_id = sl->elem_struct_id;
                        }
                        goto method_done;
                    }
                }
                const char *dtname = NULL;
                size_t dtlen = 0;
                if (dt == RS_TY_STRUCT && dsid >= 0 && (size_t)dsid < ctx->mod->struct_count) {
                    dtname = ctx->mod->structs[dsid].name;
                    dtlen = ctx->mod->structs[dsid].name_len;
                } else if (dt == RS_TY_ENUM && dsid >= 0 && (size_t)dsid < ctx->mod->enum_count) {
                    dtname = ctx->mod->enums[dsid].name;
                    dtlen = ctx->mod->enums[dsid].name_len;
                }
                if (!dtname) continue;
                size_t cdt = dtlen < 80 ? dtlen : 80;
                char tm[192];
                memcpy(tm, dtname, cdt);
                tm[cdt] = '_';
                tm[cdt + 1] = '_';
                memcpy(tm + cdt + 2, e->u.method_call.name, mlen);
                const RsFn *tfn = find_fn(ctx->mod, tm, cdt + 2 + mlen);
                if (tfn && tfn->param_count > 0) {
                    RsExpr *dcall = rs_new_expr(&ctx->mod->arena, RS_EXPR_METHOD_CALL, e->span);
                    dcall->u.method_call.receiver = recv;
                    dcall->u.method_call.name = k_deref[di];
                    dcall->u.method_call.name_len = dnl;
                    dcall->u.method_call.recv_struct_id = recv->struct_id;
                    dcall->u.method_call.recv_is_ref = dfn->params[0].is_ref;
                    dcall->callee = dfn;
                    dcall->type = dfn->ret_type;
                    dcall->struct_id = dfn->ret_struct_id;
                    e->u.method_call.receiver = dcall;
                    recv = dcall;
                    tname = dtname;
                    tlen = dtlen;
                    fn = tfn;
                    break;
                }
            }
        }
        if (!fn || fn->param_count == 0) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "no method '%.*s' on type '%.*s'",
                                   (int)e->u.method_call.name_len, e->u.method_call.name,
                                   (int)tlen, tname);
        }
        if (e->u.method_call.args.count + 1 != fn->param_count) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "method '%.*s::%.*s' expects %zu argument(s), got %zu",
                                   (int)tlen, tname,
                                   (int)e->u.method_call.name_len, e->u.method_call.name,
                                   fn->param_count - 1, e->u.method_call.args.count);
        }
        e->u.method_call.recv_struct_id = recv->struct_id;
        e->u.method_call.recv_is_ref = fn->params[0].is_ref;
        e->callee = fn;
        e->type = fn->ret_type;
        e->struct_id = fn->ret_struct_id;
    method_done:
        break;
    }
    case RS_EXPR_TUPLE_LIT: {
        RsTypeKind types[8];
        int sids[8];
        size_t n = e->u.tuple_lit.elems.count;
        if (n > 8) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "too many tuple elements (max 8)");
        }
        for (size_t i = 0; i < n; i++) {
            check_expr(ctx, e->u.tuple_lit.elems.items[i]);
            types[i] = e->u.tuple_lit.elems.items[i]->type;
            sids[i] = e->u.tuple_lit.elems.items[i]->struct_id;
        }
        e->type = RS_TY_TUPLE;
        e->struct_id = rs_intern_tuple(ctx->mod, types, sids, n);
        break;
    }
    case RS_EXPR_TUPLE_INDEX: {
        check_expr(ctx, e->u.tuple_index.base);
        if (e->u.tuple_index.base->type != RS_TY_TUPLE) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple indexing on non-tuple value");
        }
        int tid = e->u.tuple_index.base->struct_id;
        const RsTupleDef *td = &ctx->mod->tuples[tid];
        if (e->u.tuple_index.index >= td->count) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple index %zu out of range (len %zu)",
                                   e->u.tuple_index.index, td->count);
        }
        e->type = td->types[e->u.tuple_index.index];
        e->struct_id = td->struct_ids[e->u.tuple_index.index];
        break;
    }
    case RS_EXPR_BORROW: {
        check_expr(ctx, e->u.borrow.expr);
        const RsExpr *v = e->u.borrow.expr;
        if (v->type != RS_TY_ARRAY && v->type != RS_TY_SLICE) {
            e->type = RS_TY_PTR;
            e->elem_type = v->type;
            e->elem_struct_id = v->struct_id;
            e->struct_id = rs_intern_ptr(ctx->mod, v->type, v->struct_id, e->u.borrow.is_mut);
            break;
        }
        e->type = RS_TY_SLICE;
        e->elem_type = v->elem_type;
        e->elem_struct_id = v->elem_struct_id;
        e->array_len = v->array_len;
        e->struct_id = rs_intern_slice(ctx->mod, e->elem_type, e->elem_struct_id, e->u.borrow.is_mut);
        break;
    }
    case RS_EXPR_BSTR:
        e->type = RS_TY_SLICE;
        e->elem_type = RS_TY_U8;
        e->elem_struct_id = -1;
        e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
        break;
    case RS_EXPR_ASSERT:
        check_expr(ctx, e->u.assert_expr.cond);
        e->type = RS_TY_VOID;
        e->struct_id = -1;
        break;
    case RS_EXPR_TRY: {
        check_expr(ctx, e->u.try_expr.expr);
        if (e->u.try_expr.expr->type != RS_TY_ENUM ||
            e->u.try_expr.expr->struct_id < 0 ||
            (size_t)e->u.try_expr.expr->struct_id >= ctx->mod->enum_count) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "'?' requires a tagged enum value");
        }
        int eid = e->u.try_expr.expr->struct_id;
        const RsEnumDef *ed = &ctx->mod->enums[eid];
        int ok_vid = -1;
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *ev = &ed->variants[i];
            if (ev->has_payload &&
                ((ev->name_len == 4 && memcmp(ev->name, "Some", 4) == 0) ||
                 (ev->name_len == 2 && memcmp(ev->name, "Ok", 2) == 0))) {
                ok_vid = (int)i;
                break;
            }
        }
        if (ok_vid < 0) {
            for (size_t i = 0; i < ed->variant_count; i++) {
                if (ed->variants[i].has_payload) { ok_vid = (int)i; break; }
            }
        }
        if (ok_vid < 0) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "enum '%.*s' has no payload variant for '?'",
                                   (int)ed->name_len, ed->name);
        }
        e->u.try_expr.ok_variant = ok_vid;
        e->type = ed->variants[ok_vid].payload_type;
        e->struct_id = ed->variants[ok_vid].payload_struct_id;
        break;
    }
    }
    if (e->type == RS_TY_SLICE) {
        const RsSliceDef *sd = &ctx->mod->slices[e->struct_id];
        e->elem_type = sd->elem_type;
        e->elem_struct_id = sd->elem_struct_id;
    }
    if (e->callee) {
        size_t first = e->kind == RS_EXPR_METHOD_CALL ? 1 : 0;
        const RsExprList *args = first ? &e->u.method_call.args :
                                 e->kind == RS_EXPR_PATH ? &e->u.path.args :
                                 e->kind == RS_EXPR_CALL ? &e->u.call.args : NULL;
        for (size_t i = first; args && i < e->callee->param_count && i - first < args->count; i++) {
            const RsParam *param = &e->callee->params[i];
            if (!param->is_ref || param->type != RS_TY_ARRAY) continue;
            const RsExpr *arg = args->items[i - first];
            if (arg->kind != RS_EXPR_BORROW || (param->is_mut && !arg->u.borrow.is_mut))
                cf_micro_diag_error_at(arg->span.line, arg->span.col, "expected matching fixed array borrow");
            const RsExpr *base = arg->u.borrow.expr;
            if (base->type != RS_TY_ARRAY || base->array_len != param->array_len ||
                base->elem_type != param->elem_type || base->elem_struct_id != param->elem_struct_id)
                cf_micro_diag_error_at(arg->span.line, arg->span.col, "fixed array reference type mismatch");
        }
    }
    if (e->callee && e->callee->is_unsafe && !ctx->unsafe_context)
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "call to unsafe function requires an unsafe block");
}

static void check_stmt(RsCheckCtx *ctx, RsStmt *s) {
    switch (s->kind) {
    case RS_STMT_LET: {
        RsTypeKind ty = s->u.let_s.type;
        int sid = s->u.let_s.struct_id;
        RsTypeKind ety = s->u.let_s.elem_type;
        int esid = s->u.let_s.elem_struct_id;
        size_t alen = s->u.let_s.array_len;
        if (s->u.let_s.init) {
            if (ty == RS_TY_STRUCT && sid >= 0 &&
                (size_t)sid < ctx->mod->struct_count &&
                s->u.let_s.init->kind == RS_EXPR_PATH &&
                s->u.let_s.init->u.path.is_call) {
                const RsStructDef *sd = &ctx->mod->structs[sid];
                size_t pl = s->u.let_s.init->u.path.type_len;
                if (sd->name_len > pl + 2 &&
                    memcmp(sd->name, s->u.let_s.init->u.path.type_name, pl) == 0 &&
                    sd->name[pl] == '_' && sd->name[pl + 1] == '_') {
                    s->u.let_s.init->u.path.type_name = sd->name;
                    s->u.let_s.init->u.path.type_len = sd->name_len;
                }
            }
            check_expr(ctx, s->u.let_s.init);
            if (ty == RS_TY_INFER) {
                ty = s->u.let_s.init->type;
                sid = s->u.let_s.init->struct_id;
                ety = s->u.let_s.init->elem_type;
                esid = s->u.let_s.init->elem_struct_id;
                alen = s->u.let_s.init->array_len;
            }
        }
        if (ty == RS_TY_INFER || ty == RS_TY_VOID) ty = RS_TY_I64;
        s->u.let_s.type = ty;
        s->u.let_s.struct_id = sid;
        s->u.let_s.elem_type = ety;
        s->u.let_s.elem_struct_id = esid;
        s->u.let_s.array_len = alen;
        push_sym_full(ctx, s->u.let_s.name, s->u.let_s.name_len,
                      s->u.let_s.is_mut, ty, sid, ety, esid, alen, s->span);
        break;
    }
    case RS_STMT_ASSIGN: {
        if (s->u.assign_s.is_deref) {
            RsExpr *ptr = s->u.assign_s.deref_target;
            check_expr(ctx, ptr);
            if (ptr->type != RS_TY_PTR || !ctx->mod->ptrs[ptr->struct_id].is_mut)
                cf_micro_diag_error_at(s->span.line, s->span.col, "expected mutable pointer");
            check_expr(ctx, s->u.assign_s.value);
            break;
        }
        const RsSym *sym = find_sym(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
        if (!sym) {
            cf_micro_diag_error_at(s->span.line, s->span.col,
                                   "undefined variable '%.*s'",
                                   (int)s->u.assign_s.name_len, s->u.assign_s.name);
        }
        s->binding = sym - ctx->syms;
        if (s->u.assign_s.field || s->u.assign_s.index || s->u.assign_s.op != RS_ASSIGN_EQ) {
            bool is_mut_slice_idx = (s->u.assign_s.index && !s->u.assign_s.field &&
                                     sym->type == RS_TY_SLICE && sym->struct_id >= 0 &&
                                     (size_t)sym->struct_id < ctx->mod->slice_count &&
                                     ctx->mod->slices[sym->struct_id].is_mut);
            if (!is_mut_slice_idx && (!sym->is_mut || (s->u.assign_s.index && sym->type == RS_TY_SLICE))) {
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "cannot assign to immutable variable '%.*s'",
                                       (int)s->u.assign_s.name_len, s->u.assign_s.name);
            }
        }
        if (s->u.assign_s.field) {
            if (sym->type != RS_TY_STRUCT) {
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "field assignment on non-struct variable '%.*s'",
                                       (int)s->u.assign_s.name_len, s->u.assign_s.name);
            }
            if (sym->struct_id >= 0 && ctx->mod->structs[sym->struct_id].is_union &&
                !ctx->unsafe_context && (s->u.assign_s.op != RS_ASSIGN_EQ || s->u.assign_s.index))
                cf_micro_diag_error_at(s->span.line, s->span.col, "union read requires unsafe block");
            int fid = find_field(ctx->mod, sym->struct_id, s->u.assign_s.field, s->u.assign_s.field_len);
            if (fid < 0) {
                const RsStructDef *sd = &ctx->mod->structs[sym->struct_id];
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "struct '%.*s' has no field '%.*s'",
                                       (int)sd->name_len, sd->name,
                                       (int)s->u.assign_s.field_len, s->u.assign_s.field);
            }
            s->u.assign_s.field_index = fid;
        }
        if (s->u.assign_s.index) {
            if (s->u.assign_s.field) {
                unsigned fid = s->u.assign_s.field_index;
                RsTypeKind fty = ctx->mod->structs[sym->struct_id].fields[fid].type;
                if (fty != RS_TY_ARRAY && fty != RS_TY_SLICE) {
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "index assignment on non-array/slice field '%.*s'",
                                           (int)s->u.assign_s.field_len, s->u.assign_s.field);
                }
            } else if (sym->type != RS_TY_ARRAY && sym->type != RS_TY_SLICE) {
                bool deref_slice = false;
                int stid = -1;
                if (sym->type == RS_TY_STRUCT) {
                    stid = sym->struct_id;
                } else if (sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
                           (size_t)sym->struct_id < ctx->mod->ptr_count &&
                           ctx->mod->ptrs[sym->struct_id].elem_type == RS_TY_STRUCT) {
                    stid = ctx->mod->ptrs[sym->struct_id].elem_struct_id;
                }
                if (stid >= 0 && (size_t)stid < ctx->mod->struct_count) {
                    const char *tn = ctx->mod->structs[stid].name;
                    size_t tl = ctx->mod->structs[stid].name_len;
                    size_t ctl = tl < 80 ? tl : 80;
                    static const char *const k_deref[2] = { "deref_mut", "deref" };
                    for (int di = 0; di < 2; di++) {
                        size_t dnl = strlen(k_deref[di]);
                        char dm[192];
                        memcpy(dm, tn, ctl);
                        dm[ctl] = '_';
                        dm[ctl + 1] = '_';
                        memcpy(dm + ctl + 2, k_deref[di], dnl);
                        const RsFn *dfn = find_fn(ctx->mod, dm, ctl + 2 + dnl);
                        if (!dfn || dfn->param_count != 1) continue;
                        RsTypeKind dt = dfn->ret_type;
                        int dsid = dfn->ret_struct_id;
                        if (dt == RS_TY_PTR && dsid >= 0 && (size_t)dsid < ctx->mod->ptr_count) {
                            dt = ctx->mod->ptrs[dsid].elem_type;
                        }
                        if (dt == RS_TY_SLICE) { deref_slice = true; break; }
                    }
                }
                if (!deref_slice) {
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "index assignment on non-array/slice variable '%.*s'",
                                           (int)s->u.assign_s.name_len, s->u.assign_s.name);
                }
            }
            check_index(ctx, s->u.assign_s.index);
        }
        check_expr(ctx, s->u.assign_s.value);
        break;
    }
    case RS_STMT_EXPR:
        check_expr(ctx, s->u.expr);
        break;
    case RS_STMT_RETURN:
        if (ctx->fn && ctx->fn->diverges)
            cf_micro_diag_error_at(s->span.line, s->span.col, "return in diverging function");
        if (s->u.ret_expr) check_expr(ctx, s->u.ret_expr);
        break;
    case RS_STMT_IF:
        check_expr(ctx, s->u.if_s.cond);
        check_block(ctx, &s->u.if_s.then_blk);
        if (s->u.if_s.has_else) check_block(ctx, &s->u.if_s.else_blk);
        break;
    case RS_STMT_WHILE:
        check_expr(ctx, s->u.while_s.cond);
        check_block(ctx, &s->u.while_s.body);
        break;
    case RS_STMT_FOR: {
        check_expr(ctx, s->u.for_s.start);
        check_expr(ctx, s->u.for_s.end);
        size_t saved = ctx->sym_count;
        push_sym(ctx, s->u.for_s.var, s->u.for_s.var_len, false, RS_TY_I64, -1, s->span);
        check_block(ctx, &s->u.for_s.body);
        ctx->sym_count = saved;
        break;
    }
    case RS_STMT_LOOP:
        check_block(ctx, &s->u.loop_s.body);
        break;
    case RS_STMT_BLOCK: {
        bool saved = ctx->unsafe_context;
        ctx->unsafe_context |= s->unsafe_block;
        check_block(ctx, &s->u.block_s);
        ctx->unsafe_context = saved;
        break;
    }
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
}

static void check_block_constants(RsModule *mod, const ConstScope *scope) {
    RsCheckCtx init = {.mod = mod, .constants = scope};
    for (size_t i = scope->head; i; i = mod->consts[i - 1].next_local)
        check_expr(&init, mod->consts[i - 1].value);
}

static void check_block(RsCheckCtx *ctx, RsBlock *blk) {
    size_t saved = ctx->sym_count;
    ConstScope scope = {blk->local_constants, ctx->constants};
    ctx->constants = &scope;
    /* Item visibility spans the whole block. Initializers cannot capture locals. */
    if (scope.head) check_block_constants(ctx->mod, &scope);
    for (size_t i = 0; i < blk->count; i++) {
        check_stmt(ctx, blk->items[i]);
    }
    if (blk->tail) {
        check_expr(ctx, blk->tail);
    }
    ctx->constants = scope.parent;
    ctx->sym_count = saved;
}

/* Only accept exits we can prove cannot fall through. panic! lowers
 * to an unconditional assertion failure in this frontend. */
static bool block_diverges(const RsBlock *block) {
    const RsExpr *e = block->tail;
    if (!e && block->count) {
        const RsStmt *last = block->items[block->count - 1];
        if (last->kind == RS_STMT_BLOCK) return block_diverges(&last->u.block_s);
        if (last->kind == RS_STMT_EXPR) e = last->u.expr;
    }
    if (!e) return false;
    if (e->kind == RS_EXPR_IF)
        return e->u.if_expr.has_else && block_diverges(&e->u.if_expr.then_blk) &&
               block_diverges(&e->u.if_expr.else_blk);
    if (e->kind == RS_EXPR_ASSERT) {
        const RsExpr *cond = e->u.assert_expr.cond;
        return cond->kind == RS_EXPR_BOOL && !cond->u.bool_val;
    }
    return e->callee && e->callee->diverges;
}

void rs_check_module(RsModule *mod) {
    /* Verify every `impl Trait for Type` covers all required trait methods. */
    for (size_t i = 0; i < mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &mod->trait_impls[i];
        if ((ti->trait_len == 4 && memcmp(ti->trait_name, "Drop", 4) == 0) ||
            (ti->trait_len == 7 && memcmp(ti->trait_name, "Default", 7) == 0) ||
            (ti->trait_len == 5 && memcmp(ti->trait_name, "Deref", 5) == 0) ||
            (ti->trait_len == 8 && memcmp(ti->trait_name, "DerefMut", 8) == 0) ||
            (ti->trait_len == 5 && memcmp(ti->trait_name, "Clone", 5) == 0) ||
            (ti->trait_len == 4 && memcmp(ti->trait_name, "Copy", 4) == 0) ||
            (ti->trait_len == 5 && memcmp(ti->trait_name, "Index", 5) == 0) ||
            (ti->trait_len == 8 && memcmp(ti->trait_name, "IndexMut", 8) == 0))
            continue;
        int tid = rs_find_trait(mod, ti->trait_name, ti->trait_len);
        if (tid < 0) {
            cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                   "unknown trait '%.*s'",
                                   (int)ti->trait_len, ti->trait_name);
        }
        const RsTraitDef *td = &mod->traits[tid];
        if (td->generic != (ti->argument != RS_TY_INFER))
            cf_micro_diag_error_at(ti->span.line, ti->span.col, "trait argument count mismatch");
        if (ti->negative) continue;
        if (td->is_unsafe != ti->is_unsafe)
            cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                   td->is_unsafe ? "trait requires unsafe impl"
                                                 : "unexpected unsafe impl for safe trait");
        for (size_t m = 0; m < td->method_count; m++) {
            const RsTraitMethodSig *sig = &td->methods[m];
            char mangled[192];
            const char *prefix = ti->method_prefix ? ti->method_prefix : ti->type_name;
            size_t tlen = ti->method_prefix ? strlen(prefix) : ti->type_len;
            if (tlen > 80) tlen = 80;
            size_t mlen = sig->name_len < 80 ? sig->name_len : 80;
            memcpy(mangled, prefix, tlen);
            mangled[tlen] = '_';
            mangled[tlen + 1] = '_';
            memcpy(mangled + tlen + 2, sig->name, mlen);
            const RsFn *fn = find_fn(mod, mangled, tlen + 2 + mlen);
            if (!fn) {
                cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                       "impl '%.*s' for '%.*s' is missing method '%.*s'",
                                       (int)ti->trait_len, ti->trait_name,
                                       (int)ti->type_len, ti->type_name,
                                       (int)sig->name_len, sig->name);
            }
            if (sig->returns_param && fn->ret_type != ti->argument)
                cf_micro_diag_error_at(fn->span.line, fn->span.col, "trait return type mismatch");
            if (fn->is_unsafe != sig->is_unsafe)
                cf_micro_diag_error_at(fn->span.line, fn->span.col,
                                       "method '%.*s' safety differs from trait declaration",
                                       (int)sig->name_len, sig->name);
            if (fn->param_count != sig->param_count) {
                cf_micro_diag_error_at(fn->span.line, fn->span.col,
                                       "method '%.*s::%.*s' has %zu parameter(s), trait '%.*s' expects %zu",
                                       (int)ti->type_len, ti->type_name,
                                       (int)sig->name_len, sig->name,
                                       fn->param_count,
                                       (int)ti->trait_len, ti->trait_name,
                                       sig->param_count);
            }
        }
    }
    for (size_t i = 0; i < mod->const_count; i++) {
        if (mod->consts[i].local) continue;
        RsCheckCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        check_expr(&ctx, mod->consts[i].value);
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        RsFn *fn = &mod->fns[i];
        RsCheckCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        ctx.fn = fn;
        ctx.unsafe_context = fn->is_unsafe;
        for (size_t j = 0; j < fn->param_count; j++) {
            const RsParam *p = &fn->params[j];
            bool can_mut = p->is_mut;
            if (p->type == RS_TY_ARRAY) {
                push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                              p->struct_id, p->elem_type, p->elem_struct_id, p->array_len, p->span);
            } else if (p->type == RS_TY_SLICE && p->struct_id >= 0 &&
                (size_t)p->struct_id < mod->slice_count) {
                const RsSliceDef *sd = &mod->slices[p->struct_id];
                push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                              p->struct_id, sd->elem_type, sd->elem_struct_id, 0, p->span);
            } else {
                push_sym(&ctx, p->name, p->name_len, can_mut, p->type, p->struct_id, p->span);
            }
        }
        check_block(&ctx, &fn->body);
        if (fn->diverges && !fn->extern_name && !block_diverges(&fn->body))
            cf_micro_diag_error_at(fn->span.line, fn->span.col, "cannot prove diverging function never returns");
    }
}
