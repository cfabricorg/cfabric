#include "internal.h"
static bool has_trait_impl(const RsModule *mod, const char *trait_name,
                           size_t trait_len, const char *type_name,
                           size_t type_len, size_t depth);
bool rs_type_has_trait_impl(const RsModule *mod, const char *trait_name,
                            size_t trait_len, const char *type_name,
                            size_t type_len) {
    return has_trait_impl(mod, trait_name, trait_len, type_name, type_len, 0);
}




#include "diag.h"
#include "driver.h"
static bool s_virtual_mode;



#include <stdio.h>



#include <stdlib.h>



#include <string.h>







/* Simple generic function monomorphization pass (mono.c).



 * Clones generic RsFn templates (e.g. `fn max_of<T>(a: T, b: T) -> T`) once per



 * concrete argument type tuple inferred from call sites, rewriting calls to



 * mangled names (`max_of__i32`, `max_of__f64`, ...). */







static const char *s_mono_cur_fn = NULL;



static size_t s_mono_cur_fn_len = 0;







typedef struct {



    const char *name;



    size_t len;



    RsTypeKind type;



    int struct_id;



    const char *fn_name;



    size_t fn_len;



    RsTypeKind elem_type;



    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len;

} RsMonoSym;







typedef struct {



    RsModule *mod;



    RsMonoSym syms[256];



    size_t sym_count;



    int owner_module_id; /* crate module that owns instantiated functions */



} RsMonoCtx;







/* Values of the const generic parameters of the function instance currently



 * being substituted; resolved from RsExpr::array_len_param1. */



static size_t s_mono_const_args[8];







/* Element type and length of the generic type arguments currently being



 * substituted (arrays carry these outside (kind, sid)). */



static const RsTypeKind *s_subst_elem_types;



static const int *s_subst_elem_sids;



static const size_t *s_subst_arr_lens;







static size_t mono_arg_array_len(const RsMonoCtx *ctx, const RsExpr *arg) {
    while (arg && arg->kind == RS_EXPR_BORROW) arg = arg->u.borrow.expr;
    if (!arg) return 0;
    if (arg->array_len) return arg->array_len;
    if (arg->kind == RS_EXPR_ARRAY_LIT) return arg->u.array_lit.elems.count;
    if (arg->kind == RS_EXPR_ARRAY_REPEAT) return arg->u.array_repeat.count;
    if (arg->kind == RS_EXPR_VAR) {
        for (size_t i = ctx->sym_count; i > 0; i--) {
            const RsMonoSym *ms = &ctx->syms[i - 1];
            if (rs_slice_eq(ms->name, ms->len, arg->u.var.name, arg->u.var.len))
                return ms->array_len;
        }
    }
    return 0;
}
static RsTypeKind infer_arg_type(const RsMonoCtx *ctx, const RsExpr *e, int *out_sid);







/* Give lifted captures distinct names even when they shadow parameters. */
static RsParam mono_capture_param(RsModule *mod, RsParam param, size_t index) {
    size_t cap = param.name_len + 40;
    char *name = (char *)rs_alloc(&mod->arena, cap);
    int len = snprintf(name, cap, "__cf_cap_%zu_%.*s",
                       index, (int)param.name_len, param.name);
    param.name = name;
    param.name_len = len > 0 ? (size_t)len : 0;
    param.is_closure_capture = true;
    return param;
}
/* When a closure is forwarded from a specialized host whose own capture
 * parameters were renamed (__cf_cap_<n>_<orig>), forward the renamed
 * local rather than the closure's original capture name. */
static void mono_capture_forward_var(const RsMonoCtx *ctx,
                                     const RsParam *cap,
                                     const char **out_name,
                                     size_t *out_len) {
    *out_name = cap->name;
    *out_len = cap->name_len;
    for (size_t i = ctx->sym_count; i > 0; i--) {
        const RsMonoSym *ms = &ctx->syms[i - 1];
        if (rs_slice_eq(ms->name, ms->len, cap->name, cap->name_len))
            return;
    }
    for (size_t i = ctx->sym_count; i > 0; i--) {
        const RsMonoSym *ms = &ctx->syms[i - 1];
        if (ms->len <= 9 || memcmp(ms->name, "__cf_cap_", 9) != 0)
            continue;
        size_t p = 10;
        while (p < ms->len && ms->name[p] >= '0' && ms->name[p] <= '9') p++;
        if (p >= ms->len || ms->name[p] != '_') continue;
        size_t off = p + 1;
        if (ms->len - off == cap->name_len &&
            memcmp(ms->name + off, cap->name, cap->name_len) == 0) {
            *out_name = ms->name;
            *out_len = ms->len;
            return;
        }
    }
}

static int mono_fn_ptr_type(RsModule *mod, const RsFn *cf) {



    if (!cf) return -1;



    size_t arity = cf->param_count >= cf->closure_cap_count



                       ? cf->param_count - cf->closure_cap_count : 0;



    RsTypeKind at[8];



    int as[8];



    if (arity > 8) arity = 8;



    for (size_t i = 0; i < arity; i++) {



        at[i] = cf->params[i].type;



        as[i] = cf->params[i].struct_id;



    }



    RsTypeKind rt = cf->ret_type;



    int rsid = cf->ret_struct_id;



    if (rs_type_is_unresolved(rt) && cf->body.tail) {



        RsMonoCtx tc;



        memset(&tc, 0, sizeof(tc));



        tc.mod = mod;



        for (size_t i = 0; i < cf->param_count && tc.sym_count < 256; i++)



            tc.syms[tc.sym_count++] = (RsMonoSym){



                cf->params[i].name, cf->params[i].name_len,



                cf->params[i].type, cf->params[i].struct_id, NULL, 0, RS_TY_INFER, -1, 0, 0



            };



        int isid = -1;



        RsTypeKind ity = infer_arg_type(&tc, cf->body.tail, &isid);



        if (!rs_type_is_unresolved(ity) && ity != RS_TY_VOID) {



            rt = ity;



            rsid = isid;



        }



    }



    return rs_intern_fn_ptr(mod, at, as, arity, rt, rsid);



}







static int find_fn_idx(const RsModule *mod, const char *name, size_t len);







RsExpr *rs_clone_expr(RsArena *arena, const RsExpr *e);



void rs_clone_block(RsArena *arena, const RsBlock *src, RsBlock *dst);







static RsStmt *clone_stmt(RsArena *arena, const RsStmt *s) {



    RsStmt *d = rs_new_stmt(arena, s->kind, s->span);



    *d = *s;



    switch (s->kind) {



    case RS_STMT_LET:



        d->u.let_s.init = rs_clone_expr(arena, s->u.let_s.init);



        break;



    case RS_STMT_ASSIGN:



        d->u.assign_s.deref_target = rs_clone_expr(arena, s->u.assign_s.deref_target);



        d->u.assign_s.target = rs_clone_expr(arena, s->u.assign_s.target);



        d->u.assign_s.index = rs_clone_expr(arena, s->u.assign_s.index);



        d->u.assign_s.value = rs_clone_expr(arena, s->u.assign_s.value);



        break;



    case RS_STMT_EXPR:



        d->u.expr = rs_clone_expr(arena, s->u.expr);



        break;



    case RS_STMT_RETURN:



        d->u.ret_expr = rs_clone_expr(arena, s->u.ret_expr);



        break;



    case RS_STMT_IF:



        d->u.if_s.cond = rs_clone_expr(arena, s->u.if_s.cond);



        rs_clone_block(arena, &s->u.if_s.then_blk, &d->u.if_s.then_blk);



        if (s->u.if_s.has_else) rs_clone_block(arena, &s->u.if_s.else_blk, &d->u.if_s.else_blk);



        break;



    case RS_STMT_WHILE:



        d->u.while_s.cond = rs_clone_expr(arena, s->u.while_s.cond);



        rs_clone_block(arena, &s->u.while_s.body, &d->u.while_s.body);



        break;



    case RS_STMT_FOR:



        d->u.for_s.start = rs_clone_expr(arena, s->u.for_s.start);



        d->u.for_s.end = rs_clone_expr(arena, s->u.for_s.end);



        rs_clone_block(arena, &s->u.for_s.body, &d->u.for_s.body);



        break;



    case RS_STMT_LOOP:



        rs_clone_block(arena, &s->u.loop_s.body, &d->u.loop_s.body);



        break;



    case RS_STMT_BLOCK:



        rs_clone_block(arena, &s->u.block_s, &d->u.block_s);



        break;



    case RS_STMT_BREAK:



        d->u.ret_expr = rs_clone_expr(arena, s->u.ret_expr);



        break;



    case RS_STMT_CONTINUE:



        break;



    }



    return d;



}







void rs_clone_block(RsArena *arena, const RsBlock *src, RsBlock *dst) {



    memset(dst, 0, sizeof(*dst));



    for (size_t i = 0; i < src->count; i++) {



        rs_block_push(arena, dst, clone_stmt(arena, src->items[i]));



    }



    dst->local_constants = src->local_constants;

    dst->tail = rs_clone_expr(arena, src->tail);



}







RsExpr *rs_clone_expr(RsArena *arena, const RsExpr *e) {



    if (!e) return NULL;



    RsExpr *d = rs_new_expr(arena, e->kind, e->span);



    *d = *e;



    switch (e->kind) {



    case RS_EXPR_UNARY:



        d->u.unary.operand = rs_clone_expr(arena, e->u.unary.operand);



        break;



    case RS_EXPR_BINARY:



        d->u.binary.lhs = rs_clone_expr(arena, e->u.binary.lhs);



        d->u.binary.rhs = rs_clone_expr(arena, e->u.binary.rhs);



        break;



    case RS_EXPR_CAST:



        d->u.cast.expr = rs_clone_expr(arena, e->u.cast.expr);



        break;



    case RS_EXPR_RANGE:



        d->u.range_expr.lo = rs_clone_expr(arena, e->u.range_expr.lo);



        d->u.range_expr.hi = rs_clone_expr(arena, e->u.range_expr.hi);



        break;



    case RS_EXPR_CALL:



        d->u.call.callee_expr = rs_clone_expr(arena, e->u.call.callee_expr);



        d->u.call.args = (RsExprList){0};



        for (size_t i = 0; i < e->u.call.args.count; i++)



            rs_expr_list_push(arena, &d->u.call.args, rs_clone_expr(arena, e->u.call.args.items[i]));



        break;



    case RS_EXPR_PRINTLN:



        d->u.println.args = (RsExprList){0};



        for (size_t i = 0; i < e->u.println.args.count; i++)



            rs_expr_list_push(arena, &d->u.println.args, rs_clone_expr(arena, e->u.println.args.items[i]));



        break;



    case RS_EXPR_IF:



        d->u.if_expr.cond = rs_clone_expr(arena, e->u.if_expr.cond);



        rs_clone_block(arena, &e->u.if_expr.then_blk, &d->u.if_expr.then_blk);



        if (e->u.if_expr.has_else)



            rs_clone_block(arena, &e->u.if_expr.else_blk, &d->u.if_expr.else_blk);



        break;



    case RS_EXPR_STRUCT_LIT:



        if (e->u.struct_lit.field_count > 0) {



            d->u.struct_lit.fields = (RsFieldInit *)rs_alloc(



                arena, e->u.struct_lit.field_count * sizeof(RsFieldInit));



            for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {



                d->u.struct_lit.fields[i] = e->u.struct_lit.fields[i];



                d->u.struct_lit.fields[i].value = rs_clone_expr(arena, e->u.struct_lit.fields[i].value);



            }



        }



        break;



    case RS_EXPR_FIELD:



        d->u.field.base = rs_clone_expr(arena, e->u.field.base);



        break;



    case RS_EXPR_ARRAY_LIT:



        d->u.array_lit.elems = (RsExprList){0};



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            rs_expr_list_push(arena, &d->u.array_lit.elems, rs_clone_expr(arena, e->u.array_lit.elems.items[i]));



        break;



    case RS_EXPR_ARRAY_REPEAT:



        d->u.array_repeat.val = rs_clone_expr(arena, e->u.array_repeat.val);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            d->u.vec_lit.is_repeat = true;



            d->u.vec_lit.repeat_val = rs_clone_expr(arena, e->u.vec_lit.repeat_val);



            d->u.vec_lit.repeat_count = rs_clone_expr(arena, e->u.vec_lit.repeat_count);



        } else {



            d->u.vec_lit.elems = (RsExprList){0};

            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                rs_expr_list_push(arena, &d->u.vec_lit.elems,



                                  rs_clone_expr(arena, e->u.vec_lit.elems.items[i]));



        }



        break;



    case RS_EXPR_INDEX:



        d->u.index.base = rs_clone_expr(arena, e->u.index.base);



        d->u.index.index = rs_clone_expr(arena, e->u.index.index);



        d->u.index.hi = rs_clone_expr(arena, e->u.index.hi);



        break;



    case RS_EXPR_PATH:



        if (e->u.path.is_call) {



            d->u.path.args = (RsExprList){0};



            for (size_t i = 0; i < e->u.path.args.count; i++)



                rs_expr_list_push(arena, &d->u.path.args, rs_clone_expr(arena, e->u.path.args.items[i]));



        }



        if (e->u.path.is_struct_lit && e->u.path.field_count > 0) {



            d->u.path.fields = (RsFieldInit *)rs_alloc(



                arena, e->u.path.field_count * sizeof(RsFieldInit));



            for (size_t i = 0; i < e->u.path.field_count; i++) {



                d->u.path.fields[i] = e->u.path.fields[i];



                d->u.path.fields[i].value = rs_clone_expr(arena, e->u.path.fields[i].value);



            }



        }



        break;



    case RS_EXPR_MATCH:



        d->u.match_expr.subject = rs_clone_expr(arena, e->u.match_expr.subject);



        if (e->u.match_expr.arm_count > 0) {



            d->u.match_expr.arms = (RsMatchArm *)rs_alloc(



                arena, e->u.match_expr.arm_count * sizeof(RsMatchArm));



            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



                RsMatchArm *sa = &e->u.match_expr.arms[i];



                RsMatchArm *da = &d->u.match_expr.arms[i];



                *da = *sa;



                da->guard = rs_clone_expr(arena, sa->guard);



                da->body = rs_clone_expr(arena, sa->body);



                if (sa->pat_count > 0) {



                    da->pats = (RsMatchPat *)rs_alloc(arena, sa->pat_count * sizeof(RsMatchPat));



                    for (size_t j = 0; j < sa->pat_count; j++) {



                        da->pats[j] = sa->pats[j];



                        da->pats[j].lo = rs_clone_expr(arena, sa->pats[j].lo);



                        da->pats[j].hi = rs_clone_expr(arena, sa->pats[j].hi);



                    }



                }



            }



        }



        break;



    case RS_EXPR_METHOD_CALL:



        d->u.method_call.receiver = rs_clone_expr(arena, e->u.method_call.receiver);



        d->u.method_call.args = (RsExprList){0};



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            rs_expr_list_push(arena, &d->u.method_call.args, rs_clone_expr(arena, e->u.method_call.args.items[i]));



        break;



    case RS_EXPR_TUPLE_LIT:



        d->u.tuple_lit.elems = (RsExprList){0};



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            rs_expr_list_push(arena, &d->u.tuple_lit.elems, rs_clone_expr(arena, e->u.tuple_lit.elems.items[i]));



        break;



    case RS_EXPR_TUPLE_INDEX:



        d->u.tuple_index.base = rs_clone_expr(arena, e->u.tuple_index.base);



        break;



    case RS_EXPR_AT_PATTERN:



        d->u.at_pattern.subpat = rs_clone_expr(arena, e->u.at_pattern.subpat);



        break;



    case RS_EXPR_BORROW:



        d->u.borrow.expr = rs_clone_expr(arena, e->u.borrow.expr);



        break;



    case RS_EXPR_TRY:



        d->u.try_expr.expr = rs_clone_expr(arena, e->u.try_expr.expr);



        break;



    case RS_EXPR_AWAIT:



        d->u.await_expr.expr = rs_clone_expr(arena, e->u.await_expr.expr);



        break;



    case RS_EXPR_ASSERT:



        d->u.assert_expr.cond = rs_clone_expr(arena, e->u.assert_expr.cond);



        d->u.assert_expr.msg = rs_clone_expr(arena, e->u.assert_expr.msg);



        break;



    case RS_EXPR_SIZEOF:



    case RS_EXPR_ALIGNOF:



        break;



    case RS_EXPR_OFFSETOF:



        if (e->u.offset_of.count) {



            d->u.offset_of.sels = (RsFieldSel *)rs_alloc(



                arena, e->u.offset_of.count * sizeof(RsFieldSel));



            memcpy(d->u.offset_of.sels, e->u.offset_of.sels,



                   e->u.offset_of.count * sizeof(RsFieldSel));



        }



        break;



    case RS_EXPR_SIZEOF_VAL:



    case RS_EXPR_ALIGN_VAL:



        d->u.sizeof_val.expr = rs_clone_expr(arena, e->u.sizeof_val.expr);



        break;



    default:



        break;



    }



    return d;



}







static void subst_meta(RsModule *mod, RsTypeKind *ty, int *sid,



                       RsTypeKind *ety, int *esid, size_t *len,



                       const RsTypeKind *args, const int *sids,



                       size_t argc, RsSpan span) {



    if (!ty || !sid) return;



    rs_subst_generic_type_ex(mod, ty, sid, ety, esid, len,



                             args, sids, argc, span, s_subst_elem_types,



                             s_subst_elem_sids, s_subst_arr_lens);



}







static void subst_block_types(RsModule *mod, RsBlock *b,



                              const RsTypeKind *args, const int *sids,



                              size_t argc, RsSpan span);







static void subst_path_type_name(RsModule *mod, RsExpr *e,



                                 const RsTypeKind *args, const int *sids,



                                 size_t argc, RsSpan span) {



    const char *tn = e->u.path.type_name;



    size_t tl = e->u.path.type_len;



    if (!tn || !tl) return;



    for (size_t si = 0; si < mod->struct_count; si++) {



        const RsStructDef *sd = &mod->structs[si];



        if (!rs_slice_eq(sd->name, sd->name_len, tn, tl)) continue;



        if (!sd->is_instance || sd->template_sid < 0 ||



            sd->template_arg_count == 0)



            return;



        size_t ac = sd->template_arg_count < 8 ? sd->template_arg_count : 8;



        RsTypeKind nargs[8];



        int nsids[8];



        size_t ncargs[8];



        bool changed = false;



        for (size_t k = 0; k < ac; k++) {



            nargs[k] = sd->template_args[k];



            nsids[k] = sd->template_arg_sids[k];



            ncargs[k] = sd->template_const_args[k];



            if (rs_subst_generic_type(mod, &nargs[k], &nsids[k], NULL, NULL,



                                      NULL, args, sids, argc, span))



                changed = true;



        }



        if (!changed) return;



        int nid = rs_intern_generic_struct_n(mod, sd->template_sid, nargs,



                                             nsids, ncargs, ac, span);



        if (nid >= 0) {



            e->u.path.type_name = mod->structs[nid].name;



            e->u.path.type_len = mod->structs[nid].name_len;



        }



        return;



    }



    for (size_t ei = 0; ei < mod->enum_count; ei++) {



        const RsEnumDef *ed = &mod->enums[ei];



        if (!rs_slice_eq(ed->name, ed->name_len, tn, tl)) continue;



        if (!ed->is_instance || ed->template_eid < 0 ||



            ed->template_arg_count == 0)



            return;



        size_t ac = ed->template_arg_count < 8 ? ed->template_arg_count : 8;



        RsTypeKind nargs[8];



        int nsids[8];



        bool changed = false;



        for (size_t k = 0; k < ac; k++) {



            nargs[k] = ed->template_args[k];



            nsids[k] = ed->template_arg_sids[k];



            if (rs_subst_generic_type(mod, &nargs[k], &nsids[k], NULL, NULL,



                                      NULL, args, sids, argc, span))



                changed = true;



        }



        if (!changed) return;



        int nid = rs_intern_generic_enum_n(mod, ed->template_eid, nargs,



                                           nsids, ac, span);



        if (nid >= 0) {



            e->u.path.type_name = mod->enums[nid].name;



            e->u.path.type_len = mod->enums[nid].name_len;



        }



        return;



    }



}







static void subst_expr_types(RsModule *mod, RsExpr *e,



                             const RsTypeKind *args, const int *sids,



                             size_t argc, RsSpan span) {



    if (!e) return;
    if (e->kind == RS_EXPR_INT && e->const_param_index > 0 &&
        e->const_param_index <= 8)
        e->u.int_lit.val = s_mono_const_args[e->const_param_index - 1];
    if (e->array_len_param1 > 0 && e->array_len_param1 <= 8) {
        size_t clen = s_mono_const_args[e->array_len_param1 - 1];
        e->array_len = clen;
        if (e->explicit_type_count > 0 &&
            e->explicit_types[0] == RS_TY_ARRAY)
            e->explicit_array_lens[0] = clen;
    }



    subst_meta(mod, &e->type, &e->struct_id, &e->elem_type,



               &e->elem_struct_id, &e->array_len, args, sids, argc, span);



    for (size_t i = 0; i < e->explicit_type_count && i < 8; i++)
        subst_meta(mod, &e->explicit_types[i], &e->explicit_sids[i],
                   &e->explicit_elem_types[i], &e->explicit_elem_sids[i],
                   &e->explicit_array_lens[i], args, sids, argc, span);



    switch (e->kind) {



    case RS_EXPR_UNARY:



        subst_expr_types(mod, e->u.unary.operand, args, sids, argc, span);



        break;



    case RS_EXPR_BINARY:



        subst_expr_types(mod, e->u.binary.lhs, args, sids, argc, span);



        subst_expr_types(mod, e->u.binary.rhs, args, sids, argc, span);



        break;



    case RS_EXPR_CAST:



        subst_expr_types(mod, e->u.cast.expr, args, sids, argc, span);



        subst_meta(mod, &e->u.cast.target, &e->u.cast.target_struct_id,



                   NULL, NULL, NULL, args, sids, argc, span);



        break;



    case RS_EXPR_RANGE:



        subst_expr_types(mod, e->u.range_expr.lo, args, sids, argc, span);



        subst_expr_types(mod, e->u.range_expr.hi, args, sids, argc, span);



        break;



    case RS_EXPR_CALL:



        subst_expr_types(mod, e->u.call.callee_expr, args, sids, argc, span);



        for (size_t i = 0; i < e->u.call.args.count; i++)



            subst_expr_types(mod, e->u.call.args.items[i], args, sids, argc, span);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            subst_expr_types(mod, e->u.println.args.items[i], args, sids, argc, span);



        break;



    case RS_EXPR_IF:



        subst_expr_types(mod, e->u.if_expr.cond, args, sids, argc, span);



        subst_block_types(mod, &e->u.if_expr.then_blk, args, sids, argc, span);



        if (e->u.if_expr.has_else)



            subst_block_types(mod, &e->u.if_expr.else_blk, args, sids, argc, span);



        break;



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            subst_expr_types(mod, e->u.struct_lit.fields[i].value,



                             args, sids, argc, span);



        break;



    case RS_EXPR_FIELD:



        subst_expr_types(mod, e->u.field.base, args, sids, argc, span);



        break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            subst_expr_types(mod, e->u.array_lit.elems.items[i], args, sids, argc, span);



        break;



    case RS_EXPR_ARRAY_REPEAT:



        subst_expr_types(mod, e->u.array_repeat.val, args, sids, argc, span);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            subst_expr_types(mod, e->u.vec_lit.repeat_val, args, sids, argc, span);



            subst_expr_types(mod, e->u.vec_lit.repeat_count, args, sids, argc, span);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                subst_expr_types(mod, e->u.vec_lit.elems.items[i], args, sids, argc, span);



        }



        break;



    case RS_EXPR_INDEX:



        subst_expr_types(mod, e->u.index.base, args, sids, argc, span);



        subst_expr_types(mod, e->u.index.index, args, sids, argc, span);



        subst_expr_types(mod, e->u.index.hi, args, sids, argc, span);



        break;



    case RS_EXPR_PATH:



        subst_path_type_name(mod, e, args, sids, argc, span);



        if (e->qual_trait_name)



            rs_subst_generic_type(mod, &e->qual_self_type, &e->qual_self_sid,



                                  NULL, NULL, NULL, args, sids, argc, span);



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                subst_expr_types(mod, e->u.path.args.items[i], args, sids, argc, span);



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                subst_expr_types(mod, e->u.path.fields[i].value, args, sids, argc, span);



        break;



    case RS_EXPR_MATCH:



        subst_expr_types(mod, e->u.match_expr.subject, args, sids, argc, span);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            RsMatchArm *arm = &e->u.match_expr.arms[i];



            for (size_t j = 0; j < arm->pat_count; j++) {



                if (arm->pats[j].lo)



                    subst_expr_types(mod, arm->pats[j].lo, args, sids, argc, span);



                if (arm->pats[j].hi)



                    subst_expr_types(mod, arm->pats[j].hi, args, sids, argc, span);



            }



            subst_expr_types(mod, arm->guard, args, sids, argc, span);



            subst_expr_types(mod, arm->body, args, sids, argc, span);



        }



        break;



    case RS_EXPR_METHOD_CALL:



        subst_expr_types(mod, e->u.method_call.receiver, args, sids, argc, span);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            subst_expr_types(mod, e->u.method_call.args.items[i], args, sids, argc, span);



        break;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            subst_expr_types(mod, e->u.tuple_lit.elems.items[i], args, sids, argc, span);



        break;



    case RS_EXPR_TUPLE_INDEX:



        subst_expr_types(mod, e->u.tuple_index.base, args, sids, argc, span);



        break;



    case RS_EXPR_BORROW:



        subst_expr_types(mod, e->u.borrow.expr, args, sids, argc, span);



        break;



    case RS_EXPR_TRY:



        subst_expr_types(mod, e->u.try_expr.expr, args, sids, argc, span);



        break;



    case RS_EXPR_AWAIT:



        subst_expr_types(mod, e->u.await_expr.expr, args, sids, argc, span);



        break;



    case RS_EXPR_ASSERT:



        subst_expr_types(mod, e->u.assert_expr.cond, args, sids, argc, span);



        subst_expr_types(mod, e->u.assert_expr.msg, args, sids, argc, span);



        break;



    case RS_EXPR_SIZEOF:



    case RS_EXPR_ALIGNOF:



    case RS_EXPR_OFFSETOF:



        if (e->array_len_param1 > 0 && e->array_len_param1 - 1 < 8) {



            e->array_len = s_mono_const_args[e->array_len_param1 - 1];



        }



        subst_meta(mod, &e->elem_type, &e->struct_id, &e->u.sizeof_elem,



                   &e->elem_struct_id, &e->array_len, args, sids, argc, span);



        break;



    case RS_EXPR_SIZEOF_VAL:



    case RS_EXPR_ALIGN_VAL:



        subst_expr_types(mod, e->u.sizeof_val.expr, args, sids, argc, span);



        break;



    case RS_EXPR_DEFAULT:



        subst_meta(mod, &e->type, &e->struct_id, &e->elem_type,



                   &e->elem_struct_id, &e->array_len, args, sids, argc, span);



        break;



    case RS_EXPR_AT_PATTERN:



        subst_expr_types(mod, e->u.at_pattern.subpat, args, sids, argc, span);



        break;



    default:



        break;



    }



}







static void subst_stmt_types(RsModule *mod, RsStmt *s,



                             const RsTypeKind *args, const int *sids,



                             size_t argc, RsSpan span) {



    if (!s) return;



    switch (s->kind) {



    case RS_STMT_LET:



        subst_meta(mod, &s->u.let_s.type, &s->u.let_s.struct_id,



                   &s->u.let_s.elem_type, &s->u.let_s.elem_struct_id,



                   &s->u.let_s.array_len, args, sids, argc, span);



        subst_expr_types(mod, s->u.let_s.init, args, sids, argc, span);



        break;



    case RS_STMT_ASSIGN:



        subst_expr_types(mod, s->u.assign_s.value, args, sids, argc, span);



        subst_expr_types(mod, s->u.assign_s.target, args, sids, argc, span);



        subst_expr_types(mod, s->u.assign_s.deref_target, args, sids, argc, span);



        subst_expr_types(mod, s->u.assign_s.index, args, sids, argc, span);



        break;



    case RS_STMT_EXPR:



        subst_expr_types(mod, s->u.expr, args, sids, argc, span);



        break;



    case RS_STMT_RETURN:



        subst_expr_types(mod, s->u.ret_expr, args, sids, argc, span);



        break;



    case RS_STMT_IF:



        subst_expr_types(mod, s->u.if_s.cond, args, sids, argc, span);



        subst_block_types(mod, &s->u.if_s.then_blk, args, sids, argc, span);



        if (s->u.if_s.has_else)



            subst_block_types(mod, &s->u.if_s.else_blk, args, sids, argc, span);



        break;



    case RS_STMT_WHILE:



        subst_expr_types(mod, s->u.while_s.cond, args, sids, argc, span);



        subst_block_types(mod, &s->u.while_s.body, args, sids, argc, span);



        break;



    case RS_STMT_FOR:



        subst_expr_types(mod, s->u.for_s.start, args, sids, argc, span);



        subst_expr_types(mod, s->u.for_s.end, args, sids, argc, span);



        subst_block_types(mod, &s->u.for_s.body, args, sids, argc, span);



        break;



    case RS_STMT_LOOP:



        subst_block_types(mod, &s->u.loop_s.body, args, sids, argc, span);



        break;



    case RS_STMT_BLOCK:



        subst_block_types(mod, &s->u.block_s, args, sids, argc, span);



        break;



    case RS_STMT_BREAK:



        subst_expr_types(mod, s->u.ret_expr, args, sids, argc, span);



        break;



    default:



        break;



    }



}







static void subst_block_types(RsModule *mod, RsBlock *b,



                              const RsTypeKind *args, const int *sids,



                              size_t argc, RsSpan span) {



    if (!b) return;



    for (size_t i = 0; i < b->count; i++)



        subst_stmt_types(mod, b->items[i], args, sids, argc, span);



    subst_expr_types(mod, b->tail, args, sids, argc, span);



}







static void mono_push_pat_sym(RsMonoCtx *ctx, const char *name, size_t len,



                              RsTypeKind ty, int sid, bool is_ref, bool is_mut) {



    if (!name || (len == 1 && name[0] == '_') || ctx->sym_count >= 256) return;



    if (is_ref) {



        int pid = rs_intern_ptr(ctx->mod, ty, sid, is_mut);



        ty = RS_TY_PTR;



        sid = pid;



    }



    ctx->syms[ctx->sym_count++] = (RsMonoSym){ name, len, ty, sid, NULL, 0, RS_TY_INFER, -1, 0, 0 };



}







static void mono_bind_pattern(RsMonoCtx *ctx, const RsMatchPat *pat,



                              RsTypeKind ty, int sid,



                              bool subject_ref, bool subject_mut) {



    if (!pat || pat->is_wildcard || !pat->lo) return;



    const RsExpr *lo = pat->lo;



    bool is_ref = pat->bind_ref || subject_ref;



    bool is_mut = pat->bind_mut || subject_mut;



    if (lo->kind == RS_EXPR_VAR) {



        mono_push_pat_sym(ctx, lo->u.var.name, lo->u.var.len,



                          ty, sid, is_ref || lo->binding_ref,



                          is_mut || lo->binding_mut);



        return;



    }



    if (lo->kind == RS_EXPR_AT_PATTERN) {



        mono_push_pat_sym(ctx, lo->u.at_pattern.name, lo->u.at_pattern.name_len,



                          ty, sid, is_ref, is_mut || lo->u.at_pattern.is_mut);



        RsMatchPat sub = *pat;



        sub.lo = lo->u.at_pattern.subpat;



        sub.bind_name = NULL;



        sub.bind_len = 0;



        sub.bind_ref = false;



        sub.bind_mut = false;



        mono_bind_pattern(ctx, &sub, ty, sid, subject_ref, subject_mut);



        return;



    }



    if (lo->kind == RS_EXPR_PATH && ty == RS_TY_ENUM && sid >= 0 &&



        (size_t)sid < ctx->mod->enum_count) {



        const RsEnumDef *ed = &ctx->mod->enums[sid];



        int vid = rs_find_enum_variant(ed, lo->u.path.member,



                                       lo->u.path.member_len);



        if (vid < 0) return;



        const RsEnumVariant *ev = &ed->variants[vid];



        if (!ev->has_payload) return;



        RsTypeKind pty = ev->payload_type;



        int psid = ev->payload_struct_id;



        if (pat->bind_name) {



            mono_push_pat_sym(ctx, pat->bind_name, pat->bind_len,



                              pty, psid, is_ref, is_mut);



            return;



        }



        if (ev->is_struct_variant || ev->field_count > 1) {



            const RsStructDef *psd = (psid >= 0 &&



                                      (size_t)psid < ctx->mod->struct_count)



                                         ? &ctx->mod->structs[psid] : NULL;



            if (!psd) return;



            if (lo->u.path.is_struct_lit) {



                for (size_t fi = 0; fi < lo->u.path.field_count; fi++) {



                    const RsFieldInit *f = &lo->u.path.fields[fi];



                    for (size_t k = 0; k < psd->field_count; k++) {



                        if (rs_slice_eq(psd->fields[k].name, psd->fields[k].name_len, f->name, f->name_len)) {



                            if (f->value && f->value->kind == RS_EXPR_VAR)



                                mono_push_pat_sym(ctx, f->value->u.var.name,



                                                  f->value->u.var.len,



                                                  psd->fields[k].type,



                                                  psd->fields[k].struct_id,



                                                  is_ref || f->value->binding_ref,



                                                  is_mut || f->value->binding_mut);



                            break;



                        }



                    }



                }



            } else if (lo->u.path.is_call) {



                for (size_t ai = 0; ai < lo->u.path.args.count &&



                                   ai < psd->field_count; ai++) {



                    const RsExpr *el = lo->u.path.args.items[ai];



                    if (el && el->kind == RS_EXPR_VAR)



                        mono_push_pat_sym(ctx, el->u.var.name, el->u.var.len,



                                          psd->fields[ai].type,



                                          psd->fields[ai].struct_id,



                                          is_ref || el->binding_ref,



                                          is_mut || el->binding_mut);



                }



            }



        } else if (lo->u.path.is_call && lo->u.path.args.count == 1) {



            const RsExpr *el = lo->u.path.args.items[0];



            if (el && el->kind == RS_EXPR_VAR)



                mono_push_pat_sym(ctx, el->u.var.name, el->u.var.len,



                                  pty, psid, is_ref || el->binding_ref,



                                  is_mut || el->binding_mut);



        }



        return;



    }



    if (lo->kind == RS_EXPR_TUPLE_LIT && ty == RS_TY_TUPLE &&



        sid >= 0 && (size_t)sid < ctx->mod->tuple_count) {



        const RsTupleDef *td = &ctx->mod->tuples[sid];



        for (size_t i = 0; i < lo->u.tuple_lit.elems.count && i < td->count; i++) {



            const RsExpr *el = lo->u.tuple_lit.elems.items[i];



            if (el && el->kind == RS_EXPR_VAR)



                mono_push_pat_sym(ctx, el->u.var.name, el->u.var.len,



                                  td->types[i], td->struct_ids[i], is_ref,



                                  is_mut);



        }



        return;



    }



}







static RsTypeKind infer_arg_type(const RsMonoCtx *ctx, const RsExpr *e, int *out_sid);







static RsTypeKind infer_closure_return(const RsMonoCtx *ctx, const RsExpr *arg,



                                       RsTypeKind item_ty, int item_sid,



                                       int *out_sid) {



    if (out_sid) *out_sid = -1;



    if (!arg || arg->kind != RS_EXPR_VAR) return RS_TY_UNKNOWN;



    const RsFn *cf = NULL;



    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {



        const RsFn *f = &ctx->mod->fns[fi];



        if (rs_slice_eq(f->name, f->name_len, arg->u.var.name, arg->u.var.len)) {



            cf = f;



            break;



        }



    }



    if (!cf || !cf->body.tail) return RS_TY_UNKNOWN;



    RsMonoCtx tc = *ctx;



    size_t call_arity = cf->param_count >= cf->closure_cap_count



                            ? cf->param_count - cf->closure_cap_count : 0;



    for (size_t i = 0; i < cf->param_count && tc.sym_count < 256; i++) {



        RsTypeKind pt = cf->params[i].type;



        int psid = cf->params[i].struct_id;



        if (i < call_arity && (i == 0 || rs_type_is_unresolved(pt))) {



            pt = item_ty;



            psid = item_sid;



        } else if (rs_type_is_unresolved(pt) ||
                   (((pt == RS_TY_STRUCT || pt == RS_TY_ENUM ||
                      pt == RS_TY_PTR || pt == RS_TY_SLICE ||
                      pt == RS_TY_TUPLE || pt == RS_TY_DYN)) && psid < 0)) {
            const char *nm = cf->params[i].name;
            size_t nl = cf->params[i].name_len;
            if (nl >= 10 && memcmp(nm, "__cf_cap_", 9) == 0) {
                size_t sp = 10;
                while (sp < nl && nm[sp] >= '0' && nm[sp] <= '9') sp++;
                if (sp < nl && nm[sp] == '_') { nm += sp + 1; nl -= sp + 1; }
            }
            for (size_t si = tc.sym_count; si > 0; si--) {
                if (rs_slice_eq(tc.syms[si - 1].name, tc.syms[si - 1].len, nm, nl) &&
                    !rs_type_is_unresolved(tc.syms[si - 1].type)) {
                    pt = tc.syms[si - 1].type;
                    psid = tc.syms[si - 1].struct_id;
                    break;
                }
            }
            if (rs_type_is_unresolved(pt)) {
                for (size_t si = ctx->sym_count; si > 0; si--) {
                    if (rs_slice_eq(ctx->syms[si - 1].name, ctx->syms[si - 1].len, nm, nl) &&
                        !rs_type_is_unresolved(ctx->syms[si - 1].type)) {
                        pt = ctx->syms[si - 1].type;
                        psid = ctx->syms[si - 1].struct_id;
                        break;
                    }
                }
            }
        }



        tc.syms[tc.sym_count++] = (RsMonoSym){



            cf->params[i].name, cf->params[i].name_len, pt, psid, NULL, 0, RS_TY_INFER, -1, 0, 0



        };



    }



    const RsExpr *tail = cf->body.tail;
    for (int hop9 = 0; hop9 < 8 && tail && tail->kind == RS_EXPR_VAR; hop9++) {
        const char *vn = tail->u.var.name;
        size_t vl = tail->u.var.len;
        const RsExpr *found = NULL;
        for (size_t bi = cf->body.count; bi > 0; bi--) {
            const RsStmt *st = cf->body.items[bi - 1];
            if (!st) continue;
            if (st->kind == RS_STMT_LET &&
                rs_slice_eq(st->u.let_s.name, st->u.let_s.name_len, vn, vl)) {
                found = st->u.let_s.init;
                break;
            }
            if (st->kind == RS_STMT_ASSIGN &&
                rs_slice_eq(st->u.assign_s.name, st->u.assign_s.name_len, vn, vl) &&
                !st->u.assign_s.target) {
                found = st->u.assign_s.value;
                break;
            }
        }
        if (!found) break;
        tail = found;
    }
    return infer_arg_type(&tc, tail, out_sid);



}







static bool mono_unify_type_param(RsModule *mod, RsTypeKind pty, int psid,
                                  RsTypeKind aty, int asid,
                                  RsTypeKind *tp_types, int *tp_sids,
                                  size_t tp_count, int depth);

/* Build the concrete enum instance for a variant constructor such as



 * `Some(&x)` or `Ok(value)` when the enum is still a template. */



static int infer_enum_variant_instance(const RsMonoCtx *ctx, int teid,
                                       const char *vname, size_t vlen,
                                       const RsExprList *args, RsSpan span) {
    if (teid < 0 || (size_t)teid >= ctx->mod->enum_count) return -1;
    const RsEnumDef *ted = &ctx->mod->enums[teid];
    if (ted->type_param_count == 0 || ted->is_instance ||
        !args || args->count < 1)
        return -1;
    int vid = rs_find_enum_variant(ted, vname, vlen);
    if (vid < 0 || !ted->variants[vid].has_payload)
        return -1;
    RsTypeKind targs[8];
    int tsids[8];
    size_t ntps = ted->type_param_count;
    if (ntps > 8) return -1;
    for (size_t k = 0; k < ntps; k++) {
        targs[k] = RS_TY_UNKNOWN;
        tsids[k] = -1;
        if (ted->type_params[k].is_const) targs[k] = RS_TY_USIZE;
    }
    const RsEnumVariant *ev0 = &ted->variants[vid];
    if (ev0->fields && ev0->field_count > 0) {
        size_t nf = ev0->field_count < args->count ? ev0->field_count : args->count;
        for (size_t fi = 0; fi < nf; fi++) {
            ted = &ctx->mod->enums[teid];
            ev0 = &ted->variants[vid];
            const RsStructField *pf = &ev0->fields[fi];
            int asid = -1;
            RsTypeKind at = infer_arg_type(ctx, args->items[fi], &asid);
            if (rs_type_is_unresolved(at)) continue;
            if (pf->type_param) {
                for (size_t k = 0; k < ntps; k++)
                    if (!ted->type_params[k].is_const &&
                        rs_slice_eq(ted->type_params[k].name, ted->type_params[k].len,
                                    pf->type_param, pf->type_param_len) &&
                        rs_type_is_unresolved(targs[k])) {
                        targs[k] = at;
                        tsids[k] = asid;
                    }
            }
            mono_unify_type_param(ctx->mod, pf->type, pf->struct_id,
                                  at, asid, targs, tsids, ntps, 0);
        }
    } else {
        int asid = -1;
        RsTypeKind at = infer_arg_type(ctx, args->items[0], &asid);
        if (rs_type_is_unresolved(at)) return -1;
        ted = &ctx->mod->enums[teid];
        ev0 = &ted->variants[vid];
        if (ev0->payload_type_param && ev0->payload_type_param_len > 0) {
            for (size_t k = 0; k < ntps; k++)
                if (!ted->type_params[k].is_const &&
                    rs_slice_eq(ted->type_params[k].name, ted->type_params[k].len,
                                ev0->payload_type_param, ev0->payload_type_param_len) &&
                    rs_type_is_unresolved(targs[k])) {
                    targs[k] = at;
                    tsids[k] = asid;
                }
        }
        mono_unify_type_param(ctx->mod, ev0->payload_type, ev0->payload_struct_id,
                              at, asid, targs, tsids, ntps, 0);
    }
    ted = &ctx->mod->enums[teid];
    for (size_t k = 0; k < ntps; k++) {
        if (ted->type_params[k].is_const) continue;
        if (rs_type_is_unresolved(targs[k])) return -1;
        if (targs[k] == RS_TY_ENUM && tsids[k] >= 0 &&
            (size_t)tsids[k] < ctx->mod->enum_count &&
            ctx->mod->enums[tsids[k]].type_param_count > 0 &&
            !ctx->mod->enums[tsids[k]].is_instance)
            return -1;
        if (targs[k] == RS_TY_STRUCT && tsids[k] >= 0 &&
            (size_t)tsids[k] < ctx->mod->struct_count &&
            ctx->mod->structs[tsids[k]].type_param_count > 0 &&
            !ctx->mod->structs[tsids[k]].is_instance)
            return -1;
    }
    return rs_intern_generic_enum_n(ctx->mod, teid, targs, tsids,
                                    ted->type_param_count, span);
}

static bool mono_type_is_bare_template(const RsModule *mod, RsTypeKind ty, int sid) {
    if (!mod || sid < 0) return false;
    if (ty == RS_TY_STRUCT && (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        return sd->type_param_count > 0 && !sd->is_instance;
    }
    if (ty == RS_TY_ENUM && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        return ed->type_param_count > 0 && !ed->is_instance;
    }
    return false;
}

static RsTypeKind infer_arg_type(const RsMonoCtx *ctx, const RsExpr *e, int *out_sid) {



    if (out_sid) *out_sid = -1;



    if (!e) return RS_TY_UNKNOWN;



    /* Arrays carry their length outside RsTypeKind, which generic



     * instantiation cannot currently represent. Leave the parameter unknown



     * and let check-time parameter refinement use the concrete array type. */



    if (e->kind == RS_EXPR_ARRAY_LIT || e->kind == RS_EXPR_ARRAY_REPEAT)



        return rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN,



                               "array generic argument");



    /* format!(...) has parse-time VOID type but yields String;
     * handle it before the resolved-type early return below. */
    if (e->kind == RS_EXPR_PRINTLN && e->u.println.is_format) {

        int ssid = rs_find_struct(ctx->mod, "String", 6);

        if (ssid >= 0) {

            if (out_sid) *out_sid = ssid;

            return RS_TY_STRUCT;

        }

    }
    if (!rs_type_is_unresolved(e->type) &&



        !((e->type == RS_TY_STRUCT || e->type == RS_TY_ENUM ||



           e->type == RS_TY_PTR || e->type == RS_TY_SLICE ||



           e->type == RS_TY_TUPLE || e->type == RS_TY_DYN) &&



          e->struct_id < 0)) {



        if (out_sid) *out_sid = e->struct_id;



        return e->type;



    }




    switch (e->kind) {



    case RS_EXPR_INT: return e->u.int_lit.suffix ? e->u.int_lit.suffix : RS_TY_I64;



    case RS_EXPR_FLOAT: return e->u.float_lit.suffix ? e->u.float_lit.suffix : RS_TY_F64;



    case RS_EXPR_BOOL: return RS_TY_BOOL;



    case RS_EXPR_STR:



        if (out_sid) *out_sid = rs_intern_str_slice(ctx->mod, false);



        return RS_TY_SLICE;



    case RS_EXPR_BSTR:



        if (out_sid) *out_sid = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);



        return RS_TY_SLICE;



    case RS_EXPR_CAST: return e->u.cast.target;

    case RS_EXPR_PRINTLN: {

        /* format!(...) yields a String; print!/println! yield (). */
        if (e->u.println.is_format) {

            int ssid = rs_find_struct(ctx->mod, "String", 6);

            if (ssid >= 0) {

                if (out_sid) *out_sid = ssid;

                return RS_TY_STRUCT;

            }

        }

        return RS_TY_VOID;

    }

    case RS_EXPR_TUPLE_LIT: {

        /* Infer the tuple type from element types so generic
         * parameters unify against tuple arguments (e.g.
         * get_third((1, 2, 3)) with param (T, T, T)). */
        RsTypeKind etys[16];

        int esids[16];

        size_t ecnt = e->u.tuple_lit.elems.count;

        if (ecnt > 16) return RS_TY_UNKNOWN;

        for (size_t ei = 0; ei < ecnt; ei++) {

            esids[ei] = -1;

            etys[ei] = infer_arg_type(ctx, e->u.tuple_lit.elems.items[ei],
                                      &esids[ei]);

            if (rs_type_is_unresolved(etys[ei])) return RS_TY_UNKNOWN;

        }

        if (out_sid)
            *out_sid = rs_intern_tuple(ctx->mod, etys, esids, ecnt);

        return RS_TY_TUPLE;

    }



    case RS_EXPR_TRY: {



        int isid = -1;



        RsTypeKind ity = infer_arg_type(ctx, e->u.try_expr.expr, &isid);



        if (ity == RS_TY_ENUM && isid >= 0 && (size_t)isid < ctx->mod->enum_count) {



            const RsEnumDef *ed = &ctx->mod->enums[isid];



            int v = rs_find_enum_variant(ed, "Some", 4);



            if (v < 0) v = rs_find_enum_variant(ed, "Ok", 2);



            if (v >= 0 && ed->variants[v].has_payload) {



                if (out_sid) *out_sid = ed->variants[v].payload_struct_id;



                return ed->variants[v].payload_type;



            }



        }



        if (out_sid) *out_sid = isid;



        return ity;



    }



    case RS_EXPR_UNARY: {



        int isid = -1;



        RsTypeKind ity = infer_arg_type(ctx, e->u.unary.operand, &isid);



        if (e->u.unary.op == RS_UN_DEREF && ity == RS_TY_PTR &&



            isid >= 0 && (size_t)isid < ctx->mod->ptr_count) {



            if (out_sid) *out_sid = ctx->mod->ptrs[isid].elem_struct_id;



            return ctx->mod->ptrs[isid].elem_type;



        }



        if (out_sid) *out_sid = isid;



        return ity;



    }



    case RS_EXPR_BINARY: {



        int lsid = -1, rsid = -1;



        RsTypeKind lty = infer_arg_type(ctx, e->u.binary.lhs, &lsid);



        if (e->u.binary.op == RS_BIN_EQ || e->u.binary.op == RS_BIN_NEQ ||



            e->u.binary.op == RS_BIN_LT || e->u.binary.op == RS_BIN_LE ||



            e->u.binary.op == RS_BIN_GT || e->u.binary.op == RS_BIN_GE ||



            e->u.binary.op == RS_BIN_AND || e->u.binary.op == RS_BIN_OR) {



            if (out_sid) *out_sid = -1;



            return RS_TY_BOOL;



        }



        if (!rs_type_is_unresolved(lty)) {



            if (out_sid) *out_sid = lsid;



            return lty;



        }



        RsTypeKind rty = infer_arg_type(ctx, e->u.binary.rhs, &rsid);



        if (out_sid) *out_sid = rsid;



        return rty;



    }



    case RS_EXPR_IF: {



        const RsExpr *tail = e->u.if_expr.then_blk.tail;



        if (!tail && e->u.if_expr.has_else) tail = e->u.if_expr.else_blk.tail;



        return tail ? infer_arg_type(ctx, tail, out_sid) : RS_TY_VOID;



    }



    case RS_EXPR_MATCH: {



        for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {



            const RsExpr *body = e->u.match_expr.arms[ai].body;



            if (!body) continue;



            int asid = -1;



            RsTypeKind aty = infer_arg_type(ctx, body, &asid);



            if (!rs_type_is_unresolved(aty) && aty != RS_TY_VOID) {



                if (out_sid) *out_sid = asid;



                return aty;



            }



        }



        int ssid = -1;



        RsTypeKind sty = infer_arg_type(ctx, e->u.match_expr.subject, &ssid);



        if (sty == RS_TY_ENUM && ssid >= 0 &&



            (size_t)ssid < ctx->mod->enum_count) {



            const RsEnumDef *ed = &ctx->mod->enums[ssid];



            int sv = rs_find_enum_variant(ed, "Some", 4);



            if (sv < 0) sv = rs_find_enum_variant(ed, "Ok", 2);



            if (sv >= 0 && ed->variants[sv].has_payload &&



                !rs_type_is_unresolved(ed->variants[sv].payload_type) &&



                ed->variants[sv].payload_type != RS_TY_VOID) {



                if (out_sid) *out_sid = ed->variants[sv].payload_struct_id;



                return ed->variants[sv].payload_type;



            }



        }



        if (sty == RS_TY_STRUCT && ssid >= 0 &&



            (size_t)ssid < ctx->mod->struct_count) {



            const RsStructDef *sd = &ctx->mod->structs[ssid];



            for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {



                const RsMatchArm *arm = &e->u.match_expr.arms[ai];



                if (!arm->body || arm->body->kind != RS_EXPR_VAR) continue;



                const char *vn = arm->body->u.var.name;



                size_t vl = arm->body->u.var.len;



                for (size_t pi = 0; pi < arm->pat_count; pi++) {



                    const RsExpr *lo = arm->pats[pi].lo;



                    if (!lo) continue;



                    const RsFieldInit *fields = NULL;



                    size_t fc = 0;



                    if (lo->kind == RS_EXPR_STRUCT_LIT) {



                        fields = lo->u.struct_lit.fields;



                        fc = lo->u.struct_lit.field_count;



                    } else if (lo->kind == RS_EXPR_PATH &&



                               lo->u.path.is_struct_lit) {



                        fields = lo->u.path.fields;



                        fc = lo->u.path.field_count;



                    }



                    for (size_t fi = 0; fi < fc; fi++) {



                        if (!rs_slice_eq(fields[fi].name, fields[fi].name_len, vn, vl))



                            continue;



                        for (size_t si = 0; si < sd->field_count; si++) {



                            if (rs_slice_eq(sd->fields[si].name, sd->fields[si].name_len, vn, vl)) {



                                if (out_sid) *out_sid = sd->fields[si].struct_id;



                                return sd->fields[si].type;



                            }



                        }



                    }



                }



            }



        }



        return RS_TY_UNKNOWN;



    }



    case RS_EXPR_CALL: {



        int fi = find_fn_idx(ctx->mod, e->u.call.name, e->u.call.name_len);



        if (fi >= 0 && !rs_type_is_unresolved(ctx->mod->fns[fi].ret_type)) {



            if (out_sid) *out_sid = ctx->mod->fns[fi].ret_struct_id;



            return ctx->mod->fns[fi].ret_type;



        }



        const char *cn = e->u.call.name;



        size_t cl = e->u.call.name_len;



        int teid = -1;



        if (cn && ((RS_STR_EQ(cn, cl, "Some")) ||



                   (RS_STR_EQ(cn, cl, "None"))))



            teid = rs_find_enum(ctx->mod, "Option", 6);



        else if (cn && ((RS_STR_EQ(cn, cl, "Ok")) ||



                        (RS_STR_EQ(cn, cl, "Err"))))



            teid = rs_find_enum(ctx->mod, "Result", 6);



        if (teid >= 0) {



            int vinst = infer_enum_variant_instance(ctx, teid, cn, cl,



                                                    &e->u.call.args, e->span);



            if (vinst >= 0) {



                if (out_sid) *out_sid = vinst;



                return RS_TY_ENUM;



            }



        }



        if (e->u.call.callee_expr) {



            int psid = -1;



            RsTypeKind pty = infer_arg_type(ctx, e->u.call.callee_expr, &psid);



            if (pty == RS_TY_PTR && psid >= 0 &&



                (size_t)psid < ctx->mod->ptr_count) {



                const RsPtrDef *pd = &ctx->mod->ptrs[psid];



                if (pd->is_fn && !rs_type_is_unresolved(pd->fn_ret_type)) {



                    if (out_sid) *out_sid = pd->fn_ret_sid;



                    return pd->fn_ret_type;



                }



            }



        }



        return RS_TY_UNKNOWN;



    }



    case RS_EXPR_VAR:



        for (size_t i = ctx->sym_count; i > 0; i--) {



            if (rs_slice_eq(ctx->syms[i - 1].name, ctx->syms[i - 1].len, e->u.var.name, e->u.var.len)) {



                if (out_sid) *out_sid = ctx->syms[i - 1].struct_id;



                return ctx->syms[i - 1].type;



            }



        }



        {



            int fi = find_fn_idx(ctx->mod, e->u.var.name, e->u.var.len);



            if (fi >= 0) {



                int fpid = mono_fn_ptr_type(ctx->mod, &ctx->mod->fns[fi]);



                if (fpid >= 0) {



                    if (out_sid) *out_sid = fpid;



                    return RS_TY_PTR;



                }



            }



        }



        for (size_t i = 0; i < ctx->mod->struct_count; i++) {



            const RsStructDef *sd = &ctx->mod->structs[i];



            bool match = (rs_slice_eq(sd->name, sd->name_len, e->u.var.name, e->u.var.len)) ||



                         (sd->name_len > e->u.var.len + 2 &&



                          sd->name[sd->name_len - e->u.var.len - 2] == '_' &&



                          sd->name[sd->name_len - e->u.var.len - 1] == '_' &&



                          memcmp(sd->name + sd->name_len - e->u.var.len,



                                 e->u.var.name, e->u.var.len) == 0);



            if (match) {



                if (out_sid) *out_sid = (int)i;



                return RS_TY_STRUCT;



            }



        }



        for (size_t i = 0; i < ctx->mod->enum_count; i++) {



            const RsEnumDef *ed = &ctx->mod->enums[i];



            bool match = (rs_slice_eq(ed->name, ed->name_len, e->u.var.name, e->u.var.len)) ||



                         (ed->name_len > e->u.var.len + 2 &&



                          ed->name[ed->name_len - e->u.var.len - 2] == '_' &&



                          ed->name[ed->name_len - e->u.var.len - 1] == '_' &&



                          memcmp(ed->name + ed->name_len - e->u.var.len,



                                 e->u.var.name, e->u.var.len) == 0);



            if (match) {



                if (out_sid) *out_sid = (int)i;



                return RS_TY_ENUM;



            }



        }



        return rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN,



                               "generic argument type not inferred");



    case RS_EXPR_STRUCT_LIT:



        if (out_sid) *out_sid = e->u.struct_lit.struct_id;



        return RS_TY_STRUCT;



    case RS_EXPR_VEC_LIT: {



        RsTypeKind ety = RS_TY_INFER;



        int esid = -1;



        if (e->u.vec_lit.is_repeat)



            ety = infer_arg_type(ctx, e->u.vec_lit.repeat_val, &esid);



        else if (e->u.vec_lit.elems.count > 0)



            ety = infer_arg_type(ctx, e->u.vec_lit.elems.items[0], &esid);



        if (!rs_type_is_unresolved(ety)) {



            int vsid = rs_find_struct(ctx->mod, "Vec", 3);



            if (vsid >= 0 && ctx->mod->structs[vsid].type_param_count == 1) {



                int inst = rs_intern_generic_struct1(ctx->mod, vsid, ety, esid,



                                                     e->span);



                if (inst >= 0) {



                    if (out_sid) *out_sid = inst;



                    return RS_TY_STRUCT;



                }



            }



        }



        break;



    }



    case RS_EXPR_TUPLE_INDEX: {



        int bsid = -1;



        RsTypeKind bty = infer_arg_type(ctx, e->u.tuple_index.base, &bsid);



        if (bty == RS_TY_PTR && bsid >= 0 &&



            (size_t)bsid < ctx->mod->ptr_count) {



            bty = ctx->mod->ptrs[bsid].elem_type;



            bsid = ctx->mod->ptrs[bsid].elem_struct_id;



        }



        if (bty == RS_TY_STRUCT && bsid >= 0 &&



            (size_t)bsid < ctx->mod->struct_count) {



            const RsStructDef *sd = &ctx->mod->structs[bsid];



            size_t idx = e->u.tuple_index.index;



            if (idx < sd->field_count) {



                if (out_sid) *out_sid = sd->fields[idx].struct_id;



                return sd->fields[idx].type;



            }



        }



        if (bty == RS_TY_TUPLE && bsid >= 0 &&



            (size_t)bsid < ctx->mod->tuple_count) {



            const RsTupleDef *td = &ctx->mod->tuples[bsid];



            size_t idx = e->u.tuple_index.index;



            if (idx < td->count) {



                if (out_sid) *out_sid = td->struct_ids[idx];



                return td->types[idx];



            }



        }



        if (out_sid) *out_sid = -1;



        return RS_TY_UNKNOWN;



    }



    case RS_EXPR_FIELD: {



        int bsid = -1;



        RsTypeKind bty = infer_arg_type(ctx, e->u.field.base, &bsid);



        if (bty == RS_TY_PTR && bsid >= 0 && (size_t)bsid < ctx->mod->ptr_count) {



            bty = ctx->mod->ptrs[bsid].elem_type;



            bsid = ctx->mod->ptrs[bsid].elem_struct_id;



        }



        if (bty == RS_TY_STRUCT && bsid >= 0 &&



            (size_t)bsid < ctx->mod->struct_count) {



            const RsStructDef *sd = &ctx->mod->structs[bsid];



            for (size_t i = 0; i < sd->field_count; i++) {



                if (rs_slice_eq(sd->fields[i].name, sd->fields[i].name_len, e->u.field.name, e->u.field.name_len)) {



                    if (out_sid) *out_sid = sd->fields[i].struct_id;



                    return sd->fields[i].type;



                }



            }



        }



        break;



    }



    case RS_EXPR_BORROW: {



        int isid = -1;



        RsTypeKind ity = infer_arg_type(ctx, e->u.borrow.expr, &isid);



        if (ity == RS_TY_SLICE || ity == RS_TY_ARRAY) {



            RsTypeKind ety = RS_TY_INFER;



            int esid = -1;



            if (ity == RS_TY_SLICE && isid >= 0 &&



                (size_t)isid < ctx->mod->slice_count) {



                ety = ctx->mod->slices[isid].elem_type;



                esid = ctx->mod->slices[isid].elem_struct_id;



            } else if (ity == RS_TY_ARRAY) {



                ety = e->u.borrow.expr->elem_type;



                esid = e->u.borrow.expr->elem_struct_id;



            }



            bool is_str9 = ity == RS_TY_SLICE && isid >= 0 &&
                           (size_t)isid < ctx->mod->slice_count &&
                           ctx->mod->slices[isid].is_str;
            int sl = is_str9
                         ? rs_intern_str_slice(ctx->mod, e->u.borrow.is_mut)
                         : rs_intern_slice(ctx->mod, ety, esid,
                                           e->u.borrow.is_mut);



            if (out_sid) *out_sid = sl;



            return RS_TY_SLICE;



        }



        int pid = rs_intern_ptr(ctx->mod, ity, isid, e->u.borrow.is_mut);



        if (out_sid) *out_sid = pid;



        return RS_TY_PTR;



    }



    case RS_EXPR_INDEX: {



        int bsid = -1;



        RsTypeKind bty = infer_arg_type(ctx, e->u.index.base, &bsid);



        if (bty == RS_TY_PTR && bsid >= 0 &&



            (size_t)bsid < ctx->mod->ptr_count) {



            bty = ctx->mod->ptrs[bsid].elem_type;



            bsid = ctx->mod->ptrs[bsid].elem_struct_id;



        }



        RsTypeKind ety = RS_TY_INFER;



        int esid = -1;



        bool is_mut = false;



        if (bty == RS_TY_SLICE && bsid >= 0 &&



            (size_t)bsid < ctx->mod->slice_count) {



            ety = ctx->mod->slices[bsid].elem_type;



            esid = ctx->mod->slices[bsid].elem_struct_id;



            is_mut = ctx->mod->slices[bsid].is_mut;



        } else if (bty == RS_TY_ARRAY) {



            ety = e->u.index.base->elem_type;



            esid = e->u.index.base->elem_struct_id;



        }



        if (e->u.index.is_range) {



            bool is_str9 = bty == RS_TY_SLICE && bsid >= 0 &&
                           (size_t)bsid < ctx->mod->slice_count &&
                           ctx->mod->slices[bsid].is_str;
            int sl = is_str9 ? rs_intern_str_slice(ctx->mod, is_mut)
                             : rs_intern_slice(ctx->mod, ety, esid, is_mut);



            if (out_sid) *out_sid = sl;



            return RS_TY_SLICE;



        }



        if (out_sid) *out_sid = esid;



        return ety;



    }



    case RS_EXPR_PATH: {
        if (!e->u.path.is_call && e->u.path.type_name && e->u.path.member &&
            e->u.path.member_len > 0) {
            char cbuf[256];
            int cn = snprintf(cbuf, sizeof(cbuf), "%.*s__%.*s",
                               (int)e->u.path.type_len, e->u.path.type_name,
                               (int)e->u.path.member_len, e->u.path.member);
            int cid = (cn > 0) ? rs_find_const(ctx->mod, cbuf, (size_t)cn) : -1;
            if (cid < 0) {
                const char *tt = e->u.path.type_name;
                size_t ttl = e->u.path.type_len;
                const char *mem = e->u.path.member;
                size_t meml = e->u.path.member_len;
                for (size_t ci = 0; ci < ctx->mod->const_count; ci++) {
                    const RsConstDef *cd = &ctx->mod->consts[ci];
                    if (cd->name_len < meml + 2 + ttl) continue;
                    if (cd->name[cd->name_len - meml - 2] != '_' ||
                        cd->name[cd->name_len - meml - 1] != '_' ||
                        memcmp(cd->name + cd->name_len - meml, mem, meml) != 0)
                        continue;
                    size_t pos = cd->name_len - meml - 2;
                    if (pos < ttl) continue;
                    if (memcmp(cd->name + pos - ttl, tt, ttl) != 0) continue;
                    if (pos != ttl &&
                        !(pos >= ttl + 2 &&
                          cd->name[pos - ttl - 2] == '_' &&
                          cd->name[pos - ttl - 1] == '_'))
                        continue;
                    cid = (int)ci;
                    break;
                }
            }
            if (cid >= 0) {
                const RsConstDef *cd = &ctx->mod->consts[cid];
                if (!rs_type_is_unresolved(cd->type)) {
                    if (out_sid) *out_sid = cd->struct_id;
                    return cd->type;
                }
            }
        }



        if (e->u.path.type_name) {



            int tsid = rs_find_struct(ctx->mod, e->u.path.type_name,



                                      e->u.path.type_len);



            if (tsid >= 0) {



                if (out_sid) *out_sid = tsid;



                return RS_TY_STRUCT;



            }



            int teid = rs_find_enum(ctx->mod, e->u.path.type_name,



                                    e->u.path.type_len);



            if (teid >= 0) {



                int vinst = infer_enum_variant_instance(



                    ctx, teid, e->u.path.member, e->u.path.member_len,



                    &e->u.path.args, e->span);



                if (vinst >= 0) {



                    if (out_sid) *out_sid = vinst;



                    return RS_TY_ENUM;



                }



                if (e->explicit_type_count > 0 &&



                    ctx->mod->enums[teid].type_param_count > 0 &&



                    !ctx->mod->enums[teid].is_instance) {



                    RsTypeKind ga9[8];



                    int gs9[8];



                    size_t gn9 = ctx->mod->enums[teid].type_param_count;



                    if (gn9 > 8) gn9 = 8;



                    for (size_t k9 = 0; k9 < gn9; k9++) {



                        ga9[k9] = k9 < e->explicit_type_count ? e->explicit_types[k9] : RS_TY_INFER;



                        gs9[k9] = k9 < e->explicit_type_count ? e->explicit_sids[k9] : -1;



                    }



                    int inst9 = rs_intern_generic_enum_n(ctx->mod, teid, ga9, gs9, gn9, e->span);



                    if (inst9 >= 0) { if (out_sid) *out_sid = inst9; return RS_TY_ENUM; }



                }



                if (out_sid) *out_sid = teid;



                return RS_TY_ENUM;



            }



        }



        if (e->u.path.is_call && e->u.path.type_name && e->u.path.member) {



            char pkey[512];



            int pkl = snprintf(pkey, sizeof(pkey), "%.*s__%.*s",



                               (int)e->u.path.type_len, e->u.path.type_name,



                               (int)e->u.path.member_len, e->u.path.member);



            int fidx = (pkl > 0 && (size_t)pkl < sizeof(pkey))



                           ? find_fn_idx(ctx->mod, pkey, (size_t)pkl) : -1;



            if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count == 0 &&



                !rs_type_is_unresolved(ctx->mod->fns[fidx].ret_type)) {



                if (out_sid) *out_sid = ctx->mod->fns[fidx].ret_struct_id;



                return ctx->mod->fns[fidx].ret_type;



            }



            if (fidx < 0 && RS_STR_EQ(e->u.path.member, e->u.path.member_len, "default")) {



                int tsid = rs_find_struct(ctx->mod, e->u.path.type_name,



                                          e->u.path.type_len);



                if (tsid >= 0) {



                    if (out_sid) *out_sid = tsid;



                    return RS_TY_STRUCT;



                }



                int teid = rs_find_enum(ctx->mod, e->u.path.type_name,



                                        e->u.path.type_len);



                if (teid >= 0) {



                    if (out_sid) *out_sid = teid;



                    return RS_TY_ENUM;



                }



            }



        }



        break;



    }



    case RS_EXPR_RANGE: {



        RsTypeKind it = RS_TY_I64;



        int isid = -1;
        int lsid = -1;



        if (e->u.range_expr.hi) {



            RsTypeKind ht = infer_arg_type(ctx, e->u.range_expr.hi, &isid);



            if (!rs_type_is_unresolved(ht)) it = ht;



        }



        if (it == RS_TY_I64 && e->u.range_expr.lo) {



            lsid = -1;



            RsTypeKind lt = infer_arg_type(ctx, e->u.range_expr.lo, &lsid);



            if (!rs_type_is_unresolved(lt)) it = lt;



        }



        int item_sid = isid >= 0 ? isid : (it == RS_TY_I64 ? lsid : -1);
        int rsid = -1;
        int rtpl = rs_find_struct(ctx->mod, "Range", 5);
        if (rtpl >= 0 && (size_t)rtpl < ctx->mod->struct_count &&
            ctx->mod->structs[rtpl].type_param_count == 1) {
            if (ctx->mod->structs[rtpl].is_instance &&
                ctx->mod->structs[rtpl].template_sid >= 0)
                rtpl = ctx->mod->structs[rtpl].template_sid;
            if (rtpl >= 0 && (size_t)rtpl < ctx->mod->struct_count)
                rsid = rs_instantiate_generic_struct(ctx->mod, rtpl, it,
                                                      item_sid, e->span);
        }
        if (rsid < 0)
            rsid = rs_intern_range_iter(ctx->mod, it, item_sid);



        if (out_sid) *out_sid = rsid;



        return RS_TY_STRUCT;



    }



    case RS_EXPR_METHOD_CALL: {



        int rsid = -1;



        RsTypeKind rty = infer_arg_type(ctx, e->u.method_call.receiver, &rsid);



        const char *mn = e->u.method_call.name;



        size_t ml = e->u.method_call.name_len;



        if (rty == RS_TY_PTR) {



            if (((RS_STR_EQ(mn, ml, "swap") ||



                             RS_STR_EQ(mn, ml, "load"))) ||



                (RS_STR_EQ(mn, ml, "get_mut")) ||



                (RS_STR_EQ(mn, ml, "cast"))) {



                if (out_sid) *out_sid = rsid;



                return rty;



            }



            if ((RS_STR_EQ(mn, ml, "store")) ||



                (RS_STR_EQ(mn, ml, "set"))) {



                if (out_sid) *out_sid = -1;



                return RS_TY_VOID;



            }



            if (RS_STR_EQ(mn, ml, "is_null")) {



                if (out_sid) *out_sid = -1;



                return RS_TY_BOOL;



            }



            if ((RS_STR_EQ(mn, ml, "addr")) ||



                (RS_STR_EQ(mn, ml, "expose_provenance"))) {



                if (out_sid) *out_sid = -1;



                return RS_TY_USIZE;



            }



            if ((RS_STR_EQ(mn, ml, "take")) ||



                (RS_STR_EQ(mn, ml, "get")) ||



                (RS_STR_EQ(mn, ml, "replace")) ||



                (RS_STR_EQ(mn, ml, "into_inner"))) {



                if (rsid >= 0 && (size_t)rsid < ctx->mod->ptr_count) {



                    if (out_sid) *out_sid = ctx->mod->ptrs[rsid].elem_struct_id;



                    return ctx->mod->ptrs[rsid].elem_type;



                }



            }



        }



        if (rty == RS_TY_PTR && rsid >= 0 && (size_t)rsid < ctx->mod->ptr_count) {



            rty = ctx->mod->ptrs[rsid].elem_type;



            rsid = ctx->mod->ptrs[rsid].elem_struct_id;



        }



        if (rty == RS_TY_ENUM && rsid >= 0 &&



            (size_t)rsid < ctx->mod->enum_count &&



            ((RS_STR_EQ(mn, ml, "take")) ||

             (RS_STR_EQ(mn, ml, "clone")) ||

             (RS_STR_EQ(mn, ml, "as_ref")) ||

             (RS_STR_EQ(mn, ml, "as_mut")) ||

             (RS_STR_EQ(mn, ml, "or_else")) ||

             (RS_STR_EQ(mn, ml, "or")) ||

             (RS_STR_EQ(mn, ml, "or_default")) ||

             (RS_STR_EQ(mn, ml, "and")) ||

             (RS_STR_EQ(mn, ml, "and_then")) ||

             (RS_STR_EQ(mn, ml, "filter")) ||

             (RS_STR_EQ(mn, ml, "inspect")) ||

             (RS_STR_EQ(mn, ml, "map")) ||

             (RS_STR_EQ(mn, ml, "map_or")) ||

             (RS_STR_EQ(mn, ml, "map_or_else")) ||

             (RS_STR_EQ(mn, ml, "iter")) ||

             (RS_STR_EQ(mn, ml, "into_iter")))) {



            if (out_sid) *out_sid = rsid;



            return rty;



        }



        if (rty == RS_TY_SLICE && rsid >= 0 &&



            (size_t)rsid < ctx->mod->slice_count &&



            e->u.method_call.args.count == 0 &&



            RS_STR_EQ(mn, ml, "rev")) {



            const RsSliceDef *sl = &ctx->mod->slices[rsid];



            int slice_iter = rs_intern_slice_iter(ctx->mod, sl->elem_type,



                                                  sl->elem_struct_id, sl->is_mut);



            if (slice_iter >= 0 && (size_t)slice_iter < ctx->mod->iter_count) {



                if (out_sid) *out_sid = ctx->mod->iters[slice_iter].struct_id;



                return RS_TY_STRUCT;



            }



        }



        if (rty == RS_TY_SLICE && rsid >= 0 &&



            (size_t)rsid < ctx->mod->slice_count &&



            e->u.method_call.args.count == 1 &&



            RS_STR_EQ(mn, ml, "map")) {



            const RsSliceDef *sl = &ctx->mod->slices[rsid];



            int csid = -1;



            RsTypeKind cty = infer_closure_return(ctx, e->u.method_call.args.items[0],



                                                  sl->elem_type,



                                                  sl->elem_struct_id, &csid);



            if (!rs_type_is_unresolved(cty) && cty != RS_TY_VOID) {



                int nsid = rs_intern_slice(ctx->mod, cty, csid, false);



                if (nsid >= 0) {



                    if (out_sid) *out_sid = nsid;



                    return RS_TY_SLICE;



                }



            }



            if (out_sid) *out_sid = rsid;



            return rty;



        }



        if ((rty == RS_TY_SLICE || rty == RS_TY_ARRAY) &&



            (((RS_STR_EQ(mn, ml, "as_ref") ||



                          RS_STR_EQ(mn, ml, "as_mut"))) ||



             (RS_STR_EQ(mn, ml, "as_slice")) ||



             (RS_STR_EQ(mn, ml, "as_slice_")) ||



             (RS_STR_EQ(mn, ml, "iter")) ||



             (RS_STR_EQ(mn, ml, "iter_mut")) ||



             (RS_STR_EQ(mn, ml, "into_iter")) ||



             ((RS_STR_EQ(mn, ml, "copied") ||



                          RS_STR_EQ(mn, ml, "cloned"))) ||



             (RS_STR_EQ(mn, ml, "rev")))) {



            if (out_sid) *out_sid = rsid;



            return rty;



        }



        if (rty == RS_TY_STRUCT && rsid >= 0 &&



            (size_t)rsid < ctx->mod->struct_count &&



            e->u.method_call.args.count == 0 &&



            ((RS_STR_EQ(mn, ml, "iter")) ||



             (RS_STR_EQ(mn, ml, "iter_mut")) ||



             (RS_STR_EQ(mn, ml, "into_iter")) ||



             (RS_STR_EQ(mn, ml, "as_slice")) ||



             ((RS_STR_EQ(mn, ml, "as_slice_mut") ||



                           RS_STR_EQ(mn, ml, "as_mut_slice"))))) {



            const RsStructDef *csd = &ctx->mod->structs[rsid];



            bool is_seq_container =



                (RS_STR_PREFIX(csd->name, csd->name_len, "Vec") &&



                 (csd->name_len == 3 || csd->name[3] == '_')) ||



                (RS_STR_PREFIX(csd->name, csd->name_len, "VecDeque") &&



                 (csd->name_len == 8 || csd->name[8] == '_')) ||



                (RS_STR_PREFIX(csd->name, csd->name_len, "Slab") &&



                 (csd->name_len == 4 || csd->name[4] == '_')) ||



                (RS_STR_PREFIX(csd->name, csd->name_len, "String") &&



                 (csd->name_len == 6 || csd->name[6] == '_'));



            if (is_seq_container && csd->template_arg_count >= 1 &&



                !rs_type_is_unresolved(csd->template_args[0])) {



                bool is_mut = (RS_STR_EQ(mn, ml, "iter_mut")) ||



                              ((RS_STR_EQ(mn, ml, "as_slice_mut") ||



                                            RS_STR_EQ(mn, ml, "as_mut_slice")));



                if (out_sid)



                    *out_sid = rs_intern_slice(ctx->mod, csd->template_args[0],



                                               csd->template_arg_sids[0], is_mut);



                return RS_TY_SLICE;



            }



        }



        if ((RS_STR_EQ(mn, ml, "to_string")) ||



            (RS_STR_EQ(mn, ml, "into_owned"))) {



            int ssid = rs_find_struct(ctx->mod, "String", 6);



            if (ssid >= 0) {



                if (out_sid) *out_sid = ssid;



                return RS_TY_STRUCT;



            }



        }



        if (e->u.method_call.args.count == 0) {
            if (RS_STR_EQ(mn, ml, "chars")) {
                int csid = rs_intern_chars_iter(ctx->mod);
                if (out_sid) *out_sid = csid;
                return RS_TY_STRUCT;
            }
            if (RS_STR_EQ(mn, ml, "lines")) {
                int lsid = rs_intern_split_pat_iter(ctx->mod);
                if (out_sid) *out_sid = lsid;
                return RS_TY_STRUCT;
            }
        }
        if ((rty == RS_TY_STRUCT || rty == RS_TY_ENUM) && rsid >= 0 &&



            RS_STR_EQ(mn, ml, "clone")) {



            if (out_sid) *out_sid = rsid;



            return rty;



        }



        if ((rty == RS_TY_STRUCT || rty == RS_TY_ENUM) && rsid >= 0) {



            const char *tn = NULL;



            size_t tl = 0;



            if (rty == RS_TY_STRUCT && (size_t)rsid < ctx->mod->struct_count) {



                tn = ctx->mod->structs[rsid].name;



                tl = ctx->mod->structs[rsid].name_len;



            } else if (rty == RS_TY_ENUM && (size_t)rsid < ctx->mod->enum_count) {



                tn = ctx->mod->enums[rsid].name;



                tl = ctx->mod->enums[rsid].name_len;



            }



            if (tn && tl < 80 && ml < 80) {



                char key[192];



                memcpy(key, tn, tl);



                key[tl] = '_'; key[tl + 1] = '_';



                memcpy(key + tl + 2, mn, ml);



                int fidx = find_fn_idx(ctx->mod, key, tl + 2 + ml);



                if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count == 0 &&



                    !rs_type_is_unresolved(ctx->mod->fns[fidx].ret_type)) {



                    if (out_sid) *out_sid = ctx->mod->fns[fidx].ret_struct_id;



                    return ctx->mod->fns[fidx].ret_type;



                }



            }



        }



        break;



    }



    default:



        break;



    }



    return rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN,



                           "generic argument type not inferred");



}







__attribute__((unused))



static void mono_subst_nested_type(RsModule *mod, RsTypeKind *ty, int *sid,



                                   const RsTypeKind *tp_types,



                                   const int *tp_sids, size_t tp_count,



                                   RsSpan span) {



    if (!ty || tp_count != 1) return;



    if (*ty == RS_TY_INFER) {



        *ty = tp_types[0];



        *sid = tp_sids[0];



        return;



    }



    if (*ty == RS_TY_ENUM && *sid >= 0 && (size_t)*sid < mod->enum_count) {



        RsEnumDef ed = mod->enums[*sid];



        if (ed.is_instance && ed.template_eid >= 0 &&



            ed.template_arg_count >= 1 &&



            rs_type_is_unresolved(ed.template_args[0])) {



            int nid = rs_intern_generic_enum1(mod, ed.template_eid,



                                              tp_types[0], tp_sids[0], span);



            if (nid >= 0) *sid = nid;



        }



        return;



    }



    if (*ty == RS_TY_STRUCT && *sid >= 0 && (size_t)*sid < mod->struct_count) {



        RsStructDef sd = mod->structs[*sid];



        if (sd.is_instance && sd.template_sid >= 0 &&



            sd.template_arg_count >= 1 &&



            rs_type_is_unresolved(sd.template_args[0])) {



            int nid = rs_intern_generic_struct1(mod, sd.template_sid,



                                                tp_types[0], tp_sids[0], span);



            if (nid >= 0) *sid = nid;



        }



        return;



    }



    if (*ty == RS_TY_PTR && *sid >= 0 && (size_t)*sid < mod->ptr_count) {



        RsPtrDef pd = mod->ptrs[*sid];



        if (pd.is_fn) {



            RsTypeKind fargs[8];



            int fsids[8];



            bool changed = false;



            for (size_t fi = 0; fi < pd.fn_arg_count && fi < 8; fi++) {



                fargs[fi] = pd.fn_arg_types[fi];



                fsids[fi] = pd.fn_arg_sids[fi];



                RsTypeKind before = fargs[fi];



                int bsid = fsids[fi];



                mono_subst_nested_type(mod, &fargs[fi], &fsids[fi],



                                       tp_types, tp_sids, tp_count, span);



                if (fargs[fi] != before || fsids[fi] != bsid) changed = true;



            }



            RsTypeKind fret = pd.fn_ret_type;



            int frsid = pd.fn_ret_sid;



            RsTypeKind fbefore = fret;



            int fbsid = frsid;



            mono_subst_nested_type(mod, &fret, &frsid, tp_types, tp_sids, tp_count, span);



            if (fret != fbefore || frsid != fbsid) changed = true;



            if (changed) {



                int nid = rs_intern_fn_ptr(mod, fargs, fsids, pd.fn_arg_count,



                                           fret, frsid);



                if (nid >= 0) *sid = nid;



            }



            return;



        }



        if (rs_type_is_unresolved(pd.elem_type)) {



            int nid = rs_intern_ptr(mod, tp_types[0], tp_sids[0], pd.is_mut);



            if (nid >= 0) *sid = nid;



        }



        return;



    }



    if (*ty == RS_TY_SLICE && *sid >= 0 && (size_t)*sid < mod->slice_count) {



        RsSliceDef sl = mod->slices[*sid];



        if (rs_type_is_unresolved(sl.elem_type)) {



            int nid = rs_intern_slice(mod, tp_types[0], tp_sids[0], sl.is_mut);



            if (nid >= 0) *sid = nid;



        }



        return;



    }



}







/* Recursively unify a parameter type with an argument type, assigning any



 * type parameters encountered along the way. This is what makes



 * `fn f<T>(o: Option<&T>)` infer T from `Some(&x)`. */



/* Find a const/static by its (possibly mangled) name. */



static const RsConstDef *mono_find_const_value(RsModule *mod, const char *name,



                                               size_t len) {



    for (size_t ci = 0; ci < mod->const_count; ci++) {



        const RsConstDef *cd = &mod->consts[ci];



        if (rs_slice_eq(cd->name, cd->name_len, name, len))



            return cd;



        if (cd->name_len > len + 2 &&



            cd->name[cd->name_len - len - 1] == '_' &&



            cd->name[cd->name_len - len - 2] == '_' &&



            memcmp(cd->name + cd->name_len - len, name, len) == 0)



            return cd;



    }



    return NULL;



}







static bool mono_unify_type_param(RsModule *mod, RsTypeKind pty, int psid,



                                  RsTypeKind aty, int asid,



                                  RsTypeKind *tp_types, int *tp_sids,



                                  size_t tp_count, int depth) {



    if (depth > 12) return false;



    if (pty == RS_TY_INFER) {



        int pi = rs_type_param_sid_index(psid);



        if (pi < 0 || (size_t)pi >= tp_count) return false;



        if (!rs_type_is_unresolved(tp_types[pi])) return false;



        if (rs_type_is_unresolved(aty)) return false;



        tp_types[pi] = aty;



        tp_sids[pi] = asid;



        return true;



    }



    if (pty == RS_TY_PTR && aty == RS_TY_PTR && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->ptr_count && (size_t)asid < mod->ptr_count) {



        return mono_unify_type_param(mod, mod->ptrs[psid].elem_type,



                                     mod->ptrs[psid].elem_struct_id,



                                     mod->ptrs[asid].elem_type,



                                     mod->ptrs[asid].elem_struct_id,



                                     tp_types, tp_sids, tp_count, depth + 1);



    }



    if (pty == RS_TY_PTR && aty == RS_TY_PTR && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->ptr_count && (size_t)asid < mod->ptr_count) {



        /* `&[T]` parameter against a `&[T; N]` argument (or the reverse):



         * unify the slice element with the array element. */



        const RsPtrDef *ppd2 = &mod->ptrs[psid];



        const RsPtrDef *apd2 = &mod->ptrs[asid];



        if (ppd2->elem_type == RS_TY_SLICE && ppd2->elem_struct_id >= 0 &&



            (size_t)ppd2->elem_struct_id < mod->slice_count &&



            apd2->elem_type == RS_TY_ARRAY) {



            const RsSliceDef *psl2 = &mod->slices[ppd2->elem_struct_id];



            return mono_unify_type_param(mod, psl2->elem_type,



                                         psl2->elem_struct_id,



                                         apd2->arr_elem_type, apd2->arr_elem_sid,



                                         tp_types, tp_sids, tp_count, depth + 1);



        }



        if (apd2->elem_type == RS_TY_SLICE && apd2->elem_struct_id >= 0 &&



            (size_t)apd2->elem_struct_id < mod->slice_count &&



            ppd2->elem_type == RS_TY_ARRAY) {



            const RsSliceDef *asl2 = &mod->slices[apd2->elem_struct_id];



            return mono_unify_type_param(mod, ppd2->arr_elem_type,



                                         ppd2->arr_elem_sid, asl2->elem_type,



                                         asl2->elem_struct_id, tp_types, tp_sids,



                                         tp_count, depth + 1);



        }



    }



    if (pty == RS_TY_SLICE && aty == RS_TY_SLICE && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->slice_count && (size_t)asid < mod->slice_count) {



        return mono_unify_type_param(mod, mod->slices[psid].elem_type,



                                     mod->slices[psid].elem_struct_id,



                                     mod->slices[asid].elem_type,



                                     mod->slices[asid].elem_struct_id,



                                     tp_types, tp_sids, tp_count, depth + 1);



    }



    if (pty == RS_TY_ENUM && aty == RS_TY_ENUM && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->enum_count && (size_t)asid < mod->enum_count) {



        const RsEnumDef *pd = &mod->enums[psid];



        const RsEnumDef *ad = &mod->enums[asid];



        if (pd->is_instance && ad->is_instance &&



            pd->template_eid >= 0 && pd->template_eid == ad->template_eid) {



            size_t n = pd->template_arg_count < ad->template_arg_count



                           ? pd->template_arg_count : ad->template_arg_count;



            bool changed = false;



            for (size_t i = 0; i < n && i < 8; i++)



                if (mono_unify_type_param(mod, pd->template_args[i],



                                          pd->template_arg_sids[i],



                                          ad->template_args[i],



                                          ad->template_arg_sids[i],



                                          tp_types, tp_sids, tp_count,



                                          depth + 1))



                    changed = true;



            return changed;



        }



    }



    if (pty == RS_TY_STRUCT && aty == RS_TY_STRUCT && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->struct_count && (size_t)asid < mod->struct_count) {



        const RsStructDef *pd = &mod->structs[psid];



        const RsStructDef *ad = &mod->structs[asid];



        if (pd->is_instance && ad->is_instance &&



            pd->template_sid >= 0 && pd->template_sid == ad->template_sid) {



            size_t n = pd->template_arg_count < ad->template_arg_count



                           ? pd->template_arg_count : ad->template_arg_count;



            bool changed = false;



            for (size_t i = 0; i < n && i < 8; i++)



                if (mono_unify_type_param(mod, pd->template_args[i],



                                          pd->template_arg_sids[i],



                                          ad->template_args[i],



                                          ad->template_arg_sids[i],



                                          tp_types, tp_sids, tp_count,



                                          depth + 1))



                    changed = true;



            return changed;



        }



    }



    if (pty == RS_TY_TUPLE && aty == RS_TY_TUPLE && psid >= 0 && asid >= 0 &&



        (size_t)psid < mod->tuple_count && (size_t)asid < mod->tuple_count) {



        const RsTupleDef *pd = &mod->tuples[psid];



        const RsTupleDef *ad = &mod->tuples[asid];



        bool changed = false;



        for (size_t i = 0; i < pd->count && i < ad->count && i < RS_MAX_TUPLE; i++)



            if (mono_unify_type_param(mod, pd->types[i], pd->struct_ids[i],



                                      ad->types[i], ad->struct_ids[i],



                                      tp_types, tp_sids, tp_count, depth + 1))



                changed = true;



        return changed;



    }



    /* `&[T]` parameter against a `Vec<T>` argument (autoderef to
     * slice): unify the slice element with Vec's template arg. */
    if (pty == RS_TY_SLICE && aty == RS_TY_STRUCT && psid >= 0 && asid >= 0 &&
        (size_t)psid < mod->slice_count &&
        (size_t)asid < mod->struct_count) {

        const RsStructDef *ad9 = &mod->structs[asid];

        int vec_sid9 = rs_find_struct(mod, "Vec", 3);

        if (ad9->is_instance && ad9->template_arg_count >= 1 &&
            ad9->template_sid == vec_sid9) {

            return mono_unify_type_param(
                mod, mod->slices[psid].elem_type,
                mod->slices[psid].elem_struct_id, ad9->template_args[0],
                ad9->template_arg_sids[0], tp_types, tp_sids, tp_count,
                depth + 1);

        }

    }

    return false;



}







static bool mono_infer_nested_param(RsModule *mod, const RsMonoCtx *ctx,



                                    const RsParam *pm,



                                    RsTypeKind arg_ty, int arg_sid,



                                    RsTypeKind *tp_types, int *tp_sids,



                                    size_t tp_count, const RsExpr *arg) {



    if (!pm || tp_count == 0) return false;



    /* Array literals carry their element type outside (ty, sid). When the



     * parameter is a slice/array of a type parameter, infer it from the



     * literal itself. */



    if (arg) {



        const RsExpr *a = arg->kind == RS_EXPR_BORROW ? arg->u.borrow.expr : arg;



        RsTypeKind ety = RS_TY_INFER;



        int esid = -1;



        if (a && a->kind == RS_EXPR_ARRAY_LIT && a->u.array_lit.elems.count > 0) {



            ety = a->u.array_lit.elems.items[0]->type;



            esid = a->u.array_lit.elems.items[0]->struct_id;
            if (rs_type_is_unresolved(ety) && ctx)
                ety = infer_arg_type(ctx, a->u.array_lit.elems.items[0], &esid);



        } else if (a && a->kind == RS_EXPR_ARRAY_REPEAT) {



            ety = a->u.array_repeat.val->type;



            esid = a->u.array_repeat.val->struct_id;



        } else if (a && a->kind == RS_EXPR_VAR) {



            const RsConstDef *cd = mono_find_const_value(



                mod, a->u.var.name, a->u.var.len);



            if (cd && cd->type == RS_TY_ARRAY) {



                ety = cd->elem_type;



                esid = cd->elem_struct_id;



            }



        }



        if (rs_type_is_unresolved(ety) && a && a->type == RS_TY_ARRAY) {



            ety = a->elem_type;



            esid = a->elem_struct_id;



        }



        if (rs_type_is_unresolved(ety) && ctx && a &&



            a->kind == RS_EXPR_VAR) {



            for (size_t si = ctx->sym_count; si > 0; si--) {



                const RsMonoSym *ms = &ctx->syms[si - 1];



                if (rs_slice_eq(ms->name, ms->len, a->u.var.name, a->u.var.len)) {



                    if (ms->type == RS_TY_ARRAY) {



                        ety = ms->elem_type;



                        esid = ms->elem_struct_id;



                    }



                    break;



                }



            }



        }



        if (!rs_type_is_unresolved(ety)) {
            int pi = -1;



            if (pm->type == RS_TY_SLICE && pm->struct_id >= 0 &&



                (size_t)pm->struct_id < mod->slice_count)



                pi = rs_type_param_sid_index(



                    mod->slices[pm->struct_id].elem_struct_id);



            else if (pm->type == RS_TY_ARRAY)



                pi = rs_type_param_sid_index(pm->struct_id);



            else if (pm->type == RS_TY_PTR && pm->struct_id >= 0 &&



                     (size_t)pm->struct_id < mod->ptr_count &&



                     mod->ptrs[pm->struct_id].elem_type == RS_TY_SLICE)



                pi = rs_type_param_sid_index(



                    mod->ptrs[pm->struct_id].elem_struct_id);



            if (pi >= 0 && (size_t)pi < tp_count &&



                rs_type_is_unresolved(tp_types[pi])) {



                tp_types[pi] = ety;



                tp_sids[pi] = esid;



                return true;



            }



        }



    }



    /* `&[T]` parameter (SLICE type with is_ref) against a `&[T; N]`



     * argument: unify slice element with the pointer-to-array element



     * before the reference unwrap below discards it. */



    if (pm->type == RS_TY_SLICE && pm->struct_id >= 0 &&



        (size_t)pm->struct_id < mod->slice_count &&



        arg_ty == RS_TY_PTR && arg_sid >= 0 &&



        (size_t)arg_sid < mod->ptr_count &&



        mod->ptrs[arg_sid].elem_type == RS_TY_ARRAY) {



        const RsSliceDef *psl3 = &mod->slices[pm->struct_id];



        const RsPtrDef *apd3 = &mod->ptrs[arg_sid];



        if (mono_unify_type_param(mod, psl3->elem_type, psl3->elem_struct_id,



                                  apd3->arr_elem_type, apd3->arr_elem_sid,



                                  tp_types, tp_sids, tp_count, 0))



            return true;



    }



    /* `&T`/`&mut T` parameters carry the pointee type in `pm->type`; the



     * argument is the reference value. Unify against what it points at. */



    if (pm->is_ref && arg_ty == RS_TY_PTR && arg_sid >= 0 &&



        (size_t)arg_sid < mod->ptr_count) {



        arg_ty = mod->ptrs[arg_sid].elem_type;



        arg_sid = mod->ptrs[arg_sid].elem_struct_id;



    }



    if (mono_unify_type_param(mod, pm->type, pm->struct_id, arg_ty, arg_sid,



                              tp_types, tp_sids, tp_count, 0))



        return true;



    /* A `&T` parameter whose pointee type was erased to UNKNOWN

     * (is_ref only): bind the sole unresolved type parameter

     * to the (reference-unwrapped) argument type. */

    if (pm->type == RS_TY_UNKNOWN && pm->is_ref &&

        !rs_type_is_unresolved(arg_ty)) {

        int found9 = -1;

        size_t nun9 = 0;


        for (size_t k9 = 0; k9 < tp_count; k9++) {

            if (!rs_type_is_unresolved(tp_types[k9])) continue;

            found9 = (int)k9;

            nun9++;

        }

        if (nun9 == 1 && found9 >= 0) {

            tp_types[found9] = arg_ty;

            tp_sids[found9] = arg_sid;

            return true;

        }

    }

    if (pm->type == RS_TY_ENUM && pm->struct_id >= 0 &&



        (size_t)pm->struct_id < mod->enum_count) {



        const RsEnumDef *ped = &mod->enums[pm->struct_id];



        if (ped->is_instance && ped->template_eid >= 0 &&



            ped->template_arg_count >= 1 &&



            rs_type_is_unresolved(ped->template_args[0])) {



            int pi = rs_type_param_sid_index(ped->template_arg_sids[0]);



            if (pi < 0 || (size_t)pi >= tp_count) pi = 0;



            if (arg_ty == RS_TY_ENUM && arg_sid >= 0 &&



                (size_t)arg_sid < mod->enum_count) {



                const RsEnumDef *aed = &mod->enums[arg_sid];



                if (aed->is_instance && aed->template_eid == ped->template_eid &&



                    aed->template_arg_count >= 1) {



                    tp_types[pi] = aed->template_args[0];



                    tp_sids[pi] = aed->template_arg_sids[0];



                    return true;



                }






            }



        }



    }



    if (pm->type == RS_TY_STRUCT && pm->struct_id >= 0 &&



        (size_t)pm->struct_id < mod->struct_count) {



        const RsStructDef *psd = &mod->structs[pm->struct_id];



        if (psd->is_instance && psd->template_sid >= 0 &&



            psd->template_arg_count >= 1 &&



            rs_type_is_unresolved(psd->template_args[0])) {



            int pi = rs_type_param_sid_index(psd->template_arg_sids[0]);



            if (pi < 0 || (size_t)pi >= tp_count) pi = 0;



            if (arg_ty == RS_TY_STRUCT && arg_sid >= 0 &&



                (size_t)arg_sid < mod->struct_count) {



                const RsStructDef *asd = &mod->structs[arg_sid];



                if (asd->is_instance && asd->template_sid == psd->template_sid &&



                    asd->template_arg_count >= 1) {



                    tp_types[pi] = asd->template_args[0];



                    tp_sids[pi] = asd->template_arg_sids[0];



                    return true;



                }



            }



        }



    }



    if (pm->type == RS_TY_PTR && pm->struct_id >= 0 &&



        (size_t)pm->struct_id < mod->ptr_count &&



        rs_type_is_unresolved(mod->ptrs[pm->struct_id].elem_type)) {



        int pi = rs_type_param_sid_index(mod->ptrs[pm->struct_id].elem_struct_id);



        if (pi < 0 || (size_t)pi >= tp_count) pi = 0;



        if (arg_ty == RS_TY_PTR && arg_sid >= 0 &&



            (size_t)arg_sid < mod->ptr_count) {



            tp_types[pi] = mod->ptrs[arg_sid].elem_type;



            tp_sids[pi] = mod->ptrs[arg_sid].elem_struct_id;



            return true;



        }



    }



    if (pm->type == RS_TY_SLICE && pm->struct_id >= 0 &&



        (size_t)pm->struct_id < mod->slice_count &&



        rs_type_is_unresolved(mod->slices[pm->struct_id].elem_type)) {



        int pi = rs_type_param_sid_index(mod->slices[pm->struct_id].elem_struct_id);



        if (pi < 0 || (size_t)pi >= tp_count) pi = 0;



        if (arg_ty == RS_TY_SLICE && arg_sid >= 0 &&



            (size_t)arg_sid < mod->slice_count) {



            tp_types[pi] = mod->slices[arg_sid].elem_type;



            tp_sids[pi] = mod->slices[arg_sid].elem_struct_id;



            return true;



        }



    }



    return false;



}



static int find_fn_idx(const RsModule *mod, const char *name, size_t len) {
    return rs_find_fn_index_ex(mod, name, len, true, true);
}







static bool mono_type_has_unresolved(const RsModule *mod, RsTypeKind ty,
                                     int sid, int depth) {
    if (depth > 8) return false;
    if (rs_type_is_unresolved(ty)) return true;
    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        if (!sd->is_instance && sd->type_param_count > 0) return true;
        for (size_t k = 0; k < sd->template_arg_count && k < 8; k++)
            if (mono_type_has_unresolved(mod, sd->template_args[k],
                                         sd->template_arg_sids[k], depth + 1))
                return true;
    } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        if (!ed->is_instance && ed->type_param_count > 0) return true;
        for (size_t k = 0; k < ed->template_arg_count && k < 8; k++)
            if (mono_type_has_unresolved(mod, ed->template_args[k],
                                         ed->template_arg_sids[k], depth + 1))
                return true;
    } else if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count) {
        return mono_type_has_unresolved(mod, mod->ptrs[sid].elem_type,
                                        mod->ptrs[sid].elem_struct_id, depth + 1);
    } else if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count) {
        return mono_type_has_unresolved(mod, mod->slices[sid].elem_type,
                                        mod->slices[sid].elem_struct_id, depth + 1);
    } else if (ty == RS_TY_TUPLE && sid >= 0 && (size_t)sid < mod->tuple_count) {
        const RsTupleDef *td = &mod->tuples[sid];
        for (size_t k = 0; k < td->count && k < RS_MAX_TUPLE; k++)
            if (mono_type_has_unresolved(mod, td->types[k], td->struct_ids[k],
                                         depth + 1))
                return true;
    }
    return false;
}

/* When a bound fn return type (e.g. Option<B> or Vec<B>) still has an
 * unresolved generic argument and the closure's actual return type is the
 * same aggregate with concrete arguments, yield the concrete argument at
 * the first unresolved position so the pending type parameter binds to
 * the payload element type, not the whole aggregate. */
static bool mono_bound_payload(const RsModule *mod, RsTypeKind fr_kind,
                               int fr_sid, RsTypeKind cr_kind, int cr_sid,
                               RsTypeKind *out_kind, int *out_sid) {
    if (fr_kind == RS_TY_ENUM && cr_kind == RS_TY_ENUM && fr_sid >= 0 &&
        cr_sid >= 0 && (size_t)fr_sid < mod->enum_count &&
        (size_t)cr_sid < mod->enum_count) {
        const RsEnumDef *fr = &mod->enums[fr_sid];
        const RsEnumDef *cr = &mod->enums[cr_sid];
        for (size_t k = 0; k < fr->template_arg_count && k < cr->template_arg_count; k++) {
            if (mono_type_has_unresolved(mod, fr->template_args[k],
                                         fr->template_arg_sids[k], 0)) {
                if (rs_type_is_unresolved(cr->template_args[k])) return false;
                *out_kind = cr->template_args[k];
                *out_sid = cr->template_arg_sids[k];
                return true;
            }
        }
        return false;
    }
    if (fr_kind == RS_TY_STRUCT && cr_kind == RS_TY_STRUCT && fr_sid >= 0 &&
        cr_sid >= 0 && (size_t)fr_sid < mod->struct_count &&
        (size_t)cr_sid < mod->struct_count) {
        const RsStructDef *fr = &mod->structs[fr_sid];
        const RsStructDef *cr = &mod->structs[cr_sid];
        for (size_t k = 0; k < fr->template_arg_count && k < cr->template_arg_count; k++) {
            if (mono_type_has_unresolved(mod, fr->template_args[k],
                                         fr->template_arg_sids[k], 0)) {
                if (rs_type_is_unresolved(cr->template_args[k])) return false;
                *out_kind = cr->template_args[k];
                *out_sid = cr->template_arg_sids[k];
                return true;
            }
        }
        return false;
    }
    if (fr_kind == RS_TY_PTR && cr_kind == RS_TY_PTR && fr_sid >= 0 &&
        cr_sid >= 0 && (size_t)fr_sid < mod->ptr_count &&
        (size_t)cr_sid < mod->ptr_count) {
        return mono_bound_payload(mod, mod->ptrs[fr_sid].elem_type,
                                  mod->ptrs[fr_sid].elem_struct_id,
                                  mod->ptrs[cr_sid].elem_type,
                                  mod->ptrs[cr_sid].elem_struct_id,
                                  out_kind, out_sid);
    }
    if (fr_kind == RS_TY_SLICE && cr_kind == RS_TY_SLICE && fr_sid >= 0 &&
        cr_sid >= 0 && (size_t)fr_sid < mod->slice_count &&
        (size_t)cr_sid < mod->slice_count) {
        return mono_bound_payload(mod, mod->slices[fr_sid].elem_type,
                                  mod->slices[fr_sid].elem_struct_id,
                                  mod->slices[cr_sid].elem_type,
                                  mod->slices[cr_sid].elem_struct_id,
                                  out_kind, out_sid);
    }
    if (fr_kind == RS_TY_TUPLE && cr_kind == RS_TY_TUPLE && fr_sid >= 0 &&
        cr_sid >= 0 && (size_t)fr_sid < mod->tuple_count &&
        (size_t)cr_sid < mod->tuple_count) {
        const RsTupleDef *fr = &mod->tuples[fr_sid];
        const RsTupleDef *cr = &mod->tuples[cr_sid];
        for (size_t k = 0; k < fr->count && k < cr->count; k++) {
            if (mono_type_has_unresolved(mod, fr->types[k], fr->struct_ids[k], 0)) {
                if (rs_type_is_unresolved(cr->types[k])) return false;
                *out_kind = cr->types[k];
                *out_sid = cr->struct_ids[k];
                return true;
            }
        }
    }
    return false;
}

static int mono_resolve_fn_arg(const RsMonoCtx *ctx, const RsExpr *arg) {



    if (!arg || arg->kind != RS_EXPR_VAR) return -1;



    for (size_t i = ctx->sym_count; i > 0; i--) {



        const RsMonoSym *sym = &ctx->syms[i - 1];



        if (rs_slice_eq(sym->name, sym->len, arg->u.var.name, arg->u.var.len)) {



            if (sym->fn_name)



                return find_fn_idx(ctx->mod, sym->fn_name, sym->fn_len);



            return -1;



        }



    }



    return find_fn_idx(ctx->mod, arg->u.var.name, arg->u.var.len);



}







static bool has_trait_impl(const RsModule *mod, const char *trait_name, size_t trait_len,



                           const char *type_name, size_t type_len, size_t depth) {



    if (RS_STR_EQ(trait_name, trait_len, "Props")) {



        for (size_t i = 0; i < mod->struct_count; i++) {



            const RsStructDef *sd = &mod->structs[i];



            if (sd->derive_props && rs_slice_eq(sd->name, sd->name_len, type_name, type_len))



                return true;



        }



    }



    if (RS_STR_EQ(trait_name, trait_len, "Clone")) {



        for (size_t i = 0; i < mod->struct_count; i++) {



            const RsStructDef *sd = &mod->structs[i];



            if (sd->derive_clone && rs_slice_eq(sd->name, sd->name_len, type_name, type_len))



                return true;



        }



        for (size_t i = 0; i < mod->enum_count; i++) {



            const RsEnumDef *ed = &mod->enums[i];



            if (ed->derive_clone && rs_slice_eq(ed->name, ed->name_len, type_name, type_len))



                return true;



        }



    }



    /* Primitive types satisfy the usual builtin traits. */



    if (rs_parse_type_name(type_name, type_len) != RS_TY_INFER) {



        static const char *const prim_traits[] = {



            "Copy", "Clone", "PartialEq", "Eq", "PartialOrd", "Ord",



            "Hash", "Debug", "Display", "Default", "Send", "Sync",



            "Unpin", "Sized", "UnwindSafe", "RefUnwindSafe"



        };



        for (size_t pi = 0; pi < sizeof(prim_traits) / sizeof(prim_traits[0]); pi++)



            if (strlen(prim_traits[pi]) == trait_len &&



                memcmp(prim_traits[pi], trait_name, trait_len) == 0)



                return true;



    }



    if (RS_STR_EQ(trait_name, trait_len, "Default")) {



        for (size_t i = 0; i < mod->struct_count; i++) {



            const RsStructDef *sd = &mod->structs[i];



            if (sd->derive_default && rs_slice_eq(sd->name, sd->name_len, type_name, type_len))



                return true;



        }



        for (size_t i = 0; i < mod->enum_count; i++) {



            const RsEnumDef *ed = &mod->enums[i];



            if (ed->derive_default && rs_slice_eq(ed->name, ed->name_len, type_name, type_len))



                return true;



        }



    }



    for (size_t i = 0; i < mod->trait_impl_count; i++) {



        const RsTraitImpl *ti = &mod->trait_impls[i];



        if (ti->trait_len == trait_len && ti->type_len == type_len &&



            memcmp(ti->trait_name, trait_name, trait_len) == 0 &&



            memcmp(ti->type_name, type_name, type_len) == 0) {



            return !ti->negative;



        }



    }



    {

        int tid = rs_find_trait(mod, trait_name, trait_len);

        if (tid >= 0 && mod->traits[tid].is_auto && depth <= mod->struct_count) {

            RsTypeKind primitive = rs_parse_type_name(type_name, type_len);

            if (primitive >= RS_TY_BOOL && primitive <= RS_TY_F64) return true;

            int sid = rs_find_struct(mod, type_name, type_len);

            if (sid >= 0 && mod->structs[sid].is_opaque) return false;

            if (sid >= 0) {

                const RsStructDef *sd = &mod->structs[sid];

                bool ok = true;

                for (size_t i = 0; i < sd->field_count; i++) {

                    const RsStructField *f = &sd->fields[i];

                    if (f->type >= RS_TY_BOOL && f->type <= RS_TY_F64) continue;

                    if (f->type != RS_TY_STRUCT || f->struct_id < 0) { ok = false; break; }

                    const RsStructDef *field = &mod->structs[f->struct_id];

                    if (!has_trait_impl(mod, trait_name, trait_len, field->name, field->name_len, depth + 1)) { ok = false; break; }

                }

                if (ok) return true;

            }

        }

    }



    /* Blanket impls: `impl<T: Bound> Trait for T` applies whenever Bound



     * holds for the type; auto traits (Send/Sync/Sized/Unpin) always hold



     * in this single-threaded model, and primitive types satisfy the



     * usual builtin traits. */



    for (size_t i = 0; i < mod->blanket_impl_count; i++) {



        const struct RsBlanketImplRec *bi = &mod->blanket_impls[i];



        if (!rs_slice_eq(bi->trait_name, bi->trait_len, trait_name, trait_len))



            continue;



        if (bi->bound_len == 0) return true;

        const char *bn = bi->bound_name;



        size_t bl = bi->bound_len;



        if ((RS_STR_EQ(bn, bl, "?Sized")))
            return true;

        if ((RS_STR_EQ(bn, bl, "Send")) ||



            (RS_STR_EQ(bn, bl, "Sync")) ||



            (RS_STR_EQ(bn, bl, "Sized")) ||



            (RS_STR_EQ(bn, bl, "Unpin")) ||
            (RS_STR_EQ(bn, bl, "UnwindSafe")) ||
            (RS_STR_EQ(bn, bl, "RefUnwindSafe")))



            return true;



        if (rs_slice_eq(bn, bl, trait_name, trait_len))



            continue;



        if (has_trait_impl(mod, bn, bl, type_name, type_len, 0))



            return true;



    }



    return false;



}







static bool closure_name_candidate(const char *name, size_t len) {



    return name && RS_STR_PREFIX(name, len, "_rs_closure_");



}







static void collect_closure_names_expr(const RsExpr *e, const char **names,



                                       size_t *lens, size_t *count, size_t max);



static void collect_closure_names_block(const RsBlock *blk, const char **names,



                                        size_t *lens, size_t *count, size_t max);







static void collect_closure_names_expr(const RsExpr *e, const char **names,



                                       size_t *lens, size_t *count, size_t max) {



    if (!e) return;



    const char *cn = NULL;



    size_t cl = 0;



    if (e->kind == RS_EXPR_VAR) { cn = e->u.var.name; cl = e->u.var.len; }



    else if (e->kind == RS_EXPR_CALL) { cn = e->u.call.name; cl = e->u.call.name_len; }



    if (closure_name_candidate(cn, cl)) {



        bool dup = false;



        for (size_t i = 0; i < *count; i++)



            if (rs_slice_eq(names[i], lens[i], cn, cl)) { dup = true; break; }



        if (!dup && *count < max) { names[*count] = cn; lens[*count] = cl; (*count)++; }



    }



    switch (e->kind) {



    case RS_EXPR_CALL:



        collect_closure_names_expr(e->u.call.callee_expr, names, lens, count, max);



        for (size_t i = 0; i < e->u.call.args.count; i++)



            collect_closure_names_expr(e->u.call.args.items[i], names, lens, count, max);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            collect_closure_names_expr(e->u.println.args.items[i], names, lens, count, max);



        break;



    case RS_EXPR_UNARY: collect_closure_names_expr(e->u.unary.operand, names, lens, count, max); break;



    case RS_EXPR_BINARY:



        collect_closure_names_expr(e->u.binary.lhs, names, lens, count, max);



        collect_closure_names_expr(e->u.binary.rhs, names, lens, count, max);



        break;



    case RS_EXPR_CAST: collect_closure_names_expr(e->u.cast.expr, names, lens, count, max); break;



    case RS_EXPR_BORROW: collect_closure_names_expr(e->u.borrow.expr, names, lens, count, max); break;



    case RS_EXPR_TRY: collect_closure_names_expr(e->u.try_expr.expr, names, lens, count, max); break;



    case RS_EXPR_AWAIT: collect_closure_names_expr(e->u.await_expr.expr, names, lens, count, max); break;



    case RS_EXPR_FIELD: collect_closure_names_expr(e->u.field.base, names, lens, count, max); break;



    case RS_EXPR_TUPLE_INDEX: collect_closure_names_expr(e->u.tuple_index.base, names, lens, count, max); break;



    case RS_EXPR_INDEX:



        collect_closure_names_expr(e->u.index.base, names, lens, count, max);



        collect_closure_names_expr(e->u.index.index, names, lens, count, max);



        collect_closure_names_expr(e->u.index.hi, names, lens, count, max);



        break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            collect_closure_names_expr(e->u.array_lit.elems.items[i], names, lens, count, max);



        break;



    case RS_EXPR_ARRAY_REPEAT:



        collect_closure_names_expr(e->u.array_repeat.val, names, lens, count, max);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            collect_closure_names_expr(e->u.vec_lit.repeat_val, names, lens, count, max);



            collect_closure_names_expr(e->u.vec_lit.repeat_count, names, lens, count, max);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                collect_closure_names_expr(e->u.vec_lit.elems.items[i], names, lens, count, max);



        }



        break;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            collect_closure_names_expr(e->u.tuple_lit.elems.items[i], names, lens, count, max);



        break;



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            collect_closure_names_expr(e->u.struct_lit.fields[i].value, names, lens, count, max);



        break;



    case RS_EXPR_PATH:



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                collect_closure_names_expr(e->u.path.args.items[i], names, lens, count, max);



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                collect_closure_names_expr(e->u.path.fields[i].value, names, lens, count, max);



        break;



    case RS_EXPR_METHOD_CALL:



        collect_closure_names_expr(e->u.method_call.receiver, names, lens, count, max);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            collect_closure_names_expr(e->u.method_call.args.items[i], names, lens, count, max);



        break;



    case RS_EXPR_MATCH:



        collect_closure_names_expr(e->u.match_expr.subject, names, lens, count, max);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            collect_closure_names_expr(e->u.match_expr.arms[i].guard, names, lens, count, max);



            collect_closure_names_expr(e->u.match_expr.arms[i].body, names, lens, count, max);



        }



        break;



    case RS_EXPR_IF:



        collect_closure_names_expr(e->u.if_expr.cond, names, lens, count, max);



        collect_closure_names_block(&e->u.if_expr.then_blk, names, lens, count, max);



        if (e->u.if_expr.has_else)



            collect_closure_names_block(&e->u.if_expr.else_blk, names, lens, count, max);



        break;



    case RS_EXPR_RANGE:



        collect_closure_names_expr(e->u.range_expr.lo, names, lens, count, max);



        collect_closure_names_expr(e->u.range_expr.hi, names, lens, count, max);



        break;



    case RS_EXPR_AT_PATTERN:



        collect_closure_names_expr(e->u.at_pattern.subpat, names, lens, count, max);



        break;



    case RS_EXPR_ASSERT:



        collect_closure_names_expr(e->u.assert_expr.cond, names, lens, count, max);



        collect_closure_names_expr(e->u.assert_expr.msg, names, lens, count, max);



        break;



    default: break;



    }



}







static void collect_closure_names_block(const RsBlock *blk, const char **names,



                                        size_t *lens, size_t *count, size_t max) {



    if (!blk) return;



    for (size_t i = 0; i < blk->count; i++) {



        const RsStmt *st = blk->items[i];



        if (!st) continue;



        switch (st->kind) {



        case RS_STMT_LET: collect_closure_names_expr(st->u.let_s.init, names, lens, count, max); break;



        case RS_STMT_EXPR: collect_closure_names_expr(st->u.expr, names, lens, count, max); break;



        case RS_STMT_RETURN: collect_closure_names_expr(st->u.ret_expr, names, lens, count, max); break;



        case RS_STMT_ASSIGN:



            collect_closure_names_expr(st->u.assign_s.index, names, lens, count, max);



            collect_closure_names_expr(st->u.assign_s.deref_target, names, lens, count, max);



            collect_closure_names_expr(st->u.assign_s.target, names, lens, count, max);



            collect_closure_names_expr(st->u.assign_s.value, names, lens, count, max);



            break;



        case RS_STMT_IF:



            collect_closure_names_expr(st->u.if_s.cond, names, lens, count, max);



            collect_closure_names_block(&st->u.if_s.then_blk, names, lens, count, max);



            if (st->u.if_s.has_else)



                collect_closure_names_block(&st->u.if_s.else_blk, names, lens, count, max);



            break;



        case RS_STMT_WHILE:



            collect_closure_names_expr(st->u.while_s.cond, names, lens, count, max);



            collect_closure_names_block(&st->u.while_s.body, names, lens, count, max);



            break;



        case RS_STMT_FOR:



            collect_closure_names_expr(st->u.for_s.start, names, lens, count, max);



            collect_closure_names_expr(st->u.for_s.end, names, lens, count, max);



            collect_closure_names_block(&st->u.for_s.body, names, lens, count, max);



            break;



        case RS_STMT_LOOP:



            collect_closure_names_block(&st->u.loop_s.body, names, lens, count, max);



            break;



        case RS_STMT_BREAK:



            collect_closure_names_expr(st->u.ret_expr, names, lens, count, max);



            break;



        case RS_STMT_BLOCK:



            collect_closure_names_block(&st->u.block_s, names, lens, count, max);



            break;



        default: break;



        }



    }



    collect_closure_names_expr(blk->tail, names, lens, count, max);



}







static void rename_closure_expr(RsExpr *e, const char *oldn, size_t oldl,



                                const char *newn, size_t newl);



static void rename_closure_block(RsBlock *blk, const char *oldn, size_t oldl,



                                 const char *newn, size_t newl);







static void rename_closure_expr(RsExpr *e, const char *oldn, size_t oldl,



                                const char *newn, size_t newl) {



    if (!e) return;



    if (e->kind == RS_EXPR_VAR && rs_slice_eq(e->u.var.name, e->u.var.len, oldn, oldl)) {



        e->u.var.name = newn;



        e->u.var.len = newl;



    } else if (e->kind == RS_EXPR_CALL && rs_slice_eq(e->u.call.name, e->u.call.name_len, oldn, oldl)) {



        e->u.call.name = newn;



        e->u.call.name_len = newl;



    }



    switch (e->kind) {



    case RS_EXPR_CALL:



        rename_closure_expr(e->u.call.callee_expr, oldn, oldl, newn, newl);



        for (size_t i = 0; i < e->u.call.args.count; i++)



            rename_closure_expr(e->u.call.args.items[i], oldn, oldl, newn, newl);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            rename_closure_expr(e->u.println.args.items[i], oldn, oldl, newn, newl);



        break;



    case RS_EXPR_UNARY: rename_closure_expr(e->u.unary.operand, oldn, oldl, newn, newl); break;



    case RS_EXPR_BINARY:



        rename_closure_expr(e->u.binary.lhs, oldn, oldl, newn, newl);



        rename_closure_expr(e->u.binary.rhs, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_CAST: rename_closure_expr(e->u.cast.expr, oldn, oldl, newn, newl); break;



    case RS_EXPR_BORROW: rename_closure_expr(e->u.borrow.expr, oldn, oldl, newn, newl); break;



    case RS_EXPR_TRY: rename_closure_expr(e->u.try_expr.expr, oldn, oldl, newn, newl); break;



    case RS_EXPR_AWAIT: rename_closure_expr(e->u.await_expr.expr, oldn, oldl, newn, newl); break;



    case RS_EXPR_FIELD: rename_closure_expr(e->u.field.base, oldn, oldl, newn, newl); break;



    case RS_EXPR_TUPLE_INDEX: rename_closure_expr(e->u.tuple_index.base, oldn, oldl, newn, newl); break;



    case RS_EXPR_INDEX:



        rename_closure_expr(e->u.index.base, oldn, oldl, newn, newl);



        rename_closure_expr(e->u.index.index, oldn, oldl, newn, newl);



        rename_closure_expr(e->u.index.hi, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            rename_closure_expr(e->u.array_lit.elems.items[i], oldn, oldl, newn, newl);



        break;



    case RS_EXPR_ARRAY_REPEAT:



        rename_closure_expr(e->u.array_repeat.val, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            rename_closure_expr(e->u.vec_lit.repeat_val, oldn, oldl, newn, newl);



            rename_closure_expr(e->u.vec_lit.repeat_count, oldn, oldl, newn, newl);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                rename_closure_expr(e->u.vec_lit.elems.items[i], oldn, oldl, newn, newl);



        }



        break;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            rename_closure_expr(e->u.tuple_lit.elems.items[i], oldn, oldl, newn, newl);



        break;



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            rename_closure_expr(e->u.struct_lit.fields[i].value, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_PATH:



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                rename_closure_expr(e->u.path.args.items[i], oldn, oldl, newn, newl);



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                rename_closure_expr(e->u.path.fields[i].value, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_METHOD_CALL:



        rename_closure_expr(e->u.method_call.receiver, oldn, oldl, newn, newl);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            rename_closure_expr(e->u.method_call.args.items[i], oldn, oldl, newn, newl);



        break;



    case RS_EXPR_MATCH:



        rename_closure_expr(e->u.match_expr.subject, oldn, oldl, newn, newl);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            rename_closure_expr(e->u.match_expr.arms[i].guard, oldn, oldl, newn, newl);



            rename_closure_expr(e->u.match_expr.arms[i].body, oldn, oldl, newn, newl);



        }



        break;



    case RS_EXPR_IF:



        rename_closure_expr(e->u.if_expr.cond, oldn, oldl, newn, newl);



        rename_closure_block(&e->u.if_expr.then_blk, oldn, oldl, newn, newl);



        if (e->u.if_expr.has_else)



            rename_closure_block(&e->u.if_expr.else_blk, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_RANGE:



        rename_closure_expr(e->u.range_expr.lo, oldn, oldl, newn, newl);



        rename_closure_expr(e->u.range_expr.hi, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_AT_PATTERN:



        rename_closure_expr(e->u.at_pattern.subpat, oldn, oldl, newn, newl);



        break;



    case RS_EXPR_ASSERT:



        rename_closure_expr(e->u.assert_expr.cond, oldn, oldl, newn, newl);



        rename_closure_expr(e->u.assert_expr.msg, oldn, oldl, newn, newl);



        break;



    default: break;



    }



}







static void rename_closure_block(RsBlock *blk, const char *oldn, size_t oldl,



                                 const char *newn, size_t newl) {



    if (!blk) return;



    for (size_t i = 0; i < blk->count; i++) {



        RsStmt *st = blk->items[i];



        if (!st) continue;



        switch (st->kind) {



        case RS_STMT_LET: rename_closure_expr(st->u.let_s.init, oldn, oldl, newn, newl); break;



        case RS_STMT_EXPR: rename_closure_expr(st->u.expr, oldn, oldl, newn, newl); break;



        case RS_STMT_RETURN: rename_closure_expr(st->u.ret_expr, oldn, oldl, newn, newl); break;



        case RS_STMT_ASSIGN:



            rename_closure_expr(st->u.assign_s.index, oldn, oldl, newn, newl);



            rename_closure_expr(st->u.assign_s.deref_target, oldn, oldl, newn, newl);



            rename_closure_expr(st->u.assign_s.target, oldn, oldl, newn, newl);



            rename_closure_expr(st->u.assign_s.value, oldn, oldl, newn, newl);



            break;



        case RS_STMT_IF:



            rename_closure_expr(st->u.if_s.cond, oldn, oldl, newn, newl);



            rename_closure_block(&st->u.if_s.then_blk, oldn, oldl, newn, newl);



            if (st->u.if_s.has_else)



                rename_closure_block(&st->u.if_s.else_blk, oldn, oldl, newn, newl);



            break;



        case RS_STMT_WHILE:



            rename_closure_expr(st->u.while_s.cond, oldn, oldl, newn, newl);



            rename_closure_block(&st->u.while_s.body, oldn, oldl, newn, newl);



            break;



        case RS_STMT_FOR:



            rename_closure_expr(st->u.for_s.start, oldn, oldl, newn, newl);



            rename_closure_expr(st->u.for_s.end, oldn, oldl, newn, newl);



            rename_closure_block(&st->u.for_s.body, oldn, oldl, newn, newl);



            break;



        case RS_STMT_LOOP:



            rename_closure_block(&st->u.loop_s.body, oldn, oldl, newn, newl);



            break;



        case RS_STMT_BREAK:



            rename_closure_expr(st->u.ret_expr, oldn, oldl, newn, newl);



            break;



        case RS_STMT_BLOCK:



            rename_closure_block(&st->u.block_s, oldn, oldl, newn, newl);



            break;



        default: break;



        }



    }



    rename_closure_expr(blk->tail, oldn, oldl, newn, newl);



}







static const char *const *s_host_skip_closure_names = NULL;
static const size_t *s_host_skip_closure_lens = NULL;
static size_t s_host_skip_closure_count = 0;
static bool mono_skip_host_closure(const char *name, size_t len) {
    for (size_t i = 0; i < s_host_skip_closure_count; i++) {
        if (s_host_skip_closure_names && s_host_skip_closure_names[i] &&
            s_host_skip_closure_lens &&
            rs_slice_eq(s_host_skip_closure_names[i],
                        s_host_skip_closure_lens[i], name, len))
            return true;
    }
    return false;
}
static void specialize_host_closures_impl(RsModule *mod, RsFn *inst,
                                     const RsTypeKind *tp_types,
                                     const int *tp_sids, size_t tp_count,
                                     RsSpan span, bool inherited) {



    const char *names[32];



    size_t lens[32];



    size_t count = 0;



    collect_closure_names_block(&inst->body, names, lens, &count, 32);



    for (size_t ci = 0; ci < count; ci++) {
        if (mono_skip_host_closure(names[ci], lens[ci])) continue;



        int fidx = find_fn_idx(mod, names[ci], lens[ci]);



        if (fidx < 0) continue;



        RsFn orig = mod->fns[fidx];



        char nb[1024];



        int nn = snprintf(nb, sizeof(nb), "%.*s__s%zu",



                          (int)lens[ci], names[ci], mod->fn_count);



        if (nn <= 0 || (size_t)nn >= sizeof(nb)) continue;



        char *newn = (char *)rs_alloc(&mod->arena, (size_t)nn + 1);



        memcpy(newn, nb, (size_t)nn + 1);



        RsFn cf = orig;



        cf.name = newn;



        cf.name_len = (size_t)nn;



        cf.module_id = inst->module_id;



        cf.emitted_generic_copy = inst->emitted_generic_copy;



        cf.is_public = false;



        cf.export_symbol = false;



        cf.mono_instantiated = true;
        cf.template_fidx = fidx;



        cf.emitted_generic_copy = true;



        cf.export_symbol = false;



        cf.is_public = false;



        cf.from_generic_template = false;



        cf.checked = false;



        cf.body = (RsBlock){0};



        if (orig.param_count > 0) {



            cf.params = (RsParam *)rs_alloc(&mod->arena,



                                            orig.param_count * sizeof(RsParam));



            memcpy(cf.params, orig.params, orig.param_count * sizeof(RsParam));



        } else {



            cf.params = NULL;



        }



        rs_clone_block(&mod->arena, &orig.body, &cf.body);



        subst_block_types(mod, &cf.body, tp_types, tp_sids, tp_count, span);



        for (size_t pi = 0; pi < cf.param_count; pi++) {



            RsParam *cp = &cf.params[pi];



            rs_subst_generic_type(mod, &cp->type, &cp->struct_id, NULL, NULL,



                                  NULL, tp_types, tp_sids, tp_count, span);



            /* Only closures defined inside the generic host capture its



             * locals; a closure passed in from elsewhere captures the



             * caller's locals, which may coincidentally share a parameter



             * name with the host. */



            size_t cf_arity = cf.param_count >= cf.closure_cap_count
                                  ? cf.param_count - cf.closure_cap_count : 0;
            if (pi >= cf_arity && (orig.from_generic_template || inherited) &&
                (inherited || rs_type_is_unresolved(cp->type) ||
                 cp->type == RS_TY_UNKNOWN)) {



                for (size_t hi = 0; hi < inst->param_count; hi++) {



                    const RsParam *hp = &inst->params[hi];



                    if (rs_slice_eq(hp->name, hp->name_len, cp->name, cp->name_len)) {



                        cp->type = hp->type;



                        cp->struct_id = hp->struct_id;



                        cp->elem_type = hp->elem_type;



                        cp->elem_struct_id = hp->elem_struct_id;



                        cp->array_len = hp->array_len;



                        break;



                    }



                }



            }



        }



        specialize_host_closures_impl(mod, &cf, tp_types, tp_sids, tp_count,
                                      span, true);
        if (mod->fn_count == mod->fn_cap) {



            size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;



            (void)rs_module_realloc_fns(mod, ncap);



        }



        mod->fns[mod->fn_count++] = cf;



        rename_closure_block(&inst->body, names[ci], lens[ci], newn, (size_t)nn);



    }



}







static void specialize_host_closures(RsModule *mod, RsFn *inst,
                                     const RsTypeKind *tp_types,
                                     const int *tp_sids, size_t tp_count,
                                     RsSpan span) {
    specialize_host_closures_impl(mod, inst, tp_types, tp_sids, tp_count,
                                  span, false);
}
void rs_mono_specialize_host_closures(RsModule *mod, RsFn *inst,
                                      const RsTypeKind *tp_types,
                                      const int *tp_sids, size_t tp_count,
                                      RsSpan span) {
    specialize_host_closures(mod, inst, tp_types, tp_sids, tp_count, span);
}
static void specialize_host_closures_skip(RsModule *mod, RsFn *inst,
                                          const RsTypeKind *tp_types,
                                          const int *tp_sids, size_t tp_count,
                                          RsSpan span,
                                          const char *const *skip_names,
                                          const size_t *skip_lens,
                                          size_t skip_count) {
    const char *const *sv_n = s_host_skip_closure_names;
    const size_t *sv_l = s_host_skip_closure_lens;
    size_t sv_c = s_host_skip_closure_count;
    s_host_skip_closure_names = skip_names;
    s_host_skip_closure_lens = skip_lens;
    s_host_skip_closure_count = skip_count;
    specialize_host_closures_impl(mod, inst, tp_types, tp_sids, tp_count,
                                  span, false);
    s_host_skip_closure_names = sv_n;
    s_host_skip_closure_lens = sv_l;
    s_host_skip_closure_count = sv_c;
}

static void mono_infer_enclosing_struct_args(const RsModule *mod,



                                             const RsFn *tpl,



                                             RsTypeKind *tp_types,



                                             int *tp_sids) {



    if (!s_mono_cur_fn || s_mono_cur_fn_len == 0) return;



    for (size_t si = 0; si < mod->struct_count; si++) {



        const RsStructDef *sd = &mod->structs[si];



        if (!sd->is_instance || sd->template_sid < 0 ||



            (size_t)sd->template_sid >= mod->struct_count)



            continue;



        if (s_mono_cur_fn_len <= sd->name_len + 2) continue;



        if (memcmp(s_mono_cur_fn, sd->name, sd->name_len) != 0 ||



            s_mono_cur_fn[sd->name_len] != '_' ||



            s_mono_cur_fn[sd->name_len + 1] != '_')



            continue;



        const RsStructDef *tsd = &mod->structs[sd->template_sid];



        if (tpl->name_len <= tsd->name_len + 2 ||



            memcmp(tpl->name, tsd->name, tsd->name_len) != 0 ||



            tpl->name[tsd->name_len] != '_' ||



            tpl->name[tsd->name_len + 1] != '_')



            continue;



        for (size_t k = 0; k < tpl->type_param_count; k++) {



            if (!rs_type_is_unresolved(tp_types[k])) continue;



            for (size_t j = 0; j < tsd->type_param_count &&



                               j < sd->template_arg_count && j < 8; j++) {



                if (rs_slice_eq(tsd->type_params[j].name, tsd->type_params[j].len, tpl->type_params[k].name, tpl->type_params[k].len)) {



                    if (tsd->type_params[j].is_const) {



                        tp_types[k] = RS_TY_USIZE;



                        tp_sids[k] = -1;



                    } else {



                        tp_types[k] = sd->template_args[j];



                        tp_sids[k] = sd->template_arg_sids[j];



                    }



                    break;



                }



            }



        }



        return;



    }



}







static int mono_type_suffix(const RsModule *mod, RsTypeKind ty, int sid,



                            char *buf, size_t cap) {



    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count)



        return snprintf(buf, cap, "%.*s",



                        (int)mod->structs[sid].name_len, mod->structs[sid].name);



    if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count)



        return snprintf(buf, cap, "%.*s",



                        (int)mod->enums[sid].name_len, mod->enums[sid].name);



    if (ty == RS_TY_PTR || ty == RS_TY_SLICE || ty == RS_TY_TUPLE ||



        ty == RS_TY_DYN || ty == RS_TY_ARRAY)



        return rs_stable_type_suffix(mod, buf, cap, ty, sid,



                                     RS_TY_INFER, -1, 0, 0);



    return snprintf(buf, cap, "%s", rs_type_name(ty));



}







static void rewrite_generic_trait_consts_expr(RsModule *mod, RsExpr *e,



                                               const RsFn *tpl,



                                               const RsTypeKind *tp_types,



                                               const int *tp_sids,



                                               size_t argc);



static void rewrite_generic_trait_consts_block(RsModule *mod, RsBlock *b,



                                                const RsFn *tpl,



                                                const RsTypeKind *tp_types,



                                                const int *tp_sids,



                                                size_t argc) {



    if (!b) return;



    for (size_t i = 0; i < b->count; i++) {



        RsStmt *st = b->items[i];



        if (!st) continue;



        switch (st->kind) {



        case RS_STMT_LET: rewrite_generic_trait_consts_expr(mod, st->u.let_s.init, tpl, tp_types, tp_sids, argc); break;



        case RS_STMT_EXPR: rewrite_generic_trait_consts_expr(mod, st->u.expr, tpl, tp_types, tp_sids, argc); break;



        case RS_STMT_RETURN: rewrite_generic_trait_consts_expr(mod, st->u.ret_expr, tpl, tp_types, tp_sids, argc); break;



        case RS_STMT_ASSIGN:



            rewrite_generic_trait_consts_expr(mod, st->u.assign_s.value, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, st->u.assign_s.target, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, st->u.assign_s.deref_target, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, st->u.assign_s.index, tpl, tp_types, tp_sids, argc);



            break;



        case RS_STMT_IF:



            rewrite_generic_trait_consts_expr(mod, st->u.if_s.cond, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_block(mod, &st->u.if_s.then_blk, tpl, tp_types, tp_sids, argc);



            if (st->u.if_s.has_else)



                rewrite_generic_trait_consts_block(mod, &st->u.if_s.else_blk, tpl, tp_types, tp_sids, argc);



            break;



        case RS_STMT_WHILE:



            rewrite_generic_trait_consts_expr(mod, st->u.while_s.cond, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_block(mod, &st->u.while_s.body, tpl, tp_types, tp_sids, argc);



            break;



        case RS_STMT_FOR:



            rewrite_generic_trait_consts_expr(mod, st->u.for_s.start, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, st->u.for_s.end, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_block(mod, &st->u.for_s.body, tpl, tp_types, tp_sids, argc);



            break;



        case RS_STMT_LOOP:



            rewrite_generic_trait_consts_block(mod, &st->u.loop_s.body, tpl, tp_types, tp_sids, argc);



            break;



        case RS_STMT_BLOCK:



            rewrite_generic_trait_consts_block(mod, &st->u.block_s, tpl, tp_types, tp_sids, argc);



            break;



        default: break;



        }



    }



    rewrite_generic_trait_consts_expr(mod, b->tail, tpl, tp_types, tp_sids, argc);



}







static void rewrite_generic_trait_consts_expr(RsModule *mod, RsExpr *e,



                                               const RsFn *tpl,



                                               const RsTypeKind *tp_types,



                                               const int *tp_sids,



                                               size_t argc) {



    if (!e) return;



    if (e->kind == RS_EXPR_VAR && RS_STR_PREFIX_GT(e->u.var.name, e->u.var.len, "__cf_generic_trait_const__")) {



        const char *rest = e->u.var.name + 26;



        size_t rl = e->u.var.len - 26;



        const char *sep = NULL;



        for (size_t i = 0; i + 1 < rl; i++) {



            if (rest[i] == '_' && rest[i + 1] == '_') { sep = rest + i; break; }



        }



        if (sep) {



            size_t plen = (size_t)(sep - rest);



            const char *mem = sep + 2;



            size_t mlen = rl - plen - 2;



            int pidx = -1;



            for (size_t k = 0; k < tpl->type_param_count && k < argc; k++) {



                if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, rest, plen)) {



                    pidx = (int)k;



                    break;



                }



            }



            if (pidx >= 0) {



                RsTypeKind cty = tp_types[pidx];



                int csid = tp_sids[pidx];



                const char *tn = NULL;



                size_t tl = 0;



                if (cty == RS_TY_STRUCT && csid >= 0 &&



                    (size_t)csid < mod->struct_count) {



                    tn = mod->structs[csid].name;



                    tl = mod->structs[csid].name_len;



                } else if (cty == RS_TY_ENUM && csid >= 0 &&



                           (size_t)csid < mod->enum_count) {



                    tn = mod->enums[csid].name;



                    tl = mod->enums[csid].name_len;



                } else {



                    tn = rs_type_name(cty);



                    tl = strlen(tn);



                }



                int found = -1;



                if (tn && tl > 0) {



                    for (size_t ci = 0; ci < mod->const_count; ci++) {



                        const RsConstDef *cd = &mod->consts[ci];



                        if (cd->name_len == tl + 2 + mlen &&



                            memcmp(cd->name, tn, tl) == 0 &&



                            cd->name[tl] == '_' && cd->name[tl + 1] == '_' &&



                            memcmp(cd->name + tl + 2, mem, mlen) == 0) {



                            found = (int)ci;



                            break;



                        }



                    }



                }



                if (found < 0 && plen > 0) {
                    for (size_t ci = 0; ci < mod->const_count; ci++) {
                        const RsConstDef *tcd = &mod->consts[ci];
                        if (!tcd->value || tcd->name_len != plen + 2 + mlen) continue;
                        if (memcmp(tcd->name, rest, plen) != 0 ||
                            tcd->name[plen] != '_' || tcd->name[plen + 1] != '_' ||
                            memcmp(tcd->name + plen + 2, mem, mlen) != 0)
                            continue;
                        RsSpan orig_span = e->span;
                        RsExpr *cloned = rs_clone_expr(&mod->arena, tcd->value);
                        if (!cloned) break;
                        subst_expr_types(mod, cloned, tp_types, tp_sids, argc,
                                         orig_span);
                        rewrite_generic_trait_consts_expr(mod, cloned, tpl,
                                                          tp_types, tp_sids, argc);
                        *e = *cloned;
                        e->span = orig_span;
                        return;
                    }
                }
                if (found >= 0) {



                    e->kind = RS_EXPR_VAR;



                    e->u.var.name = mod->consts[found].name;



                    e->u.var.len = mod->consts[found].name_len;



                    e->struct_id = -1;



                    e->type = RS_TY_INFER;



                    e->elem_type = RS_TY_INFER;



                    e->elem_struct_id = -1;



                    e->array_len = 0;



                    return;



                }
                if (tn && tl > 0 && tpl->type_params[pidx].trait_bound) {
                    RsTypeKind aty = RS_TY_UNKNOWN;
                    int asid = -1;
                    bool ok = rs_lookup_impl_assoc_type_trait(
                            tn, tl, tpl->type_params[pidx].trait_bound,
                            tpl->type_params[pidx].trait_bound_len,
                            mem, mlen, &aty, &asid);
                    if (ok) {
                        e->kind = RS_EXPR_DEFAULT;
                        e->type = aty;
                        e->struct_id = asid;
                        e->elem_type = RS_TY_INFER;
                        e->elem_struct_id = -1;
                        e->array_len = 0;
                        return;
                    }
                }



                e->kind = RS_EXPR_DEFAULT;



                e->type = cty;



                e->struct_id = csid;



                e->elem_type = RS_TY_INFER;



                e->elem_struct_id = -1;



                e->array_len = 0;



                return;



            }



        }



    }



    switch (e->kind) {



    case RS_EXPR_UNARY: rewrite_generic_trait_consts_expr(mod, e->u.unary.operand, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_BINARY:



        rewrite_generic_trait_consts_expr(mod, e->u.binary.lhs, tpl, tp_types, tp_sids, argc);



        rewrite_generic_trait_consts_expr(mod, e->u.binary.rhs, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_CAST: rewrite_generic_trait_consts_expr(mod, e->u.cast.expr, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_RANGE:



        rewrite_generic_trait_consts_expr(mod, e->u.range_expr.lo, tpl, tp_types, tp_sids, argc);



        rewrite_generic_trait_consts_expr(mod, e->u.range_expr.hi, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_CALL:



        rewrite_generic_trait_consts_expr(mod, e->u.call.callee_expr, tpl, tp_types, tp_sids, argc);



        for (size_t i = 0; i < e->u.call.args.count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.call.args.items[i], tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.println.args.items[i], tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_IF:



        rewrite_generic_trait_consts_expr(mod, e->u.if_expr.cond, tpl, tp_types, tp_sids, argc);



        rewrite_generic_trait_consts_block(mod, &e->u.if_expr.then_blk, tpl, tp_types, tp_sids, argc);



        if (e->u.if_expr.has_else)



            rewrite_generic_trait_consts_block(mod, &e->u.if_expr.else_blk, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.struct_lit.fields[i].value, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_FIELD: rewrite_generic_trait_consts_expr(mod, e->u.field.base, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_INDEX:



        rewrite_generic_trait_consts_expr(mod, e->u.index.base, tpl, tp_types, tp_sids, argc);



        rewrite_generic_trait_consts_expr(mod, e->u.index.index, tpl, tp_types, tp_sids, argc);



        rewrite_generic_trait_consts_expr(mod, e->u.index.hi, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.array_lit.elems.items[i], tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_ARRAY_REPEAT:



        rewrite_generic_trait_consts_expr(mod, e->u.array_repeat.val, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            rewrite_generic_trait_consts_expr(mod, e->u.vec_lit.repeat_val, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, e->u.vec_lit.repeat_count, tpl, tp_types, tp_sids, argc);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                rewrite_generic_trait_consts_expr(mod, e->u.vec_lit.elems.items[i], tpl, tp_types, tp_sids, argc);



        }



        break;



    case RS_EXPR_PATH:
        if (e->from_type_param_call && e->u.path.type_name) {
            for (size_t k = 0; k < tpl->type_param_count && k < argc; k++) {
                if (rs_slice_eq(tpl->type_params[k].name,
                                tpl->type_params[k].len,
                                e->u.path.type_name,
                                e->u.path.type_len)) {
                    RsTypeKind cty = tp_types[k];
                    int csid = tp_sids[k];
                    const char *tn = NULL;
                    size_t tl = 0;
                    if (cty == RS_TY_STRUCT && csid >= 0 &&
                        (size_t)csid < mod->struct_count) {
                        tn = mod->structs[csid].name;
                        tl = mod->structs[csid].name_len;
                    } else if (cty == RS_TY_ENUM && csid >= 0 &&
                               (size_t)csid < mod->enum_count) {
                        tn = mod->enums[csid].name;
                        tl = mod->enums[csid].name_len;
                    } else if (!rs_type_is_unresolved(cty)) {
                        tn = rs_type_name(cty);
                        tl = strlen(tn);
                    }
                    if (tn && tl) {
                        e->u.path.type_name = tn;
                        e->u.path.type_len = tl;
                    }
                    break;
                }
            }
        }



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                rewrite_generic_trait_consts_expr(mod, e->u.path.args.items[i], tpl, tp_types, tp_sids, argc);



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                rewrite_generic_trait_consts_expr(mod, e->u.path.fields[i].value, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_METHOD_CALL:



        rewrite_generic_trait_consts_expr(mod, e->u.method_call.receiver, tpl, tp_types, tp_sids, argc);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.method_call.args.items[i], tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            rewrite_generic_trait_consts_expr(mod, e->u.tuple_lit.elems.items[i], tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_TUPLE_INDEX:



        rewrite_generic_trait_consts_expr(mod, e->u.tuple_index.base, tpl, tp_types, tp_sids, argc);



        break;



    case RS_EXPR_BORROW: rewrite_generic_trait_consts_expr(mod, e->u.borrow.expr, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_TRY: rewrite_generic_trait_consts_expr(mod, e->u.try_expr.expr, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_AWAIT: rewrite_generic_trait_consts_expr(mod, e->u.await_expr.expr, tpl, tp_types, tp_sids, argc); break;



    case RS_EXPR_ASSERT:
        rewrite_generic_trait_consts_expr(mod, e->u.assert_expr.cond, tpl, tp_types, tp_sids, argc);
        rewrite_generic_trait_consts_expr(mod, e->u.assert_expr.msg, tpl, tp_types, tp_sids, argc);
        break;



    case RS_EXPR_MATCH:



        rewrite_generic_trait_consts_expr(mod, e->u.match_expr.subject, tpl, tp_types, tp_sids, argc);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            rewrite_generic_trait_consts_expr(mod, e->u.match_expr.arms[i].guard, tpl, tp_types, tp_sids, argc);



            rewrite_generic_trait_consts_expr(mod, e->u.match_expr.arms[i].body, tpl, tp_types, tp_sids, argc);



        }



        break;



    default: break;



    }



}



void rs_mono_rewrite_generic_trait_calls(RsModule *mod, RsBlock *b,
                                         const RsFn *tpl,
                                         const RsTypeKind *tp_types,
                                         const int *tp_sids, size_t argc) {
    rewrite_generic_trait_consts_block(mod, b, tpl, tp_types, tp_sids, argc);
}





void rs_solve_bound_params(RsModule *mod, const RsTypeParam *tps,

                                  size_t tpc, RsTypeKind *ltypes, int *lsids) {

        /* A bound parameter left at the i64 placeholder can be unified
         * when exactly one impl of the bound trait has a concrete Self
         * type matching the (already resolved) bound arguments. */
        for (size_t bi9 = 0; bi9 < tpc; bi9++) {
            const RsTypeParam *btp9 = &tps[bi9];
            if (!btp9->trait_bound || btp9->is_const) continue;
            if (btp9->bound_on_constructed) continue;
            if (!rs_type_is_unresolved(ltypes[bi9]) &&
                !(ltypes[bi9] == RS_TY_I64 && lsids[bi9] < 0)) continue;
            RsTypeKind bself9 = RS_TY_INFER; int bsid9 = -1; bool bmulti9 = false;
            for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++) {
                const RsTraitImpl *impl9 = &mod->trait_impls[ii9];
                if (!rs_slice_eq(impl9->trait_name, impl9->trait_len, btp9->trait_bound, btp9->trait_bound_len)) continue;
                if (btp9->bound_arg_count > 0 && impl9->trait_arg_count == 0)
                    continue;
                bool args_ok9 = true;
                for (size_t ak9 = 0; ak9 < btp9->bound_arg_count; ak9++) {
                    RsTypeKind want9 = btp9->bound_arg_types[ak9];
                    int wsid9 = btp9->bound_arg_sids[ak9];
                    int pj9 = rs_type_param_sid_index(wsid9);
                    if (pj9 >= 0 && (size_t)pj9 < tpc) {
                        want9 = ltypes[pj9]; wsid9 = lsids[pj9];
                    }
                    if (rs_type_is_unresolved(want9)) continue;
                    if (ak9 < impl9->trait_arg_count) {
                        RsTypeKind have9 = impl9->trait_arg_types[ak9];
                        if (rs_type_is_unresolved(have9) ||
                            rs_type_param_sid_index(impl9->trait_arg_sids[ak9]) >= 0) continue;
                        if (have9 != want9 ||
                            ((have9 == RS_TY_STRUCT || have9 == RS_TY_ENUM ||
                              have9 == RS_TY_PTR || have9 == RS_TY_SLICE ||
                              have9 == RS_TY_TUPLE || have9 == RS_TY_ARRAY ||
                              have9 == RS_TY_DYN) &&
                             impl9->trait_arg_sids[ak9] != wsid9)) { args_ok9 = false; break; }
                    }
                }
                if (!args_ok9) continue;
                const char *stn9 = impl9->type_name;
                size_t stl9 = impl9->type_len;
                if (btp9->bound_ref_self) {
                    if (RS_STR_PREFIX_GT(stn9, stl9, "__cf_ref")) {
                        size_t spos9 = 8;
                        while (spos9 < stl9 && stn9[spos9] >= '0' && stn9[spos9] <= '9') spos9++;
                        if (spos9 < stl9 && stn9[spos9] == '_') { stn9 += spos9 + 1; stl9 -= spos9 + 1; }
                        else continue;
                    } else if (stl9 > 1 && stn9[0] == '&') {
                        stn9++; stl9--;
                        if (RS_STR_PREFIX_GT(stn9, stl9, "mut ")) { stn9 += 4; stl9 -= 4; }
                    } else continue;
                }
                RsTypeKind st9 = rs_parse_type_name(impl9->type_name, impl9->type_len);
                int ssid9 = -1;
                if (st9 == RS_TY_INFER) {
                    ssid9 = rs_find_struct(mod, stn9, stl9);
                    if (ssid9 >= 0 && mod->structs[ssid9].type_param_count > 0) continue;
                    if (ssid9 >= 0) st9 = RS_TY_STRUCT;
                    else {
                        ssid9 = rs_find_enum(mod, stn9, stl9);
                        if (ssid9 >= 0) st9 = RS_TY_ENUM;
                    }
                }
                if (st9 == RS_TY_INFER) continue;
                if (bself9 == RS_TY_INFER) { bself9 = st9; bsid9 = ssid9; }
                else if (bself9 != st9 || bsid9 != ssid9) bmulti9 = true;
            }
            if (!bmulti9 && bself9 != RS_TY_INFER) {
                ltypes[bi9] = bself9; lsids[bi9] = bsid9;
            }
        }

        /* Bound-argument solving: `T: Convert<U>` with T known and
         * U unresolved — bind U from the unique impl for T. */
        for (size_t bi9 = 0; bi9 < tpc; bi9++) {
            const RsTypeParam *btp9 = &tps[bi9];
            if (!btp9->trait_bound || btp9->is_const) continue;
            if (btp9->bound_on_constructed) continue;
            if (rs_type_is_unresolved(ltypes[bi9]) ||
                (ltypes[bi9] == RS_TY_I64 && lsids[bi9] < 0))
                continue;
            const char *sname9 = NULL;
            size_t snlen9 = 0;
            char sbuf9[64];
            if (ltypes[bi9] == RS_TY_STRUCT && lsids[bi9] >= 0 &&
                (size_t)lsids[bi9] < mod->struct_count) {
                sname9 = mod->structs[lsids[bi9]].name;
                snlen9 = mod->structs[lsids[bi9]].name_len;
            } else if (ltypes[bi9] == RS_TY_ENUM && lsids[bi9] >= 0 &&
                       (size_t)lsids[bi9] < mod->enum_count) {
                sname9 = mod->enums[lsids[bi9]].name;
                snlen9 = mod->enums[lsids[bi9]].name_len;
            } else {
                const char *pn9 = rs_type_name(ltypes[bi9]);
                if (!pn9) continue;
                snprintf(sbuf9, sizeof(sbuf9), "%s", pn9);
                sname9 = sbuf9;
                snlen9 = strlen(sbuf9);
            }
            for (size_t ak9 = 0; ak9 < btp9->bound_arg_count; ak9++) {
                int pj9 = rs_type_param_sid_index(btp9->bound_arg_sids[ak9]);
                if (pj9 < 0 || (size_t)pj9 >= tpc) continue;
                if (pj9 == (int)bi9) continue;
                if (!rs_type_is_unresolved(ltypes[pj9]) &&
                    !(ltypes[pj9] == RS_TY_I64 && lsids[pj9] < 0))
                    continue;
                RsTypeKind cand9 = RS_TY_INFER;
                int csid9 = -1;
                bool multi9 = false;
                for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++) {
                    const RsTraitImpl *impl9 = &mod->trait_impls[ii9];
                    if (!rs_slice_eq(impl9->trait_name, impl9->trait_len, btp9->trait_bound, btp9->trait_bound_len))
                        continue;
                    if (!rs_slice_eq(impl9->type_name, impl9->type_len, sname9, snlen9))
                        continue;
                    if (ak9 >= impl9->trait_arg_count) continue;
                    RsTypeKind have9 = impl9->trait_arg_types[ak9];
                    int hsid9 = impl9->trait_arg_sids[ak9];
                    if (rs_type_is_unresolved(have9) ||
                        rs_type_param_sid_index(hsid9) >= 0)
                        continue;
                    if (cand9 == RS_TY_INFER) { cand9 = have9; csid9 = hsid9; }
                    else if (cand9 != have9 || csid9 != hsid9) multi9 = true;
                }
                if (!multi9 && cand9 != RS_TY_INFER) {
                    ltypes[pj9] = cand9;
                    lsids[pj9] = csid9;
                }
            }
        }

        /* HRTB ref-subject solving: `for<'a> &'a T: Bar<'b>` with T
         * unresolved — bind T from the unique `&Concrete` impl. */
        for (size_t bi9 = 0; bi9 < tpc; bi9++) {
            const RsTypeParam *btp9 = &tps[bi9];
            if (!btp9->bound_ref_self || !btp9->trait_bound || btp9->is_const)
                continue;
            if (btp9->bound_on_constructed) continue;
            if (!rs_type_is_unresolved(ltypes[bi9]) &&
                !(ltypes[bi9] == RS_TY_I64 && lsids[bi9] < 0))
                continue;
            RsTypeKind cand9 = RS_TY_INFER;
            int csid9 = -1;
            bool multi9 = false;
            for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++) {
                const RsTraitImpl *impl9 = &mod->trait_impls[ii9];
                if (!rs_slice_eq(impl9->trait_name, impl9->trait_len, btp9->trait_bound, btp9->trait_bound_len))
                    continue;
                if (btp9->bound_arg_count > 0 && impl9->trait_arg_count == 0)
                    continue;
                const char *tn9 = impl9->type_name;
                size_t tl9 = impl9->type_len;
                if (RS_STR_PREFIX_GT(tn9, tl9, "__cf_ref")) {
                    size_t spos9 = 8;
                    while (spos9 < tl9 && tn9[spos9] >= '0' && tn9[spos9] <= '9')
                        spos9++;
                    if (spos9 < tl9 && tn9[spos9] == '_') spos9++;
                    tn9 += spos9;
                    tl9 -= spos9;
                } else if (tl9 > 1 && tn9[0] == '&') {
                    tn9++;
                    tl9--;
                    if (RS_STR_PREFIX_GT(tn9, tl9, "mut ")) {
                        tn9 += 4;
                        tl9 -= 4;
                    }
                } else {
                    continue;
                }
                RsTypeKind st9 = rs_parse_type_name(tn9, tl9);
                int ssid9 = -1;
                if (st9 == RS_TY_INFER) {
                    ssid9 = rs_find_struct(mod, tn9, tl9);
                    if (ssid9 >= 0 && mod->structs[ssid9].type_param_count > 0)
                        continue;
                    if (ssid9 >= 0) st9 = RS_TY_STRUCT;
                    else {
                        ssid9 = rs_find_enum(mod, tn9, tl9);
                        if (ssid9 >= 0) st9 = RS_TY_ENUM;
                    }
                }
                if (st9 == RS_TY_INFER) continue;
                if (cand9 == RS_TY_INFER) { cand9 = st9; csid9 = ssid9; }
                else if (cand9 != st9 || csid9 != ssid9) multi9 = true;
            }
            if (!multi9 && cand9 != RS_TY_INFER) {
                ltypes[bi9] = cand9;
                lsids[bi9] = csid9;
            }
        }

        /* Constructed-subject solving: `where Option<T>: Foo` with T
         * at an integer placeholder (or unsatisfied) — bind T from
         * the impls' Self instance arguments. Multiple candidates
         * resolve to the i32 integer fallback, mirroring Rust. */
        for (size_t bi9 = 0; bi9 < tpc; bi9++) {
            const RsTypeParam *btp9 = &tps[bi9];
            if (!btp9->bound_on_constructed || !btp9->trait_bound ||
                btp9->is_const)
                continue;
            RsTypeKind cur9 = ltypes[bi9];
            int csid9 = lsids[bi9];
            bool int9 = cur9 >= RS_TY_BOOL && cur9 <= RS_TY_F64;
            if (!rs_type_is_unresolved(cur9) && !int9) continue;
            RsTypeKind cands9[16];
            int csids9[16];
            size_t ncand9 = 0;
            bool satisfied9 = false;
            for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++) {
                const RsTraitImpl *impl9 = &mod->trait_impls[ii9];
                if (!rs_slice_eq(impl9->trait_name, impl9->trait_len, btp9->trait_bound, btp9->trait_bound_len))
                    continue;
                if (btp9->bound_arg_count > 0 && impl9->trait_arg_count == 0)
                    continue;
                bool args_ok9 = true;
                for (size_t ak9 = 0; ak9 < btp9->bound_arg_count; ak9++) {
                    RsTypeKind want9 = btp9->bound_arg_types[ak9];
                    int wsid9 = btp9->bound_arg_sids[ak9];
                    int pj9 = rs_type_param_sid_index(wsid9);
                    if (pj9 >= 0 && (size_t)pj9 < tpc) {
                        want9 = ltypes[pj9]; wsid9 = lsids[pj9];
                    }
                    if (rs_type_is_unresolved(want9)) continue;
                    if (ak9 < impl9->trait_arg_count) {
                        RsTypeKind have9 = impl9->trait_arg_types[ak9];
                        if (rs_type_is_unresolved(have9) ||
                            rs_type_param_sid_index(impl9->trait_arg_sids[ak9]) >= 0)
                            continue;
                        if (have9 != want9 ||
                            ((have9 == RS_TY_STRUCT || have9 == RS_TY_ENUM ||
                              have9 == RS_TY_PTR || have9 == RS_TY_SLICE ||
                              have9 == RS_TY_TUPLE || have9 == RS_TY_ARRAY ||
                              have9 == RS_TY_DYN) &&
                             impl9->trait_arg_sids[ak9] != wsid9)) { args_ok9 = false; break; }
                    }
                }
                if (!args_ok9) continue;
                RsTypeKind ak9 = RS_TY_INFER;
                int asid9 = -1;
                int def9 = rs_find_enum(mod, impl9->type_name, impl9->type_len);
                if (def9 >= 0 && !mod->enums[def9].is_instance) def9 = -1;
                if (def9 < 0) {
                    int sdef9 = rs_find_struct(mod, impl9->type_name,
                                               impl9->type_len);
                    if (sdef9 >= 0 && mod->structs[sdef9].is_instance) {
                        const RsStructDef *sd9 = &mod->structs[sdef9];
                        int ap9 = btp9->bound_self_arg_pos;
                        if (ap9 >= 0 && (size_t)ap9 < sd9->template_arg_count) {
                            ak9 = sd9->template_args[ap9];
                            asid9 = sd9->template_arg_sids[ap9];
                        }
                    }
                } else {
                    const RsEnumDef *ed9 = &mod->enums[def9];
                    int ap9 = btp9->bound_self_arg_pos;
                    if (ap9 >= 0 && (size_t)ap9 < ed9->template_arg_count) {
                        ak9 = ed9->template_args[ap9];
                        asid9 = ed9->template_arg_sids[ap9];
                    }
                }
                if (ak9 == RS_TY_INFER || rs_type_is_unresolved(ak9)) continue;
                if (ak9 == cur9 &&
                    ((ak9 == RS_TY_STRUCT || ak9 == RS_TY_ENUM ||
                      ak9 == RS_TY_PTR || ak9 == RS_TY_SLICE ||
                      ak9 == RS_TY_TUPLE || ak9 == RS_TY_ARRAY ||
                      ak9 == RS_TY_DYN) ? asid9 == csid9 : true))
                    satisfied9 = true;
                bool dup9 = false;
                for (size_t ci9 = 0; ci9 < ncand9; ci9++)
                    if (cands9[ci9] == ak9 && csids9[ci9] == asid9) dup9 = true;
                if (!dup9 && ncand9 < 16) {
                    cands9[ncand9] = ak9;
                    csids9[ncand9] = asid9;
                    ncand9++;
                }
            }
            if (satisfied9 || !ncand9) continue;
            if (ncand9 == 1) {
                ltypes[bi9] = cands9[0];
                lsids[bi9] = csids9[0];
            } else if (int9) {
                for (size_t ci9 = 0; ci9 < ncand9; ci9++)
                    if (cands9[ci9] == RS_TY_I32) {
                        ltypes[bi9] = RS_TY_I32;
                        lsids[bi9] = csids9[ci9];
                        break;
                    }
            }
        }

}

static const char *mono_instantiate(RsModule *mod, int owner_module_id, int tpl_idx,



                                    const RsTypeKind *tp_types, const int *tp_sids,



                                    const RsTypeKind *tp_elem_types,



                                    const int *tp_elem_sids,



                                    const size_t *tp_arr_lens,



                                    const size_t *const_args,



                                    size_t *out_len) {



    const RsFn *tpl = &mod->fns[tpl_idx];
    {
        /* Record specialization provenance for virtual diagnostics. */
        char pbuf[512];
        size_t pn = (size_t)snprintf(pbuf, sizeof(pbuf), "%.*s",
                                     (int)tpl->name_len, tpl->name);
        for (size_t pz = 0; pz < tpl->type_param_count && pn < sizeof(pbuf) - 8;
             pz++) {
            char tb[96];
            if (pz < 8 && tp_types) {
                if (tp_types[pz] == RS_TY_STRUCT && tp_sids[pz] >= 0 &&
                    (size_t)tp_sids[pz] < mod->struct_count)
                    snprintf(tb, sizeof(tb), "%.*s",
                             (int)mod->structs[tp_sids[pz]].name_len,
                             mod->structs[tp_sids[pz]].name);
                else if (tp_types[pz] == RS_TY_ENUM && tp_sids[pz] >= 0 &&
                         (size_t)tp_sids[pz] < mod->enum_count)
                    snprintf(tb, sizeof(tb), "%.*s",
                             (int)mod->enums[tp_sids[pz]].name_len,
                             mod->enums[tp_sids[pz]].name);
                else
                    snprintf(tb, sizeof(tb), "%s",
                             rs_type_name(tp_types[pz]));
            } else {
                snprintf(tb, sizeof(tb), "?");
            }
            pn += (size_t)snprintf(pbuf + pn, sizeof(pbuf) - pn, "%s%.*s",
                                   pz ? ", " : "<", (int)strlen(tb), tb);
        }
        if (tpl->type_param_count > 0 && pn < sizeof(pbuf) - 2)
            pn += (size_t)snprintf(pbuf + pn, sizeof(pbuf) - pn, ">");
        if (s_virtual_mode) {
            if (s_mono_cur_fn && s_mono_cur_fn_len) {
                size_t pn2 = strlen(pbuf);
                snprintf(pbuf + pn2, sizeof(pbuf) - pn2, " <- %.*s",
                         (int)(s_mono_cur_fn_len < 120 ? s_mono_cur_fn_len : 120),
                         s_mono_cur_fn);
            }
            cf_diag_provenance_push("instantiate", pbuf);
        }
    }

    if (getenv("CF_TRACE_TYPE") && (memmem(tpl->name, tpl->name_len, "Tree", 4) ||
                                    memmem(tpl->name, tpl->name_len, "render", 6))) {
        fprintf(stderr, "TRACE monoinst tpl=%.*s ntp=%zu curfn=%.*s\n",
                (int)tpl->name_len, tpl->name, (size_t)tpl->type_param_count,
                (int)(s_mono_cur_fn_len ? s_mono_cur_fn_len : 0),
                s_mono_cur_fn ? s_mono_cur_fn : "");
        for (size_t z = 0; z < tpl->type_param_count; z++) {
            const char *nm9 = "?";
            if (tp_types[z] == RS_TY_STRUCT && tp_sids[z] >= 0 &&
                (size_t)tp_sids[z] < mod->struct_count)
                nm9 = mod->structs[tp_sids[z]].name;
            fprintf(stderr, "TRACE  arg%d ty=%d sid=%d sname=%s\n", (int)z,
                    (int)tp_types[z], tp_sids[z], nm9);
        }
    }

    RsTypeKind ltypes[8];



    int lsids[8];



    if (tpl->type_param_count > 0 && tpl->type_param_count <= 8) {



        memcpy(ltypes, tp_types, tpl->type_param_count * sizeof(RsTypeKind));



        memcpy(lsids, tp_sids, tpl->type_param_count * sizeof(int));



        rs_infer_assoc_bound_params(mod, tpl->type_params,



                                    tpl->type_param_count, ltypes, lsids);



        rs_solve_bound_params(mod, tpl->type_params,

                            tpl->type_param_count, ltypes, lsids);

        /* Float literals default to f64; when the bound is
         * implemented only by f32, the literal is f32 (Rust float
         * inference against the bound). */
        for (size_t i = 0; i < tpl->type_param_count; i++) {
            if (ltypes[i] != RS_TY_F64 || !tpl->type_params[i].trait_bound)
                continue;
            const char *tb9 = tpl->type_params[i].trait_bound;
            size_t tbl9 = tpl->type_params[i].trait_bound_len;
            if (rs_find_trait(mod, tb9, tbl9) < 0) continue;
            if (!has_trait_impl(mod, tb9, tbl9, "f64", 3, 0) &&
                has_trait_impl(mod, tb9, tbl9, "f32", 3, 0)) {
                ltypes[i] = RS_TY_F32;
                lsids[i] = -1;
            }
        }

        tp_types = ltypes;



        tp_sids = lsids;



    }



    for (size_t i = 0; i < tpl->type_param_count; i++) {



        if (!tpl->type_params[i].trait_bound) continue;



        /* i64 with no struct id is the placeholder used when a generic type



         * argument cannot be inferred yet (for example nested `&Arc<W>`



         * parameters). Don't emit a bogus trait-bound diagnostic for it. */



        if (rs_type_is_unresolved(tp_types[i]) ||



            (tp_types[i] == RS_TY_I64 && tp_sids[i] < 0)) {



            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, tpl->span);



            continue;



        }



        const char *tn = rs_type_name(tp_types[i]);



        size_t tl = strlen(tn);



        if (tp_types[i] == RS_TY_PTR && tp_sids[i] >= 0 &&
            (size_t)tp_sids[i] < mod->ptr_count &&
            !mod->ptrs[tp_sids[i]].is_fn && !mod->ptrs[tp_sids[i]].is_raw) {
            size_t rl9 = 0;
            const char *rn9 = rs_tuple_impl_inst_name(mod, tp_types[i],
                                                      tp_sids[i], &rl9);
            /* Instantiating a ref impl appends method fns; refresh tpl. */
            tpl = &mod->fns[tpl_idx];
            if (rn9 && rl9 > 0) {
                tn = rn9;
                tl = rl9;
            }
        } else if (tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0) {



            tn = mod->structs[tp_sids[i]].name;



            tl = mod->structs[tp_sids[i]].name_len;



        } else if (tp_types[i] == RS_TY_ENUM && tp_sids[i] >= 0) {



            tn = mod->enums[tp_sids[i]].name;



            tl = mod->enums[tp_sids[i]].name_len;



        }



        bool is_builtin_scalar = (tp_types[i] >= RS_TY_BOOL && tp_types[i] <= RS_TY_F64) ||



                                 tp_types[i] == RS_TY_SLICE || tp_types[i] == RS_TY_PTR;



        const char *tb = tpl->type_params[i].trait_bound;



        size_t tbl = tpl->type_params[i].trait_bound_len;



        static const char *const scalar_traits[] = {



            "Copy", "Clone", "PartialEq", "Eq", "PartialOrd", "Ord", "Hash",



            "Debug", "Display", "Default", "Sized", "Send", "Sync", "Unpin", "UnwindSafe", "RefUnwindSafe",



            "From", "Into", "TryFrom", "TryInto", "Add", "Sub", "Mul", "Div",



            "Rem", "Neg", "Shl", "Shr", "BitAnd", "BitOr", "BitXor", "Not",



            "AddAssign", "SubAssign", "MulAssign", "DivAssign", "RemAssign",



            "FromStr", "ToString", "Iterator", "IntoIterator"



        };



        bool is_copy_clone = false;



        for (size_t si = 0; si < sizeof(scalar_traits) / sizeof(scalar_traits[0]); si++) {



            if (strlen(scalar_traits[si]) == tbl &&



                memcmp(tb, scalar_traits[si], tbl) == 0) {



                is_copy_clone = true;



                break;



            }



        }



        /* A dyn Trait value satisfies a Trait bound (and Sized
         * bounds are vacuous here): the object was built from an
         * impl of exactly this trait. */
        bool dyn_satisfies9 = false;

        if (tp_types[i] == RS_TY_DYN || tp_types[i] == RS_TY_PTR) {
            int did9 = -1;

            if (tp_types[i] == RS_TY_DYN && tp_sids[i] >= 0 &&
                (size_t)tp_sids[i] < mod->dyn_count)
                did9 = tp_sids[i];
            else if (tp_types[i] == RS_TY_PTR && tp_sids[i] >= 0 &&
                     (size_t)tp_sids[i] < mod->ptr_count &&
                     mod->ptrs[tp_sids[i]].elem_type == RS_TY_DYN &&
                     mod->ptrs[tp_sids[i]].elem_struct_id >= 0 &&
                     (size_t)mod->ptrs[tp_sids[i]].elem_struct_id < mod->dyn_count)
                did9 = mod->ptrs[tp_sids[i]].elem_struct_id;

            if (did9 >= 0) {
                const RsDynDef *dd9 = &mod->dyns[did9];
                const char *seg9 = dd9->trait_name;
                size_t sl9 = dd9->trait_len;

                for (size_t k9 = 0; k9 + 1 < dd9->trait_len; k9++)
                    if (dd9->trait_name[k9] == '_' && dd9->trait_name[k9 + 1] == '_') {
                        seg9 = dd9->trait_name + k9 + 2;
                        sl9 = dd9->trait_len - k9 - 2;
                    }

                if (rs_slice_eq(seg9, sl9, tb, tbl))
                            dyn_satisfies9 = true;
                        /* dyn Sub satisfies bounds of Sub's supertraits. */
                        if (!dyn_satisfies9) {
                            int tid9 = rs_find_trait(mod, seg9, sl9);

                            if (tid9 >= 0) {
                                const RsTraitDef *td9 = &mod->traits[tid9];

                                for (size_t si9 = 0; si9 < td9->supertrait_count; si9++)
                                    if (rs_slice_eq(td9->supertraits[si9], td9->supertrait_lens[si9], tb, tbl))
                                        dyn_satisfies9 = true;
                            }
                        }
                if ((rs_slice_eq(seg9, sl9, tb, tbl)) ||
                    (RS_STR_EQ(tb, tbl, "Sized")))
                    dyn_satisfies9 = true;
            }
        }

        /* HRTB ref-subject bounds (`&'a T: Bar`) are satisfied by an
         * impl for &Concrete, registered under the synth ref name. */
        bool ref_self_ok9 = false;
        if (tpl->type_params[i].bound_ref_self) {
            char synth9[256];
            const char *pfxs9[3] = { "__cf_ref1_", "__cf_ref2_", "&" };
            for (size_t pi9 = 0; pi9 < 3 && !ref_self_ok9; pi9++) {
                size_t pl9 = strlen(pfxs9[pi9]);
                if (pl9 + tl >= sizeof(synth9)) continue;
                memcpy(synth9, pfxs9[pi9], pl9);
                memcpy(synth9 + pl9, tn, tl);
                if (has_trait_impl(mod, tb, tbl, synth9, pl9 + tl, 0))
                    ref_self_ok9 = true;
            }
        }

        /* Constructed-subject bounds (`where Option<T>: Foo`) are
         * satisfied by an impl whose Self instance shares the
         * subject's template and binds this parameter's type. */
        bool constructed_ok9 = false;
        if (tpl->type_params[i].bound_on_constructed) {
            const RsTypeParam *btp9 = &tpl->type_params[i];
            int tmpl9 = -1;
            if (btp9->bound_self_type == RS_TY_ENUM && btp9->bound_self_sid >= 0 &&
                (size_t)btp9->bound_self_sid < mod->enum_count)
                tmpl9 = mod->enums[btp9->bound_self_sid].template_eid;
            else if (btp9->bound_self_type == RS_TY_STRUCT &&
                     btp9->bound_self_sid >= 0 &&
                     (size_t)btp9->bound_self_sid < mod->struct_count)
                tmpl9 = mod->structs[btp9->bound_self_sid].template_sid;
            if (tmpl9 >= 0) {
                for (size_t ii9 = 0; ii9 < mod->trait_impl_count && !constructed_ok9; ii9++) {
                    const RsTraitImpl *impl9 = &mod->trait_impls[ii9];
                    if (!rs_slice_eq(impl9->trait_name, impl9->trait_len, tb, tbl))
                        continue;
                    int ap9 = btp9->bound_self_arg_pos;
                    int edef9 = rs_find_enum(mod, impl9->type_name, impl9->type_len);
                    if (edef9 >= 0 && mod->enums[edef9].is_instance &&
                        mod->enums[edef9].template_eid == tmpl9 &&
                        btp9->bound_self_type == RS_TY_ENUM &&
                        ap9 >= 0 && (size_t)ap9 < mod->enums[edef9].template_arg_count) {
                        RsTypeKind ak9 = mod->enums[edef9].template_args[ap9];
                        int asid9 = mod->enums[edef9].template_arg_sids[ap9];
                        if (ak9 == tp_types[i] &&
                            ((ak9 == RS_TY_STRUCT || ak9 == RS_TY_ENUM ||
                              ak9 == RS_TY_PTR || ak9 == RS_TY_SLICE ||
                              ak9 == RS_TY_TUPLE || ak9 == RS_TY_ARRAY ||
                              ak9 == RS_TY_DYN) ? asid9 == tp_sids[i] : true))
                            constructed_ok9 = true;
                    }
                    int sdef9 = rs_find_struct(mod, impl9->type_name, impl9->type_len);
                    if (sdef9 >= 0 && mod->structs[sdef9].is_instance &&
                        mod->structs[sdef9].template_sid == tmpl9 &&
                        btp9->bound_self_type == RS_TY_STRUCT &&
                        ap9 >= 0 && (size_t)ap9 < mod->structs[sdef9].template_arg_count) {
                        RsTypeKind ak9 = mod->structs[sdef9].template_args[ap9];
                        int asid9 = mod->structs[sdef9].template_arg_sids[ap9];
                        if (ak9 == tp_types[i] &&
                            ((ak9 == RS_TY_STRUCT || ak9 == RS_TY_ENUM ||
                              ak9 == RS_TY_PTR || ak9 == RS_TY_SLICE ||
                              ak9 == RS_TY_TUPLE || ak9 == RS_TY_ARRAY ||
                              ak9 == RS_TY_DYN) ? asid9 == tp_sids[i] : true))
                            constructed_ok9 = true;
                    }
                }
            }
        }

        bool trait_declared = rs_find_trait(mod, tb, tbl) >= 0;



        if (tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0 &&



            (size_t)tp_sids[i] < mod->struct_count &&



            !has_trait_impl(mod, tb, tbl, tn, tl, 0))



            rs_activate_struct_instance_force(mod, tp_sids[i]);



        /* Struct impls are registered, so an empty impl set is conclusive
         * for a concrete struct. Non-struct impls can be missing. */
        bool any_impl_info9 = tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0 &&
                              (size_t)tp_sids[i] < mod->struct_count;
        if (tp_types[i] == RS_TY_PTR && tp_sids[i] >= 0 &&
            (size_t)tp_sids[i] < mod->ptr_count &&
            !mod->ptrs[tp_sids[i]].is_fn)
            any_impl_info9 = true;

        for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++)
            if (rs_slice_eq(mod->trait_impls[ii9].trait_name, mod->trait_impls[ii9].trait_len, tb, tbl))
                any_impl_info9 = true;
        for (size_t ii9 = 0; ii9 < mod->blanket_impl_count; ii9++)
            if (rs_slice_eq(mod->blanket_impls[ii9].trait_name, mod->blanket_impls[ii9].trait_len, tb, tbl))
                any_impl_info9 = true;

        if (getenv("CF_TRACE_TYPE") && any_impl_info9 && !has_trait_impl(mod, tb, tbl, tn, tl, 0) && trait_declared) {
            fprintf(stderr, "TRACE typefail tpl=%.*s tp[%zu]=%.*s sid=%d ty=%d\n",
                    (int)tpl->name_len, tpl->name, i, (int)tl, tn, tp_sids[i], (int)tp_types[i]);
            if (tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0 &&
                (size_t)tp_sids[i] < mod->struct_count) {
                const RsStructDef *sd9 = &mod->structs[tp_sids[i]];
                fprintf(stderr, "TRACE  struct=%.*s inst=%d tmpl_sid=%d targs=%zu\n",
                        (int)sd9->name_len, sd9->name, sd9->is_instance,
                        sd9->template_sid, sd9->template_arg_count);
                for (size_t z = 0; z < sd9->template_arg_count && z < 4; z++) {
                    const char *an9 = "?";
                    if (sd9->template_args[z] == RS_TY_STRUCT &&
                        sd9->template_arg_sids[z] >= 0 &&
                        (size_t)sd9->template_arg_sids[z] < mod->struct_count)
                        an9 = mod->structs[sd9->template_arg_sids[z]].name;
                    fprintf(stderr, "TRACE   arg[%zu] ty=%d sid=%d name=%s\n",
                            z, (int)sd9->template_args[z],
                            sd9->template_arg_sids[z], an9);
                }
            }
            for (size_t ii9 = 0; ii9 < mod->trait_impl_count; ii9++) {
                const RsTraitImpl *imp9 = &mod->trait_impls[ii9];
                if (rs_slice_eq(imp9->trait_name, imp9->trait_len, tb, tbl))
                    fprintf(stderr, "TRACE  impl for %.*s -> %.*s\n",
                            (int)imp9->type_len, imp9->type_name,
                            (int)imp9->trait_len, imp9->trait_name);
            }
        }
        if (any_impl_info9 && !dyn_satisfies9 && !constructed_ok9 && !(is_builtin_scalar && is_copy_clone) &&



            !ref_self_ok9 && !has_trait_impl(mod, tb, tbl, tn, tl, 0) && trait_declared) {



            cf_micro_diag_error_at(tpl->span.line, tpl->span.col,



                                   "type '%.*s' does not implement trait '%.*s' required by '%.*s'",



                                   (int)tl, tn,



                                   (int)tpl->type_params[i].trait_bound_len,



                                   tpl->type_params[i].trait_bound,



                                   (int)tpl->name_len, tpl->name);



        }



    }



    char buf[256];



    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);



    for (size_t i = 0; i < tpl->type_param_count && n < (int)sizeof(buf) - 16; i++) {



        if (tpl->type_params[i].is_const) {



            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__c%zu",



                          const_args ? const_args[i] : 0);



            continue;



        }



        char tbuf[192];



        mono_type_suffix(mod, tp_types[i], tp_sids[i], tbuf, sizeof(tbuf));



        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%s", tbuf);



        /* Arrays carry their element type and length outside the suffix. */



        if (tp_types[i] == RS_TY_ARRAY)



            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "_a%d_%zu",



                          (int)(tp_elem_types ? tp_elem_types[i] : RS_TY_INFER),



                          tp_arr_lens ? tp_arr_lens[i] : 0);



    }



    size_t mlen = (size_t)n;



    *out_len = mlen;







    int existing = find_fn_idx(mod, buf, mlen);



    if (existing >= 0) {
        if (s_virtual_mode) mod->fns[existing].virtual_reachable = true;
        if (s_virtual_mode) cf_diag_provenance_pop();
        return mod->fns[existing].name;
    }







    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);



    memcpy(mangled, buf, mlen + 1);







    RsFn inst;



    memset(&inst, 0, sizeof(inst));



    inst.mono_instantiated = true;
    inst.virtual_reachable = s_virtual_mode;



    inst.emitted_generic_copy = true;



    inst.export_symbol = false;



    inst.is_public = false;



    inst.name = mangled;



    inst.name_len = mlen;



    inst.param_count = tpl->param_count;



    memcpy(inst.substitutions, tp_types, tpl->type_param_count * sizeof(*tp_types));

    inst.diverges = tpl->diverges;

    inst.is_unsafe = tpl->is_unsafe;
    inst.body_unsafe = tpl->body_unsafe;

    inst.attrs = tpl->attrs;



    inst.span = tpl->span;



    inst.module_id = owner_module_id >= 0 ? owner_module_id : tpl->module_id;



    inst.source_path = tpl->source_path;



    inst.source = tpl->source;



    inst.template_fidx = tpl_idx;



    inst.template_arg_count = tpl->type_param_count < 8 ? tpl->type_param_count : 8;



    for (size_t ai = 0; ai < inst.template_arg_count; ai++) {



        inst.template_args[ai] = tp_types[ai];



        inst.template_arg_sids[ai] = tp_sids[ai];



        inst.template_arg_elem_types[ai] =



            tp_elem_types ? tp_elem_types[ai] : RS_TY_INFER;



        inst.template_arg_elem_sids[ai] = tp_elem_sids ? tp_elem_sids[ai] : -1;



        inst.template_arg_array_lens[ai] = tp_arr_lens ? tp_arr_lens[ai] : 0;
        inst.template_const_args[ai] = const_args ? const_args[ai] : 0;



    }



    inst.inferred_ret = tpl->inferred_ret;



    if (tpl->param_count > 0) {



        inst.params = (RsParam *)rs_alloc(&mod->arena, tpl->param_count * sizeof(RsParam));



        for (size_t i = 0; i < tpl->param_count; i++) {



            inst.params[i] = tpl->params[i];



            if (inst.params[i].array_len_param1 > 0 && const_args &&



                inst.params[i].array_len_param1 - 1 < 8)



                inst.params[i].array_len =



                    const_args[inst.params[i].array_len_param1 - 1];



            bool param_specialized = false;
            if (tpl->params[i].type_param) {



                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) {



                        if (rs_type_is_unresolved(tp_types[k]) &&



                            tpl->type_params[k].has_iter_item) {



                            RsTypeKind ity = tpl->type_params[k].iter_item_type;



                            int isid = tpl->type_params[k].iter_item_sid;



                            if (rs_type_is_unresolved(ity)) {



                                ity = RS_TY_I64;



                                isid = -1;



                            }



                            int abs = rs_intern_abstract_iter(mod, ity, isid);



                            inst.params[i].type = RS_TY_STRUCT;



                            inst.params[i].struct_id = abs;
                            param_specialized = true;



                        } else {



                            inst.params[i].type = tp_types[k];



                            inst.params[i].struct_id = tp_sids[k];
                            param_specialized = true;



                        }



                        inst.params[i].type_param = NULL;



                        inst.params[i].type_param_len = 0;



                        break;



                    }



                }



            }



            if (!param_specialized)
                rs_subst_generic_type_ex(mod, &inst.params[i].type,
                                     &inst.params[i].struct_id,
                                     inst.params[i].type == RS_TY_ARRAY ? &inst.params[i].elem_type : NULL,
                                     inst.params[i].type == RS_TY_ARRAY ? &inst.params[i].elem_struct_id : NULL,
                                     inst.params[i].type == RS_TY_ARRAY ? &inst.params[i].array_len : NULL,



                                     tp_types, tp_sids, tpl->type_param_count,



                                     tpl->span, tp_elem_types, tp_elem_sids,



                                     tp_arr_lens);



        }



    }



    if (getenv("CF_TRACE_TYPE") && (memmem(tpl->name, tpl->name_len, "Tree", 4) ||
                                    memmem(tpl->name, tpl->name_len, "render", 6))) {
        for (size_t pi9 = 0; pi9 < inst.param_count; pi9++)
            fprintf(stderr, "TRACE  instparam[%zu] name=%.*s ty=%d sid=%d isref=%d\n",
                    pi9, (int)inst.params[pi9].name_len, inst.params[pi9].name,
                    (int)inst.params[pi9].type, inst.params[pi9].struct_id,
                    inst.params[pi9].is_ref);
    }
    inst.ret_type = tpl->ret_type;



    inst.ret_struct_id = tpl->ret_struct_id;
    inst.ret_elem_type = tpl->ret_elem_type;
    inst.ret_elem_struct_id = tpl->ret_elem_struct_id;
    inst.ret_array_len = tpl->ret_array_len;
    inst.ret_array_inner_len = tpl->ret_array_inner_len;
    if (tpl->ret_array_len_param1 > 0 && const_args &&
        tpl->ret_array_len_param1 - 1 < 8)
        inst.ret_array_len = const_args[tpl->ret_array_len_param1 - 1];
    inst.ret_array_len_param1 = tpl->ret_array_len_param1;

    bool ret_specialized = false;
    if (tpl->ret_type_param) {



        for (size_t k = 0; k < tpl->type_param_count; k++) {



            if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->ret_type_param, tpl->ret_type_param_len)) {



                inst.ret_type = tp_types[k];



                inst.ret_struct_id = tp_sids[k];
                ret_specialized = true;

                break;



            }



        }



    }



    if (!ret_specialized)
        rs_subst_generic_type_ex(mod, &inst.ret_type, &inst.ret_struct_id,
                              inst.ret_type == RS_TY_ARRAY ? &inst.ret_elem_type : NULL,
                              inst.ret_type == RS_TY_ARRAY ? &inst.ret_elem_struct_id : NULL,
                              inst.ret_type == RS_TY_ARRAY ? &inst.ret_array_len : NULL,
                              tp_types, tp_sids, tpl->type_param_count, tpl->span,
                              tp_elem_types, tp_elem_sids, tp_arr_lens);



    rs_clone_block(&mod->arena, &tpl->body, &inst.body);



    size_t saved_const_args[8];



    memcpy(saved_const_args, s_mono_const_args, sizeof(saved_const_args));



    for (size_t ci = 0; ci < 8; ci++)



        s_mono_const_args[ci] = const_args ? const_args[ci] : 0;



    const RsTypeKind *saved_ets = s_subst_elem_types;



    const int *saved_esids = s_subst_elem_sids;



    const size_t *saved_alens = s_subst_arr_lens;



    s_subst_elem_types = tp_elem_types;



    s_subst_elem_sids = tp_elem_sids;



    s_subst_arr_lens = tp_arr_lens;



    subst_block_types(mod, &inst.body, tp_types, tp_sids,



                      tpl->type_param_count, tpl->span);



    s_subst_elem_types = saved_ets;



    s_subst_elem_sids = saved_esids;



    s_subst_arr_lens = saved_alens;



    memcpy(s_mono_const_args, saved_const_args, sizeof(saved_const_args));



    rewrite_generic_trait_consts_block(mod, &inst.body, tpl, tp_types, tp_sids,



                                       tpl->type_param_count);



    specialize_host_closures(mod, &inst, tp_types, tp_sids,



                             tpl->type_param_count, tpl->span);







    if (mod->fn_count == mod->fn_cap) {



        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;



        (void)rs_module_realloc_fns(mod, ncap);



        mod->fn_cap = ncap;



    }



    mod->fns[mod->fn_count++] = inst;



    return mangled;



}








/* Re-specialize an existing generic copy in place once concrete type
 * arguments become known at checker time: substitute params/return,
 * re-clone the template body with substituted types, and re-run host
 * closure specialization. Keeping the same RsFn (and closure-parameter
 * types) intact preserves capture forwarding prepared at call sites. */
void rs_refine_fn_copy(RsModule *mod, RsFn *fn,
                       const RsTypeKind *args, const int *sids,
                       const RsTypeKind *elems, const int *esids,
                       const size_t *arr_lens, size_t count) {
    if (!mod || !fn || fn->template_fidx < 0 ||
        (size_t)fn->template_fidx >= mod->fn_count)
        return;
    const RsFn *tpl = &mod->fns[fn->template_fidx];
    for (size_t k = 0; k < count && k < 8; k++) {
        fn->template_args[k] = args[k];
        fn->template_arg_sids[k] = sids[k];
        fn->template_arg_elem_types[k] = elems ? elems[k] : RS_TY_INFER;
        fn->template_arg_elem_sids[k] = esids ? esids[k] : -1;
        fn->template_arg_array_lens[k] = arr_lens ? arr_lens[k] : 0;
    }
    if (fn->template_arg_count < count)
        fn->template_arg_count = count < 8 ? count : 8;
    for (size_t i = 0; i < fn->param_count; i++)
        rs_subst_generic_type_ex(mod, &fn->params[i].type,
                                 &fn->params[i].struct_id,
                                 &fn->params[i].elem_type,
                                 &fn->params[i].elem_struct_id,
                                 &fn->params[i].array_len,
                                 args, sids, count, fn->span,
                                 elems, esids, arr_lens);
    rs_subst_generic_type(mod, &fn->ret_type, &fn->ret_struct_id,
                          NULL, NULL, NULL, args, sids, count, fn->span);
    /* Re-clone from the copy's own body (already mono-processed: call
     * targets and closure rewrites intact), not from the template. */
    {
        RsBlock own = fn->body;
        fn->body = (RsBlock){0};
        rs_clone_block(&mod->arena, &own, &fn->body);
    }
    size_t saved_const_args[8];
    memcpy(saved_const_args, s_mono_const_args, sizeof(saved_const_args));
    for (size_t ci = 0; ci < 8; ci++) s_mono_const_args[ci] = 0;
    const RsTypeKind *saved_ets = s_subst_elem_types;
    const int *saved_esids = s_subst_elem_sids;
    const size_t *saved_alens = s_subst_arr_lens;
    s_subst_elem_types = elems;
    s_subst_elem_sids = esids;
    s_subst_arr_lens = arr_lens;
    subst_block_types(mod, &fn->body, args, sids, count, fn->span);
    s_subst_elem_types = saved_ets;
    s_subst_elem_sids = saved_esids;
    s_subst_arr_lens = saved_alens;
    memcpy(s_mono_const_args, saved_const_args, sizeof(saved_const_args));
    rewrite_generic_trait_consts_block(mod, &fn->body, tpl, args, sids, count);
    fn->checked = false;
}

void rs_mono_subst_const_block(RsModule *mod, RsBlock *b,
                                const size_t *const_args) {
    if (!mod || !b) return;
    size_t saved[8];
    memcpy(saved, s_mono_const_args, sizeof(saved));
    for (size_t ci = 0; ci < 8; ci++)
        s_mono_const_args[ci] = const_args ? const_args[ci] : 0;
    subst_block_types(mod, b, NULL, NULL, 0, (RsSpan){0});
    memcpy(s_mono_const_args, saved, sizeof(saved));
}

const char *rs_mono_instantiate_fn(RsModule *mod, int owner_module_id,
                                   int tpl_idx, const RsTypeKind *tp_types,
                                   const int *tp_sids,
                                   const RsTypeKind *tp_elem_types,
                                   const int *tp_elem_sids,
                                   const size_t *tp_arr_lens,
                                   const size_t *const_args,
                                   size_t *out_len) {
    return mono_instantiate(mod, owner_module_id, tpl_idx, tp_types, tp_sids,
                            tp_elem_types, tp_elem_sids, tp_arr_lens,
                            const_args, out_len);
}







static bool host_arg_type(const RsModule *mod, const RsFn *host,



                          const RsExpr *arg, RsTypeKind *ty, int *sid) {



    (void)mod;



    if (!arg) return false;



    if (arg->kind == RS_EXPR_VAR) {



        for (size_t j = 0; j < host->param_count; j++) {



            if (rs_slice_eq(host->params[j].name, host->params[j].name_len, arg->u.var.name, arg->u.var.len) &&



                !host->params[j].type_param &&



                !rs_type_is_unresolved(host->params[j].type)) {



                *ty = host->params[j].type;



                *sid = host->params[j].struct_id;



                return true;



            }



        }



        return false;



    }



    if (arg->kind == RS_EXPR_INT) {



        *ty = arg->u.int_lit.suffix ? arg->u.int_lit.suffix : RS_TY_I64;



        *sid = -1;



        return true;



    }



    if (arg->kind == RS_EXPR_FLOAT) {



        *ty = arg->u.float_lit.suffix ? arg->u.float_lit.suffix : RS_TY_F64;



        *sid = -1;



        return true;



    }



    if (arg->kind == RS_EXPR_BOOL) {



        *ty = RS_TY_BOOL;



        *sid = -1;



        return true;



    }



    if (arg->kind == RS_EXPR_CAST) {



        *ty = arg->u.cast.target;



        *sid = arg->u.cast.target_struct_id;



        return true;



    }



    return false;



}







static void infer_closure_expr(const RsModule *mod, const RsExpr *e,



                               const RsFn *host, const char *pname, size_t plen,



                               RsFn *cf, size_t call_arity) {



    if (!e) return;



    switch (e->kind) {



    case RS_EXPR_CALL:



        if (rs_slice_eq(e->u.call.name, e->u.call.name_len, pname, plen)) {



            for (size_t ai = 0; ai < e->u.call.args.count && ai < call_arity; ai++) {



                if (!rs_type_is_unresolved(cf->params[ai].type)) continue;



                RsTypeKind ty = RS_TY_INFER;



                int sid = -1;



                if (host_arg_type(mod, host, e->u.call.args.items[ai], &ty, &sid)) {



                    cf->params[ai].type = ty;



                    cf->params[ai].struct_id = sid;



                }
                else if (!rs_type_is_unresolved(
                               e->u.call.args.items[ai]->type)) {

                    /* Loop-variable and other non-parameter arguments:
                     * infer from the argument expression's own type
                     * (already substituted in this host copy). */
                    cf->params[ai].type = e->u.call.args.items[ai]->type;

                    cf->params[ai].struct_id =
                        e->u.call.args.items[ai]->struct_id;

                }



            }



        }



        for (size_t i = 0; i < e->u.call.args.count; i++)



            infer_closure_expr(mod, e->u.call.args.items[i], host, pname, plen, cf, call_arity);



        break;



    case RS_EXPR_METHOD_CALL:



        infer_closure_expr(mod, e->u.method_call.receiver, host, pname, plen, cf, call_arity);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            infer_closure_expr(mod, e->u.method_call.args.items[i], host, pname, plen, cf, call_arity);



        break;



    case RS_EXPR_UNARY: infer_closure_expr(mod, e->u.unary.operand, host, pname, plen, cf, call_arity); break;



    case RS_EXPR_BINARY:



        infer_closure_expr(mod, e->u.binary.lhs, host, pname, plen, cf, call_arity);



        infer_closure_expr(mod, e->u.binary.rhs, host, pname, plen, cf, call_arity);



        break;



    case RS_EXPR_CAST: infer_closure_expr(mod, e->u.cast.expr, host, pname, plen, cf, call_arity); break;



    case RS_EXPR_BORROW: infer_closure_expr(mod, e->u.borrow.expr, host, pname, plen, cf, call_arity); break;



    case RS_EXPR_TRY: infer_closure_expr(mod, e->u.try_expr.expr, host, pname, plen, cf, call_arity); break;



    case RS_EXPR_FIELD: infer_closure_expr(mod, e->u.field.base, host, pname, plen, cf, call_arity); break;



    case RS_EXPR_INDEX:



        infer_closure_expr(mod, e->u.index.base, host, pname, plen, cf, call_arity);



        infer_closure_expr(mod, e->u.index.index, host, pname, plen, cf, call_arity);



        break;



    case RS_EXPR_ASSERT:
        infer_closure_expr(mod, e->u.assert_expr.cond, host, pname, plen, cf, call_arity);
        infer_closure_expr(mod, e->u.assert_expr.msg, host, pname, plen, cf, call_arity);
        break;



    default: break;



    }



}







static void infer_closure_block(const RsModule *mod, const RsBlock *blk,



                                const RsFn *host, const char *pname, size_t plen,



                                RsFn *cf, size_t call_arity);







static void infer_closure_stmt(const RsModule *mod, const RsStmt *st,



                               const RsFn *host, const char *pname, size_t plen,



                               RsFn *cf, size_t call_arity) {



    if (!st) return;



    switch (st->kind) {



    case RS_STMT_LET: infer_closure_expr(mod, st->u.let_s.init, host, pname, plen, cf, call_arity); break;



    case RS_STMT_EXPR: infer_closure_expr(mod, st->u.expr, host, pname, plen, cf, call_arity); break;



    case RS_STMT_RETURN: infer_closure_expr(mod, st->u.ret_expr, host, pname, plen, cf, call_arity); break;



    case RS_STMT_ASSIGN:



        infer_closure_expr(mod, st->u.assign_s.value, host, pname, plen, cf, call_arity);



        infer_closure_expr(mod, st->u.assign_s.target, host, pname, plen, cf, call_arity);



        break;



    case RS_STMT_IF:



        infer_closure_expr(mod, st->u.if_s.cond, host, pname, plen, cf, call_arity);



        infer_closure_block(mod, &st->u.if_s.then_blk, host, pname, plen, cf, call_arity);



        if (st->u.if_s.has_else)



            infer_closure_block(mod, &st->u.if_s.else_blk, host, pname, plen, cf, call_arity);



        break;



    case RS_STMT_WHILE:



        infer_closure_expr(mod, st->u.while_s.cond, host, pname, plen, cf, call_arity);



        infer_closure_block(mod, &st->u.while_s.body, host, pname, plen, cf, call_arity);



        break;



    case RS_STMT_FOR:



        infer_closure_expr(mod, st->u.for_s.start, host, pname, plen, cf, call_arity);



        infer_closure_expr(mod, st->u.for_s.end, host, pname, plen, cf, call_arity);



        infer_closure_block(mod, &st->u.for_s.body, host, pname, plen, cf, call_arity);



        break;



    case RS_STMT_LOOP:



        infer_closure_block(mod, &st->u.loop_s.body, host, pname, plen, cf, call_arity);



        break;



    case RS_STMT_BLOCK:



        infer_closure_block(mod, &st->u.block_s, host, pname, plen, cf, call_arity);



        break;



    default: break;



    }



}







static void infer_closure_block(const RsModule *mod, const RsBlock *blk,



                                const RsFn *host, const char *pname, size_t plen,



                                RsFn *cf, size_t call_arity) {



    for (size_t i = 0; i < blk->count; i++)



        infer_closure_stmt(mod, blk->items[i], host, pname, plen, cf, call_arity);



    infer_closure_expr(mod, blk->tail, host, pname, plen, cf, call_arity);



}







static void infer_closure_params_from_host(RsModule *mod, RsFn *cf,



                                           const RsFn *host, size_t host_param_idx, const RsTypeKind *tp_types,
                                            const int *tp_sids, size_t tp_count) {



    if (!cf || !host || host_param_idx >= host->param_count) return;



    cf->from_generic_template = false;



    size_t call_arity = cf->param_count >= cf->closure_cap_count



                            ? cf->param_count - cf->closure_cap_count : 0;



    if (call_arity == 0) return;



    bool unresolved = false;



    for (size_t i = 0; i < call_arity; i++)



        if (rs_type_is_unresolved(cf->params[i].type)) unresolved = true;



    if (!unresolved) return;



    const RsParam *hp = &host->params[host_param_idx];



    if (hp->type_param && hp->type_param_len > 0) {



        for (size_t k = 0; k < host->type_param_count; k++) {



            const RsTypeParam *tp = &host->type_params[k];



            if (!rs_slice_eq(tp->name, tp->len, hp->type_param, hp->type_param_len))



                continue;



            if (!tp->has_fn_sig) break;



            bool assigned = false;



            for (size_t i = 0; i < call_arity && i < tp->fn_arg_count; i++) {



                if (rs_type_is_unresolved(cf->params[i].type)) {



                    RsTypeKind at9 = tp->fn_arg_types[i];
                    int asid9 = tp->fn_arg_sids[i];

                    if (tp_types && tp_count)
                        rs_subst_generic_type(mod, &at9, &asid9, NULL, NULL, NULL,
                                              tp_types, tp_sids, tp_count, cf->span);
                    cf->params[i].type = at9;



                    cf->params[i].struct_id = asid9;



                    assigned = true;



                }



            }



            if (assigned) return;



            break;



        }



    }



    infer_closure_block(mod, &host->body,



                        host, host->params[host_param_idx].name,



                        host->params[host_param_idx].name_len,



                        cf, call_arity);



}







static void mono_block(RsMonoCtx *ctx, RsBlock *blk);







static void rw_fn_block(RsBlock *blk, const char *pn, size_t pl,



                        const char *tn, size_t tl);







static RsModule *s_rw_mod = NULL;



static const RsParam *s_rw_caps = NULL;



static size_t s_rw_cap_count = 0;







static void rw_fn_expr(RsExpr *e, const char *pn, size_t pl,



                       const char *tn, size_t tl) {



    if (!e) return;



    switch (e->kind) {



    case RS_EXPR_CALL:



        if (e->u.call.callee_expr &&



            e->u.call.callee_expr->kind == RS_EXPR_VAR &&



            rs_slice_eq(e->u.call.callee_expr->u.var.name, e->u.call.callee_expr->u.var.len, pn, pl)) {



            e->u.call.callee_expr = NULL;



            e->u.call.name = tn;



            e->u.call.name_len = tl;



            if (s_rw_mod && s_rw_caps && s_rw_cap_count > 0) {



                for (size_t ci = 0; ci < s_rw_cap_count; ci++) {



                    RsExpr *cv = rs_new_expr(&s_rw_mod->arena, RS_EXPR_VAR, e->span);



                    cv->u.var.name = s_rw_caps[ci].name;



                    cv->u.var.len = s_rw_caps[ci].name_len;



                    cv->struct_id = -1;



                    rs_expr_list_push(&s_rw_mod->arena, &e->u.call.args, cv);



                }



            }



        } else if (rs_slice_eq(e->u.call.name, e->u.call.name_len, pn, pl)) {



            e->u.call.name = tn;



            e->u.call.name_len = tl;



            if (s_rw_mod && s_rw_caps && s_rw_cap_count > 0) {



                for (size_t ci = 0; ci < s_rw_cap_count; ci++) {



                    RsExpr *cv = rs_new_expr(&s_rw_mod->arena, RS_EXPR_VAR, e->span);



                    cv->u.var.name = s_rw_caps[ci].name;



                    cv->u.var.len = s_rw_caps[ci].name_len;



                    cv->struct_id = -1;



                    rs_expr_list_push(&s_rw_mod->arena, &e->u.call.args, cv);



                }



            }



        }



        if (e->u.call.callee_expr)



            rw_fn_expr(e->u.call.callee_expr, pn, pl, tn, tl);



        for (size_t i = 0; i < e->u.call.args.count; i++)



            rw_fn_expr(e->u.call.args.items[i], pn, pl, tn, tl);



        break;



    case RS_EXPR_UNARY: rw_fn_expr(e->u.unary.operand, pn, pl, tn, tl); break;



    case RS_EXPR_BINARY:



        rw_fn_expr(e->u.binary.lhs, pn, pl, tn, tl);



        rw_fn_expr(e->u.binary.rhs, pn, pl, tn, tl);



        break;



    case RS_EXPR_CAST: rw_fn_expr(e->u.cast.expr, pn, pl, tn, tl); break;



    case RS_EXPR_RANGE:



        rw_fn_expr(e->u.range_expr.lo, pn, pl, tn, tl);



        rw_fn_expr(e->u.range_expr.hi, pn, pl, tn, tl);



        break;



    case RS_EXPR_IF:



        rw_fn_expr(e->u.if_expr.cond, pn, pl, tn, tl);



        rw_fn_block(&e->u.if_expr.then_blk, pn, pl, tn, tl);



        if (e->u.if_expr.has_else) rw_fn_block(&e->u.if_expr.else_blk, pn, pl, tn, tl);



        break;



    case RS_EXPR_METHOD_CALL:



        rw_fn_expr(e->u.method_call.receiver, pn, pl, tn, tl);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            rw_fn_expr(e->u.method_call.args.items[i], pn, pl, tn, tl);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            rw_fn_expr(e->u.println.args.items[i], pn, pl, tn, tl);



        break;



    case RS_EXPR_MATCH:



        rw_fn_expr(e->u.match_expr.subject, pn, pl, tn, tl);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            rw_fn_expr(e->u.match_expr.arms[i].guard, pn, pl, tn, tl);



            rw_fn_expr(e->u.match_expr.arms[i].body, pn, pl, tn, tl);



        }



        break;



    case RS_EXPR_BORROW: rw_fn_expr(e->u.borrow.expr, pn, pl, tn, tl); break;



    case RS_EXPR_INDEX:



        rw_fn_expr(e->u.index.base, pn, pl, tn, tl);



        rw_fn_expr(e->u.index.index, pn, pl, tn, tl);



        break;



    case RS_EXPR_FIELD: rw_fn_expr(e->u.field.base, pn, pl, tn, tl); break;



    case RS_EXPR_ASSERT:
        rw_fn_expr(e->u.assert_expr.cond, pn, pl, tn, tl);
        rw_fn_expr(e->u.assert_expr.msg, pn, pl, tn, tl);
        break;



    case RS_EXPR_TRY: rw_fn_expr(e->u.try_expr.expr, pn, pl, tn, tl); break;



    case RS_EXPR_AWAIT: rw_fn_expr(e->u.await_expr.expr, pn, pl, tn, tl); break;



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            rw_fn_expr(e->u.struct_lit.fields[i].value, pn, pl, tn, tl);



        break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            rw_fn_expr(e->u.array_lit.elems.items[i], pn, pl, tn, tl);



        break;



    case RS_EXPR_ARRAY_REPEAT:



        rw_fn_expr(e->u.array_repeat.val, pn, pl, tn, tl);



        break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            rw_fn_expr(e->u.vec_lit.repeat_val, pn, pl, tn, tl);



            rw_fn_expr(e->u.vec_lit.repeat_count, pn, pl, tn, tl);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                rw_fn_expr(e->u.vec_lit.elems.items[i], pn, pl, tn, tl);



        }



        break;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            rw_fn_expr(e->u.tuple_lit.elems.items[i], pn, pl, tn, tl);



        break;



    case RS_EXPR_TUPLE_INDEX: rw_fn_expr(e->u.tuple_index.base, pn, pl, tn, tl); break;



    case RS_EXPR_PATH:



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                rw_fn_expr(e->u.path.args.items[i], pn, pl, tn, tl);



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                rw_fn_expr(e->u.path.fields[i].value, pn, pl, tn, tl);



        break;



    case RS_EXPR_VAR:



        if (rs_slice_eq(e->u.var.name, e->u.var.len, pn, pl)) {



            e->u.var.name = tn;



            e->u.var.len = tl;



            e->struct_id = -1;



        }



        break;



    case RS_EXPR_AT_PATTERN: rw_fn_expr(e->u.at_pattern.subpat, pn, pl, tn, tl); break;



    default: break;



    }



}







static void rw_fn_block(RsBlock *blk, const char *pn, size_t pl,



                        const char *tn, size_t tl) {



    for (size_t i = 0; i < blk->count; i++) {



        RsStmt *s = blk->items[i];



        switch (s->kind) {



        case RS_STMT_LET: rw_fn_expr(s->u.let_s.init, pn, pl, tn, tl); break;



        case RS_STMT_ASSIGN:



            rw_fn_expr(s->u.assign_s.index, pn, pl, tn, tl);



            rw_fn_expr(s->u.assign_s.target, pn, pl, tn, tl);



            rw_fn_expr(s->u.assign_s.value, pn, pl, tn, tl);



            break;



        case RS_STMT_EXPR: rw_fn_expr(s->u.expr, pn, pl, tn, tl); break;



        case RS_STMT_RETURN: rw_fn_expr(s->u.ret_expr, pn, pl, tn, tl); break;



        case RS_STMT_IF:



            rw_fn_expr(s->u.if_s.cond, pn, pl, tn, tl);



            rw_fn_block(&s->u.if_s.then_blk, pn, pl, tn, tl);



            if (s->u.if_s.has_else) rw_fn_block(&s->u.if_s.else_blk, pn, pl, tn, tl);



            break;



        case RS_STMT_WHILE:



            rw_fn_expr(s->u.while_s.cond, pn, pl, tn, tl);



            rw_fn_block(&s->u.while_s.body, pn, pl, tn, tl);



            break;



        case RS_STMT_FOR:



            rw_fn_expr(s->u.for_s.start, pn, pl, tn, tl);



            rw_fn_expr(s->u.for_s.end, pn, pl, tn, tl);



            rw_fn_block(&s->u.for_s.body, pn, pl, tn, tl);



            break;



        case RS_STMT_LOOP: rw_fn_block(&s->u.loop_s.body, pn, pl, tn, tl); break;



        case RS_STMT_BLOCK: rw_fn_block(&s->u.block_s, pn, pl, tn, tl); break;



        default: break;



        }



    }



    rw_fn_expr(blk->tail, pn, pl, tn, tl);



}







static bool block_uses_var(const RsBlock *b, const char *name, size_t len);



static bool expr_uses_var(const RsExpr *e, const char *name, size_t len) {



    if (!e) return false;



    switch (e->kind) {



    case RS_EXPR_VAR:



        return rs_slice_eq(e->u.var.name, e->u.var.len, name, len);



    case RS_EXPR_UNARY: return expr_uses_var(e->u.unary.operand, name, len);



    case RS_EXPR_BINARY:



        return expr_uses_var(e->u.binary.lhs, name, len) ||



               expr_uses_var(e->u.binary.rhs, name, len);



    case RS_EXPR_CAST: return expr_uses_var(e->u.cast.expr, name, len);



    case RS_EXPR_CALL:



        if (rs_slice_eq(e->u.call.name, e->u.call.name_len, name, len))



            return true;



        if (e->u.call.callee_expr && expr_uses_var(e->u.call.callee_expr, name, len))



            return true;



        for (size_t i = 0; i < e->u.call.args.count; i++)



            if (expr_uses_var(e->u.call.args.items[i], name, len)) return true;



        return false;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++)



            if (expr_uses_var(e->u.println.args.items[i], name, len)) return true;



        return false;



    case RS_EXPR_IF:



        return expr_uses_var(e->u.if_expr.cond, name, len) ||



               block_uses_var(&e->u.if_expr.then_blk, name, len) ||



               (e->u.if_expr.has_else &&



                block_uses_var(&e->u.if_expr.else_blk, name, len));



    case RS_EXPR_STRUCT_LIT:



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            if (expr_uses_var(e->u.struct_lit.fields[i].value, name, len)) return true;



        return false;



    case RS_EXPR_FIELD: return expr_uses_var(e->u.field.base, name, len);



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            if (expr_uses_var(e->u.array_lit.elems.items[i], name, len)) return true;



        return false;



    case RS_EXPR_ARRAY_REPEAT: return expr_uses_var(e->u.array_repeat.val, name, len);



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat)



            return expr_uses_var(e->u.vec_lit.repeat_val, name, len) ||



                   expr_uses_var(e->u.vec_lit.repeat_count, name, len);



        for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



            if (expr_uses_var(e->u.vec_lit.elems.items[i], name, len)) return true;



        return false;



    case RS_EXPR_INDEX:



        return expr_uses_var(e->u.index.base, name, len) ||



               expr_uses_var(e->u.index.index, name, len) ||



               expr_uses_var(e->u.index.hi, name, len);



    case RS_EXPR_PATH:



        if (e->u.path.is_call)



            for (size_t i = 0; i < e->u.path.args.count; i++)



                if (expr_uses_var(e->u.path.args.items[i], name, len)) return true;



        if (e->u.path.is_struct_lit)



            for (size_t i = 0; i < e->u.path.field_count; i++)



                if (expr_uses_var(e->u.path.fields[i].value, name, len)) return true;



        return false;



    case RS_EXPR_MATCH:



        if (expr_uses_var(e->u.match_expr.subject, name, len)) return true;



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            if (expr_uses_var(e->u.match_expr.arms[i].guard, name, len) ||



                expr_uses_var(e->u.match_expr.arms[i].body, name, len))



                return true;



        }



        return false;



    case RS_EXPR_METHOD_CALL:



        if (expr_uses_var(e->u.method_call.receiver, name, len)) return true;



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            if (expr_uses_var(e->u.method_call.args.items[i], name, len)) return true;



        return false;



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            if (expr_uses_var(e->u.tuple_lit.elems.items[i], name, len)) return true;



        return false;



    case RS_EXPR_TUPLE_INDEX: return expr_uses_var(e->u.tuple_index.base, name, len);



    case RS_EXPR_BORROW: return expr_uses_var(e->u.borrow.expr, name, len);



    case RS_EXPR_TRY: return expr_uses_var(e->u.try_expr.expr, name, len);



    case RS_EXPR_AWAIT: return expr_uses_var(e->u.await_expr.expr, name, len);



    case RS_EXPR_ASSERT:
        return expr_uses_var(e->u.assert_expr.cond, name, len) ||
               expr_uses_var(e->u.assert_expr.msg, name, len);



    case RS_EXPR_RANGE:



        return expr_uses_var(e->u.range_expr.lo, name, len) ||



               expr_uses_var(e->u.range_expr.hi, name, len);



    case RS_EXPR_AT_PATTERN: return expr_uses_var(e->u.at_pattern.subpat, name, len);



    default: return false;



    }



}



static bool stmt_uses_var(const RsStmt *st, const char *name, size_t len) {



    if (!st) return false;



    switch (st->kind) {



    case RS_STMT_LET: return expr_uses_var(st->u.let_s.init, name, len);



    case RS_STMT_EXPR: return expr_uses_var(st->u.expr, name, len);



    case RS_STMT_RETURN: return expr_uses_var(st->u.ret_expr, name, len);



    case RS_STMT_ASSIGN:



        return expr_uses_var(st->u.assign_s.value, name, len) ||



               expr_uses_var(st->u.assign_s.target, name, len) ||



               expr_uses_var(st->u.assign_s.deref_target, name, len);



    case RS_STMT_IF:



        return expr_uses_var(st->u.if_s.cond, name, len) ||



               block_uses_var(&st->u.if_s.then_blk, name, len) ||



               (st->u.if_s.has_else &&



                block_uses_var(&st->u.if_s.else_blk, name, len));



    case RS_STMT_WHILE:



        return expr_uses_var(st->u.while_s.cond, name, len) ||



               block_uses_var(&st->u.while_s.body, name, len);



    case RS_STMT_FOR:



        return expr_uses_var(st->u.for_s.start, name, len) ||



               expr_uses_var(st->u.for_s.end, name, len) ||



               block_uses_var(&st->u.for_s.body, name, len);



    case RS_STMT_LOOP: return block_uses_var(&st->u.loop_s.body, name, len);



    case RS_STMT_BLOCK: return block_uses_var(&st->u.block_s, name, len);



    case RS_STMT_BREAK: return expr_uses_var(st->u.ret_expr, name, len);



    default: return false;



    }



}



static bool block_uses_var(const RsBlock *b, const char *name, size_t len) {



    if (!b) return false;



    for (size_t i = 0; i < b->count; i++)



        if (stmt_uses_var(b->items[i], name, len)) return true;



    return expr_uses_var(b->tail, name, len);



}







typedef struct {



    RsModule *mod;



    RsTypeKind *targs;



    int *tsids;



    bool *assigned;



    bool seen[8];



    size_t nparams;



} MonoLitInfer;







static void mono_lit_unify(MonoLitInfer *u,



                           RsTypeKind dty, int dsid,



                           RsTypeKind delem, int delem_sid,



                           RsTypeKind aty, int asid,



                           RsTypeKind aelem, int aelem_sid,



                           int depth) {



    if (depth > 12) return;



    if (dty == RS_TY_INFER) {



        int pi = rs_type_param_sid_index(dsid);



        if (pi >= 0 && (size_t)pi < u->nparams) {



            u->seen[pi] = true;



            if (!u->assigned[pi] && !rs_type_is_unresolved(aty)) {



                u->targs[pi] = aty;



                u->tsids[pi] = asid;



                u->assigned[pi] = true;



            }



        }



        return;



    }



    if (rs_type_is_unresolved(dty)) return;



    if (dty == RS_TY_PTR && aty == RS_TY_PTR &&



        dsid >= 0 && (size_t)dsid < u->mod->ptr_count &&



        asid >= 0 && (size_t)asid < u->mod->ptr_count) {



        const RsPtrDef *dp = &u->mod->ptrs[dsid];



        const RsPtrDef *ap = &u->mod->ptrs[asid];



        mono_lit_unify(u, dp->elem_type, dp->elem_struct_id,



                       RS_TY_INFER, -1, ap->elem_type, ap->elem_struct_id,



                       RS_TY_INFER, -1, depth + 1);



        return;



    }



    if (dty == RS_TY_PTR && dsid >= 0 &&



        (size_t)dsid < u->mod->ptr_count && aty != RS_TY_PTR) {



        const RsPtrDef *dp = &u->mod->ptrs[dsid];



        mono_lit_unify(u, dp->elem_type, dp->elem_struct_id,



                       RS_TY_INFER, -1, aty, asid, aelem, aelem_sid,



                       depth + 1);



        return;



    }



    if (dty == RS_TY_SLICE && aty == RS_TY_SLICE &&



        dsid >= 0 && (size_t)dsid < u->mod->slice_count &&



        asid >= 0 && (size_t)asid < u->mod->slice_count) {



        const RsSliceDef *ds = &u->mod->slices[dsid];



        const RsSliceDef *as = &u->mod->slices[asid];



        mono_lit_unify(u, ds->elem_type, ds->elem_struct_id,



                       RS_TY_INFER, -1, as->elem_type, as->elem_struct_id,



                       RS_TY_INFER, -1, depth + 1);



        return;



    }



    if (dty == RS_TY_ARRAY && aty == RS_TY_ARRAY) {



        mono_lit_unify(u, delem, delem_sid, RS_TY_INFER, -1,



                       aelem, aelem_sid, RS_TY_INFER, -1, depth + 1);



        return;



    }



    if (dty == RS_TY_TUPLE && aty == RS_TY_TUPLE &&



        dsid >= 0 && (size_t)dsid < u->mod->tuple_count &&



        asid >= 0 && (size_t)asid < u->mod->tuple_count) {



        const RsTupleDef *dt = &u->mod->tuples[dsid];



        const RsTupleDef *at = &u->mod->tuples[asid];



        for (size_t i = 0; i < dt->count && i < at->count &&



                           i < RS_MAX_TUPLE; i++)



            mono_lit_unify(u, dt->types[i], dt->struct_ids[i],



                           dt->elem_types[i], dt->elem_struct_ids[i],



                           at->types[i], at->struct_ids[i],



                           at->elem_types[i], at->elem_struct_ids[i],



                           depth + 1);



        return;



    }



    if (dty == RS_TY_STRUCT && aty == RS_TY_STRUCT &&



        dsid >= 0 && (size_t)dsid < u->mod->struct_count &&



        asid >= 0 && (size_t)asid < u->mod->struct_count) {



        const RsStructDef *dd = &u->mod->structs[dsid];



        const RsStructDef *ad = &u->mod->structs[asid];



        if (dd->is_instance && ad->is_instance &&



            dd->template_sid >= 0 && dd->template_sid == ad->template_sid) {



            size_t n = dd->template_arg_count < ad->template_arg_count



                           ? dd->template_arg_count : ad->template_arg_count;



            for (size_t i = 0; i < n && i < 8; i++)



                mono_lit_unify(u, dd->template_args[i],



                               dd->template_arg_sids[i], RS_TY_INFER, -1,



                               ad->template_args[i], ad->template_arg_sids[i],



                               RS_TY_INFER, -1, depth + 1);



        }



        return;



    }



    if (dty == RS_TY_ENUM && aty == RS_TY_ENUM &&



        dsid >= 0 && (size_t)dsid < u->mod->enum_count &&



        asid >= 0 && (size_t)asid < u->mod->enum_count) {



        const RsEnumDef *dd = &u->mod->enums[dsid];



        const RsEnumDef *ad = &u->mod->enums[asid];



        if (dd->is_instance && ad->is_instance &&



            dd->template_eid >= 0 && dd->template_eid == ad->template_eid) {



            size_t n = dd->template_arg_count < ad->template_arg_count



                           ? dd->template_arg_count : ad->template_arg_count;



            for (size_t i = 0; i < n && i < 8; i++)



                mono_lit_unify(u, dd->template_args[i],



                               dd->template_arg_sids[i], RS_TY_INFER, -1,



                               ad->template_args[i], ad->template_arg_sids[i],



                               RS_TY_INFER, -1, depth + 1);



        }



        return;



    }



}







static RsTypeKind infer_arg_type_closure(const RsMonoCtx *ctx, const RsExpr *e,



                                         int *out_sid) {



    RsTypeKind raw = infer_arg_type(ctx, e, out_sid);



    if (e && e->kind == RS_EXPR_VAR) {



        int cidx = mono_resolve_fn_arg(ctx, e);



        if (cidx >= 0 && RS_STR_PREFIX(ctx->mod->fns[cidx].name, ctx->mod->fns[cidx].name_len, "_rs_closure_")) {



            int pid = mono_fn_ptr_type(ctx->mod, &ctx->mod->fns[cidx]);



            if (pid >= 0) {



                if (out_sid) *out_sid = pid;



                return RS_TY_PTR;



            }



        }



    }



    return raw;



}







static void mono_expr(RsMonoCtx *ctx, RsExpr *e) {



    if (!e) return;



    switch (e->kind) {



    case RS_EXPR_VAR:



        if (e->explicit_type_count > 0) {



            int fidx = find_fn_idx(ctx->mod, e->u.var.name, e->u.var.len);



            if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0) {



                const RsFn *tpl = &ctx->mod->fns[fidx];



                RsTypeKind tp_types[8];



                int tp_sids[8];



                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    tp_types[k] = rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN, "generic argument not inferred");



                    tp_sids[k] = -1;



                    if (k < e->explicit_type_count &&



                        e->explicit_types[k] != RS_TY_INFER) {



                        tp_types[k] = e->explicit_types[k];



                        tp_sids[k] = e->explicit_sids[k];



                    }



                }



                size_t mlen = 0;



                const char *mname = mono_instantiate(ctx->mod, ctx->owner_module_id,



                                                      fidx, tp_types, tp_sids,



                                                      NULL, NULL, NULL,



                                                      NULL, &mlen);



                e->u.var.name = mname;



                e->u.var.len = mlen;



                e->explicit_type_count = 0;



            }



        }



        break;



    case RS_EXPR_UNARY: mono_expr(ctx, e->u.unary.operand); break;



    case RS_EXPR_BINARY: mono_expr(ctx, e->u.binary.lhs); mono_expr(ctx, e->u.binary.rhs); break;



    case RS_EXPR_CAST: mono_expr(ctx, e->u.cast.expr); break;



    case RS_EXPR_RANGE:



        mono_expr(ctx, e->u.range_expr.lo);



        mono_expr(ctx, e->u.range_expr.hi);



        break;



    case RS_EXPR_PRINTLN:



        for (size_t i = 0; i < e->u.println.args.count; i++) mono_expr(ctx, e->u.println.args.items[i]);



        break;



    case RS_EXPR_CALL: {



        for (size_t i = 0; i < e->u.call.args.count; i++) mono_expr(ctx, e->u.call.args.items[i]);

        if (e->u.call.trait_name) break;


        int fidx = find_fn_idx(ctx->mod, e->u.call.name, e->u.call.name_len);



        if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0) {



            /* Inference and substitution can grow mod->fns. Keep the
             * template metadata stable until the instance is complete. */
            const RsFn template_fn = ctx->mod->fns[fidx];
            const RsFn *tpl = &template_fn;



            if (e->u.call.args.count != tpl->param_count) {



                cf_micro_diag_error_at(e->span.line, e->span.col,



                                       "generic function '%.*s' expects %zu argument(s), got %zu",



                                       (int)tpl->name_len, tpl->name,



                                       tpl->param_count, e->u.call.args.count);



            }



            RsTypeKind tp_types[8];



            int tp_sids[8];



            RsTypeKind tp_elem_types[8];
            size_t const_args[8] = {0};



            int tp_elem_sids[8];



            size_t tp_arr_lens[8];



            for (size_t k = 0; k < 8; k++) {



                tp_elem_types[k] = RS_TY_INFER;



                tp_elem_sids[k] = -1;



                tp_arr_lens[k] = 0;



            }



            for (size_t k = 0; k < tpl->type_param_count; k++) {



                tp_types[k] = rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN, "generic argument not inferred");



                tp_sids[k] = -1;



                if (k < e->explicit_type_count &&



                    e->explicit_types[k] != RS_TY_INFER) {



                    tp_types[k] = e->explicit_types[k];



                    tp_sids[k] = e->explicit_sids[k];
                if (tpl->type_params[k].is_const && k < e->explicit_type_count) const_args[k] = e->explicit_consts[k];



                }



            }



            e->explicit_type_count = 0;



            const char *fn_targets[16] = {0};



            size_t fn_lens[16] = {0};



            bool fn_target_is_ref[16] = {0};



            bool has_fn_target = false;



            for (size_t i = 0; i < tpl->param_count; i++) {



                if (!tpl->params[i].type_param) {



                    if (i < e->u.call.args.count) {



                        int nsid = -1;



                        RsTypeKind nty = infer_arg_type(ctx, e->u.call.args.items[i], &nsid);



                        mono_infer_nested_param(ctx->mod, ctx, &tpl->params[i], nty,



                                                nsid, tp_types, tp_sids,



                                                tpl->type_param_count,



                                                e->u.call.args.items[i]);



                    }





                    continue;



                }



                RsExpr *arg = e->u.call.args.items[i];



                RsExpr *arg_inner = arg && arg->kind == RS_EXPR_BORROW



                                        ? arg->u.borrow.expr : arg;



                if (i < 16 && arg_inner && arg_inner->kind == RS_EXPR_VAR) {



                    int tidx = mono_resolve_fn_arg(ctx, arg_inner);



                    if (tidx >= 0) {



                        if (RS_STR_PREFIX(ctx->mod->fns[tidx].name, ctx->mod->fns[tidx].name_len, "_rs_closure_"))



                            infer_closure_params_from_host(ctx->mod,



                                &ctx->mod->fns[tidx], tpl, i, tp_types, tp_sids, tpl->type_param_count);



                        fn_targets[i] = ctx->mod->fns[tidx].name;



                        fn_lens[i] = ctx->mod->fns[tidx].name_len;



                        fn_target_is_ref[i] = arg != arg_inner;



                        has_fn_target = true;



                        for (size_t k = 0; k < tpl->type_param_count; k++) {



                            if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) {



                                if (rs_type_is_unresolved(tp_types[k])) {



                                    int fpid = mono_fn_ptr_type(ctx->mod,



                                                                &ctx->mod->fns[tidx]);



                                    if (fpid >= 0) {



                                        tp_types[k] = RS_TY_PTR;



                                        tp_sids[k] = fpid;



                                    } else {



                                        tp_types[k] = RS_TY_I64;



                                        tp_sids[k] = -1;



                                    }



                                }



                                break;



                            }



                        }



                        /* Bind the bound's return type parameter (e.g. U in

                         * FnMut(&T) -> U) from the closure's return type. */

                        {

                            size_t fk9 = (size_t)-1;


                            for (size_t k = 0; k < tpl->type_param_count; k++) {

                                if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) { fk9 = k; break; }

                            }

                            if (fk9 != (size_t)-1 && tpl->type_params[fk9].has_fn_sig &&

                                mono_type_has_unresolved(ctx->mod, tpl->type_params[fk9].fn_ret_type, tpl->type_params[fk9].fn_ret_sid, 0)) {

                                int crid = -1;

                                RsTypeKind crty = RS_TY_UNKNOWN;

                                const RsFn *cfn = &ctx->mod->fns[tidx];


                                if (!rs_type_is_unresolved(cfn->ret_type) &&

                                    cfn->ret_type != RS_TY_VOID) {

                                    crty = cfn->ret_type;

                                    crid = cfn->ret_struct_id;

                                } else {

                                    crty = infer_closure_return(ctx, arg_inner, (tpl->type_params[fk9].fn_arg_count > 0 ? tpl->type_params[fk9].fn_arg_types[0] : RS_TY_INFER), (tpl->type_params[fk9].fn_arg_count > 0 ? tpl->type_params[fk9].fn_arg_sids[0] : -1), &crid);

                                }

                                {

                                    RsTypeKind pty9;

                                    int psid9 = -1;


                                    if (mono_bound_payload(ctx->mod, tpl->type_params[fk9].fn_ret_type, tpl->type_params[fk9].fn_ret_sid,

                                                             crty, crid, &pty9, &psid9)) {

                                        crty = pty9;

                                        crid = psid9;

                                    }

                                }



                                if (!rs_type_is_unresolved(crty) && crty != RS_TY_VOID &&

                                    crty != RS_TY_UNKNOWN) {

                                    for (size_t tk = 0; tk < tpl->type_param_count; tk++) {

                                        if (tk == fk9 || tpl->type_params[tk].is_const) continue;

                                        if (rs_type_is_unresolved(tp_types[tk])) {

                                            tp_types[tk] = crty;

                                            tp_sids[tk] = crid;

                                            break;

                                        }

                                    }

                                }

                            }

                        }


                        continue;



                    }



                }



                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) {



                        if (rs_type_is_unresolved(tp_types[k])) {



                            const RsExpr *arg0 = e->u.call.args.items[i];



                            const RsExpr *arr0 = arg0 && arg0->kind == RS_EXPR_BORROW



                                                     ? arg0->u.borrow.expr : arg0;

                            const RsExpr *arg_tp = arg0;
                            if (arg0 && arg0->kind == RS_EXPR_BORROW &&
                                tpl->params[i].is_ref)
                                arg_tp = arg0->u.borrow.expr;



                            if (arr0 && (arr0->kind == RS_EXPR_ARRAY_LIT ||



                                         arr0->kind == RS_EXPR_ARRAY_REPEAT)) {



                                /* Arrays are not representable in (ty, sid);



                                 * infer the whole array type here. */



                                tp_types[k] = RS_TY_ARRAY;



                                tp_sids[k] = -1;



                                if (arr0->kind == RS_EXPR_ARRAY_LIT &&



                                    arr0->u.array_lit.elems.count) {



                                    tp_elem_types[k] = arr0->u.array_lit.elems.items[0]->type;



                                    tp_elem_sids[k] = arr0->u.array_lit.elems.items[0]->struct_id;



                                    tp_arr_lens[k] = arr0->u.array_lit.elems.count;



                                } else if (arr0->kind == RS_EXPR_ARRAY_REPEAT) {



                                    tp_elem_types[k] = arr0->u.array_repeat.val->type;



                                    tp_elem_sids[k] = arr0->u.array_repeat.val->struct_id;



                                    tp_arr_lens[k] = arr0->u.array_repeat.count;



                                }



                            } else {



                                tp_types[k] = infer_arg_type(ctx, arg_tp, &tp_sids[k]);



                            }



                            if (tp_types[k] == RS_TY_ARRAY) {



                                const RsExpr *arr = e->u.call.args.items[i];



                                if (arr && arr->kind == RS_EXPR_BORROW)



                                    arr = arr->u.borrow.expr;



                                if (arr && arr->kind == RS_EXPR_ARRAY_LIT &&



                                    arr->u.array_lit.elems.count) {



                                    tp_elem_types[k] = arr->u.array_lit.elems.items[0]->type;



                                    tp_elem_sids[k] = arr->u.array_lit.elems.items[0]->struct_id;



                                    tp_arr_lens[k] = arr->u.array_lit.elems.count;



                                } else if (arr && arr->kind == RS_EXPR_ARRAY_REPEAT) {



                                    tp_elem_types[k] = arr->u.array_repeat.val->type;



                                    tp_elem_sids[k] = arr->u.array_repeat.val->struct_id;



                                    tp_arr_lens[k] = arr->u.array_repeat.count;



                                }



                            }



                            if (tpl->params[i].is_ref && tp_types[k] == RS_TY_PTR &&



                                tp_sids[k] >= 0 && (size_t)tp_sids[k] < ctx->mod->ptr_count) {



                                const RsPtrDef *rpd = &ctx->mod->ptrs[tp_sids[k]];



                                tp_types[k] = rpd->elem_type;



                                tp_sids[k] = rpd->elem_struct_id;



                            }



                        }



                        break;



                    }



                }



            }






            for (size_t i = 0; i < tpl->param_count; i++) {



                size_t pi = tpl->params[i].array_len_param1;




                if (!pi || pi - 1 >= 8) continue;



                const RsExpr *arg = i < e->u.call.args.count



                                        ? e->u.call.args.items[i] : NULL;



                if (arg && arg->kind == RS_EXPR_BORROW) arg = arg->u.borrow.expr;



                size_t alen = 0;



                if (arg) {
                    alen = mono_arg_array_len(ctx, arg);
                    if (!alen && arg->kind == RS_EXPR_VAR) {
                        const RsConstDef *cd = mono_find_const_value(
                            ctx->mod, arg->u.var.name, arg->u.var.len);
                        if (cd && cd->type == RS_TY_ARRAY) alen = cd->array_len;
                    }
                }



                if (alen) const_args[pi - 1] = alen;



            }



            if (getenv("CF_TRACE_TYPE") && memmem(tpl->name, tpl->name_len, "Tree", 4)) {
                fprintf(stderr, "TRACE call tpl=%.*s infn=%.*s nargs=%zu ntp=%zu\n",
                        (int)tpl->name_len, tpl->name,
                        (int)(s_mono_cur_fn_len ? s_mono_cur_fn_len : 0),
                        s_mono_cur_fn ? s_mono_cur_fn : "",
                        (size_t)e->u.call.args.count, (size_t)tpl->type_param_count);
                for (size_t z = 0; z < tpl->type_param_count; z++)
                    fprintf(stderr, "TRACE  tp[%zu] ty=%d sid=%d\n", z,
                            (int)tp_types[z], tp_sids[z]);
                for (size_t z = 0; z < e->u.call.args.count; z++) {
                    const RsExpr *a9 = e->u.call.args.items[z];
                    RsTypeKind at9 = infer_arg_type(ctx, a9, NULL);
                    int as9 = -1;
                    at9 = infer_arg_type(ctx, a9, &as9);
                    fprintf(stderr, "TRACE  arg[%zu] kind=%d ety=%d esid=%d inf=%d isid=%d\n",
                            z, (int)a9->kind, (int)a9->type, a9->struct_id,
                            (int)at9, as9);
                }
            }
            if (!has_fn_target) {



                mono_infer_enclosing_struct_args(ctx->mod, tpl, tp_types, tp_sids);



                size_t mlen = 0;



                const char *mname = mono_instantiate(ctx->mod, ctx->owner_module_id,



                                                      fidx, tp_types, tp_sids,



                                                      tp_elem_types, tp_elem_sids,



                                                      tp_arr_lens, const_args,



                                                      &mlen);



                e->u.call.name = mname;



                e->u.call.name_len = mlen;



            } else {



                char buf[256];



                int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);



                for (size_t i = 0; i < tpl->param_count && n < (int)sizeof(buf) - 16; i++) {



                    if (i < 16 && fn_targets[i])



                        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%.*s",



                                      (int)fn_lens[i], fn_targets[i]);



                }



                size_t mlen = (size_t)n;



                RsParam caps[16];



                size_t extra_caps = 0;



                for (size_t i = 0; i < tpl->param_count && i < 16; i++) {



                    if (!fn_targets[i] || !RS_STR_PREFIX(fn_targets[i], fn_lens[i], "_rs_closure_"))



                        continue;



                    int cidx = find_fn_idx(ctx->mod, fn_targets[i], fn_lens[i]);



                    if (cidx < 0) continue;



                    const RsFn *cf = &ctx->mod->fns[cidx];



                    size_t call_arity = (cf->param_count >= cf->closure_cap_count)



                                            ? (cf->param_count - cf->closure_cap_count)



                                            : 0;



                    for (size_t ci = call_arity; ci < cf->param_count && extra_caps < 16; ci++) {



                        bool dup_cap = false;



                        for (size_t j = 0; j < extra_caps; j++) {



                            if (rs_slice_eq(caps[j].name, caps[j].name_len, cf->params[ci].name, cf->params[ci].name_len)) {



                                dup_cap = true;



                                break;



                            }



                        }



                        if (!dup_cap) {
                            caps[extra_caps] = cf->params[ci];
                            /* Take the capture's concrete type from the
                             * caller's syms when known: parse-time capture
                             * types are often placeholders that would
                             * otherwise poison inference for generic calls
                             * inside the closure. */
                            if (rs_type_is_unresolved(caps[extra_caps].type)) {
                            const char *cn9 = caps[extra_caps].name;
                            size_t cl9 = caps[extra_caps].name_len;
                            if (cl9 >= 10 && memcmp(cn9, "__cf_cap_", 9) == 0) {
                                size_t spos9 = 10;
                                while (spos9 < cl9 && cn9[spos9] >= '0' &&
                                       cn9[spos9] <= '9') spos9++;
                                if (spos9 < cl9 && cn9[spos9] == '_') {
                                    cn9 += spos9 + 1;
                                    cl9 -= spos9 + 1;
                                }
                            }
                            for (size_t si9 = ctx->sym_count; si9 > 0; si9--) {
                                const RsMonoSym *sy9 = &ctx->syms[si9 - 1];
                                if (rs_slice_eq(sy9->name, sy9->len, cn9, cl9) &&
                                    !rs_type_is_unresolved(sy9->type)) {
                                    caps[extra_caps].type = sy9->type;
                                    caps[extra_caps].struct_id = sy9->struct_id;
                                    caps[extra_caps].elem_type = sy9->elem_type;
                                    caps[extra_caps].elem_struct_id = sy9->elem_struct_id;
                                    if (cidx >= 0 && (size_t)cidx < ctx->mod->fn_count &&
                                        ci < ctx->mod->fns[cidx].param_count) {
                                        RsParam *mcp = &ctx->mod->fns[cidx].params[ci];
                                        mcp->type = sy9->type;
                                        mcp->struct_id = sy9->struct_id;
                                        mcp->elem_type = sy9->elem_type;
                                        mcp->elem_struct_id = sy9->elem_struct_id;
                                    }
                                    break;
                                }
                            }
                            }
                            extra_caps++;
                        }



                    }



                }



                int existing = find_fn_idx(ctx->mod, buf, mlen);



                const char *mname = NULL;



                if (existing >= 0) {



                    mname = ctx->mod->fns[existing].name;



                } else {



                    char *mangled = (char *)rs_alloc(&ctx->mod->arena, mlen + 1);



                    memcpy(mangled, buf, mlen + 1);



                    RsFn inst;



                    memset(&inst, 0, sizeof(inst));



                    inst.mono_instantiated = true;



                    inst.emitted_generic_copy = true;



                    inst.name = mangled;



                    inst.name_len = mlen;



                    inst.param_count = tpl->param_count;



                    memcpy(inst.substitutions, tp_types, tpl->type_param_count * sizeof(*tp_types));

                    inst.diverges = tpl->diverges;

                    inst.is_unsafe = tpl->is_unsafe;
                    inst.body_unsafe = tpl->body_unsafe;
    inst.body_unsafe = tpl->body_unsafe;

                    inst.attrs = tpl->attrs;



                    inst.span = tpl->span;



                    inst.module_id = ctx->owner_module_id >= 0



                                         ? ctx->owner_module_id : tpl->module_id;



                    inst.source_path = tpl->source_path;



                    inst.source = tpl->source;
                    inst.template_fidx = fidx;
                    inst.template_arg_count = tpl->type_param_count < 8 ? tpl->type_param_count : 8;
                    for (size_t k9 = 0; k9 < inst.template_arg_count; k9++) {
                        inst.template_args[k9] = tp_types[k9];
                        inst.template_arg_sids[k9] = tp_sids[k9];
                    }



                    inst.inferred_ret = tpl->inferred_ret;



                    inst.params = (RsParam *)rs_alloc(&ctx->mod->arena, (tpl->param_count + 16) * sizeof(RsParam));



                    for (size_t i = 0; i < tpl->param_count; i++) {



                        inst.params[i] = tpl->params[i];
                        bool param_specialized = false;



                        if (inst.params[i].type_param) {



                            for (size_t k = 0; k < tpl->type_param_count; k++) {



                                if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) {



                                    inst.params[i].type = tp_types[k];



                                    inst.params[i].struct_id = tp_sids[k];



                                    inst.params[i].type_param = NULL;



                                    inst.params[i].type_param_len = 0;
                                    param_specialized = true;



                                    break;



                                }



                            }



                        }



                        if (!param_specialized) rs_subst_generic_type(ctx->mod, &inst.params[i].type,



                                              &inst.params[i].struct_id, NULL,



                                              NULL, NULL, tp_types, tp_sids,



                                              tpl->type_param_count, tpl->span);



                    }



                    RsParam rw_caps[16];



                    for (size_t ci = 0; ci < extra_caps; ci++) {



                        RsParam pp = mono_capture_param(ctx->mod, caps[ci], ci);



                        inst.params[inst.param_count++] = pp;



                        rw_caps[ci] = pp;



                    }



                    inst.ret_type = tpl->ret_type;
                    bool ret_direct = false;



                    inst.ret_struct_id = tpl->ret_struct_id;



                    if (tpl->ret_type_param) {



                        for (size_t k = 0; k < tpl->type_param_count; k++) {



                            if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->ret_type_param, tpl->ret_type_param_len)) {



                                inst.ret_type = tp_types[k];



                                inst.ret_struct_id = tp_sids[k]; ret_direct = true;



                                break;



                            }



                        }



                    }



                    if (!ret_direct) rs_subst_generic_type(ctx->mod, &inst.ret_type,



                                          &inst.ret_struct_id, NULL, NULL, NULL,



                                          tp_types, tp_sids,



                                          tpl->type_param_count, tpl->span);



                    rs_clone_block(&ctx->mod->arena, &tpl->body, &inst.body);



                    subst_block_types(ctx->mod, &inst.body, tp_types, tp_sids,



                                      tpl->type_param_count, tpl->span);



                    rewrite_generic_trait_consts_block(ctx->mod, &inst.body, tpl,



                                                       tp_types, tp_sids,



                                                       tpl->type_param_count);



                    s_rw_mod = ctx->mod;



                    s_rw_caps = rw_caps;



                    s_rw_cap_count = extra_caps;



                    for (size_t i = 0; i < tpl->param_count && i < 16; i++) {



                        if (fn_targets[i])



                            rw_fn_block(&inst.body, tpl->params[i].name, tpl->params[i].name_len,



                                        fn_targets[i], fn_lens[i]);



                    }



                    s_rw_mod = NULL;



                    s_rw_caps = NULL;



                    s_rw_cap_count = 0;



                    specialize_host_closures_skip(ctx->mod, &inst, tp_types, tp_sids,
                                             tpl->type_param_count, tpl->span,
                                             fn_targets, fn_lens,
                                             tpl->param_count < 16 ? tpl->param_count : 16);



                    if (ctx->mod->fn_count == ctx->mod->fn_cap) {



                        size_t ncap = ctx->mod->fn_cap ? ctx->mod->fn_cap * 2 : 8;



                        (void)rs_module_realloc_fns(ctx->mod, ncap);



                        ctx->mod->fn_cap = ncap;



                    }



                    ctx->mod->fns[ctx->mod->fn_count++] = inst;



                    mname = mangled;



                }



                e->u.call.name = mname;



                e->u.call.name_len = mlen;



                for (size_t i = 0; i < tpl->param_count && i < 16; i++) {



                    if (fn_targets[i] && !fn_target_is_ref[i]) {



                        RsExpr *z = rs_new_expr(&ctx->mod->arena, RS_EXPR_INT, e->span);



                        z->type = RS_TY_I64;



                        z->u.int_lit.val = 0;



                        z->u.int_lit.suffix = RS_TY_I64;



                        e->u.call.args.items[i] = z;



                    }



                }



                for (size_t ci = 0; ci < extra_caps; ci++) {



                    RsExpr *cv = rs_new_expr(&ctx->mod->arena, RS_EXPR_VAR, e->span);



                    const char *cn = NULL;
                    size_t cl = 0;
                    mono_capture_forward_var(ctx, &caps[ci], &cn, &cl);
                    cv->u.var.name = cn;



                    cv->u.var.len = cl;



                    cv->struct_id = -1;



                    rs_expr_list_push(&ctx->mod->arena, &e->u.call.args, cv);



                }



            }



        }



        break;



    }



    case RS_EXPR_IF:



        mono_expr(ctx, e->u.if_expr.cond);



        mono_block(ctx, &e->u.if_expr.then_blk);



        if (e->u.if_expr.has_else) mono_block(ctx, &e->u.if_expr.else_blk);



        break;



    case RS_EXPR_STRUCT_LIT: {



        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)



            mono_expr(ctx, e->u.struct_lit.fields[i].value);



        int sid = e->u.struct_lit.struct_id;



        if (sid >= 0 && (size_t)sid < ctx->mod->struct_count) {



            const RsStructDef *tpl = &ctx->mod->structs[sid];



            if (tpl->type_param_count > 0 && !tpl->is_instance &&



                tpl->type_param_count <= 8) {



                RsTypeKind targs[8];



                int tsids[8];



                bool assigned[8] = {0};



                size_t tcargs[8] = {0};
                RsTypeKind tarr_elems[8];

                int tarr_esids[8];

                size_t tarr_lens[8] = {0};


                for (size_t k = 0; k < 8; k++) {

                    tarr_elems[k] = RS_TY_INFER;

                    tarr_esids[k] = -1;

                }





                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    targs[k] = RS_TY_UNKNOWN;



                    tsids[k] = -1;



                    if (tpl->type_params[k].is_const) {



                        targs[k] = RS_TY_USIZE;



                        assigned[k] = true;





                    }



                }



                MonoLitInfer u = {ctx->mod, targs, tsids, assigned,



                                  {0}, tpl->type_param_count};



                for (size_t fi = 0; fi < e->u.struct_lit.field_count; fi++) {



                    RsFieldInit *initf = &e->u.struct_lit.fields[fi];



                    for (size_t tf = 0; tf < tpl->field_count; tf++) {



                        const RsStructField *sf = &tpl->fields[tf];



                        if (!rs_slice_eq(sf->name, sf->name_len, initf->name, initf->name_len))



                            continue;



                        int vsid = -1;



                        RsTypeKind vty = infer_arg_type_closure(ctx, initf->value, &vsid);



                        if (sf->type_param && sf->type_param_len > 0) {



                            for (size_t k = 0; k < tpl->type_param_count; k++) {



                                if (!tpl->type_params[k].is_const &&



                                    rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, sf->type_param, sf->type_param_len)) {



                                    u.seen[k] = true;



                                    if (!assigned[k] && !rs_type_is_unresolved(vty)) {



                                        targs[k] = vty;



                                        tsids[k] = vsid;



                                        assigned[k] = true;
                                        if (vty == RS_TY_ARRAY) {

                                            tarr_elems[k] = initf->value->elem_type;

                                            tarr_esids[k] = initf->value->elem_struct_id;

                                            tarr_lens[k] = initf->value->array_len;

                                            if (!tarr_lens[k] &&

                                                initf->value->kind == RS_EXPR_ARRAY_LIT)

                                                tarr_lens[k] = initf->value->u.array_lit.elems.count;

                                        }

                                    }

                                    if (!assigned[k] &&

                                        (initf->value->kind == RS_EXPR_ARRAY_LIT ||

                                         initf->value->kind == RS_EXPR_ARRAY_REPEAT)) {

                                        /* Array literals infer as UNKNOWN here; record the

                                         * array type (with length) directly. */

                                        const RsExpr *elem0 = initf->value->kind == RS_EXPR_ARRAY_LIT && initf->value->u.array_lit.elems.count ? initf->value->u.array_lit.elems.items[0] : initf->value->u.array_repeat.val;

                                        int esid9 = -1;


                                        targs[k] = RS_TY_ARRAY;

                                        tsids[k] = -1;

                                        assigned[k] = true;

                                        if (elem0)

                                            tarr_elems[k] = infer_arg_type_closure(ctx, elem0, &esid9);

                                        tarr_esids[k] = esid9;

                                        tarr_lens[k] = initf->value->array_len ? initf->value->array_len : (initf->value->kind == RS_EXPR_ARRAY_LIT ? initf->value->u.array_lit.elems.count : initf->value->u.array_repeat.count);

                                    }


                                    break;



                                }



                            }



                        } else {



                            mono_lit_unify(&u, sf->type, sf->struct_id,



                                           sf->elem_type, sf->elem_struct_id,



                                           vty, vsid,



                                           initf->value->elem_type,



                                           initf->value->elem_struct_id, 0);



                        }



                        break;



                    }



                }



                bool inferred = true;



                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    if (!assigned[k] && u.seen[k]) {



                        targs[k] = RS_TY_UNKNOWN;



                        tsids[k] = -1;



                        assigned[k] = true;



                    }



                    if (!assigned[k]) inferred = false;



                }



                if (inferred) {



                    int inst = rs_intern_generic_struct_n_arr(ctx->mod, sid, targs,



                                                          tsids,
                                                          tarr_elems, tarr_esids, tarr_lens,
                                                          tcargs,



                                                          tpl->type_param_count,



                                                          e->span);



                    if (inst >= 0 && (size_t)inst < ctx->mod->struct_count) {



                        e->struct_id = inst;



                        e->u.struct_lit.struct_id = inst;



                        e->u.struct_lit.name = ctx->mod->structs[inst].name;



                        e->u.struct_lit.name_len = ctx->mod->structs[inst].name_len;



                    }



                }



            }



        }



        break;



    }



    case RS_EXPR_FIELD: mono_expr(ctx, e->u.field.base); break;



    case RS_EXPR_ARRAY_LIT:



        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)



            mono_expr(ctx, e->u.array_lit.elems.items[i]);



        break;



    case RS_EXPR_ARRAY_REPEAT: mono_expr(ctx, e->u.array_repeat.val); break;



    case RS_EXPR_VEC_LIT:



        if (e->u.vec_lit.is_repeat) {



            mono_expr(ctx, e->u.vec_lit.repeat_val);



            mono_expr(ctx, e->u.vec_lit.repeat_count);



        } else {



            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)



                mono_expr(ctx, e->u.vec_lit.elems.items[i]);



        }



        break;



    case RS_EXPR_INDEX: mono_expr(ctx, e->u.index.base); mono_expr(ctx, e->u.index.index); mono_expr(ctx, e->u.index.hi); break;



    case RS_EXPR_PATH:



        if (e->u.path.is_call) {



            for (size_t i = 0; i < e->u.path.args.count; i++) mono_expr(ctx, e->u.path.args.items[i]);



            char pkey[512];



            int pkl = snprintf(pkey, sizeof(pkey), "%.*s__%.*s",



                               (int)e->u.path.type_len, e->u.path.type_name,



                               (int)e->u.path.member_len, e->u.path.member);



            int pidx = (pkl > 0 && (size_t)pkl < sizeof(pkey))



                           ? find_fn_idx(ctx->mod, pkey, (size_t)pkl) : -1;

            /* Qualified calls may name the trait (`vec_utils::map_`) or

             * the type whose instance method copies are suffixed

             * (`Vec::map_` -> `Vec__i64__map_`): fall back to impl and

             * instance-copy lookup, preferring the candidate whose first

             * parameter pointee matches the first argument. */

            if (pidx < 0) {

                int fb0 = -1;
                int fb_count = 0;
                bool fb_exact = false;


                for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {

                    const RsFn *cf = &ctx->mod->fns[fi];


                    if (cf->type_param_count == 0 ||

                        cf->param_count != e->u.path.args.count ||

                        cf->name_len <= e->u.path.member_len + 2)

                        continue;

                    if (memcmp(cf->name + cf->name_len - e->u.path.member_len,

                               e->u.path.member, e->u.path.member_len) != 0 ||

                        cf->name[cf->name_len - e->u.path.member_len - 2] != '_' ||

                        cf->name[cf->name_len - e->u.path.member_len - 1] != '_')

                        continue;

                    {

                        size_t pre9 = cf->name_len - e->u.path.member_len - 2;

                        bool name_ok = pre9 > e->u.path.type_len &&

                            memcmp(cf->name, e->u.path.type_name, e->u.path.type_len) == 0 &&

                            cf->name[e->u.path.type_len] == '_' &&

                            cf->name[e->u.path.type_len + 1] == '_';


                        if (!name_ok) {

                            for (size_t ti = 0; ti < ctx->mod->trait_impl_count; ti++) {

                                const RsTraitImpl *impl = &ctx->mod->trait_impls[ti];


                                if (rs_slice_eq(impl->trait_name, impl->trait_len, e->u.path.type_name, e->u.path.type_len) &&

                                    rs_slice_eq(cf->name, impl->type_len, impl->type_name, pre9))

                                    name_ok = true;

                            }

                        }

                        if (!name_ok) continue;

                    }

                    if (fb0 < 0) fb0 = (int)fi;
                    fb_count++;

                    if (e->u.path.args.count > 0 && cf->param_count > 0) {

                        int asid9 = -1;

                        RsTypeKind aty9 = infer_arg_type(ctx, e->u.path.args.items[0], &asid9);


                        if (cf->params[0].is_ref && aty9 == RS_TY_PTR && asid9 >= 0 &&

                            (size_t)asid9 < ctx->mod->ptr_count) {

                            const RsPtrDef *rpd9 = &ctx->mod->ptrs[asid9];


                            aty9 = rpd9->elem_type;

                            asid9 = rpd9->elem_struct_id;

                        }

                        if (aty9 == cf->params[0].type && asid9 == cf->params[0].struct_id) {

                            fb0 = (int)fi;
                            fb_exact = true;

                            break;

                        }

                    }

                }

                pidx = (fb_exact || fb_count <= 1) ? fb0 : -1;

            }







            if (pidx >= 0 && ctx->mod->fns[pidx].type_param_count > 0 &&



                rs_parse_type_name(e->u.path.type_name, e->u.path.type_len) == RS_TY_INFER &&



                e->u.path.args.count == ctx->mod->fns[pidx].param_count) {



                const RsFn *ptpl = &ctx->mod->fns[pidx];



                RsTypeKind ptp[8];



                int psid[8];



                for (size_t k = 0; k < ptpl->type_param_count; k++) {



                    ptp[k] = rs_type_unknown(ctx->mod, e->span,



                                             RS_SHIM_PARSER_GENERIC_UNKNOWN,



                                             "generic argument not inferred");



                    psid[k] = -1;



                }



                const char *fn_targets9[16] = {0};

                size_t fn_lens9[16] = {0};

                bool has_fn_target9 = false;


                for (size_t i = 0; i < e->u.path.args.count; i++) {



                    const RsParam *pm = &ptpl->params[i];



                    int asid = -1;



                    RsTypeKind aty = infer_arg_type(ctx, e->u.path.args.items[i], &asid);



                    if (pm->is_ref && aty == RS_TY_PTR &&



                        asid >= 0 && (size_t)asid < ctx->mod->ptr_count) {



                        const RsPtrDef *rpd = &ctx->mod->ptrs[asid];



                        aty = rpd->elem_type;



                        asid = rpd->elem_struct_id;



                    }



                    if (pm->type_param) {
                    {

                        const RsExpr *ain9 = e->u.path.args.items[i];

                        const RsExpr *ainner9 = ain9 && ain9->kind == RS_EXPR_BORROW ? ain9->u.borrow.expr : ain9;


                        if (ainner9 && ainner9->kind == RS_EXPR_VAR) {

                            int tidx9 = mono_resolve_fn_arg(ctx, ainner9);


                            if (tidx9 >= 0 &&

                                RS_STR_PREFIX(ctx->mod->fns[tidx9].name, ctx->mod->fns[tidx9].name_len, "_rs_closure_")) {

                                infer_closure_params_from_host(ctx->mod,

                                                             &ctx->mod->fns[tidx9], ptpl, i, ptp, psid, ptpl->type_param_count);

                                if (i < 16) {

                                    fn_targets9[i] = ctx->mod->fns[tidx9].name;

                                    fn_lens9[i] = ctx->mod->fns[tidx9].name_len;

                                    has_fn_target9 = true;

                                }

                            }

                        }

                    }







                        for (size_t k = 0; k < ptpl->type_param_count; k++) {



                            if (rs_slice_eq(ptpl->type_params[k].name, ptpl->type_params[k].len, pm->type_param, pm->type_param_len)) {



                                ptp[k] = aty;



                                psid[k] = asid;



                                break;



                            }



                        }



                    } else {



                        mono_infer_nested_param(ctx->mod, ctx, pm, aty, asid, ptp, psid,



                                                ptpl->type_param_count,
                                                e->u.path.args.items[i]);



                    }



                }



                /* Bind return type parameters from closure arguments

                 * (e.g. U in FnMut(&T) -> U) via the closure return. */

                for (size_t i = 0; i < e->u.path.args.count; i++) {

                    const RsParam *pm = &ptpl->params[i];

                    const RsExpr *arg = e->u.path.args.items[i];

                    const RsExpr *arg_inner = arg && arg->kind == RS_EXPR_BORROW ? arg->u.borrow.expr : arg;


                    if (!pm->type_param || !arg_inner || arg_inner->kind != RS_EXPR_VAR) continue;

                    {

                        int tidx = mono_resolve_fn_arg(ctx, arg_inner);


                        if (tidx < 0) continue;

                        for (size_t k = 0; k < ptpl->type_param_count; k++) {

                            if (!rs_slice_eq(ptpl->type_params[k].name, ptpl->type_params[k].len, pm->type_param, pm->type_param_len))

                                continue;

                            if (!ptpl->type_params[k].has_fn_sig ||

                                !mono_type_has_unresolved(ctx->mod, ptpl->type_params[k].fn_ret_type, ptpl->type_params[k].fn_ret_sid, 0))

                                break;

                            {

                                int crid = -1;

                                RsTypeKind crty = RS_TY_UNKNOWN;

                                const RsFn *cfn = &ctx->mod->fns[tidx];


                                if (!rs_type_is_unresolved(cfn->ret_type) &&

                                    cfn->ret_type != RS_TY_VOID) {

                                    crty = cfn->ret_type;

                                    crid = cfn->ret_struct_id;

                                } else {

                                    crty = infer_closure_return(ctx, arg_inner, (ptpl->type_params[k].fn_arg_count > 0 ? ptpl->type_params[k].fn_arg_types[0] : RS_TY_INFER), (ptpl->type_params[k].fn_arg_count > 0 ? ptpl->type_params[k].fn_arg_sids[0] : -1), &crid);

                                }

                                {

                                    RsTypeKind pty9;

                                    int psid9 = -1;


                                    if (mono_bound_payload(ctx->mod, ptpl->type_params[k].fn_ret_type, ptpl->type_params[k].fn_ret_sid,

                                                             crty, crid, &pty9, &psid9)) {

                                        crty = pty9;

                                        crid = psid9;

                                    }

                                }



                                if (!rs_type_is_unresolved(crty) && crty != RS_TY_VOID &&

                                    crty != RS_TY_UNKNOWN) {

                                    for (size_t tk = 0; tk < ptpl->type_param_count; tk++) {

                                        if (tk == k || ptpl->type_params[tk].is_const) continue;

                                        if (rs_type_is_unresolved(ptp[tk])) {

                                            ptp[tk] = crty;

                                            psid[tk] = crid;

                                            break;

                                        }

                                    }

                                }

                            }

                            break;

                        }

                    }

                }


                mono_infer_enclosing_struct_args(ctx->mod, ptpl, ptp, psid);



                size_t pmlen = 0;



                const char *pmname = mono_instantiate(ctx->mod, ctx->owner_module_id,



                                                      pidx, ptp, psid, NULL, NULL,



                                                      NULL, NULL, &pmlen);



                /* mono_instantiate may append a copy and reallocate mod->fns. */
                ptpl = &ctx->mod->fns[pidx];
                if (pmname && pmlen > ptpl->name_len + 2 &&



                    memcmp(pmname, ptpl->name, ptpl->name_len) == 0) {



                    e->u.path.type_name = ptpl->name;



                    e->u.path.type_len = ptpl->name_len;



                    e->u.path.member = pmname + ptpl->name_len + 2;



                    e->u.path.member_len = pmlen - ptpl->name_len - 2;



                }
                /* Different closure arguments can share one function-pointer
                 * signature. Give each closure target its own instance so
                 * direct closure calls in the body cannot be shared. */
                if (has_fn_target9 && pmname) {
                    int bidx9 = find_fn_idx(ctx->mod, pmname, pmlen);
                    if (bidx9 >= 0) {
                        RsFn base_fn9 = ctx->mod->fns[bidx9];
                        char nn9[1024];
                        int nnl9 = snprintf(nn9, sizeof(nn9), "%.*s",
                                             (int)pmlen, pmname);
                        for (size_t i9 = 0; i9 < ptpl->param_count &&
                                             i9 < 16 && nnl9 > 0 &&
                                             (size_t)nnl9 < sizeof(nn9) - 8; i9++) {
                            if (!fn_targets9[i9]) continue;
                            int add9 = snprintf(nn9 + nnl9,
                                                 sizeof(nn9) - (size_t)nnl9,
                                                 "__cl_%.*s",
                                                 (int)fn_lens9[i9],
                                                 fn_targets9[i9]);
                            if (add9 > 0) nnl9 += add9;
                            else break;
                        }
                        if (nnl9 > 0 && (size_t)nnl9 < sizeof(nn9)) {
                            RsFn cp9 = base_fn9;
                            char *nm9 = (char *)rs_alloc(&ctx->mod->arena,
                                                          (size_t)nnl9 + 1);
                            memcpy(nm9, nn9, (size_t)nnl9 + 1);
                            cp9.name = nm9;
                            cp9.name_len = (size_t)nnl9;
                            cp9.body = (RsBlock){0};
                            rs_clone_block(&ctx->mod->arena, &base_fn9.body,
                                            &cp9.body);
                            if (cp9.param_count) {
                                cp9.params = (RsParam *)rs_alloc(
                                    &ctx->mod->arena,
                                    cp9.param_count * sizeof(RsParam));
                                memcpy(cp9.params, base_fn9.params,
                                       cp9.param_count * sizeof(RsParam));
                            }
                            if (ctx->mod->fn_count == ctx->mod->fn_cap) {
                                size_t ncap = ctx->mod->fn_cap
                                                   ? ctx->mod->fn_cap * 2 : 8;
                                (void)rs_module_realloc_fns(ctx->mod, ncap);
                            }
                            ctx->mod->fns[ctx->mod->fn_count++] = cp9;
                            pmname = ctx->mod->fns[ctx->mod->fn_count - 1].name;
                            pmlen = (size_t)nnl9;
                            ptpl = &ctx->mod->fns[pidx];
                            e->u.path.type_name = ptpl->name;
                            e->u.path.type_len = ptpl->name_len;
                            e->u.path.member = pmname + ptpl->name_len + 2;
                            e->u.path.member_len = pmlen - ptpl->name_len - 2;
                        }
                    }
                }

                    if (has_fn_target9 && pmname) {

                        int cidx9 = find_fn_idx(ctx->mod, pmname, pmlen);


                        if (cidx9 >= 0) {

                            RsFn *copy9 = &ctx->mod->fns[cidx9];

                            RsTypeKind ext9[8];

                            int exts9[8];

                            size_t extc9 = 0;


                            /* Enclosing impl parameter (T) first: closure params

                             * patched from the bound carry impl sentinels. */

                            ext9[extc9] = ptp[0];

                            exts9[extc9] = psid[0];

                            if (e->u.path.args.count > 0) {

                                int asid9 = -1;

                                RsTypeKind aty9 = infer_arg_type(ctx, e->u.path.args.items[0], &asid9);


                                if (aty9 == RS_TY_PTR && asid9 >= 0 &&

                                    (size_t)asid9 < ctx->mod->ptr_count) {

                                    const RsPtrDef *rpd9 = &ctx->mod->ptrs[asid9];


                                    aty9 = rpd9->elem_type;

                                    asid9 = rpd9->elem_struct_id;

                                }

                                if (aty9 == RS_TY_STRUCT && asid9 >= 0 &&

                                    (size_t)asid9 < ctx->mod->struct_count &&

                                    ctx->mod->structs[asid9].is_instance &&

                                    ctx->mod->structs[asid9].template_arg_count >= 1) {

                                    ext9[0] = ctx->mod->structs[asid9].template_args[0];

                                    exts9[0] = ctx->mod->structs[asid9].template_arg_sids[0];

                                }

                            }

                            extc9 = 1;

                            for (size_t k9 = 0; k9 < ptpl->type_param_count && extc9 < 8; k9++)

                                ext9[extc9] = ptp[k9], exts9[extc9] = psid[k9], extc9++;

                            s_rw_mod = ctx->mod;

                            s_rw_caps = NULL;

                            s_rw_cap_count = 0;

                            for (size_t i2 = 0; i2 < ptpl->param_count && i2 < 16; i2++) {

                                if (fn_targets9[i2])

                                    rw_fn_block(&copy9->body, ptpl->params[i2].name,

                                                ptpl->params[i2].name_len,

                                                fn_targets9[i2], fn_lens9[i2]);

                            }

                            s_rw_mod = NULL;

                            s_rw_caps = NULL;

                            s_rw_cap_count = 0;

                            specialize_host_closures_skip(ctx->mod, copy9, ext9, exts9, extc9,
                                                     e->span,
                                                     fn_targets9, fn_lens9,
                                                     ptpl->param_count < 16 ? ptpl->param_count : 16);

                        }

                    }



            }



        }



        if (!e->u.path.is_call && e->u.path.type_name && e->u.path.member) {



            char pnm[512];



            int pnl = snprintf(pnm, sizeof(pnm), "%.*s__%.*s",



                               (int)e->u.path.type_len, e->u.path.type_name,



                               (int)e->u.path.member_len, e->u.path.member);



            int pfi = (pnl > 0 && (size_t)pnl < sizeof(pnm))



                          ? find_fn_idx(ctx->mod, pnm, (size_t)pnl) : -1;



            if (pfi >= 0) {



                const RsFn *pf = &ctx->mod->fns[pfi];



                e->kind = RS_EXPR_VAR;



                e->u.var.name = pf->name;



                e->u.var.len = pf->name_len;



                e->type = RS_TY_PTR;



                e->struct_id = -1;



                e->elem_type = RS_TY_INFER;



                e->elem_struct_id = -1;



                e->array_len = 0;



            }



        }



        if (e->u.path.is_struct_lit) {



            for (size_t i = 0; i < e->u.path.field_count; i++) mono_expr(ctx, e->u.path.fields[i].value);



        }



        break;



    case RS_EXPR_MATCH: {



        mono_expr(ctx, e->u.match_expr.subject);



        int ssid = -1;



        RsTypeKind sty = infer_arg_type(ctx, e->u.match_expr.subject, &ssid);



        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {



            size_t saved_syms = ctx->sym_count;



            RsMatchArm *arm = &e->u.match_expr.arms[i];



            for (size_t pi = 0; pi < arm->pat_count; pi++)



                mono_bind_pattern(ctx, &arm->pats[pi], sty, ssid,



                                  e->u.match_expr.subject_ref, false);



            if (arm->guard) mono_expr(ctx, arm->guard);



            mono_expr(ctx, arm->body);



            ctx->sym_count = saved_syms;



        }



        break;



    }



    case RS_EXPR_METHOD_CALL: {



        mono_expr(ctx, e->u.method_call.receiver);



        for (size_t i = 0; i < e->u.method_call.args.count; i++)



            mono_expr(ctx, e->u.method_call.args.items[i]);



        int rsid = -1;



        RsTypeKind rty = infer_arg_type(ctx, e->u.method_call.receiver, &rsid);



        if (rty == RS_TY_PTR && rsid >= 0 && (size_t)rsid < ctx->mod->ptr_count) {



            rty = ctx->mod->ptrs[rsid].elem_type;



            rsid = ctx->mod->ptrs[rsid].elem_struct_id;



        }



        const char *tn = NULL;



        size_t tl = 0;



        if (rty == RS_TY_STRUCT && rsid >= 0 && (size_t)rsid < ctx->mod->struct_count) {



            tn = ctx->mod->structs[rsid].name;



            tl = ctx->mod->structs[rsid].name_len;



        } else if (rty == RS_TY_ENUM && rsid >= 0 && (size_t)rsid < ctx->mod->enum_count) {



            tn = ctx->mod->enums[rsid].name;



            tl = ctx->mod->enums[rsid].name_len;



        } else if (rty >= RS_TY_BOOL && rty <= RS_TY_F64) {



            /* Primitive receivers (e.g. usize::multi): resolve the
             * trait method copy by primitive type name so generic
             * instantiation (and capture appending) still runs. */
            tn = rs_type_name(rty);



            tl = tn ? strlen(tn) : 0;



        }



        if (tn) {



            const char *mmn = e->u.method_call.name;



            size_t mml = e->u.method_call.name_len;



            bool special_map_call = false;



            if (rty == RS_TY_STRUCT && rsid >= 0 &&



                (size_t)rsid < ctx->mod->struct_count) {



                const RsStructDef *rsd = &ctx->mod->structs[rsid];



                bool map_family =



                    (RS_STR_EQ(mmn, mml, "map")) ||



                    (RS_STR_EQ(mmn, mml, "map_width")) ||



                    (RS_STR_EQ(mmn, mml, "map_height")) ||



                    (RS_STR_EQ(mmn, mml, "zip_map")) ||



                    (RS_STR_EQ(mmn, mml, "zip_size"));



                if (map_family && rsd->is_instance && rsd->template_sid >= 0 &&



                    rsd->template_arg_count == 1)



                    special_map_call = true;



            }



            if (special_map_call) break;



            char mkey[1024];



            size_t ctl = tl < 800 ? tl : 800;



            size_t cml = e->u.method_call.name_len < 160 ? e->u.method_call.name_len : 160;



            memcpy(mkey, tn, ctl);



            mkey[ctl] = '_';



            mkey[ctl + 1] = '_';



            memcpy(mkey + ctl + 2, e->u.method_call.name, cml);



            int fidx = find_fn_idx(ctx->mod, mkey, ctl + 2 + cml);



            if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0 &&



                e->u.method_call.args.count + 1 == ctx->mod->fns[fidx].param_count) {



                /* Inference and substitution can grow mod->fns. Keep the
                 * template metadata stable until the instance is complete. */
                const RsFn template_fn = ctx->mod->fns[fidx];
                const RsFn *tpl = &template_fn;



                const char *fn_targets[16] = {0};



                size_t fn_lens[16] = {0};



                bool has_fn_target = false;



                RsTypeKind tp_types[8];
                size_t const_args[8] = {0};



                int tp_sids[8];



                for (size_t k = 0; k < tpl->type_param_count; k++) {



                    tp_types[k] = rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN, "generic argument not inferred");



                    tp_sids[k] = -1;



                    if (k < e->explicit_type_count &&



                        e->explicit_types[k] != RS_TY_INFER) {



                        tp_types[k] = e->explicit_types[k];



                        tp_sids[k] = e->explicit_sids[k];
                    if (tpl->type_params[k].is_const && k < e->explicit_type_count) const_args[k] = e->explicit_consts[k];



                    }



                }



                e->explicit_type_count = 0;



                for (size_t i = 0; i < e->u.method_call.args.count; i++) {



                    RsParam *pm = &tpl->params[i + 1];



                    if ((!pm->type_param || pm->type_param_len == 0) &&
                        i + 1 < 16 &&
                        e->u.method_call.args.items[i]->kind == RS_EXPR_VAR) {
                        int tidx0 = mono_resolve_fn_arg(
                            ctx, e->u.method_call.args.items[i]);
                        if (tidx0 >= 0 &&
                            RS_STR_PREFIX(ctx->mod->fns[tidx0].name,
                                           ctx->mod->fns[tidx0].name_len,
                                           "_rs_closure_")) {
                            fn_targets[i + 1] = ctx->mod->fns[tidx0].name;
                            fn_lens[i + 1] = ctx->mod->fns[tidx0].name_len;
                            has_fn_target = true;
                        }
                    }
                    if (!pm->type_param || pm->type_param_len == 0) {



                        int nsid = -1;



                        RsTypeKind nty = infer_arg_type(ctx,



                                                        e->u.method_call.args.items[i],



                                                        &nsid);



                        mono_infer_nested_param(ctx->mod, ctx, pm, nty, nsid,



                                                tp_types, tp_sids,



                                                tpl->type_param_count,



                                                e->u.method_call.args.items[i]);



                        continue;



                    }



                    RsExpr *arg = e->u.method_call.args.items[i];



                    if (i + 1 < 16 && arg->kind == RS_EXPR_VAR) {



                        int tidx = mono_resolve_fn_arg(ctx, arg);



                        if (tidx >= 0) {



                            if (RS_STR_PREFIX(ctx->mod->fns[tidx].name, ctx->mod->fns[tidx].name_len, "_rs_closure_"))



                                infer_closure_params_from_host(ctx->mod,



                                    &ctx->mod->fns[tidx], tpl, i + 1, tp_types, tp_sids, tpl->type_param_count);



                            fn_targets[i + 1] = ctx->mod->fns[tidx].name;



                            fn_lens[i + 1] = ctx->mod->fns[tidx].name_len;



                            has_fn_target = true;



                            for (size_t k = 0; k < tpl->type_param_count; k++) {



                                if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, pm->type_param, pm->type_param_len)) {



                                    if (rs_type_is_unresolved(tp_types[k])) {



                                        int fpid = mono_fn_ptr_type(ctx->mod,



                                                                    &ctx->mod->fns[tidx]);



                                        if (fpid >= 0) {



                                            tp_types[k] = RS_TY_PTR;



                                            tp_sids[k] = fpid;



                                        } else {



                                            tp_types[k] = RS_TY_I64;



                                            tp_sids[k] = -1;



                                        }



                                    }



                                    if (tpl->type_params[k].has_fn_sig) {



                                        int crid = -1;



                                        RsTypeKind crty = RS_TY_UNKNOWN;



                                        const RsFn *cfn = &ctx->mod->fns[tidx];



                                        if (!rs_type_is_unresolved(cfn->ret_type) &&



                                            cfn->ret_type != RS_TY_VOID) {



                                            crty = cfn->ret_type;



                                            crid = cfn->ret_struct_id;



                                        } else {



                                            crty = infer_closure_return(



                                                ctx, arg, (tpl->type_params[k].fn_arg_count > 0 ? tpl->type_params[k].fn_arg_types[0] : RS_TY_INFER), (tpl->type_params[k].fn_arg_count > 0 ? tpl->type_params[k].fn_arg_sids[0] : -1), &crid);



                                        }



                                        {

                                            RsTypeKind pty9;

                                            int psid9 = -1;


                                            if (mono_bound_payload(ctx->mod, tpl->type_params[k].fn_ret_type, tpl->type_params[k].fn_ret_sid,

                                                                     crty, crid, &pty9, &psid9)) {

                                                crty = pty9;

                                                crid = psid9;

                                            }

                                        }



                                        if (!rs_type_is_unresolved(crty) &&



                                            crty != RS_TY_VOID &&



                                            crty != RS_TY_UNKNOWN) {



                                            for (size_t tk = 0;



                                                 tk < tpl->type_param_count; tk++) {



                                                if (tk == k ||



                                                    tpl->type_params[tk].is_const)



                                                    continue;



                                                if (rs_type_is_unresolved(tp_types[tk])) {



                                                    tp_types[tk] = crty;



                                                    tp_sids[tk] = crid;



                                                    break;



                                                }



                                            }



                                        }



                                    }



                                    break;



                                }



                            }



                            continue;



                        }



                    }



                    if (arg && arg->kind == RS_EXPR_PATH &&



                        arg->u.path.type_name) {



                        bool fn_param_bound = false;



                        for (size_t k = 0; k < tpl->type_param_count; k++) {



                            if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, pm->type_param, pm->type_param_len)) {



                                if (tpl->type_params[k].has_fn_sig)



                                    fn_param_bound = true;



                                break;



                            }



                        }



                        if (fn_param_bound) {



                            int asid = -1;



                            RsTypeKind aty = infer_arg_type(ctx, arg, &asid);



                            if (!rs_type_is_unresolved(aty) &&



                                (aty == RS_TY_STRUCT || aty == RS_TY_ENUM)) {



                                for (size_t tk = 0; tk < tpl->type_param_count; tk++) {



                                    if (tk == 0 && false) continue;



                                    if (rs_type_is_unresolved(tp_types[tk]) &&



                                        tpl->type_params[tk].name != pm->type_param) {



                                        bool same = rs_slice_eq(tpl->type_params[tk].name, tpl->type_params[tk].len, pm->type_param, pm->type_param_len);



                                        if (!same) {



                                            tp_types[tk] = aty;



                                            tp_sids[tk] = asid;



                                            break;



                                        }



                                    }



                                }



                                continue;



                            }



                        }



                    }



                    for (size_t k = 0; k < tpl->type_param_count; k++) {



                        if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, pm->type_param, pm->type_param_len)) {



                            if (rs_type_is_unresolved(tp_types[k])) {



                                tp_types[k] = infer_arg_type(ctx, arg, &tp_sids[k]);



                                if (pm->is_ref && tp_types[k] == RS_TY_PTR &&



                                    tp_sids[k] >= 0 && (size_t)tp_sids[k] < ctx->mod->ptr_count) {



                                    const RsPtrDef *rpd = &ctx->mod->ptrs[tp_sids[k]];



                                    tp_types[k] = rpd->elem_type;



                                    tp_sids[k] = rpd->elem_struct_id;



                                }



                            }



                            break;



                        }



                    }



                }



                bool mono_tp_ok = true;
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (rs_type_is_unresolved(tp_types[k]) ||
                        mono_type_is_bare_template(ctx->mod, tp_types[k], tp_sids[k])) {
                        mono_tp_ok = false;
                        break;
                    }
                }
                if (mono_tp_ok) {
                char suffix[384];



                int sn = snprintf(suffix, sizeof(suffix), "%.*s",



                                  (int)e->u.method_call.name_len, e->u.method_call.name);



                if (has_fn_target) {



                    for (size_t i = 1; i < tpl->param_count && i < 16 && sn < (int)sizeof(suffix) - 16; i++) {



                        if (fn_targets[i])



                            sn += snprintf(suffix + sn, sizeof(suffix) - (size_t)sn, "__%.*s",



                                           (int)fn_lens[i], fn_targets[i]);



                    }



                } else {



                    for (size_t k = 0; k < tpl->type_param_count && sn < (int)sizeof(suffix) - 16; k++) {
                        if (tpl->type_params[k].is_const) { sn += snprintf(suffix + sn, sizeof(suffix) - (size_t)sn, "__c%zu", const_args[k]); continue; }



                        char tbuf[192];



                        mono_type_suffix(ctx->mod, tp_types[k], tp_sids[k],



                                         tbuf, sizeof(tbuf));



                        sn += snprintf(suffix + sn, sizeof(suffix) - (size_t)sn,



                                       "__%s", tbuf);



                    }



                }



                size_t slen = (size_t)sn;



                char full[640];



                int fn_len = snprintf(full, sizeof(full), "%.*s__%.*s",



                                      (int)ctl, tn, (int)slen, suffix);



                size_t flen = (size_t)fn_len;



                RsParam caps[16];



                size_t extra_caps = 0;



                for (size_t i = 1; i < tpl->param_count && i < 16; i++) {



                    if (!fn_targets[i] || !RS_STR_PREFIX(fn_targets[i], fn_lens[i], "_rs_closure_"))



                        continue;



                    int cidx = find_fn_idx(ctx->mod, fn_targets[i], fn_lens[i]);



                    if (cidx < 0) continue;



                    const RsFn *cf = &ctx->mod->fns[cidx];



                    size_t call_arity = (cf->param_count >= cf->closure_cap_count)



                                            ? (cf->param_count - cf->closure_cap_count)



                                            : 0;



                    for (size_t ci = call_arity; ci < cf->param_count && extra_caps < 16; ci++) {



                        bool dup = false;



                        for (size_t j = 0; j < extra_caps; j++) {



                            if (rs_slice_eq(caps[j].name, caps[j].name_len, cf->params[ci].name, cf->params[ci].name_len)) {



                                dup = true;



                                break;



                            }



                        }



                        if (!dup) {
                            caps[extra_caps] = cf->params[ci];
                            /* Take the capture's concrete type from the
                             * caller's syms when known: parse-time capture
                             * types are often Vec<INFER>-style placeholders
                             * that would otherwise poison inference for
                             * generic calls inside the closure. */
                            if (rs_type_is_unresolved(caps[extra_caps].type)) {
                            const char *cn9 = caps[extra_caps].name;
                            size_t cl9 = caps[extra_caps].name_len;
                            if (cl9 >= 10 && memcmp(cn9, "__cf_cap_", 9) == 0) {
                                size_t spos9 = 10;
                                while (spos9 < cl9 && cn9[spos9] >= '0' && cn9[spos9] <= '9') spos9++;
                                if (spos9 < cl9 && cn9[spos9] == '_') { cn9 += spos9 + 1; cl9 -= spos9 + 1; }
                            }
                            for (size_t si9 = ctx->sym_count; si9 > 0; si9--) {
                                const RsMonoSym *sy9 = &ctx->syms[si9 - 1];
                                if (rs_slice_eq(sy9->name, sy9->len, cn9, cl9) &&
                                    !rs_type_is_unresolved(sy9->type)) {
                                    caps[extra_caps].type = sy9->type;
                                    caps[extra_caps].struct_id = sy9->struct_id;
                                    caps[extra_caps].elem_type = sy9->elem_type;
                                    caps[extra_caps].elem_struct_id = sy9->elem_struct_id;
                                    if (cidx >= 0 && (size_t)cidx < ctx->mod->fn_count &&
                                        ci < ctx->mod->fns[cidx].param_count) {
                                        RsParam *mcp = &ctx->mod->fns[cidx].params[ci];
                                        mcp->type = sy9->type;
                                        mcp->struct_id = sy9->struct_id;
                                        mcp->elem_type = sy9->elem_type;
                                        mcp->elem_struct_id = sy9->elem_struct_id;
                                    }
                                    break;
                                }
                            }
                            }
                            extra_caps++;
                        }



                    }



                }



                if (find_fn_idx(ctx->mod, full, flen) < 0) {



                    char *mangled = (char *)rs_alloc(&ctx->mod->arena, flen + 1);



                    memcpy(mangled, full, flen + 1);



                    RsFn inst;



                    memset(&inst, 0, sizeof(inst));



                    inst.mono_instantiated = true;



                    inst.emitted_generic_copy = true;



                    inst.name = mangled;



                    inst.name_len = flen;



                    inst.param_count = tpl->param_count;



                    memcpy(inst.substitutions, tp_types, tpl->type_param_count * sizeof(*tp_types));

                    inst.diverges = tpl->diverges;

                    inst.is_unsafe = tpl->is_unsafe;
                    inst.body_unsafe = tpl->body_unsafe;
    inst.body_unsafe = tpl->body_unsafe;

                    inst.attrs = tpl->attrs;



                    inst.span = tpl->span;



                    inst.module_id = ctx->owner_module_id >= 0



                                         ? ctx->owner_module_id : tpl->module_id;



                    inst.source_path = tpl->source_path;



                    inst.source = tpl->source;



                    inst.inferred_ret = tpl->inferred_ret;



                    inst.params = (RsParam *)rs_alloc(&ctx->mod->arena,



                                                      (tpl->param_count + extra_caps) * sizeof(RsParam));



                    for (size_t i = 0; i < tpl->param_count; i++) {



                        inst.params[i] = tpl->params[i];
                        bool param_specialized = false;



                        if (inst.params[i].type_param) {



                            for (size_t k = 0; k < tpl->type_param_count; k++) {



                                if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->params[i].type_param, tpl->params[i].type_param_len)) {



                                    inst.params[i].type = tp_types[k];



                                    inst.params[i].struct_id = tp_sids[k];



                                    inst.params[i].type_param = NULL;



                                    inst.params[i].type_param_len = 0;
                                    param_specialized = true;



                                    break;



                                }



                            }



                        }



                        if (!param_specialized) rs_subst_generic_type(ctx->mod, &inst.params[i].type,



                                              &inst.params[i].struct_id, NULL,



                                              NULL, NULL, tp_types, tp_sids,



                                              tpl->type_param_count, tpl->span);



                    }



                    RsParam rw_caps[16];



                    for (size_t ci = 0; ci < extra_caps; ci++) {



                        RsParam pp = mono_capture_param(ctx->mod, caps[ci], ci);



                        inst.params[inst.param_count++] = pp;



                        rw_caps[ci] = pp;



                    }



                    inst.ret_type = tpl->ret_type;
                    bool ret_direct = false;



                    inst.ret_struct_id = tpl->ret_struct_id;



                    if (tpl->ret_type_param) {



                        for (size_t k = 0; k < tpl->type_param_count; k++) {



                            if (rs_slice_eq(tpl->type_params[k].name, tpl->type_params[k].len, tpl->ret_type_param, tpl->ret_type_param_len)) {



                                inst.ret_type = tp_types[k];



                                inst.ret_struct_id = tp_sids[k]; ret_direct = true;



                                break;



                            }



                        }



                    }



                    if (!ret_direct) rs_subst_generic_type(ctx->mod, &inst.ret_type,



                                          &inst.ret_struct_id, NULL, NULL, NULL,



                                          tp_types, tp_sids,



                                          tpl->type_param_count, tpl->span);



                    rs_clone_block(&ctx->mod->arena, &tpl->body, &inst.body);



                    {
                        size_t saved_ca[8];
                        memcpy(saved_ca, s_mono_const_args, sizeof(saved_ca));
                        for (size_t ci = 0; ci < 8; ci++) s_mono_const_args[ci] = const_args[ci];
                        subst_block_types(ctx->mod, &inst.body, tp_types, tp_sids,
                                      tpl->type_param_count, tpl->span);
                        memcpy(s_mono_const_args, saved_ca, sizeof(saved_ca));
                    }



                    rewrite_generic_trait_consts_block(ctx->mod, &inst.body, tpl,



                                                       tp_types, tp_sids,



                                                       tpl->type_param_count);



                    s_rw_mod = ctx->mod;



                    s_rw_caps = rw_caps;



                    s_rw_cap_count = extra_caps;



                    for (size_t i = 1; i < tpl->param_count && i < 16; i++) {



                        if (fn_targets[i])



                            rw_fn_block(&inst.body, tpl->params[i].name, tpl->params[i].name_len,



                                        fn_targets[i], fn_lens[i]);



                    }



                    s_rw_mod = NULL;



                    s_rw_caps = NULL;



                    s_rw_cap_count = 0;



                    specialize_host_closures_skip(ctx->mod, &inst, tp_types, tp_sids,
                                             tpl->type_param_count, tpl->span,
                                             fn_targets, fn_lens,
                                             tpl->param_count < 16 ? tpl->param_count : 16);

                    /* Record template linkage (this manual copy path
                     * left template_fidx zeroed) so the checker can
                     * re-specialize placeholders mono could not infer
                     * (e.g. map<U> bound only by the expected return
                     * type at the call site). */
                    inst.template_fidx = fidx;
                    inst.template_arg_count = tpl->type_param_count;
                    for (size_t k9 = 0; k9 < tpl->type_param_count && k9 < 8; k9++) {
                        inst.template_args[k9] = tp_types[k9];
                        inst.template_arg_sids[k9] = tp_sids[k9];
                        inst.template_arg_elem_types[k9] = RS_TY_INFER;
                        inst.template_arg_elem_sids[k9] = -1;
                        inst.template_arg_array_lens[k9] = 0;
                    }



                    if (ctx->mod->fn_count == ctx->mod->fn_cap) {



                        size_t ncap = ctx->mod->fn_cap ? ctx->mod->fn_cap * 2 : 8;



                        (void)rs_module_realloc_fns(ctx->mod, ncap);



                        ctx->mod->fn_cap = ncap;



                    }



                    ctx->mod->fns[ctx->mod->fn_count++] = inst;



                }



                char *msuf = (char *)rs_alloc(&ctx->mod->arena, slen + 1);



                memcpy(msuf, suffix, slen + 1);



                e->u.method_call.name = msuf;



                e->u.method_call.name_len = slen;



                for (size_t i = 0; i < e->u.method_call.args.count && i + 1 < 16; i++) {



                    if (fn_targets[i + 1]) {



                        RsExpr *z = rs_new_expr(&ctx->mod->arena, RS_EXPR_INT, e->span);



                        z->type = RS_TY_I64;



                        z->u.int_lit.val = 0;



                        z->u.int_lit.suffix = RS_TY_I64;



                        e->u.method_call.args.items[i] = z;



                    }



                }



                for (size_t ci = 0; ci < extra_caps; ci++) {



                    RsExpr *cv = rs_new_expr(&ctx->mod->arena, RS_EXPR_VAR, e->span);



                    const char *cn = NULL;
                    size_t cl = 0;
                    mono_capture_forward_var(ctx, &caps[ci], &cn, &cl);
                    cv->u.var.name = cn;



                    cv->u.var.len = cl;



                    cv->struct_id = -1;



                    rs_expr_list_push(&ctx->mod->arena, &e->u.method_call.args, cv);



                }
                }



            }



        }



        break;



    }



    case RS_EXPR_TUPLE_LIT:



        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)



            mono_expr(ctx, e->u.tuple_lit.elems.items[i]);



        break;



    case RS_EXPR_TUPLE_INDEX: mono_expr(ctx, e->u.tuple_index.base); break;



    case RS_EXPR_BORROW: mono_expr(ctx, e->u.borrow.expr); break;



    case RS_EXPR_AWAIT: mono_expr(ctx, e->u.await_expr.expr); break;



    case RS_EXPR_TRY: mono_expr(ctx, e->u.try_expr.expr); break;



    case RS_EXPR_ASSERT:
        mono_expr(ctx, e->u.assert_expr.cond);
        mono_expr(ctx, e->u.assert_expr.msg);
        break;



    case RS_EXPR_SIZEOF: case RS_EXPR_ALIGNOF: case RS_EXPR_OFFSETOF: break;



    case RS_EXPR_SIZEOF_VAL: case RS_EXPR_ALIGN_VAL:



        mono_expr(ctx, e->u.sizeof_val.expr);



        break;



    default: break;



    }



}







static void mono_stmt(RsMonoCtx *ctx, RsStmt *s) {



    switch (s->kind) {



    case RS_STMT_LET: {



        mono_expr(ctx, s->u.let_s.init);



        RsTypeKind ty = s->u.let_s.type;



        int sid = s->u.let_s.struct_id;



        if (ty == RS_TY_INFER && s->u.let_s.init) ty = infer_arg_type(ctx, s->u.let_s.init, &sid);



        const char *fname = NULL;



        size_t flen = 0;



        if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_VAR) {



            int fi = find_fn_idx(ctx->mod, s->u.let_s.init->u.var.name,



                                 s->u.let_s.init->u.var.len);



            if (fi >= 0) {



                fname = ctx->mod->fns[fi].name;



                flen = ctx->mod->fns[fi].name_len;



            }



        }



        {



            RsTypeKind lety = s->u.let_s.elem_type;



            int lesid = s->u.let_s.elem_struct_id;



            const RsExpr *ini = s->u.let_s.init;



            if (ini && (ini->kind == RS_EXPR_ARRAY_LIT ||



                        ini->kind == RS_EXPR_ARRAY_REPEAT)) {



                /* Array locals: record ARRAY elem type on the sym so later



                 * nested-param inference can recover it at mono time. */



                const RsExpr *el =



                    ini->kind == RS_EXPR_ARRAY_LIT



                        ? (ini->u.array_lit.elems.count



                               ? ini->u.array_lit.elems.items[0]



                               : NULL)



                        : ini->u.array_repeat.val;



                if (el && rs_type_is_unresolved(lety)) {



                    lety = infer_arg_type(ctx, el, &lesid);



                }



                if (rs_type_is_unresolved(ty)) ty = RS_TY_ARRAY;



            } else if (rs_type_is_unresolved(lety) && ini &&



                       ini->type == RS_TY_ARRAY) {



                lety = ini->elem_type;



                lesid = ini->elem_struct_id;



            }



            if (ctx->sym_count < 256) {
                size_t alen9 = s->u.let_s.array_len;
                size_t ainner9 = 0;
                if (ini && (ini->kind == RS_EXPR_ARRAY_LIT ||
                            ini->kind == RS_EXPR_ARRAY_REPEAT)) {
                    if (ini->kind == RS_EXPR_ARRAY_LIT) {
                        alen9 = ini->u.array_lit.elems.count;
                    } else {
                        alen9 = ini->u.array_repeat.count;
                        if (ini->u.array_repeat.val &&
                            ini->u.array_repeat.val->kind == RS_EXPR_ARRAY_REPEAT)
                            ainner9 = ini->u.array_repeat.val->u.array_repeat.count;
                    }
                } else if (!alen9 && ini && !rs_type_is_unresolved(ini->type) &&
                           ini->type == RS_TY_ARRAY) {
                    alen9 = ini->array_len;
                    ainner9 = ini->array_inner_len;
                }
                ctx->syms[ctx->sym_count++] = (RsMonoSym){
                    s->u.let_s.name, s->u.let_s.name_len, ty, sid, fname, flen,
                    lety, lesid, alen9, ainner9
                };
            }



        }



        break;



    }



    case RS_STMT_ASSIGN:



        mono_expr(ctx, s->u.assign_s.deref_target);



        mono_expr(ctx, s->u.assign_s.target);



        mono_expr(ctx, s->u.assign_s.index);



        mono_expr(ctx, s->u.assign_s.value);



        break;



    case RS_STMT_EXPR: mono_expr(ctx, s->u.expr); break;



    case RS_STMT_RETURN: mono_expr(ctx, s->u.ret_expr); break;



    case RS_STMT_IF:



        mono_expr(ctx, s->u.if_s.cond);



        mono_block(ctx, &s->u.if_s.then_blk);



        if (s->u.if_s.has_else) mono_block(ctx, &s->u.if_s.else_blk);



        break;



    case RS_STMT_WHILE:



        mono_expr(ctx, s->u.while_s.cond);



        mono_block(ctx, &s->u.while_s.body);



        break;



    case RS_STMT_FOR:



        mono_expr(ctx, s->u.for_s.start);



        mono_expr(ctx, s->u.for_s.end);



        mono_block(ctx, &s->u.for_s.body);



        break;



    case RS_STMT_LOOP: mono_block(ctx, &s->u.loop_s.body); break;



    case RS_STMT_BLOCK: mono_block(ctx, &s->u.block_s); break;



    default: break;



    }



}







static void mono_block(RsMonoCtx *ctx, RsBlock *blk) {



    size_t saved = ctx->sym_count;



    for (size_t i = 0; i < blk->count; i++) mono_stmt(ctx, blk->items[i]);



    mono_expr(ctx, blk->tail);



    ctx->sym_count = saved;



}







void rs_mono_functions_from(RsModule *mod, size_t start) {



    for (size_t i = start; i < mod->fn_count; i++) {



        if (mod->fns[i].type_param_count > 0) continue;



        if (mod->fns[i].is_test && !mod->test_mode) continue;



        if (!rs_module_crate_active(mod->fns[i].module_id)) continue;



        if (mod->fns[i].from_generic_template) {



            bool unresolved = false;



            for (size_t pi = 0; pi < mod->fns[i].param_count; pi++)



                if (rs_type_is_unresolved(mod->fns[i].params[pi].type)) {



                    unresolved = true;



                    break;



                }



            if (unresolved) continue;



        }



        RsMonoCtx ctx;



        memset(&ctx, 0, sizeof(ctx));



        ctx.mod = mod;



        ctx.owner_module_id = mod->fns[i].module_id;



        for (size_t j = 0; j < mod->fns[i].param_count; j++) {



            const RsParam *p = &mod->fns[i].params[j];



            if (ctx.sym_count < 256)



                {
                    RsTypeKind sty9 = p->type;

                    int ssid9 = p->struct_id;

                    if (p->is_ref && sty9 != RS_TY_PTR) {
                        ssid9 = rs_intern_ptr(mod, sty9, ssid9, p->is_mut);
                        sty9 = RS_TY_PTR;
                    }

                    ctx.syms[ctx.sym_count++] = (RsMonoSym){

                        p->name, p->name_len, sty9, ssid9, NULL, 0, RS_TY_INFER, -1, 0, 0

                    };
                }



        }



        s_mono_cur_fn = mod->fns[i].name;



        s_mono_cur_fn_len = mod->fns[i].name_len;



        if (s_virtual_mode) {
            char vfn[220];
            snprintf(vfn, sizeof(vfn), "%.*s",
                     (int)(mod->fns[i].name_len < 200
                               ? mod->fns[i].name_len : 200),
                     mod->fns[i].name);
            cf_diag_provenance_push("mono_fn", vfn);
        }
        RsBlock body = mod->fns[i].body;



        mono_block(&ctx, &body);



        if (s_virtual_mode) cf_diag_provenance_pop();
        s_mono_cur_fn = NULL;



        s_mono_cur_fn_len = 0;



    }



}









typedef struct {
    const char *pattern;
    size_t pat_len;
    bool prefix;
    bool resolved;
    bool reported;
} VirtualSymProbe;
static VirtualSymProbe s_vsym_probes[64];
static size_t s_vsym_count;

static int virtual_try_resolve_sym_probe(RsModule *mod, VirtualSymProbe *vp) {
    if (!vp || vp->resolved || !mod) return 0;
    int marked = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        bool match = false;
        if (vp->prefix) {
            match = fn->name_len >= vp->pat_len &&
                    memcmp(fn->name, vp->pattern, vp->pat_len) == 0;
        } else {
            match = rs_slice_eq(fn->name, fn->name_len, vp->pattern, vp->pat_len);
            if (!match && fn->name_len > vp->pat_len + 2 &&
                memcmp(fn->name + fn->name_len - vp->pat_len,
                       vp->pattern, vp->pat_len) == 0 &&
                fn->name[fn->name_len - vp->pat_len - 1] == '_' &&
                fn->name[fn->name_len - vp->pat_len - 2] == '_')
                match = true;
        }
        if (!match || fn->type_param_count > 0) continue;
        if (!fn->virtual_reachable) marked++;
        mod->fns[i].virtual_reachable = true;
        mod->fns[i].virtual_root = true;
        vp->resolved = true;
        if (!vp->reported) {
            fprintf(stderr, "cfabric: virtual probe '%s%.*s' -> %.*s\n",
                    vp->prefix ? "sym_prefix:" : "sym:",
                    (int)vp->pat_len, vp->pattern,
                    (int)fn->name_len, fn->name);
            vp->reported = true;
        }
    }
    return marked;
}

int rs_virtual_resolve_deferred_probes(RsModule *mod, bool fail_unresolved) {
    if (!s_virtual_mode) return 0;
    int total_marked = 0;
    for (size_t i = 0; i < s_vsym_count; i++)
        total_marked += virtual_try_resolve_sym_probe(mod, &s_vsym_probes[i]);
    if (fail_unresolved) {
        for (size_t i = 0; i < s_vsym_count; i++) {
            if (s_vsym_probes[i].resolved) continue;
            cf_micro_diag_error_at(1, 1,
                "virtual symbol probe '%s%.*s' did not match any generated function",
                s_vsym_probes[i].prefix ? "sym_prefix:" : "sym:",
                (int)s_vsym_probes[i].pat_len, s_vsym_probes[i].pattern);
        }
    }
    return total_marked;
}

/* ---- Virtual probe-scoped specialization (--virtual-check/--probe) ---- */

bool rs_virtual_active(void) {
    return s_virtual_mode;
}

void rs_virtual_deactivate(void) {
    s_virtual_mode = false;
}

void rs_virtual_provenance_reset(void) {
    /* Defined in diag.c; helper keeps frontend code free of diag includes. */
    extern void cf_diag_provenance_reset(void);
    cf_diag_provenance_reset();
}

typedef struct {
    RsModule *mod;
    const char *p;
    const char *end;
    int line;
    int col;
} VTypeParser;

static void vtp_ws(VTypeParser *v) {
    while (v->p < v->end && (*v->p == ' ' || *v->p == '\t' || *v->p == '\n' ||
                             *v->p == '\r'))
        v->p++;
}

static bool vtp_consume(VTypeParser *v, const char *lit) {
    vtp_ws(v);
    size_t n = strlen(lit);
    if ((size_t)(v->end - v->p) >= n && memcmp(v->p, lit, n) == 0) {
        v->p += n;
        return true;
    }
    return false;
}

static bool vtp_parse_type(VTypeParser *v, RsTypeKind *out, int *out_sid,
                           RsTypeKind *out_elem, int *out_esid,
                           size_t *out_alen);

static bool virtual_decl_name_matches(const char *full, size_t flen,
                                      const char *name, size_t nlen) {
    if (!full || !name) return false;
    if (rs_slice_eq(full, flen, name, nlen)) return true;
    /* Module-mangled declaration: `_rs_m<digits>__<name>`, with no generic
     * instance suffix. */
    if (flen > nlen + 5 && memcmp(full, "_rs_m", 5) == 0) {
        size_t p = 5;
        while (p < flen && full[p] >= '0' && full[p] <= '9') p++;
        if (p > 5 && p + 2 + nlen == flen && full[p] == '_' &&
            full[p + 1] == '_' &&
            memcmp(full + p + 2, name, nlen) == 0)
            return true;
    }
    return false;
}

static int virtual_find_named_type(const RsModule *mod, const char *name,
                                   size_t nlen, bool want_enum,
                                   const char *qual, size_t qlen) {
    if (qual && qlen > 0)
        return rs_probe_find_type(mod, qual, qlen, name, nlen, want_enum);
    if (!want_enum) {
        int sid = rs_find_struct(mod, name, nlen);
        if (sid >= 0) return sid;
        for (size_t i = 0; i < mod->struct_count; i++) {
            const char *sn = mod->structs[i].name;
            if (virtual_decl_name_matches(sn, mod->structs[i].name_len, name,
                                          nlen))
                return (int)i;
        }
        return -1;
    }
    int eid = rs_find_enum(mod, name, nlen);
    if (eid >= 0) return eid;
    for (size_t i = 0; i < mod->enum_count; i++) {
        const char *en = mod->enums[i].name;
        if (virtual_decl_name_matches(en, mod->enums[i].name_len, name, nlen))
            return (int)i;
    }
    return -1;
}

static bool vtp_parse_ident(VTypeParser *v, const char **start, size_t *len) {
    vtp_ws(v);
    const char *p = v->p;
    while (p < v->end &&
           ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '_'))
        p++;
    if (p == v->p) return false;
    *start = v->p;
    *len = (size_t)(p - v->p);
    v->p = p;
    return true;
}

static bool vtp_parse_type_args(VTypeParser *v, RsTypeKind *args, int *sids,
                                RsTypeKind *elems, int *esids, size_t *lens,
                                size_t *out_count) {
    vtp_ws(v);
    if (v->p >= v->end || *v->p != '<') return false;
    v->p++;
    size_t count = 0;
    for (;;) {
        if (count >= 8) return false;
        RsTypeKind et = RS_TY_INFER;
        int esid = -1;
        if (!vtp_parse_type(v, &args[count], &sids[count], &et, &esid,
                            &lens[count]))
            return false;
        elems[count] = et;
        esids[count] = esid;
        count++;
        vtp_ws(v);
        if (v->p < v->end && *v->p == ',') { v->p++; continue; }
        if (v->p < v->end && *v->p == '>') { v->p++; break; }
        return false;
    }
    *out_count = count;
    return true;
}

static bool vtp_parse_type(VTypeParser *v, RsTypeKind *out, int *out_sid,
                           RsTypeKind *out_elem, int *out_esid,
                           size_t *out_alen) {
    RsModule *mod = v->mod;
    if (out_elem) *out_elem = RS_TY_INFER;
    if (out_esid) *out_esid = -1;
    if (out_alen) *out_alen = 0;
    vtp_ws(v);
    if (v->p >= v->end) return false;
    if (*v->p == '&') {
        v->p++;
        vtp_ws(v);
        /* Skip optional explicit lifetime (`&'a T`). */
        if (v->p < v->end && *v->p == '\'') {
            v->p++;
            while (v->p < v->end &&
                   ((*v->p >= 'a' && *v->p <= 'z') ||
                    (*v->p >= 'A' && *v->p <= 'Z') ||
                    (*v->p >= '0' && *v->p <= '9') || *v->p == '_'))
                v->p++;
            vtp_ws(v);
        }
        bool is_mut = false;
        if (vtp_consume(v, "mut")) is_mut = true;
        RsTypeKind ety = RS_TY_INFER;
        int esid = -1;
        if (!vtp_parse_type(v, &ety, &esid, NULL, NULL, NULL)) return false;
        int pid = rs_intern_ptr(mod, ety, esid, is_mut);
        *out = RS_TY_PTR;
        *out_sid = pid;
        return true;
    }
    if (*v->p == '[') {
        v->p++;
        RsTypeKind ety = RS_TY_INFER;
        int esid = -1;
        if (!vtp_parse_type(v, &ety, &esid, NULL, NULL, NULL)) return false;
        vtp_ws(v);
        if (v->p < v->end && *v->p == ']') {
            v->p++;
            int sl = rs_intern_slice(mod, ety, esid, false);
            *out = RS_TY_SLICE;
            *out_sid = sl;
            return true;
        }
        return false;
    }
    if (*v->p == '(') {
        v->p++;
        RsTypeKind tys[8];
        int sids[8];
        size_t count = 0;
        vtp_ws(v);
        if (v->p < v->end && *v->p == ')') {
            v->p++;
            *out = RS_TY_VOID;
            *out_sid = -1;
            return true;
        }
        for (;;) {
            if (count >= 8) return false;
            RsTypeKind et = RS_TY_INFER;
            int es = -1;
            if (!vtp_parse_type(v, &tys[count], &sids[count], &et, &es, NULL))
                return false;
            count++;
            vtp_ws(v);
            if (v->p < v->end && *v->p == ',') { v->p++; continue; }
            if (v->p < v->end && *v->p == ')') { v->p++; break; }
            return false;
        }
        *out = RS_TY_TUPLE;
        *out_sid = rs_intern_tuple(mod, tys, sids, count);
        return true;
    }
    const char *name = NULL;
    size_t nlen = 0;
    if (!vtp_parse_ident(v, &name, &nlen)) return false;
    char qual[256];
    size_t qlen = 0;
    qual[0] = '\0';
    /* Qualified path: preserve the qualifier segments and final name. */
    while (v->p + 1 < v->end && v->p[0] == ':' && v->p[1] == ':') {
        v->p += 2;
        const char *seg = NULL;
        size_t sl = 0;
        if (!vtp_parse_ident(v, &seg, &sl)) break;
        if (qlen + (qlen ? 2 : 0) + nlen < sizeof(qual)) {
            if (qlen) { qual[qlen++] = ':'; qual[qlen++] = ':'; }
            memcpy(qual + qlen, name, nlen);
            qlen += nlen;
            qual[qlen] = '\0';
        }
        name = seg;
        nlen = sl;
    }
    vtp_ws(v);
    /* Generic arguments for a named type. */
    RsTypeKind gargs[8];
    int gsids[8];
    RsTypeKind gelems[8];
    int gesids[8];
    size_t glens[8];
    size_t gcount = 0;
    bool has_generic = (v->p < v->end && *v->p == '<');
    if (has_generic) {
        if (!vtp_parse_type_args(v, gargs, gsids, gelems, gesids, glens,
                                 &gcount))
            return false;
    }
    if (rs_slice_eq(name, nlen, "str", 3) ||
        rs_slice_eq(name, nlen, "Path", 4) ||
        rs_slice_eq(name, nlen, "OsStr", 5)) {
        *out = RS_TY_SLICE;
        *out_sid = rs_intern_str_slice(mod, false);
        return true;
    }
    RsTypeKind prim = rs_parse_type_name(name, nlen);
    if (prim != RS_TY_INFER) {
        *out = prim;
        *out_sid = -1;
        return true;
    }
    int sid = virtual_find_named_type(mod, name, nlen, false, qual, qlen);
    if (sid >= 0) {
        const RsStructDef *sd = &mod->structs[sid];
        if (has_generic) {
            RsSpan sp = {.line = v->line, .col = v->col};
            int inst = rs_intern_generic_struct_n_arr(
                mod, sid, gargs, gsids, gelems, gesids, glens, NULL,
                gcount, sp);
            if (inst < 0) return false;
            sid = inst;
        }
        *out = RS_TY_STRUCT;
        *out_sid = sid;
        return true;
    }
    int eid = virtual_find_named_type(mod, name, nlen, true, qual, qlen);
    if (eid >= 0) {
        const RsEnumDef *ed = &mod->enums[eid];
        if (has_generic) {
            RsSpan sp = {.line = v->line, .col = v->col};
            int inst = rs_intern_generic_enum_n(mod, eid, gargs, gsids,
                                                gcount, sp);
            if (inst < 0) return false;
            eid = inst;
        }
        *out = RS_TY_ENUM;
        *out_sid = eid;
        return true;
    }
    return false;
}

static bool virtual_fn_name_matches(const RsFn *fn, const char *name,
                                    size_t nlen) {
    if (!fn || !fn->name || !name) return false;
    if (rs_slice_eq(fn->name, fn->name_len, name, nlen)) return true;
    if (fn->name_len > nlen + 2 &&
        memcmp(fn->name + fn->name_len - nlen, name, nlen) == 0 &&
        fn->name[fn->name_len - nlen - 1] == '_' &&
        fn->name[fn->name_len - nlen - 2] == '_')
        return true;
    return false;
}

static void virtual_mark_root(RsModule *mod, int idx, const char *spec) {
    if (idx < 0 || (size_t)idx >= mod->fn_count) return;
    RsFn *fn = &mod->fns[idx];
    fn->virtual_root = true;
    fn->virtual_reachable = true;
    fprintf(stderr, "cfabric: virtual probe '%s' -> %.*s\n", spec,
            (int)fn->name_len, fn->name);
}

/* Synthetic impl-Fn type parameters (__impl_fn_<n>) are inferred from
 * the closure argument at call sites, never named in probe specs:
 * count only real type parameters, and expand probe args with INFER
 * placeholders at synthetic positions for instantiation. */
static bool probe_tp_is_synthetic_impl_fn(const RsTypeParam *tp) {
    return tp->name && tp->len >= 10 &&
           memcmp(tp->name, "__impl_fn_", 10) == 0;
}
static size_t probe_effective_tp_count(const RsFn *fn) {
    size_t n = 0;
    for (size_t i = 0; i < fn->type_param_count; i++)
        if (!probe_tp_is_synthetic_impl_fn(&fn->type_params[i])) n++;
    return n;
}
static void probe_expand_args(const RsFn *fn,
                              const RsTypeKind *margs, const int *msids,
                              const RsTypeKind *melems, const int *mesids,
                              const size_t *mlens,
                              RsTypeKind *eargs, int *esids,
                              RsTypeKind *eelems, int *eesids,
                              size_t *elens) {
    size_t next = 0;
    for (size_t i = 0; i < fn->type_param_count && i < 8; i++) {
        if (probe_tp_is_synthetic_impl_fn(&fn->type_params[i])) {
            eargs[i] = RS_TY_INFER;
            esids[i] = -1;
            eelems[i] = RS_TY_INFER;
            eesids[i] = -1;
            elens[i] = 0;
        } else {
            eargs[i] = margs[next];
            esids[i] = msids[next];
            eelems[i] = melems[next];
            eesids[i] = mesids[next];
            elens[i] = mlens[next];
            next++;
        }
    }
}

/* Resolve one probe and mark its root function/instance reachable. Returns
 * true on success; emits a fatal diagnostic when the probe cannot be
 * resolved. */
static bool virtual_resolve_probe(RsModule *mod, const char *spec) {
    if (!mod || !spec || !*spec) return false;
    const char *raw = spec;
    bool method_kind = false;
    bool explicit_method = false;
    bool sym_prefix = false;
    const char *sym_raw = NULL;
    if (!strncmp(raw, "sym_prefix:", 11)) { sym_prefix = true; sym_raw = raw + 11; }
    else if (!strncmp(raw, "symbol:", 7)) sym_raw = raw + 7;
    else if (!strncmp(raw, "sym:", 4)) sym_raw = raw + 4;
    if (sym_raw) {
        while (*sym_raw == ' ' || *sym_raw == '\t') sym_raw++;
        size_t spl = strlen(sym_raw);
        while (spl > 0 && (sym_raw[spl - 1] == ' ' || sym_raw[spl - 1] == '\t'))
            spl--;
        if (spl > 0 && sym_raw[spl - 1] == '*') { spl--; sym_prefix = true; }
        for (size_t wi = 0; wi < spl; wi++)
            if (sym_raw[wi] == '*') { spl = wi; sym_prefix = true; break; }
        if (spl == 0 || spl >= 240)
            cf_micro_diag_error_at(1, 1,
                "virtual probe '%s': empty symbol pattern", spec);
        bool already_registered = false;
        for (size_t si = 0; si < s_vsym_count; si++) {
            if (s_vsym_probes[si].prefix == sym_prefix &&
                s_vsym_probes[si].pat_len == spl &&
                memcmp(s_vsym_probes[si].pattern, sym_raw, spl) == 0) {
                already_registered = true;
                break;
            }
        }
        if (!already_registered && s_vsym_count < 64) {
            VirtualSymProbe *vp = &s_vsym_probes[s_vsym_count++];
            memset(vp, 0, sizeof(*vp));
            vp->pattern = sym_raw;
            vp->pat_len = spl;
            vp->prefix = sym_prefix;
            (void)virtual_try_resolve_sym_probe(mod, vp);
            if (!vp->resolved)
                fprintf(stderr, "cfabric: virtual probe '%s' deferred (no matching function yet)\n",
                        spec);
        }
        return true;
    }
    if (!strncmp(raw, "method:", 7)) { method_kind = true; explicit_method = true; raw += 7; }
    else if (!strncmp(raw, "fn:", 3)) raw += 3;
    else if (!strncmp(raw, "type:", 5)) { raw += 5; }
    char buf[768];
    size_t blen = strlen(raw);
    if (blen >= sizeof(buf)) blen = sizeof(buf) - 1;
    memcpy(buf, raw, blen);
    buf[blen] = '\0';
    /* Strip whitespace around spec. */
    char *s = buf;
    while (*s == ' ' || *s == '\t') s++;
    size_t slen = strlen(s);
    while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t'))
        s[--slen] = '\0';
    if (!slen) return false;

    /* Split trailing turbofish/type args from the final component.  Both
     * `fn::<T>` and `Type<T>::method::<U>` use `::<...>`; `Type<T>::method`
     * and `method<T>` carry arguments without the turbofish. */
    size_t base_len = slen;
    size_t tf_start = (size_t)-1;
    {
        int depth = 0;
        for (size_t i = 0; i + 2 < slen; i++) {
            char c = s[i];
            if (c == '<') depth++;
            else if (c == '>') { if (depth > 0) depth--; }
            else if (depth == 0 && c == ':' && s[i + 1] == ':' &&
                     s[i + 2] == '<') {
                tf_start = i;
                break;
            }
        }
    }
    char arg_buf[512];
    arg_buf[0] = '\0';
    if (tf_start != (size_t)-1) {
        size_t alen = slen - (tf_start + 2);
        if (alen >= sizeof(arg_buf)) alen = sizeof(arg_buf) - 1;
        memcpy(arg_buf, s + tf_start + 2, alen);
        arg_buf[alen] = '\0';
        base_len = tf_start;
    }
    /* Find the last top-level `::` separator in the base path. */
    size_t sep = (size_t)-1;
    {
        int depth = 0;
        for (size_t i = 0; i < base_len; i++) {
            char c = s[i];
            if (c == '<') depth++;
            else if (c == '>') { if (depth > 0) depth--; }
            else if (depth == 0 && c == ':' && i + 1 < base_len &&
                     s[i + 1] == ':') {
                sep = i;
                i++;
            }
        }
    }
    char final_buf[256];
    char type_buf[512];
    type_buf[0] = '\0';
    const char *final = s;
    size_t flen = base_len;
    if (sep != (size_t)-1) {
        size_t tlen = sep < sizeof(type_buf) - 1 ? sep : sizeof(type_buf) - 1;
        memcpy(type_buf, s, tlen);
        type_buf[tlen] = '\0';
        final = s + sep + 2;
        flen = base_len - sep - 2;
    }
    if (!arg_buf[0]) {
        /* Generic args written on the final name without turbofish. */
        size_t open = (size_t)-1;
        int d = 0;
        for (size_t i = 0; i < flen; i++) {
            if (final[i] == '<') { if (d == 0) open = i; d++; }
            else if (final[i] == '>') { if (d > 0) d--; }
        }
        if (open != (size_t)-1 && d == 0 && flen > open + 1 &&
            final[flen - 1] == '>') {
            size_t alen = flen - open;
            if (alen >= sizeof(arg_buf)) alen = sizeof(arg_buf) - 1;
            memcpy(arg_buf, final + open, alen);
            arg_buf[alen] = '\0';
            flen = open;
        }
    }
    if (flen >= sizeof(final_buf)) flen = sizeof(final_buf) - 1;
    memcpy(final_buf, final, flen);
    final_buf[flen] = '\0';

    /* Determine whether this is a method probe: explicit method: prefix or
     * a Type::method split. */
    if (type_buf[0]) method_kind = true;

    const char *qualifier = NULL;
    RsSpan sp = {.line = 1, .col = 1};
    if (method_kind) {
        if (!type_buf[0]) {
            cf_micro_diag_error_at(1, 1,
                "virtual probe '%s': method probes require Type::method", spec);
        }
        VTypeParser vp = {mod, type_buf, type_buf + strlen(type_buf), 1, 1};
        RsTypeKind tty = RS_TY_INFER;
        int tsid = -1;
        bool type_ok = vtp_parse_type(&vp, &tty, &tsid, NULL, NULL, NULL);
        if (!type_ok) {
            if (explicit_method)
                cf_micro_diag_error_at(1, 1,
                    "virtual probe '%s': cannot parse receiver type '%s'",
                    spec, type_buf);
            /* Not a type: treat `crate::path::name` as a qualified
             * free-function probe. */
            method_kind = false;
            qualifier = type_buf;
            goto free_fn_probe;
        }
        char *target_name_buf = NULL;
        const char *target_name = NULL;
        size_t target_len = 0;
        if (tty == RS_TY_STRUCT && tsid >= 0 &&
            (size_t)tsid < mod->struct_count) {
            target_name = mod->structs[tsid].name;
            target_len = mod->structs[tsid].name_len;
        } else if (tty == RS_TY_ENUM && tsid >= 0 &&
                   (size_t)tsid < mod->enum_count) {
            target_name = mod->enums[tsid].name;
            target_len = mod->enums[tsid].name_len;
        } else if (tty == RS_TY_SLICE && tsid >= 0 &&
                   (size_t)tsid < mod->slice_count &&
                   mod->slices[tsid].is_str) {
            target_name = "str";
            target_len = 3;
        } else if (tty == RS_TY_PTR && tsid >= 0 &&
                   (size_t)tsid < mod->ptr_count) {
            /* Match parser registration for `impl Trait for &Base`:
             * __cf_ref<depth>_<base>. */
            unsigned pdepth = 0;
            RsTypeKind pkind = tty;
            int psid = tsid;
            const char *base = NULL;
            size_t base_len = 0;
            while (pkind == RS_TY_PTR && psid >= 0 &&
                   (size_t)psid < mod->ptr_count && pdepth < 16) {
                const RsPtrDef *pd = &mod->ptrs[psid];
                if (pd->is_fn) break;
                pdepth++;
                pkind = pd->elem_type;
                psid = pd->elem_struct_id;
            }
            if (pkind == RS_TY_STRUCT && psid >= 0 &&
                (size_t)psid < mod->struct_count) {
                base = mod->structs[psid].name;
                base_len = mod->structs[psid].name_len;
            } else if (pkind == RS_TY_ENUM && psid >= 0 &&
                       (size_t)psid < mod->enum_count) {
                base = mod->enums[psid].name;
                base_len = mod->enums[psid].name_len;
            } else if (pkind == RS_TY_SLICE && psid >= 0 &&
                       (size_t)psid < mod->slice_count &&
                       mod->slices[psid].is_str) {
                base = "str";
                base_len = 3;
            } else if (pkind >= RS_TY_BOOL && pkind <= RS_TY_F64) {
                base = rs_type_name(pkind);
                base_len = strlen(base);
            }
            if (base && pdepth > 0) {
                size_t sl = 0;
                target_name_buf = rs_synth_ref_name(&mod->arena, pdepth,
                                                    base, base_len, &sl);
                target_name = target_name_buf;
                target_len = sl;
            }
        }
        if (!target_name) {
            target_name = rs_type_name(tty);
            target_len = strlen(target_name);
        }
        /* Parse optional method type args. */
        RsTypeKind margs[8];
        int msids[8];
        RsTypeKind melems[8];
        int mesids[8];
        size_t mlens[8];
        size_t mcount = 0;
        if (arg_buf[0]) {
            VTypeParser av = {mod, arg_buf, arg_buf + strlen(arg_buf), 1, 1};
            if (!vtp_parse_type_args(&av, margs, msids, melems, mesids, mlens,
                                     &mcount))
                cf_micro_diag_error_at(1, 1,
                    "virtual probe '%s': cannot parse method type args '%s'",
                    spec, arg_buf);
        }
        int found = -1;
        /* Prefer the exact receiver-qualified method name when it exists;
         * this avoids suffix matches against methods on nested generic
         * wrappers whose mangled name merely ends with the same method. */
        {
            size_t exact_len = target_len + 2 + flen;
            if (exact_len + 1 < sizeof(buf)) {
                char exact[768];
                memcpy(exact, target_name, target_len);
                exact[target_len] = '_';
                exact[target_len + 1] = '_';
                memcpy(exact + target_len + 2, final_buf, flen);
                exact[exact_len] = '\0';
                int eidx = rs_find_fn_index_ex(mod, exact, exact_len, true, true);
                if (eidx >= 0) found = eidx;
            }
        }
        for (size_t i = 0; i < mod->fn_count && found < 0; i++) {
            RsFn *fn = &mod->fns[i];
            if (!virtual_fn_name_matches(fn, final_buf, flen)) continue;
            bool impl_ok = false;
            if (fn->impl_type_name && fn->impl_type_len) {
                if (rs_slice_eq(fn->impl_type_name, fn->impl_type_len,
                                target_name, target_len))
                    impl_ok = true;
                else if (fn->impl_type_name[0] == '_') {
                    /* Mangled module prefix: match trailing type segment. */
                    const char *in = fn->impl_type_name;
                    size_t il = fn->impl_type_len;
                    for (size_t k = 0; k + 2 < il; k++)
                        if (in[k] == '_' && in[k + 1] == '_') {
                            if (rs_slice_eq(in + k + 2, il - k - 2,
                                            target_name, target_len))
                                impl_ok = true;
                        }
                }
            }
            if (!impl_ok) {
                /* Fallback: method name prefixed by receiver type. */
                size_t nl = target_len + 2 + flen;
                if (nl < 700) {
                    char nb[700];
                    memcpy(nb, target_name, target_len);
                    nb[target_len] = '_';
                    nb[target_len + 1] = '_';
                    memcpy(nb + target_len + 2, final_buf, flen);
                    if (rs_slice_eq(fn->name, fn->name_len, nb, nl))
                        impl_ok = true;
                }
            }
            if (!impl_ok) continue;
            if (fn->type_param_count > 0) {
                if (mcount != probe_effective_tp_count(fn)) {
                    if (mcount == 0)
                        cf_micro_diag_error_at(1, 1,
                            "virtual probe '%s': method '%.*s' is generic; specify method type args "
                            "(e.g. %s::<T>)",
                            spec, (int)flen, final_buf, spec);
                    continue;
                }
                RsTypeKind eargs[8]; int esids2[8];
                RsTypeKind eelems[8]; int eesids2[8]; size_t elens2[8];
                probe_expand_args(fn, margs, msids, melems, mesids, mlens,
                                  eargs, esids2, eelems, eesids2, elens2);
                size_t mlen = 0;
                const char *mname = mono_instantiate(
                    mod, fn->module_id, (int)i, eargs, esids2, eelems, eesids2,
                    elens2, NULL, &mlen);
                int midx = rs_find_fn_index_ex(mod, mname, mlen, false, true);
                if (midx >= 0) { found = midx; break; }
                continue;
            }
            found = (int)i;
            break;
        }
        if (found < 0)
            cf_micro_diag_error_at(1, 1,
                "virtual probe '%s': method '%.*s' not found for type '%.*s'",
                spec, (int)flen, final_buf, (int)target_len, target_name);
        if (mod->fns[found].type_param_count > 0) {
            RsFn *found_fn = &mod->fns[found];
            if (mcount != probe_effective_tp_count(found_fn))
                cf_micro_diag_error_at(1, 1,
                    "virtual probe '%s': method '%.*s' is generic; specify method type args "
                    "(e.g. %s::<T>)",
                    spec, (int)flen, final_buf, spec);
            RsTypeKind eargs[8]; int esids2[8];
            RsTypeKind eelems[8]; int eesids2[8]; size_t elens2[8];
            probe_expand_args(found_fn, margs, msids, melems, mesids, mlens,
                              eargs, esids2, eelems, eesids2, elens2);
            size_t mlen = 0;
            const char *mname = mono_instantiate(
                mod, found_fn->module_id, found, eargs, esids2, eelems, eesids2,
                elens2, NULL, &mlen);
            int midx = rs_find_fn_index_ex(mod, mname, mlen, false, true);
            if (midx < 0)
                cf_micro_diag_error_at(1, 1,
                    "virtual probe '%s': failed to instantiate method '%.*s'",
                    spec, (int)flen, final_buf);
            found = midx;
        }
        virtual_mark_root(mod, found, spec);
        return true;
    }

free_fn_probe:;
    /* Free-function probe. */
    RsTypeKind targs[8];
    int tsids[8];
    RsTypeKind telems[8];
    int tesids[8];
    size_t tlens[8];
    size_t tcount = 0;
    if (arg_buf[0]) {
        VTypeParser av = {mod, arg_buf, arg_buf + strlen(arg_buf), 1, 1};
        if (!vtp_parse_type_args(&av, targs, tsids, telems, tesids, tlens,
                                 &tcount))
            cf_micro_diag_error_at(1, 1,
                "virtual probe '%s': cannot parse type args '%s'",
                spec, arg_buf);
    }
    int found = -1;
    int template_found = -1;
    char qual_norm[256];
    qual_norm[0] = '\0';
    if (qualifier && *qualifier) {
        const char *qlast = qualifier;
        for (const char *qp = qualifier; *qp; qp++) {
            if (qp[0] == ':' && qp[1] == ':') qlast = qp + 2;
        }
        size_t qi = 0;
        for (; qlast[qi] && qi + 1 < sizeof(qual_norm); qi++)
            qual_norm[qi] = qlast[qi] == '-' ? '_' : qlast[qi];
        qual_norm[qi] = '\0';
    }
    for (int pass = 0; pass < 2 && found < 0 && template_found < 0; pass++) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            RsFn *fn = &mod->fns[i];
            bool dmatch = virtual_decl_name_matches(fn->name, fn->name_len,
                                                    final_buf, flen);
            if (pass == 0) {
                if (!dmatch) continue;
            } else if (!virtual_fn_name_matches(fn, final_buf, flen)) {
                continue;
            }
            if (qual_norm[0] && fn->source_path &&
                !strstr(fn->source_path, qual_norm) &&
                !strstr(fn->source_path, qualifier))
                continue;
            if (fn->type_param_count > 0) {
                if (template_found < 0) template_found = (int)i;
                continue;
            }
            if (found < 0) found = (int)i;
            if (rs_slice_eq(fn->name, fn->name_len, final_buf, flen)) {
                found = (int)i;
                break;
            }
        }
    }
    if (template_found >= 0 && tcount > 0) {
        RsFn *tpl = &mod->fns[template_found];
        if (tcount != tpl->type_param_count)
            cf_micro_diag_error_at(1, 1,
                "virtual probe '%s': function '%.*s' expects %zu type arg(s), got %zu",
                spec, (int)flen, final_buf, tpl->type_param_count, tcount);
        size_t mlen = 0;
        const char *mname = mono_instantiate(
            mod, tpl->module_id, template_found, targs, tsids, telems, tesids,
            tlens, NULL, &mlen);
        int midx = rs_find_fn_index_ex(mod, mname, mlen, false, true);
        if (midx >= 0) found = midx;
    } else if (template_found >= 0 && tcount == 0 && found < 0) {
        cf_micro_diag_error_at(1, 1,
            "virtual probe '%s': generic function '%.*s' requires explicit type args "
            "(e.g. %.*s::<T>)",
            spec, (int)flen, final_buf, (int)flen, final_buf);
    }
    if (found < 0)
        cf_micro_diag_error_at(1, 1,
            "virtual probe '%s': function '%.*s' not found in crate graph",
            spec, (int)flen, final_buf);
    virtual_mark_root(mod, found, spec);
    return true;
}

/* ---- Virtual mono reachability scan ---- */
static void virtual_mark_name(RsModule *mod, const char *name, size_t len) {
    if (!name || !len) return;
    int idx = rs_find_fn_index_ex(mod, name, len, true, true);
    if (idx >= 0 && (size_t)idx < mod->fn_count &&
        !mod->fns[idx].virtual_reachable) {
        mod->fns[idx].virtual_reachable = true;
    }
}

static void virtual_scan_expr(RsModule *mod, const RsExpr *e);

static void virtual_scan_block(RsModule *mod, const RsBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *st = b->items[i];
        if (!st) continue;
        switch (st->kind) {
        case RS_STMT_LET:
            virtual_scan_expr(mod, st->u.let_s.init);
            break;
        case RS_STMT_ASSIGN:
            virtual_scan_expr(mod, st->u.assign_s.target);
            virtual_scan_expr(mod, st->u.assign_s.index);
            virtual_scan_expr(mod, st->u.assign_s.deref_target);
            virtual_scan_expr(mod, st->u.assign_s.value);
            break;
        case RS_STMT_EXPR:
            virtual_scan_expr(mod, st->u.expr);
            break;
        case RS_STMT_RETURN:
            virtual_scan_expr(mod, st->u.ret_expr);
            break;
        case RS_STMT_IF:
            virtual_scan_expr(mod, st->u.if_s.cond);
            virtual_scan_block(mod, &st->u.if_s.then_blk);
            if (st->u.if_s.has_else)
                virtual_scan_block(mod, &st->u.if_s.else_blk);
            break;
        case RS_STMT_WHILE:
            virtual_scan_expr(mod, st->u.while_s.cond);
            virtual_scan_block(mod, &st->u.while_s.body);
            break;
        case RS_STMT_FOR:
            virtual_scan_expr(mod, st->u.for_s.start);
            virtual_scan_expr(mod, st->u.for_s.end);
            virtual_scan_block(mod, &st->u.for_s.body);
            break;
        case RS_STMT_LOOP:
            virtual_scan_block(mod, &st->u.loop_s.body);
            break;
        case RS_STMT_BLOCK:
            virtual_scan_block(mod, &st->u.block_s);
            break;
        default:
            break;
        }
    }
    virtual_scan_expr(mod, b->tail);
}

static void virtual_scan_list(RsModule *mod, const RsExprList *l) {
    if (!l) return;
    for (size_t i = 0; i < l->count; i++)
        virtual_scan_expr(mod, l->items[i]);
}

static void virtual_scan_expr(RsModule *mod, const RsExpr *e) {
    if (!e) return;
    if (e->callee) {
        ptrdiff_t idx = e->callee - mod->fns;
        if (idx >= 0 && (size_t)idx < mod->fn_count)
            mod->fns[idx].virtual_reachable = true;
    }
    switch (e->kind) {
    case RS_EXPR_VAR:
        virtual_mark_name(mod, e->u.var.name, e->u.var.len);
        break;
    case RS_EXPR_UNARY:
        virtual_scan_expr(mod, e->u.unary.operand);
        break;
    case RS_EXPR_BINARY:
        virtual_scan_expr(mod, e->u.binary.lhs);
        virtual_scan_expr(mod, e->u.binary.rhs);
        break;
    case RS_EXPR_CAST:
        virtual_scan_expr(mod, e->u.cast.expr);
        break;
    case RS_EXPR_CALL:
        virtual_mark_name(mod, e->u.call.name, e->u.call.name_len);
        virtual_scan_expr(mod, e->u.call.callee_expr);
        virtual_scan_list(mod, &e->u.call.args);
        break;
    case RS_EXPR_PRINTLN:
        virtual_scan_list(mod, &e->u.println.args);
        break;
    case RS_EXPR_IF:
        virtual_scan_expr(mod, e->u.if_expr.cond);
        virtual_scan_block(mod, &e->u.if_expr.then_blk);
        if (e->u.if_expr.has_else)
            virtual_scan_block(mod, &e->u.if_expr.else_blk);
        break;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            virtual_scan_expr(mod, e->u.struct_lit.fields[i].value);
        break;
    case RS_EXPR_FIELD:
        virtual_scan_expr(mod, e->u.field.base);
        break;
    case RS_EXPR_ARRAY_LIT:
        virtual_scan_list(mod, &e->u.array_lit.elems);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        virtual_scan_expr(mod, e->u.array_repeat.val);
        break;
    case RS_EXPR_VEC_LIT:
        virtual_scan_list(mod, &e->u.vec_lit.elems);
        virtual_scan_expr(mod, e->u.vec_lit.repeat_val);
        virtual_scan_expr(mod, e->u.vec_lit.repeat_count);
        break;
    case RS_EXPR_INDEX:
        virtual_scan_expr(mod, e->u.index.base);
        virtual_scan_expr(mod, e->u.index.index);
        virtual_scan_expr(mod, e->u.index.hi);
        break;
    case RS_EXPR_PATH:
        virtual_scan_list(mod, &e->u.path.args);
        for (size_t i = 0; i < e->u.path.field_count; i++)
            virtual_scan_expr(mod, e->u.path.fields[i].value);
        if (e->u.path.type_name)
            virtual_mark_name(mod, e->u.path.type_name, e->u.path.type_len);
        if (e->u.path.member)
            virtual_mark_name(mod, e->u.path.member, e->u.path.member_len);
        break;
    case RS_EXPR_MATCH:
        virtual_scan_expr(mod, e->u.match_expr.subject);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            for (size_t p = 0; p < arm->pat_count; p++) {
                virtual_scan_expr(mod, arm->pats[p].lo);
                virtual_scan_expr(mod, arm->pats[p].hi);
            }
            virtual_scan_expr(mod, arm->guard);
            virtual_scan_expr(mod, arm->body);
        }
        break;
    case RS_EXPR_METHOD_CALL:
        virtual_scan_expr(mod, e->u.method_call.receiver);
        virtual_scan_list(mod, &e->u.method_call.args);
        break;
    case RS_EXPR_TUPLE_LIT:
        virtual_scan_list(mod, &e->u.tuple_lit.elems);
        break;
    case RS_EXPR_TUPLE_INDEX:
        virtual_scan_expr(mod, e->u.tuple_index.base);
        break;
    case RS_EXPR_BORROW:
        virtual_scan_expr(mod, e->u.borrow.expr);
        break;
    case RS_EXPR_TRY:
        virtual_scan_expr(mod, e->u.try_expr.expr);
        break;
    case RS_EXPR_AWAIT:
        virtual_scan_expr(mod, e->u.await_expr.expr);
        break;
    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL:
        virtual_scan_expr(mod, e->u.sizeof_val.expr);
        break;
    case RS_EXPR_ASSERT:
        virtual_scan_expr(mod, e->u.assert_expr.cond);
        virtual_scan_expr(mod, e->u.assert_expr.msg);
        break;
    case RS_EXPR_RANGE:
        virtual_scan_expr(mod, e->u.range_expr.lo);
        virtual_scan_expr(mod, e->u.range_expr.hi);
        break;
    case RS_EXPR_AT_PATTERN:
        virtual_scan_expr(mod, e->u.at_pattern.subpat);
        break;
    default:
        break;
    }
}

static void virtual_configure_probes(RsModule *mod) {
    s_virtual_mode = cf_driver_virtual_check();
    for (size_t i = 0; i < mod->fn_count; i++) {
        mod->fns[i].virtual_root = false;
        mod->fns[i].virtual_reachable = false;
        mod->fns[i].virtual_processed = false;
    }
    if (!s_virtual_mode) return;
    s_vsym_count = 0;
    cf_diag_provenance_reset();
    size_t count = cf_driver_probe_count();
    if (count == 0)
        cf_micro_diag_error_at(1, 1,
            "--virtual-check requires at least one --probe <spec>");
    for (size_t pi = 0; pi < count; pi++) {
        const char *spec = cf_driver_probe_at(pi);
        cf_diag_provenance_reset();
        cf_diag_provenance_push("probe", spec);
        if (!virtual_resolve_probe(mod, spec))
            cf_micro_diag_error_at(1, 1, "invalid virtual probe '%s'", spec);
        extern void cf_diag_provenance_pop(void);
        cf_diag_provenance_pop();
    }
}

void rs_mono_module(RsModule *mod) {
    virtual_configure_probes(mod);



    /* Monomorphize generic calls inside constant initializers too. */



    for (size_t i = 0; i < mod->const_count; i++) {



        if (s_virtual_mode) break;
        if (!mod->consts[i].value) continue;



        if (!rs_module_crate_active(mod->consts[i].module_id)) continue;



        RsMonoCtx cctx;



        memset(&cctx, 0, sizeof(cctx));



        cctx.mod = mod;



        cctx.owner_module_id = mod->consts[i].module_id;



        mono_expr(&cctx, mod->consts[i].value);



    }



    /* First instantiate calls inside concrete functions (and any newly added ones). */
    size_t virt_pass_processed = 1;
    unsigned char *mono_done = NULL;
    size_t mono_done_cap = 0;
    for (int vsym_pass = 0;; vsym_pass++) {
    while (!s_virtual_mode || virt_pass_processed > 0) {
    virt_pass_processed = 0;
    bool any_processed = false;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (s_virtual_mode &&
            (!mod->fns[i].virtual_reachable || mod->fns[i].virtual_processed))
            continue;
        if (!s_virtual_mode) {
            if (mod->fn_count > mono_done_cap) {
                size_t ncap = mono_done_cap ? mono_done_cap * 2 : 64;
                while (ncap < mod->fn_count) ncap *= 2;
                unsigned char *grown = (unsigned char *)realloc(mono_done, ncap);
                if (!grown) { fprintf(stderr, "cfabric: out of memory\n"); exit(1); }
                memset(grown + mono_done_cap, 0, ncap - mono_done_cap);
                mono_done = grown;
                mono_done_cap = ncap;
            }
            if (mono_done[i]) continue;
        }



        if (mod->fns[i].type_param_count > 0) continue;



        if (mod->fns[i].is_test && !mod->test_mode) continue;



        if (!rs_module_crate_active(mod->fns[i].module_id)) continue;



        if (RS_STR_PREFIX(mod->fns[i].name, mod->fns[i].name_len, "_rs_closure_") &&
            !mod->fns[i].mono_instantiated) {
            /* Template closure: instantiating calls inside it now would
             * bake placeholder copies (e.g. Vec__unknown) into the shared
             * body that specialized copies later inherit. Concrete copies
             * (__sN, mono_instantiated) are processed normally. */
            bool unresolved = false;
            for (size_t pi = 0; pi < mod->fns[i].param_count; pi++) {
                RsTypeKind pty = mod->fns[i].params[pi].type;
                int psid = mod->fns[i].params[pi].struct_id;
                if (rs_type_is_unresolved(pty)) unresolved = true;
                if ((pty == RS_TY_STRUCT || pty == RS_TY_ENUM) && psid >= 0) {
                    const RsStructDef *psd = pty == RS_TY_STRUCT && (size_t)psid < mod->struct_count ? &mod->structs[psid] : NULL;
                    const RsEnumDef *ped = pty == RS_TY_ENUM && (size_t)psid < mod->enum_count ? &mod->enums[psid] : NULL;
                    size_t ptac = psd ? psd->template_arg_count : ped ? ped->template_arg_count : 0;
                    for (size_t pj = 0; pj < ptac && pj < 8; pj++)
                        if (rs_type_is_unresolved(psd ? psd->template_args[pj] : ped->template_args[pj]))
                            unresolved = true;
                }
                if (unresolved) break;
            }
            if (unresolved) continue;
        }

        if (mod->fns[i].from_generic_template) {



            bool unresolved = false;



            for (size_t pi = 0; pi < mod->fns[i].param_count; pi++)



                if (rs_type_is_unresolved(mod->fns[i].params[pi].type)) {



                    unresolved = true;



                    break;



                }



            if (unresolved) continue;



        }



        if (!s_virtual_mode) { mono_done[i] = 1; any_processed = true; }
        RsMonoCtx ctx;



        memset(&ctx, 0, sizeof(ctx));



        ctx.mod = mod;



        ctx.owner_module_id = mod->fns[i].module_id;



        for (size_t j = 0; j < mod->fns[i].param_count; j++) {



            const RsParam *p = &mod->fns[i].params[j];



            if (ctx.sym_count < 256)



                {
                    RsTypeKind sty9 = p->type;

                    int ssid9 = p->struct_id;

                    if (p->is_ref && sty9 != RS_TY_PTR) {
                        ssid9 = rs_intern_ptr(mod, sty9, ssid9, p->is_mut);
                        sty9 = RS_TY_PTR;
                    }

                    ctx.syms[ctx.sym_count++] = (RsMonoSym){ p->name, p->name_len, sty9, ssid9, NULL, 0, RS_TY_INFER, -1, 0, 0 };
                }



        }



        s_mono_cur_fn = mod->fns[i].name;



        s_mono_cur_fn_len = mod->fns[i].name_len;



        RsBlock body = mod->fns[i].body;



        mono_block(&ctx, &body);



        s_mono_cur_fn = NULL;



        s_mono_cur_fn_len = 0;
        if (s_virtual_mode) {
            mod->fns[i].virtual_processed = true;
            mod->fns[i].virtual_reachable = true;
            virtual_scan_block(mod, &mod->fns[i].body);
            virt_pass_processed++;
        }
    }
    if (!s_virtual_mode) {
        if (!any_processed) break;
        continue;
    }
    }
    if (!s_virtual_mode || vsym_pass > 0) break;
    if (rs_virtual_resolve_deferred_probes(mod, false) > 0) {
        virt_pass_processed = 1;
        continue;
    }
    break;
    }
    free(mono_done);







    /* Keep generic templates for reachability analysis of consumer



     * instantiations, but never lower or export them.  Concrete copies and



     * closures are kept when reachable from a fully-resolved root function. */



    size_t old_fn_count = mod->fn_count;



    bool *keep = (bool *)calloc(old_fn_count ? old_fn_count : 1, sizeof(bool));



    for (size_t i = 0; i < old_fn_count; i++) {



        const RsFn *fn = &mod->fns[i];



        if (fn->type_param_count != 0) {



            keep[i] = true;



            continue;



        }



        bool unresolved = false;



        for (size_t pi = 0; pi < fn->param_count; pi++)



            if (rs_type_is_unresolved(fn->params[pi].type)) {



                unresolved = true;



                break;



            }



        if (!fn->from_generic_template || !unresolved)



            keep[i] = true;



    }



    bool has_unkept_concrete = false;
    for (size_t i = 0; i < old_fn_count; i++) {
        if (!keep[i] && mod->fns[i].type_param_count == 0 &&
            (!rs_module_has_lower_crate() ||
             rs_module_crate_active(mod->fns[i].module_id) ||
             RS_STR_PREFIX(mod->fns[i].name, mod->fns[i].name_len,
                            "_rs_closure_"))) {
            has_unkept_concrete = true;
            break;
        }
    }
    bool changed = has_unkept_concrete;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < old_fn_count; i++) {
            if (keep[i] || mod->fns[i].type_param_count != 0) continue;
            /* Closure fns of dependency generic templates must be kept
             * when a kept template references them: clones instantiated
             * by this crate resolve the closure by name at check time. */
            if (rs_module_has_lower_crate() &&
                !rs_module_crate_active(mod->fns[i].module_id) &&
                !RS_STR_PREFIX(mod->fns[i].name, mod->fns[i].name_len,
                               "_rs_closure_"))
                continue;
            bool referenced = false;
            for (size_t j = 0; j < old_fn_count; j++) {
                if (j == i || !keep[j]) continue;
                /* Generic templates in dependency crates may still be
                 * instantiated by this crate during checking; their
                 * references must propagate keep status. */
                if (rs_module_has_lower_crate() &&
                    !rs_module_crate_active(mod->fns[j].module_id) &&
                    mod->fns[j].type_param_count == 0)
                    continue;
                if (block_uses_var(&mod->fns[j].body,
                                   mod->fns[i].name, mod->fns[i].name_len)) {
                    referenced = true;
                    break;
                }
            }
            if (referenced) {
                keep[i] = true;
                mod->fns[i].from_generic_template = false;
                changed = true;
            }
        }
    }



    int *remap = (int *)malloc((old_fn_count ? old_fn_count : 1) * sizeof(int));
    for (size_t i = 0; i < old_fn_count; i++) remap[i] = -1;
    size_t w = 0;



    for (size_t i = 0; i < old_fn_count; i++) {



        if (keep[i]) { remap[i] = (int)w; mod->fns[w++] = mod->fns[i]; }


    }



    free(keep);
    if (remap) {
        for (size_t i = 0; i < w; i++) {
            int tf = mod->fns[i].template_fidx;
            if (tf >= 0 && (size_t)tf < old_fn_count)
                mod->fns[i].template_fidx = remap[tf];
        }
        free(remap);
    }



    mod->fn_count = w;



    /* Drop orphan closures left behind by dropped generic templates. */



    size_t pre_orphan_count = mod->fn_count;
    int *remap2 = (int *)malloc((pre_orphan_count ? pre_orphan_count : 1) * sizeof(int));
    for (size_t i = 0; i < pre_orphan_count; i++) remap2[i] = -1;
    w = 0;



    for (size_t i = 0; i < mod->fn_count; i++) {



        const RsFn *fn = &mod->fns[i];



        bool orphan = RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_");



        if (orphan) {



            bool unresolved = false;



            for (size_t pi = 0; pi < fn->param_count; pi++)



                if (rs_type_is_unresolved(fn->params[pi].type)) {



                    unresolved = true;



                    break;



                }



            if (unresolved) {
                bool referenced = false;
                for (size_t j = 0; j < mod->fn_count; j++) {
                    if (j == i) continue;
                    if (rs_module_has_lower_crate() &&
                        !rs_module_crate_active(mod->fns[j].module_id) &&
                        mod->fns[j].type_param_count == 0)
                        continue;
                    if (block_uses_var(&mod->fns[j].body, fn->name,
                                       fn->name_len)) {
                        referenced = true;
                        break;
                    }
                }
                if (!referenced) continue;
            }



        }



        if (remap2) remap2[i] = (int)w;
        mod->fns[w++] = mod->fns[i];



    }



    if (remap2) {
        for (size_t i = 0; i < w; i++) {
            int tf = mod->fns[i].template_fidx;
            if (tf >= 0 && (size_t)tf < pre_orphan_count)
                mod->fns[i].template_fidx = remap2[tf];
        }
        free(remap2);
    }
    mod->fn_count = w;







}
