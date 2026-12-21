#include "internal.h"
#include "diag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Simple generic function monomorphization pass (mono.c).
 * Clones generic RsFn templates (e.g. `fn max_of<T>(a: T, b: T) -> T`) once per
 * concrete argument type tuple inferred from call sites, rewriting calls to
 * mangled names (`max_of__i32`, `max_of__f64`, ...). */

typedef struct {
    const char *name;
    size_t len;
    RsTypeKind type;
    int struct_id;
} RsMonoSym;

typedef struct {
    RsModule *mod;
    RsMonoSym syms[256];
    size_t sym_count;
} RsMonoCtx;

static RsExpr *clone_expr(RsArena *arena, const RsExpr *e);
static void clone_block(RsArena *arena, const RsBlock *src, RsBlock *dst);

static RsStmt *clone_stmt(RsArena *arena, const RsStmt *s) {
    RsStmt *d = rs_new_stmt(arena, s->kind, s->span);
    *d = *s;
    switch (s->kind) {
    case RS_STMT_LET:
        d->u.let_s.init = clone_expr(arena, s->u.let_s.init);
        break;
    case RS_STMT_ASSIGN:
        d->u.assign_s.deref_target = clone_expr(arena, s->u.assign_s.deref_target);
        d->u.assign_s.target = clone_expr(arena, s->u.assign_s.target);
        d->u.assign_s.index = clone_expr(arena, s->u.assign_s.index);
        d->u.assign_s.value = clone_expr(arena, s->u.assign_s.value);
        break;
    case RS_STMT_EXPR:
        d->u.expr = clone_expr(arena, s->u.expr);
        break;
    case RS_STMT_RETURN:
        d->u.ret_expr = clone_expr(arena, s->u.ret_expr);
        break;
    case RS_STMT_IF:
        d->u.if_s.cond = clone_expr(arena, s->u.if_s.cond);
        clone_block(arena, &s->u.if_s.then_blk, &d->u.if_s.then_blk);
        if (s->u.if_s.has_else) clone_block(arena, &s->u.if_s.else_blk, &d->u.if_s.else_blk);
        break;
    case RS_STMT_WHILE:
        d->u.while_s.cond = clone_expr(arena, s->u.while_s.cond);
        clone_block(arena, &s->u.while_s.body, &d->u.while_s.body);
        break;
    case RS_STMT_FOR:
        d->u.for_s.start = clone_expr(arena, s->u.for_s.start);
        d->u.for_s.end = clone_expr(arena, s->u.for_s.end);
        clone_block(arena, &s->u.for_s.body, &d->u.for_s.body);
        break;
    case RS_STMT_LOOP:
        clone_block(arena, &s->u.loop_s.body, &d->u.loop_s.body);
        break;
    case RS_STMT_BLOCK:
        clone_block(arena, &s->u.block_s, &d->u.block_s);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
    return d;
}

static void clone_block(RsArena *arena, const RsBlock *src, RsBlock *dst) {
    memset(dst, 0, sizeof(*dst));
    for (size_t i = 0; i < src->count; i++) {
        rs_block_push(arena, dst, clone_stmt(arena, src->items[i]));
    }
    dst->tail = clone_expr(arena, src->tail);
}

static RsExpr *clone_expr(RsArena *arena, const RsExpr *e) {
    if (!e) return NULL;
    RsExpr *d = rs_new_expr(arena, e->kind, e->span);
    *d = *e;
    switch (e->kind) {
    case RS_EXPR_UNARY:
        d->u.unary.operand = clone_expr(arena, e->u.unary.operand);
        break;
    case RS_EXPR_BINARY:
        d->u.binary.lhs = clone_expr(arena, e->u.binary.lhs);
        d->u.binary.rhs = clone_expr(arena, e->u.binary.rhs);
        break;
    case RS_EXPR_CAST:
        d->u.cast.expr = clone_expr(arena, e->u.cast.expr);
        break;
    case RS_EXPR_RANGE:
        d->u.range_expr.lo = clone_expr(arena, e->u.range_expr.lo);
        d->u.range_expr.hi = clone_expr(arena, e->u.range_expr.hi);
        break;
    case RS_EXPR_CALL:
        d->u.call.callee_expr = clone_expr(arena, e->u.call.callee_expr);
        d->u.call.args = (RsExprList){0};
        for (size_t i = 0; i < e->u.call.args.count; i++)
            rs_expr_list_push(arena, &d->u.call.args, clone_expr(arena, e->u.call.args.items[i]));
        break;
    case RS_EXPR_PRINTLN:
        d->u.println.args = (RsExprList){0};
        for (size_t i = 0; i < e->u.println.args.count; i++)
            rs_expr_list_push(arena, &d->u.println.args, clone_expr(arena, e->u.println.args.items[i]));
        break;
    case RS_EXPR_IF:
        d->u.if_expr.cond = clone_expr(arena, e->u.if_expr.cond);
        clone_block(arena, &e->u.if_expr.then_blk, &d->u.if_expr.then_blk);
        if (e->u.if_expr.has_else)
            clone_block(arena, &e->u.if_expr.else_blk, &d->u.if_expr.else_blk);
        break;
    case RS_EXPR_STRUCT_LIT:
        if (e->u.struct_lit.field_count > 0) {
            d->u.struct_lit.fields = (RsFieldInit *)rs_alloc(
                arena, e->u.struct_lit.field_count * sizeof(RsFieldInit));
            for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
                d->u.struct_lit.fields[i] = e->u.struct_lit.fields[i];
                d->u.struct_lit.fields[i].value = clone_expr(arena, e->u.struct_lit.fields[i].value);
            }
        }
        break;
    case RS_EXPR_FIELD:
        d->u.field.base = clone_expr(arena, e->u.field.base);
        break;
    case RS_EXPR_ARRAY_LIT:
        d->u.array_lit.elems = (RsExprList){0};
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            rs_expr_list_push(arena, &d->u.array_lit.elems, clone_expr(arena, e->u.array_lit.elems.items[i]));
        break;
    case RS_EXPR_ARRAY_REPEAT:
        d->u.array_repeat.val = clone_expr(arena, e->u.array_repeat.val);
        break;
    case RS_EXPR_INDEX:
        d->u.index.base = clone_expr(arena, e->u.index.base);
        d->u.index.index = clone_expr(arena, e->u.index.index);
        d->u.index.hi = clone_expr(arena, e->u.index.hi);
        break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call) {
            d->u.path.args = (RsExprList){0};
            for (size_t i = 0; i < e->u.path.args.count; i++)
                rs_expr_list_push(arena, &d->u.path.args, clone_expr(arena, e->u.path.args.items[i]));
        }
        if (e->u.path.is_struct_lit && e->u.path.field_count > 0) {
            d->u.path.fields = (RsFieldInit *)rs_alloc(
                arena, e->u.path.field_count * sizeof(RsFieldInit));
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                d->u.path.fields[i] = e->u.path.fields[i];
                d->u.path.fields[i].value = clone_expr(arena, e->u.path.fields[i].value);
            }
        }
        break;
    case RS_EXPR_MATCH:
        d->u.match_expr.subject = clone_expr(arena, e->u.match_expr.subject);
        if (e->u.match_expr.arm_count > 0) {
            d->u.match_expr.arms = (RsMatchArm *)rs_alloc(
                arena, e->u.match_expr.arm_count * sizeof(RsMatchArm));
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                RsMatchArm *sa = &e->u.match_expr.arms[i];
                RsMatchArm *da = &d->u.match_expr.arms[i];
                *da = *sa;
                da->guard = clone_expr(arena, sa->guard);
                da->body = clone_expr(arena, sa->body);
                if (sa->pat_count > 0) {
                    da->pats = (RsMatchPat *)rs_alloc(arena, sa->pat_count * sizeof(RsMatchPat));
                    for (size_t j = 0; j < sa->pat_count; j++) {
                        da->pats[j] = sa->pats[j];
                        da->pats[j].lo = clone_expr(arena, sa->pats[j].lo);
                        da->pats[j].hi = clone_expr(arena, sa->pats[j].hi);
                    }
                }
            }
        }
        break;
    case RS_EXPR_METHOD_CALL:
        d->u.method_call.receiver = clone_expr(arena, e->u.method_call.receiver);
        d->u.method_call.args = (RsExprList){0};
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            rs_expr_list_push(arena, &d->u.method_call.args, clone_expr(arena, e->u.method_call.args.items[i]));
        break;
    case RS_EXPR_TUPLE_LIT:
        d->u.tuple_lit.elems = (RsExprList){0};
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            rs_expr_list_push(arena, &d->u.tuple_lit.elems, clone_expr(arena, e->u.tuple_lit.elems.items[i]));
        break;
    case RS_EXPR_TUPLE_INDEX:
        d->u.tuple_index.base = clone_expr(arena, e->u.tuple_index.base);
        break;
    case RS_EXPR_AT_PATTERN:
        d->u.at_pattern.subpat = clone_expr(arena, e->u.at_pattern.subpat);
        break;
    case RS_EXPR_BORROW:
        d->u.borrow.expr = clone_expr(arena, e->u.borrow.expr);
        break;
    case RS_EXPR_TRY:
        d->u.try_expr.expr = clone_expr(arena, e->u.try_expr.expr);
        break;
    case RS_EXPR_ASSERT:
        d->u.assert_expr.cond = clone_expr(arena, e->u.assert_expr.cond);
        break;
    case RS_EXPR_SIZEOF:
        break;
    default:
        break;
    }
    return d;
}

static RsTypeKind infer_arg_type(const RsMonoCtx *ctx, const RsExpr *e, int *out_sid) {
    if (out_sid) *out_sid = -1;
    if (!e) return RS_TY_UNKNOWN;
    if (!rs_type_is_unresolved(e->type)) {
        if (out_sid) *out_sid = e->struct_id;
        return e->type;
    }
    switch (e->kind) {
    case RS_EXPR_INT: return e->u.int_lit.suffix ? e->u.int_lit.suffix : RS_TY_I64;
    case RS_EXPR_FLOAT: return e->u.float_lit.suffix ? e->u.float_lit.suffix : RS_TY_F64;
    case RS_EXPR_BOOL: return RS_TY_BOOL;
    case RS_EXPR_CAST: return e->u.cast.target;
    case RS_EXPR_VAR:
        for (size_t i = ctx->sym_count; i > 0; i--) {
            if (ctx->syms[i - 1].len == e->u.var.len &&
                memcmp(ctx->syms[i - 1].name, e->u.var.name, e->u.var.len) == 0) {
                if (out_sid) *out_sid = ctx->syms[i - 1].struct_id;
                return ctx->syms[i - 1].type;
            }
        }
        return rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN,
                               "generic argument type not inferred");
    case RS_EXPR_STRUCT_LIT:
        if (out_sid) *out_sid = e->u.struct_lit.struct_id;
        return RS_TY_STRUCT;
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
                if (sd->fields[i].name_len == e->u.field.name_len &&
                    memcmp(sd->fields[i].name, e->u.field.name,
                           e->u.field.name_len) == 0) {
                    if (out_sid) *out_sid = sd->fields[i].struct_id;
                    return sd->fields[i].type;
                }
            }
        }
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        int rsid = -1;
        RsTypeKind rty = infer_arg_type(ctx, e->u.method_call.receiver, &rsid);
        if (rty == RS_TY_PTR && rsid >= 0 && (size_t)rsid < ctx->mod->ptr_count) {
            rty = ctx->mod->ptrs[rsid].elem_type;
            rsid = ctx->mod->ptrs[rsid].elem_struct_id;
        }
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        if (rty == RS_TY_ENUM && rsid >= 0 &&
            (size_t)rsid < ctx->mod->enum_count &&
            ((ml == 4 && memcmp(mn, "take", 4) == 0) ||
             (ml == 5 && memcmp(mn, "clone", 5) == 0) ||
             (ml == 6 && memcmp(mn, "as_ref", 6) == 0) ||
             (ml == 6 && memcmp(mn, "as_mut", 6) == 0))) {
            if (out_sid) *out_sid = rsid;
            return rty;
        }
        if ((rty == RS_TY_STRUCT || rty == RS_TY_ENUM) && rsid >= 0 &&
            ml == 5 && memcmp(mn, "clone", 5) == 0) {
            if (out_sid) *out_sid = rsid;
            return rty;
        }
        break;
    }
    default:
        break;
    }
    return rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN,
                           "generic argument type not inferred");
}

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

static bool mono_infer_nested_param(RsModule *mod, const RsParam *pm,
                                    RsTypeKind arg_ty, int arg_sid,
                                    RsTypeKind *tp_types, int *tp_sids,
                                    size_t tp_count) {
    if (tp_count != 1 || !pm) return false;
    if (pm->type == RS_TY_ENUM && pm->struct_id >= 0 &&
        (size_t)pm->struct_id < mod->enum_count) {
        const RsEnumDef *ped = &mod->enums[pm->struct_id];
        if (ped->is_instance && ped->template_eid >= 0 &&
            ped->template_arg_count >= 1 &&
            rs_type_is_unresolved(ped->template_args[0]) &&
            arg_ty == RS_TY_ENUM && arg_sid >= 0 &&
            (size_t)arg_sid < mod->enum_count) {
            const RsEnumDef *aed = &mod->enums[arg_sid];
            if (aed->is_instance && aed->template_eid == ped->template_eid &&
                aed->template_arg_count >= 1) {
                tp_types[0] = aed->template_args[0];
                tp_sids[0] = aed->template_arg_sids[0];
                return true;
            }
        }
    }
    if (pm->type == RS_TY_STRUCT && pm->struct_id >= 0 &&
        (size_t)pm->struct_id < mod->struct_count) {
        const RsStructDef *psd = &mod->structs[pm->struct_id];
        if (psd->is_instance && psd->template_sid >= 0 &&
            psd->template_arg_count >= 1 &&
            rs_type_is_unresolved(psd->template_args[0]) &&
            arg_ty == RS_TY_STRUCT && arg_sid >= 0 &&
            (size_t)arg_sid < mod->struct_count) {
            const RsStructDef *asd = &mod->structs[arg_sid];
            if (asd->is_instance && asd->template_sid == psd->template_sid &&
                asd->template_arg_count >= 1) {
                tp_types[0] = asd->template_args[0];
                tp_sids[0] = asd->template_arg_sids[0];
                return true;
            }
        }
    }
    if (pm->type == RS_TY_PTR && pm->struct_id >= 0 &&
        (size_t)pm->struct_id < mod->ptr_count &&
        rs_type_is_unresolved(mod->ptrs[pm->struct_id].elem_type) &&
        arg_ty == RS_TY_PTR && arg_sid >= 0 &&
        (size_t)arg_sid < mod->ptr_count) {
        tp_types[0] = mod->ptrs[arg_sid].elem_type;
        tp_sids[0] = mod->ptrs[arg_sid].elem_struct_id;
        return true;
    }
    if (pm->type == RS_TY_SLICE && pm->struct_id >= 0 &&
        (size_t)pm->struct_id < mod->slice_count &&
        rs_type_is_unresolved(mod->slices[pm->struct_id].elem_type) &&
        arg_ty == RS_TY_SLICE && arg_sid >= 0 &&
        (size_t)arg_sid < mod->slice_count) {
        tp_types[0] = mod->slices[arg_sid].elem_type;
        tp_sids[0] = mod->slices[arg_sid].elem_struct_id;
        return true;
    }
    return false;
}

static int find_fn_idx(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].name_len == len && memcmp(mod->fns[i].name, name, len) == 0)
            return (int)i;
    }
    return -1;
}

static bool has_trait_impl(const RsModule *mod, const char *trait_name, size_t trait_len,
                           const char *type_name, size_t type_len) {
    if (trait_len == 5 && memcmp(trait_name, "Props", 5) == 0) {
        for (size_t i = 0; i < mod->struct_count; i++) {
            const RsStructDef *sd = &mod->structs[i];
            if (sd->derive_props && sd->name_len == type_len &&
                memcmp(sd->name, type_name, type_len) == 0)
                return true;
        }
    }
    if (trait_len == 5 && memcmp(trait_name, "Clone", 5) == 0) {
        for (size_t i = 0; i < mod->struct_count; i++) {
            const RsStructDef *sd = &mod->structs[i];
            if (sd->derive_clone && sd->name_len == type_len &&
                memcmp(sd->name, type_name, type_len) == 0)
                return true;
        }
        for (size_t i = 0; i < mod->enum_count; i++) {
            const RsEnumDef *ed = &mod->enums[i];
            if (ed->derive_clone && ed->name_len == type_len &&
                memcmp(ed->name, type_name, type_len) == 0)
                return true;
        }
    }
    for (size_t i = 0; i < mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &mod->trait_impls[i];
        if (ti->trait_len == trait_len && ti->type_len == type_len &&
            memcmp(ti->trait_name, trait_name, trait_len) == 0 &&
            memcmp(ti->type_name, type_name, type_len) == 0) {
            return true;
        }
    }
    return false;
}

static const char *mono_instantiate(RsModule *mod, int tpl_idx,
                                    const RsTypeKind *tp_types, const int *tp_sids,
                                    size_t *out_len) {
    const RsFn *tpl = &mod->fns[tpl_idx];
    for (size_t i = 0; i < tpl->type_param_count; i++) {
        if (!tpl->type_params[i].trait_bound) continue;
        /* i64 with no struct id is the placeholder used when a generic type
         * argument cannot be inferred yet (for example nested `&Arc<W>`
         * parameters). Don't emit a bogus trait-bound diagnostic for it. */
        if ((rs_type_is_unresolved(tp_types[i]) || tp_types[i] == RS_TY_I64) &&
            tp_sids[i] < 0) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, tpl->span);
            continue;
        }
        const char *tn = rs_type_name(tp_types[i]);
        size_t tl = strlen(tn);
        if (tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0) {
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
            "Debug", "Display", "Default", "Sized", "Send", "Sync", "Unpin",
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
        bool trait_declared = rs_find_trait(mod, tb, tbl) >= 0;
        if (!(is_builtin_scalar && is_copy_clone) &&
            !has_trait_impl(mod, tb, tbl, tn, tl) && trait_declared) {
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
        if (tp_types[i] == RS_TY_STRUCT && tp_sids[i] >= 0) {
            const RsStructDef *sd = &mod->structs[tp_sids[i]];
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%.*s", (int)sd->name_len, sd->name);
        } else if (tp_types[i] == RS_TY_ENUM && tp_sids[i] >= 0) {
            const RsEnumDef *ed = &mod->enums[tp_sids[i]];
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%.*s", (int)ed->name_len, ed->name);
        } else {
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%s", rs_type_name(tp_types[i]));
        }
    }
    size_t mlen = (size_t)n;
    *out_len = mlen;

    int existing = find_fn_idx(mod, buf, mlen);
    if (existing >= 0) return mod->fns[existing].name;

    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, buf, mlen + 1);

    RsFn inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = mangled;
    inst.name_len = mlen;
    inst.param_count = tpl->param_count;
    inst.attrs = tpl->attrs;
    inst.span = tpl->span;
    inst.module_id = tpl->module_id;
    inst.source_path = tpl->source_path;
    inst.source = tpl->source;
    inst.inferred_ret = tpl->inferred_ret;
    if (tpl->param_count > 0) {
        inst.params = (RsParam *)rs_alloc(&mod->arena, tpl->param_count * sizeof(RsParam));
        for (size_t i = 0; i < tpl->param_count; i++) {
            inst.params[i] = tpl->params[i];
            if (tpl->params[i].type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].len == tpl->params[i].type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->params[i].type_param,
                               tpl->params[i].type_param_len) == 0) {
                        inst.params[i].type = tp_types[k];
                        inst.params[i].struct_id = tp_sids[k];
                        inst.params[i].type_param = NULL;
                        inst.params[i].type_param_len = 0;
                        break;
                    }
                }
            }
            mono_subst_nested_type(mod, &inst.params[i].type,
                                   &inst.params[i].struct_id, tp_types,
                                   tp_sids, tpl->type_param_count, tpl->span);
        }
    }
    inst.ret_type = tpl->ret_type;
    inst.ret_struct_id = tpl->ret_struct_id;
    if (tpl->ret_type_param) {
        for (size_t k = 0; k < tpl->type_param_count; k++) {
            if (tpl->type_params[k].len == tpl->ret_type_param_len &&
                memcmp(tpl->type_params[k].name, tpl->ret_type_param,
                       tpl->ret_type_param_len) == 0) {
                inst.ret_type = tp_types[k];
                inst.ret_struct_id = tp_sids[k];
                break;
            }
        }
    }
    mono_subst_nested_type(mod, &inst.ret_type, &inst.ret_struct_id,
                           tp_types, tp_sids, tpl->type_param_count, tpl->span);
    clone_block(&mod->arena, &tpl->body, &inst.body);

    if (mod->fn_count == mod->fn_cap) {
        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;
        mod->fns = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));
        mod->fn_cap = ncap;
    }
    mod->fns[mod->fn_count++] = inst;
    return mangled;
}

static bool host_arg_type(const RsModule *mod, const RsFn *host,
                          const RsExpr *arg, RsTypeKind *ty, int *sid) {
    (void)mod;
    if (!arg) return false;
    if (arg->kind == RS_EXPR_VAR) {
        for (size_t j = 0; j < host->param_count; j++) {
            if (host->params[j].name_len == arg->u.var.len &&
                memcmp(host->params[j].name, arg->u.var.name,
                       arg->u.var.len) == 0 &&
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
        if (e->u.call.name_len == plen &&
            memcmp(e->u.call.name, pname, plen) == 0) {
            for (size_t ai = 0; ai < e->u.call.args.count && ai < call_arity; ai++) {
                if (!rs_type_is_unresolved(cf->params[ai].type)) continue;
                RsTypeKind ty = RS_TY_INFER;
                int sid = -1;
                if (host_arg_type(mod, host, e->u.call.args.items[ai], &ty, &sid)) {
                    cf->params[ai].type = ty;
                    cf->params[ai].struct_id = sid;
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
    case RS_EXPR_ASSERT: infer_closure_expr(mod, e->u.assert_expr.cond, host, pname, plen, cf, call_arity); break;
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

static void infer_closure_params_from_host(const RsModule *mod, RsFn *cf,
                                           const RsFn *host, size_t host_param_idx) {
    if (!cf || !host || host_param_idx >= host->param_count) return;
    size_t call_arity = cf->param_count >= cf->closure_cap_count
                            ? cf->param_count - cf->closure_cap_count : 0;
    if (call_arity == 0) return;
    bool unresolved = false;
    for (size_t i = 0; i < call_arity; i++)
        if (rs_type_is_unresolved(cf->params[i].type)) unresolved = true;
    if (!unresolved) return;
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
        if (e->u.call.name_len == pl && !memcmp(e->u.call.name, pn, pl)) {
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
    case RS_EXPR_ASSERT: rw_fn_expr(e->u.assert_expr.cond, pn, pl, tn, tl); break;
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
                const char *mname = mono_instantiate(ctx->mod, fidx,
                                                      tp_types, tp_sids,
                                                      &mlen);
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
        int fidx = find_fn_idx(ctx->mod, e->u.call.name, e->u.call.name_len);
        if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0 &&
            e->explicit_type_count > 0) {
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
            const char *mname = mono_instantiate(ctx->mod, fidx, tp_types,
                                                  tp_sids, &mlen);
            e->u.call.name = mname;
            e->u.call.name_len = mlen;
            e->explicit_type_count = 0;
            break;
        }
        if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0) {
            const RsFn *tpl = &ctx->mod->fns[fidx];
            if (e->u.call.args.count != tpl->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "generic function '%.*s' expects %zu argument(s), got %zu",
                                       (int)tpl->name_len, tpl->name,
                                       tpl->param_count, e->u.call.args.count);
            }
            RsTypeKind tp_types[8];
            int tp_sids[8];
            for (size_t k = 0; k < tpl->type_param_count; k++) {
                tp_types[k] = rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN, "generic argument not inferred");
                tp_sids[k] = -1;
            }
            const char *fn_targets[16] = {0};
            size_t fn_lens[16] = {0};
            bool has_fn_target = false;
            for (size_t i = 0; i < tpl->param_count; i++) {
                if (!tpl->params[i].type_param) {
                    if (i < e->u.call.args.count) {
                        int nsid = -1;
                        RsTypeKind nty = infer_arg_type(ctx, e->u.call.args.items[i], &nsid);
                        mono_infer_nested_param(ctx->mod, &tpl->params[i], nty,
                                                nsid, tp_types, tp_sids,
                                                tpl->type_param_count);
                    }
                    continue;
                }
                RsExpr *arg = e->u.call.args.items[i];
                if (i < 16 && arg->kind == RS_EXPR_VAR) {
                    int tidx = find_fn_idx(ctx->mod, arg->u.var.name, arg->u.var.len);
                    if (tidx >= 0) {
                        if (ctx->mod->fns[tidx].name_len >= 12 &&
                            memcmp(ctx->mod->fns[tidx].name, "_rs_closure_", 12) == 0)
                            infer_closure_params_from_host(ctx->mod,
                                &ctx->mod->fns[tidx], tpl, i);
                        fn_targets[i] = ctx->mod->fns[tidx].name;
                        fn_lens[i] = ctx->mod->fns[tidx].name_len;
                        has_fn_target = true;
                        for (size_t k = 0; k < tpl->type_param_count; k++) {
                            if (tpl->type_params[k].len == tpl->params[i].type_param_len &&
                                memcmp(tpl->type_params[k].name, tpl->params[i].type_param,
                                       tpl->params[i].type_param_len) == 0) {
                                /* Function/closure values are lowered through a
                                 * placeholder scalar argument at call sites. */
                                tp_types[k] = RS_TY_I64;
                                tp_sids[k] = -1;
                                break;
                            }
                        }
                        continue;
                    }
                }
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].len == tpl->params[i].type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->params[i].type_param,
                               tpl->params[i].type_param_len) == 0) {
                        tp_types[k] = infer_arg_type(ctx, e->u.call.args.items[i], &tp_sids[k]);
                        break;
                    }
                }
            }
            if (!has_fn_target) {
                size_t mlen = 0;
                const char *mname = mono_instantiate(ctx->mod, fidx, tp_types, tp_sids, &mlen);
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
                    if (!fn_targets[i] || fn_lens[i] < 12 ||
                        memcmp(fn_targets[i], "_rs_closure_", 12) != 0)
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
                            if (caps[j].name_len == cf->params[ci].name_len &&
                                !memcmp(caps[j].name, cf->params[ci].name,
                                        cf->params[ci].name_len)) {
                                dup_cap = true;
                                break;
                            }
                        }
                        if (!dup_cap) caps[extra_caps++] = cf->params[ci];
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
                    inst.name = mangled;
                    inst.name_len = mlen;
                    inst.param_count = tpl->param_count;
                    inst.attrs = tpl->attrs;
                    inst.span = tpl->span;
                    inst.module_id = tpl->module_id;
                    inst.source_path = tpl->source_path;
                    inst.source = tpl->source;
                    inst.inferred_ret = tpl->inferred_ret;
                    inst.params = (RsParam *)rs_alloc(&ctx->mod->arena, (tpl->param_count + 16) * sizeof(RsParam));
                    for (size_t i = 0; i < tpl->param_count; i++) {
                        inst.params[i] = tpl->params[i];
                        if (inst.params[i].type_param) {
                            for (size_t k = 0; k < tpl->type_param_count; k++) {
                                if (tpl->type_params[k].len == tpl->params[i].type_param_len &&
                                    memcmp(tpl->type_params[k].name, tpl->params[i].type_param,
                                           tpl->params[i].type_param_len) == 0) {
                                    inst.params[i].type = tp_types[k];
                                    inst.params[i].struct_id = tp_sids[k];
                                    inst.params[i].type_param = NULL;
                                    inst.params[i].type_param_len = 0;
                                    break;
                                }
                            }
                        }
                    }
                    RsParam rw_caps[16];
                    for (size_t ci = 0; ci < extra_caps; ci++) {
                        RsParam pp = caps[ci];
                        bool dup_param = false;
                        for (size_t j = 0; j < inst.param_count; j++) {
                            if (inst.params[j].name_len == pp.name_len &&
                                !memcmp(inst.params[j].name, pp.name, pp.name_len)) {
                                dup_param = true;
                                break;
                            }
                        }
                        if (dup_param) {
                            size_t cap_len = pp.name_len + 40;
                            char *un = (char *)rs_alloc(&ctx->mod->arena, cap_len + 1);
                            int unlen = snprintf(un, cap_len + 1, "__cf_cap_%zu_%.*s",
                                                 ci, (int)pp.name_len, pp.name);
                            pp.name = un;
                            pp.name_len = unlen > 0 ? (size_t)unlen : 0;
                        }
                        inst.params[inst.param_count++] = pp;
                        rw_caps[ci] = pp;
                    }
                    inst.ret_type = tpl->ret_type;
                    inst.ret_struct_id = tpl->ret_struct_id;
                    if (tpl->ret_type_param) {
                        for (size_t k = 0; k < tpl->type_param_count; k++) {
                            if (tpl->type_params[k].len == tpl->ret_type_param_len &&
                                memcmp(tpl->type_params[k].name, tpl->ret_type_param,
                                       tpl->ret_type_param_len) == 0) {
                                inst.ret_type = tp_types[k];
                                inst.ret_struct_id = tp_sids[k];
                                break;
                            }
                        }
                    }
                    clone_block(&ctx->mod->arena, &tpl->body, &inst.body);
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
                    if (ctx->mod->fn_count == ctx->mod->fn_cap) {
                        size_t ncap = ctx->mod->fn_cap ? ctx->mod->fn_cap * 2 : 8;
                        ctx->mod->fns = (RsFn *)realloc(ctx->mod->fns, ncap * sizeof(RsFn));
                        ctx->mod->fn_cap = ncap;
                    }
                    ctx->mod->fns[ctx->mod->fn_count++] = inst;
                    mname = mangled;
                }
                e->u.call.name = mname;
                e->u.call.name_len = mlen;
                for (size_t i = 0; i < tpl->param_count && i < 16; i++) {
                    if (fn_targets[i]) {
                        RsExpr *z = rs_new_expr(&ctx->mod->arena, RS_EXPR_INT, e->span);
                        z->type = RS_TY_I64;
                        z->u.int_lit.val = 0;
                        z->u.int_lit.suffix = RS_TY_I64;
                        e->u.call.args.items[i] = z;
                    }
                }
                for (size_t ci = 0; ci < extra_caps; ci++) {
                    RsExpr *cv = rs_new_expr(&ctx->mod->arena, RS_EXPR_VAR, e->span);
                    cv->u.var.name = caps[ci].name;
                    cv->u.var.len = caps[ci].name_len;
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
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            mono_expr(ctx, e->u.struct_lit.fields[i].value);
        break;
    case RS_EXPR_FIELD: mono_expr(ctx, e->u.field.base); break;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            mono_expr(ctx, e->u.array_lit.elems.items[i]);
        break;
    case RS_EXPR_ARRAY_REPEAT: mono_expr(ctx, e->u.array_repeat.val); break;
    case RS_EXPR_INDEX: mono_expr(ctx, e->u.index.base); mono_expr(ctx, e->u.index.index); mono_expr(ctx, e->u.index.hi); break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count; i++) mono_expr(ctx, e->u.path.args.items[i]);
        }
        if (e->u.path.is_struct_lit) {
            for (size_t i = 0; i < e->u.path.field_count; i++) mono_expr(ctx, e->u.path.fields[i].value);
        }
        break;
    case RS_EXPR_MATCH:
        mono_expr(ctx, e->u.match_expr.subject);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            if (e->u.match_expr.arms[i].guard) mono_expr(ctx, e->u.match_expr.arms[i].guard);
            mono_expr(ctx, e->u.match_expr.arms[i].body);
        }
        break;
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
        }
        if (tn) {
            char mkey[192];
            size_t ctl = tl < 80 ? tl : 80;
            size_t cml = e->u.method_call.name_len < 80 ? e->u.method_call.name_len : 80;
            memcpy(mkey, tn, ctl);
            mkey[ctl] = '_';
            mkey[ctl + 1] = '_';
            memcpy(mkey + ctl + 2, e->u.method_call.name, cml);
            int fidx = find_fn_idx(ctx->mod, mkey, ctl + 2 + cml);
            if (fidx >= 0 && ctx->mod->fns[fidx].type_param_count > 0 &&
                e->u.method_call.args.count + 1 == ctx->mod->fns[fidx].param_count) {
                const RsFn *tpl = &ctx->mod->fns[fidx];
                const char *fn_targets[16] = {0};
                size_t fn_lens[16] = {0};
                bool has_fn_target = false;
                RsTypeKind tp_types[8];
                int tp_sids[8];
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    tp_types[k] = rs_type_unknown(ctx->mod, e->span, RS_SHIM_PARSER_GENERIC_UNKNOWN, "generic argument not inferred");
                    tp_sids[k] = -1;
                }
                for (size_t i = 0; i < e->u.method_call.args.count; i++) {
                    RsParam *pm = &tpl->params[i + 1];
                    if (!pm->type_param) {
                        int nsid = -1;
                        RsTypeKind nty = infer_arg_type(ctx,
                                                        e->u.method_call.args.items[i],
                                                        &nsid);
                        mono_infer_nested_param(ctx->mod, pm, nty, nsid,
                                                tp_types, tp_sids,
                                                tpl->type_param_count);
                        continue;
                    }
                    RsExpr *arg = e->u.method_call.args.items[i];
                    if (i + 1 < 16 && arg->kind == RS_EXPR_VAR) {
                        int tidx = find_fn_idx(ctx->mod, arg->u.var.name, arg->u.var.len);
                        if (tidx >= 0) {
                            if (ctx->mod->fns[tidx].name_len >= 12 &&
                                memcmp(ctx->mod->fns[tidx].name, "_rs_closure_", 12) == 0)
                                infer_closure_params_from_host(ctx->mod,
                                    &ctx->mod->fns[tidx], tpl, i + 1);
                            fn_targets[i + 1] = ctx->mod->fns[tidx].name;
                            fn_lens[i + 1] = ctx->mod->fns[tidx].name_len;
                            has_fn_target = true;
                            for (size_t k = 0; k < tpl->type_param_count; k++) {
                                if (tpl->type_params[k].len == pm->type_param_len &&
                                    memcmp(tpl->type_params[k].name, pm->type_param,
                                           pm->type_param_len) == 0) {
                                    tp_types[k] = RS_TY_I64;
                                    tp_sids[k] = -1;
                                    break;
                                }
                            }
                            continue;
                        }
                    }
                    for (size_t k = 0; k < tpl->type_param_count; k++) {
                        if (tpl->type_params[k].len == pm->type_param_len &&
                            !memcmp(tpl->type_params[k].name, pm->type_param, pm->type_param_len)) {
                            tp_types[k] = infer_arg_type(ctx, arg, &tp_sids[k]);
                            break;
                        }
                    }
                }
                char suffix[192];
                int sn = snprintf(suffix, sizeof(suffix), "%.*s",
                                  (int)e->u.method_call.name_len, e->u.method_call.name);
                if (has_fn_target) {
                    for (size_t i = 1; i < tpl->param_count && i < 16 && sn < (int)sizeof(suffix) - 16; i++) {
                        if (fn_targets[i])
                            sn += snprintf(suffix + sn, sizeof(suffix) - (size_t)sn, "__%.*s",
                                           (int)fn_lens[i], fn_targets[i]);
                    }
                } else {
                    for (size_t k = 0; k < tpl->type_param_count && sn < (int)sizeof(suffix) - 16; k++)
                        sn += snprintf(suffix + sn, sizeof(suffix) - (size_t)sn, "__%s",
                                       rs_type_name(tp_types[k]));
                }
                size_t slen = (size_t)sn;
                char full[256];
                int fn_len = snprintf(full, sizeof(full), "%.*s__%.*s",
                                      (int)ctl, tn, (int)slen, suffix);
                size_t flen = (size_t)fn_len;
                RsParam caps[16];
                size_t extra_caps = 0;
                for (size_t i = 1; i < tpl->param_count && i < 16; i++) {
                    if (!fn_targets[i] || fn_lens[i] < 12 ||
                        memcmp(fn_targets[i], "_rs_closure_", 12) != 0)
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
                            if (caps[j].name_len == cf->params[ci].name_len &&
                                !memcmp(caps[j].name, cf->params[ci].name,
                                        cf->params[ci].name_len)) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) caps[extra_caps++] = cf->params[ci];
                    }
                }
                if (find_fn_idx(ctx->mod, full, flen) < 0) {
                    char *mangled = (char *)rs_alloc(&ctx->mod->arena, flen + 1);
                    memcpy(mangled, full, flen + 1);
                    RsFn inst;
                    memset(&inst, 0, sizeof(inst));
                    inst.name = mangled;
                    inst.name_len = flen;
                    inst.param_count = tpl->param_count;
                    inst.attrs = tpl->attrs;
                    inst.span = tpl->span;
                    inst.inferred_ret = tpl->inferred_ret;
                    inst.params = (RsParam *)rs_alloc(&ctx->mod->arena,
                                                      (tpl->param_count + extra_caps) * sizeof(RsParam));
                    for (size_t i = 0; i < tpl->param_count; i++) {
                        inst.params[i] = tpl->params[i];
                        if (inst.params[i].type_param) {
                            for (size_t k = 0; k < tpl->type_param_count; k++) {
                                if (tpl->type_params[k].len == tpl->params[i].type_param_len &&
                                    !memcmp(tpl->type_params[k].name, tpl->params[i].type_param,
                                            tpl->params[i].type_param_len)) {
                                    inst.params[i].type = tp_types[k];
                                    inst.params[i].struct_id = tp_sids[k];
                                    inst.params[i].type_param = NULL;
                                    inst.params[i].type_param_len = 0;
                                    break;
                                }
                            }
                        }
                    }
                    RsParam rw_caps[16];
                    for (size_t ci = 0; ci < extra_caps; ci++) {
                        RsParam pp = caps[ci];
                        bool dup = false;
                        for (size_t j = 0; j < inst.param_count; j++) {
                            if (inst.params[j].name_len == pp.name_len &&
                                !memcmp(inst.params[j].name, pp.name, pp.name_len)) {
                                dup = true;
                                break;
                            }
                        }
                        if (dup) {
                            size_t cap_len = pp.name_len + 40;
                            char *un = (char *)rs_alloc(&ctx->mod->arena, cap_len + 1);
                            int unlen = snprintf(un, cap_len + 1, "__cf_cap_%zu_%.*s",
                                                 ci, (int)pp.name_len, pp.name);
                            pp.name = un;
                            pp.name_len = unlen > 0 ? (size_t)unlen : 0;
                        }
                        inst.params[inst.param_count++] = pp;
                        rw_caps[ci] = pp;
                    }
                    inst.ret_type = tpl->ret_type;
                    inst.ret_struct_id = tpl->ret_struct_id;
                    if (tpl->ret_type_param) {
                        for (size_t k = 0; k < tpl->type_param_count; k++) {
                            if (tpl->type_params[k].len == tpl->ret_type_param_len &&
                                !memcmp(tpl->type_params[k].name, tpl->ret_type_param,
                                        tpl->ret_type_param_len)) {
                                inst.ret_type = tp_types[k];
                                inst.ret_struct_id = tp_sids[k];
                                break;
                            }
                        }
                    }
                    clone_block(&ctx->mod->arena, &tpl->body, &inst.body);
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
                    if (ctx->mod->fn_count == ctx->mod->fn_cap) {
                        size_t ncap = ctx->mod->fn_cap ? ctx->mod->fn_cap * 2 : 8;
                        ctx->mod->fns = (RsFn *)realloc(ctx->mod->fns, ncap * sizeof(RsFn));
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
                    cv->u.var.name = caps[ci].name;
                    cv->u.var.len = caps[ci].name_len;
                    cv->struct_id = -1;
                    rs_expr_list_push(&ctx->mod->arena, &e->u.method_call.args, cv);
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
    case RS_EXPR_ASSERT: mono_expr(ctx, e->u.assert_expr.cond); break;
    case RS_EXPR_SIZEOF: break;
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
        if (ctx->sym_count < 256)
            ctx->syms[ctx->sym_count++] = (RsMonoSym){ s->u.let_s.name, s->u.let_s.name_len, ty, sid };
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

void rs_mono_module(RsModule *mod) {
    /* Monomorphize generic calls inside constant initializers too. */
    for (size_t i = 0; i < mod->const_count; i++) {
        if (!mod->consts[i].value) continue;
        if (rs_module_crate_trusted(mod->consts[i].module_id)) continue;
        RsMonoCtx cctx;
        memset(&cctx, 0, sizeof(cctx));
        cctx.mod = mod;
        mono_expr(&cctx, mod->consts[i].value);
    }
    /* First instantiate calls inside concrete functions (and any newly added ones). */
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].type_param_count > 0) continue;
        if (mod->fns[i].is_test && !mod->test_mode) continue;
        if (rs_module_crate_trusted(mod->fns[i].module_id)) continue;
        RsMonoCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        for (size_t j = 0; j < mod->fns[i].param_count; j++) {
            const RsParam *p = &mod->fns[i].params[j];
            if (ctx.sym_count < 256)
                ctx.syms[ctx.sym_count++] = (RsMonoSym){ p->name, p->name_len, p->type, p->struct_id };
        }
        mono_block(&ctx, &mod->fns[i].body);
    }

    /* Drop unspecialized generic templates so check/borrow/emit only see concrete functions. */
    size_t w = 0;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].type_param_count == 0) {
            mod->fns[w++] = mod->fns[i];
        }
    }
    mod->fn_count = w;
}
