#include "internal.h"
#include "diag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_ctor_module_id = -1;
static const char *s_ctor_source_path = NULL;
static const char *s_ctor_source = NULL;

static const RsFn *resolve_tuple_struct_ctor_expr(RsModule *mod, RsExpr *fn_e,
                                                  RsTypeKind expected_ty,
                                                  int expected_sid,
                                                  RsSpan span);

typedef struct {
    const char *name;
    size_t len;
    bool is_mut;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    size_t array_inner_len;
    RsStmt *decl;
} RsSym;

typedef struct {
    RsModule *mod;
    const RsFn *fn;
    const char *const_name;
    size_t const_name_len;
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
        name, len, is_mut, type, struct_id, elem_type, elem_struct_id,
        array_len, 0, NULL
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

static const RsTraitMethodSig *find_trait_method_depth(const RsModule *mod,
                                                        int tid,
                                                        const char *name,
                                                        size_t name_len,
                                                        int depth) {
    if (tid < 0 || (size_t)tid >= mod->trait_count || depth > 16) return NULL;
    const RsTraitDef *td = &mod->traits[tid];
    for (size_t m = 0; m < td->method_count; m++) {
        if (td->methods[m].name_len == name_len &&
            memcmp(td->methods[m].name, name, name_len) == 0)
            return &td->methods[m];
    }
    for (size_t s = 0; s < td->supertrait_count; s++) {
        int stid = rs_find_trait(mod, td->supertraits[s],
                                 td->supertrait_lens[s]);
        if (stid < 0 || stid == tid) continue;
        const RsTraitMethodSig *sig = find_trait_method_depth(mod, stid, name,
                                                              name_len, depth + 1);
        if (sig) return sig;
    }
    return NULL;
}

static const RsTraitMethodSig *find_trait_method(const RsModule *mod, int tid,
                                                  const char *name,
                                                  size_t name_len) {
    return find_trait_method_depth(mod, tid, name, name_len, 0);
}

static const RsFn *find_fn(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->is_test && !mod->test_mode) continue;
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

/* Return the outermost type name, ignoring a module mangling prefix and
 * generic argument suffixes. Generic arguments are themselves mangled with
 * "__" separators, so scanning every "__"-delimited segment misclassifies a
 * type such as SlotMap<K, Vec<V>> as a Vec. */
static bool type_base_name(const char *name, size_t len,
                           const char **out, size_t *out_len) {
    if (!name) return false;
    size_t start = 0;
    if (len > 5 && memcmp(name, "_rs_m", 5) == 0) {
        const char *sep = NULL;
        for (size_t i = 5; i + 1 < len; i++) {
            if (name[i] == '_' && name[i + 1] == '_') {
                sep = name + i;
                break;
            }
        }
        if (sep) start = (size_t)(sep - name) + 2;
    }
    size_t end = len;
    for (size_t i = start; i + 1 < len; i++) {
        if (name[i] == '_' && name[i + 1] == '_') {
            end = i;
            break;
        }
    }
    *out = name + start;
    *out_len = end - start;
    return end > start;
}

static bool type_name_starts_with_ident(const char *name, size_t len,
                                        const char *prefix) {
    const char *base = NULL;
    size_t bl = 0;
    if (!type_base_name(name, len, &base, &bl)) return false;
    size_t pl = strlen(prefix);
    return pl > 0 && bl == pl && memcmp(base, prefix, pl) == 0;
}

static bool type_name_has_prefix_ident(const char *name, size_t len,
                                       const char *prefix) {
    return type_name_starts_with_ident(name, len, prefix);
}

static bool is_hls_helper(const char *name, size_t len) {
    return (len == 11 && !memcmp(name, "cf_q8_8_mul", 11)) ||
           (len == 13 && !memcmp(name, "cf_q16_16_mul", 13)) ||
           (len == 14 && !memcmp(name, "cf_q15_sat_add", 14));
}

static void check_block(RsCheckCtx *ctx, RsBlock *blk);
static void ensure_opaque_iter_def(RsModule *mod, int sid);
static bool is_known_builtin_trait(const char *name, size_t len) {
    static const char *const names[] = {
        "Drop", "PinnedDrop", "Clone", "Copy", "Default", "PartialEq", "Eq", "PartialOrd",
        "Ord", "Hash", "Debug", "Display", "Deref", "DerefMut", "Index",
        "IndexMut", "AsRef", "AsMut", "Borrow", "BorrowMut", "From", "Into",
        "TryFrom", "TryInto", "Iterator", "IntoIterator", "FromIterator",
        "ExactSizeIterator", "DoubleEndedIterator", "FusedIterator", "Binary",
        "LowerHex", "UpperHex", "Octal", "LowerExp", "UpperExp", "Pointer",
        "Write", "Send", "Sync", "Extend", "FromStr", "ToString", "Future",
        "Stream", "Serialize", "Deserialize", "Visitor", "Wake", "Fn",
        "FnMut", "FnOnce", "Unpin", "Sized", "Any", "Error"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strlen(names[i]) == len && memcmp(names[i], name, len) == 0)
            return true;
    }
    return false;
}

static bool is_builtin_trait_name_mangled(const char *name, size_t len) {
    if (is_known_builtin_trait(name, len)) return true;
    for (size_t i = 0; i + 2 < len; i++) {
        if (name[i] == '_' && name[i + 1] == '_' &&
            is_known_builtin_trait(name + i + 2, len - i - 2))
            return true;
    }
    return false;
}

static bool is_builtin_any_trait_name(const char *name, size_t len) {
    if (len == 3 && memcmp(name, "Any", 3) == 0) return true;
    for (size_t i = 0; i + 5 <= len; i++) {
        if (name[i] == '_' && name[i + 1] == '_' &&
            len - (i + 2) == 3 && memcmp(name + i + 2, "Any", 3) == 0)
            return true;
    }
    return false;
}

static bool trait_inherits_builtin_any(const RsModule *mod, const RsTraitDef *td,
                                       int depth) {
    if (!td || depth > 8) return false;
    if (is_builtin_any_trait_name(td->name, td->name_len)) return true;
    for (size_t i = 0; i < td->supertrait_count; i++) {
        const char *sn = td->supertraits[i];
        size_t sl = td->supertrait_lens[i];
        if (is_builtin_any_trait_name(sn, sl)) return true;
        int stid = rs_find_trait(mod, sn, sl);
        if (stid >= 0 && (size_t)stid < mod->trait_count &&
            trait_inherits_builtin_any(mod, &mod->traits[stid], depth + 1))
            return true;
    }
    return false;
}

static void contextualize_expr(RsModule *mod, RsExpr *e, RsTypeKind ty,
                                int sid) {
    if (!e) return;
    if ((e->kind == RS_EXPR_INT || e->kind == RS_EXPR_FLOAT) &&
        ty >= RS_TY_I8 && ty <= RS_TY_F64 &&
        (e->kind == RS_EXPR_INT
             ? e->u.int_lit.suffix == RS_TY_INFER
             : e->u.float_lit.suffix == RS_TY_INFER)) {
        e->type = ty;
        e->struct_id = -1;
        if (e->kind == RS_EXPR_INT) e->u.int_lit.suffix = ty;
        else e->u.float_lit.suffix = ty;
        return;
    }
    if (e->kind == RS_EXPR_ARRAY_LIT &&
        !(ty == RS_TY_ARRAY && sid < 0)) {
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            contextualize_expr(mod, e->u.array_lit.elems.items[i], ty, sid);
        return;
    }
    if (e->kind == RS_EXPR_PATH && e->u.path.is_call &&
        e->u.path.member_len == 3 &&
        memcmp(e->u.path.member, "new", 3) == 0 &&
        e->u.path.args.count == 1) {
        const char *tn = e->u.path.type_name;
        size_t tl = e->u.path.type_len;
        bool shared = (tl == 7 && memcmp(tn, "RefCell", 7) == 0) ||
                      (tl == 4 && memcmp(tn, "Cell", 4) == 0) ||
                      (tl == 3 && memcmp(tn, "Arc", 3) == 0) ||
                      (tl == 2 && memcmp(tn, "Rc", 2) == 0) ||
                      (tl == 5 && memcmp(tn, "Mutex", 5) == 0) ||
                      (tl == 4 && memcmp(tn, "Weak", 4) == 0) ||
                      (tl == 10 && memcmp(tn, "UnsafeCell", 10) == 0);
        if (shared) {
            e->type = ty;
            e->struct_id = sid;
            contextualize_expr(mod, e->u.path.args.items[0], ty, sid);
            return;
        }
    }
    if (e->kind == RS_EXPR_BORROW && ty == RS_TY_SLICE &&
        sid >= 0 && (size_t)sid < mod->slice_count) {
        const RsSliceDef *sd = &mod->slices[sid];
        contextualize_expr(mod, e->u.borrow.expr, sd->elem_type,
                           sd->elem_struct_id);
        return;
    }
    if (e->kind == RS_EXPR_RANGE && ty == RS_TY_STRUCT &&
        sid >= 0 && (size_t)sid < mod->struct_count) {
        const RsStructDef *rsd = &mod->structs[sid];
        if (rsd->iter_def > 0) {
            int iid = rsd->iter_def - 1;
            if ((size_t)iid < mod->iter_count &&
                mod->iters[iid].kind == RS_ITER_RANGE) {
                const RsIterDef *id = &mod->iters[iid];
                contextualize_expr(mod, e->u.range_expr.lo, id->item_type, id->item_sid);
                contextualize_expr(mod, e->u.range_expr.hi, id->item_type, id->item_sid);
            }
            return;
        }
        if (rsd->name_len >= 5 && memcmp(rsd->name, "Range", 5) == 0) {
            e->type = ty;
            e->struct_id = sid;
            return;
        }
    }
    if (e->kind == RS_EXPR_METHOD_CALL &&
        e->u.method_call.args.count == 0 &&
        e->u.method_call.name_len == 4 &&
        memcmp(e->u.method_call.name, "into", 4) == 0 &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID) {
        e->type = ty;
        e->struct_id = sid;
        return;
    }
    if (e->kind == RS_EXPR_METHOD_CALL &&
        e->u.method_call.args.count == 0 &&
        ((e->u.method_call.name_len == 11 &&
          memcmp(e->u.method_call.name, "assume_init", 11) == 0) ||
         (e->u.method_call.name_len == 10 &&
          memcmp(e->u.method_call.name, "into_inner", 10) == 0)) &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID) {
        e->type = ty;
        e->struct_id = sid;
        contextualize_expr(mod, e->u.method_call.receiver, ty, sid);
        return;
    }
    if (e->kind == RS_EXPR_METHOD_CALL &&
        e->u.method_call.args.count == 0 &&
        e->u.method_call.name_len == 7 &&
        memcmp(e->u.method_call.name, "collect", 7) == 0 &&
        ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < mod->struct_count) {
        const RsStructDef *csd = &mod->structs[sid];
        if (type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
            type_name_starts_with_ident(csd->name, csd->name_len, "Vec")) {
            e->type = ty;
            e->struct_id = sid;
            return;
        }
    }
    if (e->kind == RS_EXPR_METHOD_CALL &&
        e->u.method_call.args.count == 1 &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID) {
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        bool same_numeric =
            (ml == 12 && (memcmp(mn, "wrapping_add", 12) == 0 ||
                          memcmp(mn, "wrapping_sub", 12) == 0 ||
                          memcmp(mn, "wrapping_mul", 12) == 0 ||
                          memcmp(mn, "rotate_left", 11) == 0 ||
                          memcmp(mn, "rotate_right", 12) == 0)) ||
            (ml == 14 && (memcmp(mn, "saturating_add", 14) == 0 ||
                          memcmp(mn, "saturating_sub", 14) == 0)) ||
            (ml == 19 && memcmp(mn, "wrapping_add_signed", 19) == 0) ||
            (ml == 21 && (memcmp(mn, "wrapping_add_unsigned", 21) == 0 ||
                          memcmp(mn, "saturating_add_signed", 21) == 0)) ||
            (ml == 23 && memcmp(mn, "saturating_add_unsigned", 23) == 0) ||
            (ml == 3 && (memcmp(mn, "min", 3) == 0 || memcmp(mn, "max", 3) == 0));
        if (same_numeric && e->u.method_call.receiver &&
            e->u.method_call.receiver->kind == RS_EXPR_VAR &&
            rs_type_is_unresolved(e->u.method_call.receiver->type)) {
            e->type = ty;
            e->struct_id = sid;
            contextualize_expr(mod, e->u.method_call.receiver, ty, sid);
            return;
        }
    }
    if (e->kind == RS_EXPR_METHOD_CALL &&
        e->u.method_call.args.count == 1 &&
        e->u.method_call.name_len == 3 &&
        memcmp(e->u.method_call.name, "map", 3) == 0 &&
        ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        int sv = rs_find_enum_variant(ed, "Some", 4);
        if (sv < 0) sv = rs_find_enum_variant(ed, "Ok", 2);
        if (sv >= 0 && ed->variants[sv].has_payload) {
            RsTypeKind pty = ed->variants[sv].payload_type;
            int psid = ed->variants[sv].payload_struct_id;
            const RsExpr *fn_e = e->u.method_call.args.items[0];
            if (fn_e && fn_e->kind == RS_EXPR_VAR) {
                const RsFn *ctor = resolve_tuple_struct_ctor_expr(
                    mod, (RsExpr *)fn_e, pty, psid, fn_e->span);
                if (ctor) {
                    e->type = ty;
                    e->struct_id = sid;
                    return;
                }
                for (size_t fi = 0; fi < mod->fn_count; fi++) {
                    RsFn *cf = &mod->fns[fi];
                    if (cf->name_len != fn_e->u.var.len ||
                        memcmp(cf->name, fn_e->u.var.name, cf->name_len) != 0)
                        continue;
                    if (cf->inferred_ret || rs_type_is_unresolved(cf->ret_type)) {
                        cf->ret_type = pty;
                        cf->ret_struct_id = psid;
                    }
                    if (cf->body.tail)
                        contextualize_expr(mod, cf->body.tail, pty, psid);
                    break;
                }
            }
        }
        return;
    }
    if (e->kind == RS_EXPR_VAR && !rs_type_is_unresolved(ty) &&
        ty != RS_TY_VOID) {
        e->type = ty;
        e->struct_id = sid;
        return;
    }
    if (e->kind == RS_EXPR_IF) {
        if (e->u.if_expr.then_blk.tail)
            contextualize_expr(mod, e->u.if_expr.then_blk.tail, ty, sid);
        if (e->u.if_expr.has_else && e->u.if_expr.else_blk.tail)
            contextualize_expr(mod, e->u.if_expr.else_blk.tail, ty, sid);
        return;
    }
    if (e->kind == RS_EXPR_MATCH) {
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
            contextualize_expr(mod, e->u.match_expr.arms[i].body, ty, sid);
        return;
    }
    if (ty == RS_TY_TUPLE && sid >= 0 &&
        (size_t)sid < mod->tuple_count) {
        if (e->kind == RS_EXPR_TUPLE_LIT) {
            const RsTupleDef *td = &mod->tuples[sid];
            for (size_t i = 0; i < e->u.tuple_lit.elems.count && i < td->count; i++)
                contextualize_expr(mod, e->u.tuple_lit.elems.items[i],
                                   td->types[i], td->struct_ids[i]);
        }
        return;
    }
    if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count &&
        e->kind == RS_EXPR_BORROW) {
        const RsPtrDef *pd = &mod->ptrs[sid];
        contextualize_expr(mod, e->u.borrow.expr, pd->elem_type,
                           pd->elem_struct_id);
        return;
    }
    if (ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < mod->struct_count) {
        ensure_opaque_iter_def(mod, sid);
        const RsStructDef *tsd = &mod->structs[sid];
        if (e->kind == RS_EXPR_VEC_LIT && tsd->template_arg_count >= 1 &&
            tsd->name_len >= 3 && memcmp(tsd->name, "Vec", 3) == 0) {
            e->type = ty;
            e->struct_id = sid;
            RsTypeKind ety = tsd->template_args[0];
            int esid = tsd->template_arg_sids[0];
            if (!rs_type_is_unresolved(ety)) {
                if (e->u.vec_lit.is_repeat)
                    contextualize_expr(mod, e->u.vec_lit.repeat_val, ety, esid);
                else
                    for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
                        contextualize_expr(mod, e->u.vec_lit.elems.items[i], ety, esid);
            }
            return;
        }
        const char *tpl_name = tsd->name;
        size_t tpl_len = tsd->name_len;
        if (tsd->is_instance && tsd->template_sid >= 0 &&
            (size_t)tsd->template_sid < mod->struct_count) {
            tpl_name = mod->structs[tsd->template_sid].name;
            tpl_len = mod->structs[tsd->template_sid].name_len;
        }
        if (e->kind == RS_EXPR_PATH && e->u.path.is_call) {
            bool matches_target =
                (e->u.path.type_len == tsd->name_len &&
                 memcmp(e->u.path.type_name, tsd->name, tsd->name_len) == 0) ||
                (e->u.path.type_len == tpl_len &&
                 memcmp(e->u.path.type_name, tpl_name, tpl_len) == 0);
            if (matches_target) {
                e->u.path.type_name = tsd->name;
                e->u.path.type_len = tsd->name_len;
                e->type = RS_TY_STRUCT;
                e->struct_id = sid;
            }
            return;
        }
        if (e->kind == RS_EXPR_STRUCT_LIT &&
            e->u.struct_lit.struct_id != sid) {
            int csid = e->u.struct_lit.struct_id;
            const RsStructDef *csd = (csid >= 0 &&
                                      (size_t)csid < mod->struct_count)
                                         ? &mod->structs[csid] : NULL;
            bool same_template = csd && tsd->is_instance && csd->is_instance &&
                                 tsd->template_sid >= 0 &&
                                 csd->template_sid == tsd->template_sid;
            bool name_matches = csd &&
                                ((csd->name_len == tsd->name_len &&
                                  memcmp(csd->name, tsd->name, tsd->name_len) == 0) ||
                                 (csd->name_len == tpl_len &&
                                  memcmp(csd->name, tpl_name, tpl_len) == 0));
            if (same_template || name_matches) {
                e->u.struct_lit.struct_id = sid;
                e->u.struct_lit.name = tsd->name;
                e->u.struct_lit.name_len = tsd->name_len;
                e->type = RS_TY_STRUCT;
                e->struct_id = sid;
            }
        }
        return;
    }
    if (ty != RS_TY_ENUM || sid < 0 ||
        (size_t)sid >= mod->enum_count)
        return;
    const RsEnumDef *ed = &mod->enums[sid];
    if (e->kind == RS_EXPR_CALL) {
        const char *vn = e->u.call.name;
        size_t vl = e->u.call.name_len;
        bool is_bare = (vl == 4 && memcmp(vn, "Some", 4) == 0) ||
                       (vl == 2 && memcmp(vn, "Ok", 2) == 0) ||
                       (vl == 3 && memcmp(vn, "Err", 3) == 0);
        if (is_bare && rs_find_enum_variant(ed, vn, vl) >= 0) {
            RsExprList args = e->u.call.args;
            e->kind = RS_EXPR_PATH;
            e->u.path.type_name = ed->name;
            e->u.path.type_len = ed->name_len;
            e->u.path.member = vn;
            e->u.path.member_len = vl;
            e->u.path.is_call = true;
            e->u.path.args = args;
            e->type = RS_TY_ENUM;
            e->struct_id = sid;
        }
        return;
    }
    if (e->kind == RS_EXPR_VAR && e->u.var.len == 4 &&
        memcmp(e->u.var.name, "None", 4) == 0 &&
        rs_find_enum_variant(ed, "None", 4) >= 0) {
        e->kind = RS_EXPR_PATH;
        e->u.path.type_name = ed->name;
        e->u.path.type_len = ed->name_len;
        e->u.path.member = "None";
        e->u.path.member_len = 4;
        e->u.path.is_call = false;
        e->type = RS_TY_ENUM;
        e->struct_id = sid;
        return;
    }
    if (e->kind == RS_EXPR_PATH &&
        e->u.path.type_name != ed->name) {
        int vid = rs_find_enum_variant(ed, e->u.path.member,
                                       e->u.path.member_len);
        if (vid >= 0) {
            e->u.path.type_name = ed->name;
            e->u.path.type_len = ed->name_len;
            e->type = RS_TY_ENUM;
            e->struct_id = sid;
            const RsEnumVariant *ev = &ed->variants[vid];
            if (ev->has_payload && e->u.path.is_call) {
                for (size_t i = 0; i < e->u.path.args.count; i++)
                    contextualize_expr(mod, e->u.path.args.items[i],
                                       ev->payload_type, ev->payload_struct_id);
            }
        }
        return;
    }
}

static void check_expr(RsCheckCtx *ctx, RsExpr *e);
static void refine_local_binding_type(RsCheckCtx *ctx, RsExpr *e,
                                      RsTypeKind ty, int sid);
static void refine_local_by_name(RsCheckCtx *ctx, const char *name,
                                 size_t len, RsTypeKind ty, int sid);

static void refine_expr_refs(RsCheckCtx *ctx, RsExpr *e, int binding,
                             RsTypeKind cty, int csid) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_VAR:
        if ((int)e->binding == binding) {
            e->type = cty;
            e->struct_id = csid;
        }
        break;
    case RS_EXPR_UNARY: refine_expr_refs(ctx, e->u.unary.operand, binding, cty, csid); break;
    case RS_EXPR_BINARY:
        refine_expr_refs(ctx, e->u.binary.lhs, binding, cty, csid);
        refine_expr_refs(ctx, e->u.binary.rhs, binding, cty, csid);
        break;
    case RS_EXPR_CAST: refine_expr_refs(ctx, e->u.cast.expr, binding, cty, csid); break;
    case RS_EXPR_BORROW: refine_expr_refs(ctx, e->u.borrow.expr, binding, cty, csid); break;
    case RS_EXPR_TRY: refine_expr_refs(ctx, e->u.try_expr.expr, binding, cty, csid); break;
    case RS_EXPR_AWAIT: refine_expr_refs(ctx, e->u.await_expr.expr, binding, cty, csid); break;
    case RS_EXPR_FIELD: refine_expr_refs(ctx, e->u.field.base, binding, cty, csid); break;
    case RS_EXPR_TUPLE_INDEX: refine_expr_refs(ctx, e->u.tuple_index.base, binding, cty, csid); break;
    case RS_EXPR_INDEX:
        refine_expr_refs(ctx, e->u.index.base, binding, cty, csid);
        refine_expr_refs(ctx, e->u.index.index, binding, cty, csid);
        break;
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            refine_expr_refs(ctx, e->u.tuple_lit.elems.items[i], binding, cty, csid);
        break;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            refine_expr_refs(ctx, e->u.array_lit.elems.items[i], binding, cty, csid);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        refine_expr_refs(ctx, e->u.array_repeat.val, binding, cty, csid);
        break;
    case RS_EXPR_VEC_LIT:
        if (e->u.vec_lit.is_repeat) {
            refine_expr_refs(ctx, e->u.vec_lit.repeat_val, binding, cty, csid);
            refine_expr_refs(ctx, e->u.vec_lit.repeat_count, binding, cty, csid);
        } else {
            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
                refine_expr_refs(ctx, e->u.vec_lit.elems.items[i], binding, cty, csid);
        }
        break;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            refine_expr_refs(ctx, e->u.struct_lit.fields[i].value, binding, cty, csid);
        break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call)
            for (size_t i = 0; i < e->u.path.args.count; i++)
                refine_expr_refs(ctx, e->u.path.args.items[i], binding, cty, csid);
        if (e->u.path.is_struct_lit)
            for (size_t i = 0; i < e->u.path.field_count; i++)
                refine_expr_refs(ctx, e->u.path.fields[i].value, binding, cty, csid);
        break;
    case RS_EXPR_CALL:
        if (e->u.call.callee_expr)
            refine_expr_refs(ctx, e->u.call.callee_expr, binding, cty, csid);
        for (size_t i = 0; i < e->u.call.args.count; i++)
            refine_expr_refs(ctx, e->u.call.args.items[i], binding, cty, csid);
        break;
    case RS_EXPR_METHOD_CALL: {
        refine_expr_refs(ctx, e->u.method_call.receiver, binding, cty, csid);
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            refine_expr_refs(ctx, e->u.method_call.args.items[i], binding, cty, csid);
        if (cty == RS_TY_STRUCT && csid >= 0 &&
            (size_t)csid < ctx->mod->struct_count &&
            e->u.method_call.receiver &&
            e->u.method_call.receiver->kind == RS_EXPR_VAR &&
            (int)e->u.method_call.receiver->binding == binding &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "push", 4) == 0 &&
            e->u.method_call.args.count == 1) {
            const RsStructDef *cd = &ctx->mod->structs[csid];
            if (cd->template_arg_count >= 1) {
                RsTypeKind ety = cd->template_args[0];
                int esid = cd->template_arg_sids[0];
                RsExpr *arg = e->u.method_call.args.items[0];
                if (arg->kind == RS_EXPR_STRUCT_LIT &&
                    arg->struct_id != esid) {
                    contextualize_expr(ctx->mod, arg, ety, esid);
                    check_expr(ctx, arg);
                }
            }
        }
        break;
    }
    case RS_EXPR_IF:
        refine_expr_refs(ctx, e->u.if_expr.cond, binding, cty, csid);
        break;
    case RS_EXPR_RANGE:
        refine_expr_refs(ctx, e->u.range_expr.lo, binding, cty, csid);
        refine_expr_refs(ctx, e->u.range_expr.hi, binding, cty, csid);
        break;
    default: break;
    }
}

static void refine_block_refs(RsCheckCtx *ctx, const RsBlock *blk,
                              int binding, RsTypeKind cty, int csid) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        const RsStmt *st = blk->items[i];
        if (!st) continue;
        switch (st->kind) {
        case RS_STMT_LET: refine_expr_refs(ctx, st->u.let_s.init, binding, cty, csid); break;
        case RS_STMT_EXPR: refine_expr_refs(ctx, st->u.expr, binding, cty, csid); break;
        case RS_STMT_RETURN: refine_expr_refs(ctx, st->u.ret_expr, binding, cty, csid); break;
        case RS_STMT_ASSIGN: refine_expr_refs(ctx, st->u.assign_s.value, binding, cty, csid); break;
        default: break;
        }
    }
    refine_expr_refs(ctx, blk->tail, binding, cty, csid);
}

static void refine_init_expr_type(RsCheckCtx *ctx, RsExpr *init,
                                  RsTypeKind ty, int sid) {
    if (!init) return;
    if (init->kind == RS_EXPR_METHOD_CALL &&
        init->u.method_call.args.count == 0 &&
        init->u.method_call.name_len == 16 &&
        memcmp(init->u.method_call.name, "into_boxed_slice", 16) == 0 &&
        ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < ctx->mod->struct_count) {
        const RsStructDef *bsd = &ctx->mod->structs[sid];
        if (bsd->template_arg_count >= 1) {
            RsTypeKind ity = bsd->template_args[0];
            int isid = bsd->template_arg_sids[0];
            if (ity == RS_TY_SLICE && isid >= 0 &&
                (size_t)isid < ctx->mod->slice_count) {
                RsTypeKind elem = ctx->mod->slices[isid].elem_type;
                int esid = ctx->mod->slices[isid].elem_struct_id;
                int vec_tpl = rs_find_struct(ctx->mod, "Vec", 3);
                if (vec_tpl >= 0 &&
                    ctx->mod->structs[vec_tpl].type_param_count == 1) {
                    int vinst = rs_instantiate_generic_struct(ctx->mod, vec_tpl,
                                                              elem, esid,
                                                              init->span);
                    if (vinst >= 0) {
                        RsExpr *recv = init->u.method_call.receiver;
                        init->type = ty;
                        init->struct_id = sid;
                        recv->type = RS_TY_STRUCT;
                        recv->struct_id = vinst;
                        recv->elem_type = elem;
                        recv->elem_struct_id = esid;
                        if (recv->kind == RS_EXPR_VEC_LIT) {
                            contextualize_expr(ctx->mod, recv, RS_TY_STRUCT, vinst);
                            if (recv->u.vec_lit.is_repeat)
                                contextualize_expr(ctx->mod,
                                    recv->u.vec_lit.repeat_val, elem, esid);
                            else
                                for (size_t i = 0; i < recv->u.vec_lit.elems.count; i++)
                                    contextualize_expr(ctx->mod,
                                        recv->u.vec_lit.elems.items[i], elem, esid);
                        }
                        return;
                    }
                }
            }
        }
    }
    contextualize_expr(ctx->mod, init, ty, sid);
}

static void refine_local_by_name(RsCheckCtx *ctx, const char *name,
                                 size_t len, RsTypeKind ty, int sid) {
    if (!ctx->fn) return;
    for (size_t i = ctx->sym_count; i > 0; i--) {
        RsSym *sym = &ctx->syms[i - 1];
        if (sym->len == len && memcmp(sym->name, name, len) == 0) {
            int binding = (int)(i - 1);
            sym->type = ty;
            sym->struct_id = sid;
            if (sym->decl && sym->decl->kind == RS_STMT_LET) {
                sym->decl->u.let_s.type = ty;
                sym->decl->u.let_s.struct_id = sid;
                RsExpr *init = sym->decl->u.let_s.init;
                if (init && init->kind == RS_EXPR_STRUCT_LIT &&
                    ty == RS_TY_STRUCT && sid >= 0 &&
                    (size_t)sid < ctx->mod->struct_count) {
                    init->type = ty;
                    init->struct_id = sid;
                    init->u.struct_lit.struct_id = sid;
                    init->u.struct_lit.name = ctx->mod->structs[sid].name;
                    init->u.struct_lit.name_len = ctx->mod->structs[sid].name_len;
                } else {
                    refine_init_expr_type(ctx, init, ty, sid);
                }
            }
            refine_block_refs(ctx, &ctx->fn->body, binding, ty, sid);
            return;
        }
    }
}

/* True when a type's metadata still contains an inference variable or an
 * unresolved aggregate id anywhere in its generic arguments. */
static bool type_meta_has_unresolved(const RsModule *mod, RsTypeKind ty,
                                     int sid, int depth) {
    if (depth > 8) return false;
    if (rs_type_is_unresolved(ty)) return true;
    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        if (!sd->is_instance && sd->type_param_count > 0) return true;
        for (size_t k = 0; k < sd->template_arg_count && k < 8; k++)
            if (type_meta_has_unresolved(mod, sd->template_args[k],
                                         sd->template_arg_sids[k], depth + 1))
                return true;
    } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        if (!ed->is_instance && ed->type_param_count > 0) return true;
        for (size_t k = 0; k < ed->template_arg_count && k < 8; k++)
            if (type_meta_has_unresolved(mod, ed->template_args[k],
                                         ed->template_arg_sids[k], depth + 1))
                return true;
    } else if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count) {
        return type_meta_has_unresolved(mod, mod->ptrs[sid].elem_type,
                                        mod->ptrs[sid].elem_struct_id, depth + 1);
    } else if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count) {
        return type_meta_has_unresolved(mod, mod->slices[sid].elem_type,
                                        mod->slices[sid].elem_struct_id, depth + 1);
    } else if (ty == RS_TY_TUPLE && sid >= 0 && (size_t)sid < mod->tuple_count) {
        const RsTupleDef *td = &mod->tuples[sid];
        for (size_t k = 0; k < td->count && k < RS_MAX_TUPLE; k++)
            if (type_meta_has_unresolved(mod, td->types[k], td->struct_ids[k],
                                         depth + 1))
                return true;
    }
    return false;
}

static int intern_fn_ptr_type(RsModule *mod, const RsFn *fn) {
    RsTypeKind args[8];
    int sids[8];
    size_t ac = 0;
    for (size_t i = 0; i < fn->param_count && ac < 8; i++) {
        args[ac] = fn->params[i].type;
        sids[ac] = fn->params[i].struct_id;
        ac++;
    }
    return rs_intern_fn_ptr(mod, args, sids, ac, fn->ret_type, fn->ret_struct_id);
}

static const RsFn *ensure_tuple_struct_ctor_fn(RsModule *mod, int sid,
                                                RsSpan span) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return NULL;
    const RsStructDef *sd = &mod->structs[sid];
    if (sd->field_count == 0 || sd->field_count > 8 || !sd->fields ||
        sd->fields[0].name_len == 0 || sd->fields[0].name[0] != '_')
        return NULL;
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsStructField *sf = &sd->fields[i];
        if (sf->type_param || sf->elem_type_param || sf->array_len_param)
            return NULL;
        if (rs_type_is_unresolved(sf->type)) return NULL;
        if (sf->type == RS_TY_ARRAY && rs_type_is_unresolved(sf->elem_type))
            return NULL;
    }
    char cname[64];
    int cn = snprintf(cname, sizeof(cname), "__cf_ctor_%d", sid);
    if (cn <= 0 || (size_t)cn >= sizeof(cname)) return NULL;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].name_len == (size_t)cn &&
            memcmp(mod->fns[i].name, cname, (size_t)cn) == 0)
            return &mod->fns[i];
    }
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)cn + 1);
    memcpy(nm, cname, (size_t)cn + 1);
    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    fn.name = nm;
    fn.name_len = (size_t)cn;
    fn.param_count = sd->field_count;
    fn.params = (RsParam *)rs_alloc(&mod->arena,
                                    sd->field_count * sizeof(RsParam));
    RsExpr *lit = rs_new_expr(&mod->arena, RS_EXPR_STRUCT_LIT, span);
    lit->type = RS_TY_STRUCT;
    lit->struct_id = sid;
    lit->u.struct_lit.name = sd->name;
    lit->u.struct_lit.name_len = sd->name_len;
    lit->u.struct_lit.struct_id = sid;
    lit->u.struct_lit.field_count = sd->field_count;
    lit->u.struct_lit.fields = (RsFieldInit *)rs_alloc(
        &mod->arena, sd->field_count * sizeof(RsFieldInit));
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsStructField *sf = &sd->fields[i];
        char pn[32];
        int pl = snprintf(pn, sizeof(pn), "__cf_cp%zu", i);
        char *pname = (char *)rs_alloc(&mod->arena, (size_t)pl + 1);
        memcpy(pname, pn, (size_t)pl + 1);
        fn.params[i] = (RsParam){
            .name = pname,
            .name_len = (size_t)pl,
            .type = sf->type,
            .struct_id = sf->struct_id,
            .elem_type = sf->elem_type,
            .elem_struct_id = sf->elem_struct_id,
            .array_len = sf->array_len,
            .array_inner_len = sf->array_inner_len,
            .span = span
        };
        RsExpr *pv = rs_new_expr(&mod->arena, RS_EXPR_VAR, span);
        pv->u.var.name = pname;
        pv->u.var.len = (size_t)pl;
        pv->struct_id = -1;
        lit->u.struct_lit.fields[i] = (RsFieldInit){
            .name = sf->name,
            .name_len = sf->name_len,
            .value = pv,
            .span = span,
            .index = (unsigned)i
        };
    }
    fn.ret_type = RS_TY_STRUCT;
    fn.ret_struct_id = sid;
    fn.span = span;
    fn.module_id = s_ctor_module_id;
    fn.source_path = s_ctor_source_path;
    fn.source = s_ctor_source;
    fn.body.tail = lit;
    if (mod->fn_count == mod->fn_cap) {
        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;
        mod->fns = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));
        mod->fn_cap = ncap;
    }
    mod->fns[mod->fn_count] = fn;
    return &mod->fns[mod->fn_count++];
}

static const RsFn *resolve_tuple_struct_ctor_expr(RsModule *mod, RsExpr *fn_e,
                                                  RsTypeKind expected_ty,
                                                  int expected_sid,
                                                  RsSpan span) {
    if (!fn_e || fn_e->kind != RS_EXPR_VAR) return NULL;
    int sid = rs_find_struct(mod, fn_e->u.var.name, fn_e->u.var.len);
    if (sid < 0) return NULL;
    const RsStructDef *sd = &mod->structs[sid];
    if (sd->field_count == 0 || !sd->fields ||
        sd->fields[0].name_len == 0 || sd->fields[0].name[0] != '_')
        return NULL;
    int target = sid;
    if (expected_ty == RS_TY_STRUCT && expected_sid >= 0 &&
        (size_t)expected_sid < mod->struct_count) {
        const RsStructDef *tsd = &mod->structs[expected_sid];
        if (expected_sid == sid || tsd->template_sid == sid)
            target = expected_sid;
    }
    const RsFn *cf = ensure_tuple_struct_ctor_fn(mod, target, span);
    if (!cf && target != sid)
        cf = ensure_tuple_struct_ctor_fn(mod, sid, span);
    if (!cf) return NULL;
    fn_e->u.var.name = cf->name;
    fn_e->u.var.len = cf->name_len;
    fn_e->struct_id = -1;
    return cf;
}

static bool check_simd_intrinsic(RsCheckCtx *ctx, RsExpr *e) {
    const char *n = e->u.call.name;
    size_t nl = e->u.call.name_len;
    const char *ret = NULL;
    RsTypeKind rk = RS_TY_STRUCT;
    size_t argc = 0;
    if (nl == 10 && !memcmp(n, "vdupq_n_u8", 10)) { ret = "uint8x16_t"; argc = 1; }
    else if (nl == 8 && !memcmp(n, "vld1q_u8", 8)) { ret = "uint8x16_t"; argc = 1; }
    else if (nl == 20 && !memcmp(n, "vreinterpretq_u16_u8", 20)) { ret = "uint16x8_t"; argc = 1; }
    else if (nl == 11 && !memcmp(n, "vshrn_n_u16", 11)) { ret = "uint8x8_t"; argc = 2; }
    else if (nl == 19 && !memcmp(n, "vreinterpret_u64_u8", 19)) { ret = "uint64x1_t"; argc = 1; }
    else if (nl == 13 && !memcmp(n, "vget_lane_u64", 13)) { rk = RS_TY_U64; argc = 2; }
    else if (nl == 10 && !memcmp(n, "vrev16q_u8", 10)) { ret = "uint8x16_t"; argc = 1; }
    else if (nl == 8 && !memcmp(n, "vceqq_u8", 8)) { ret = "uint8x16_t"; argc = 2; }
    else if (nl == 8 && !memcmp(n, "vandq_u8", 8)) { ret = "uint8x16_t"; argc = 2; }
    else if (nl == 8 && !memcmp(n, "vorrq_u8", 8)) { ret = "uint8x16_t"; argc = 2; }
    else if (nl == 9 && !memcmp(n, "vpmaxq_u8", 9)) { ret = "uint8x16_t"; argc = 2; }
    else if (nl == 20 && !memcmp(n, "vreinterpretq_u64_u8", 20)) { ret = "uint64x2_t"; argc = 1; }
    else if (nl == 14 && !memcmp(n, "vgetq_lane_u64", 14)) { rk = RS_TY_U64; argc = 2; }
    else if (nl == 10 && !memcmp(n, "vshrq_n_u8", 10)) { ret = "uint8x16_t"; argc = 2; }
    else if (nl == 8 && !memcmp(n, "vextq_u8", 8)) { ret = "uint8x16_t"; argc = 3; }
    else if (nl == 10 && !memcmp(n, "vqtbl1q_u8", 10)) { ret = "uint8x16_t"; argc = 2; }
    else return false;
    RS_SHIM(RS_SHIM_CHECK_CORE_SIMD_INTRINSICS, e->span);
    for (size_t i = 0; i < e->u.call.args.count; i++)
        check_expr(ctx, e->u.call.args.items[i]);
    if (e->u.call.args.count != argc)
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "intrinsic '%.*s' expects %zu argument(s), got %zu",
                               (int)nl, n, argc, e->u.call.args.count);
    if (rk == RS_TY_STRUCT) {
        int sid = rs_intern_core_simd_type(ctx->mod, ret, strlen(ret));
        e->type = RS_TY_STRUCT;
        e->struct_id = sid;
    } else {
        e->type = rk;
        e->struct_id = -1;
    }
    return true;
}

static void contextualize_arg(RsCheckCtx *ctx, RsExpr *e,
                              RsTypeKind ty, int sid) {
    if (!e) return;
    if (e->kind == RS_EXPR_BORROW) {
        RsTypeKind ity = ty;
        int isid = sid;
        if (ity == RS_TY_PTR && isid >= 0 &&
            (size_t)isid < ctx->mod->ptr_count) {
            ity = ctx->mod->ptrs[isid].elem_type;
            isid = ctx->mod->ptrs[isid].elem_struct_id;
        }
        if (ity == RS_TY_SLICE && isid >= 0 &&
            (size_t)isid < ctx->mod->slice_count) {
            RsTypeKind ety = ctx->mod->slices[isid].elem_type;
            int esid = ctx->mod->slices[isid].elem_struct_id;
            RsExpr *inner = e->u.borrow.expr;
            if (inner && inner->kind == RS_EXPR_VAR) {
                const RsSym *bs = find_sym(ctx, inner->u.var.name, inner->u.var.len);
                if (bs && bs->type == RS_TY_ARRAY && bs->decl &&
                    bs->decl->kind == RS_STMT_LET) {
                    RsSym *bms = (RsSym *)bs;
                    RsExpr *binit = bms->decl->u.let_s.init;
                    bms->elem_type = ety;
                    bms->elem_struct_id = esid;
                    bms->decl->u.let_s.elem_type = ety;
                    bms->decl->u.let_s.elem_struct_id = esid;
                    if (binit) {
                        binit->elem_type = ety;
                        binit->elem_struct_id = esid;
                        if (binit->kind == RS_EXPR_ARRAY_REPEAT)
                            contextualize_expr(ctx->mod,
                                binit->u.array_repeat.val, ety, esid);
                        else if (binit->kind == RS_EXPR_ARRAY_LIT)
                            for (size_t i = 0; i < binit->u.array_lit.elems.count; i++)
                                contextualize_expr(ctx->mod,
                                    binit->u.array_lit.elems.items[i], ety, esid);
                    }
                }
            }
        }
    }
    if (e->kind == RS_EXPR_VAR) {
        if (rs_type_is_unresolved(ty) || ty == RS_TY_VOID) return;
        if (ty == RS_TY_ENUM && sid >= 0 &&
            (size_t)sid < ctx->mod->enum_count &&
            e->u.var.len == 4 &&
            memcmp(e->u.var.name, "None", 4) == 0) {
            const RsEnumDef *ed = &ctx->mod->enums[sid];
            int vid = rs_find_enum_variant(ed, "None", 4);
            if (vid >= 0) {
                RsSpan sp = e->span;
                e->kind = RS_EXPR_PATH;
                e->u.path.type_name = ed->name;
                e->u.path.type_len = ed->name_len;
                e->u.path.member = "None";
                e->u.path.member_len = 4;
                e->u.path.is_call = false;
                e->type = RS_TY_ENUM;
                e->struct_id = sid;
                e->span = sp;
                return;
            }
        }
        const RsSym *cs = find_sym(ctx, e->u.var.name, e->u.var.len);
        if (!cs) return;
        if (cs->type == RS_TY_STRUCT && ty == RS_TY_STRUCT &&
            cs->struct_id >= 0 && sid >= 0 &&
            (size_t)cs->struct_id < ctx->mod->struct_count &&
            (size_t)sid < ctx->mod->struct_count) {
            const RsStructDef *csd = &ctx->mod->structs[cs->struct_id];
            const RsStructDef *tsd = &ctx->mod->structs[sid];
            if (type_name_starts_with_ident(csd->name, csd->name_len, "Vec") &&
                type_name_starts_with_ident(tsd->name, tsd->name_len, "Vec")) {
                RsSym *sym = (RsSym *)cs;
                RsExpr *init = (sym->decl && sym->decl->kind == RS_STMT_LET)
                                   ? sym->decl->u.let_s.init : NULL;
                if (init && init->kind == RS_EXPR_VEC_LIT) {
                    sym->type = ty;
                    sym->struct_id = sid;
                    sym->decl->u.let_s.type = ty;
                    sym->decl->u.let_s.struct_id = sid;
                    init->type = ty;
                    init->struct_id = sid;
                    e->type = ty;
                    e->struct_id = sid;
                    return;
                }
            }
        }
        if (!rs_type_is_unresolved(cs->type)) {
            bool sym_tpl_opt = cs->type == RS_TY_ENUM && cs->struct_id >= 0 &&
                (size_t)cs->struct_id < ctx->mod->enum_count &&
                ((ctx->mod->enums[cs->struct_id].name_len == 6 &&
                  (memcmp(ctx->mod->enums[cs->struct_id].name, "Option", 6) == 0 ||
                   memcmp(ctx->mod->enums[cs->struct_id].name, "Result", 6) == 0)));
            bool want_inst = ty == RS_TY_ENUM && sid >= 0 &&
                (size_t)sid < ctx->mod->enum_count &&
                ctx->mod->enums[sid].name_len > 8 &&
                memcmp(ctx->mod->enums[sid].name,
                       ctx->mod->enums[cs->struct_id].name, 6) == 0 &&
                ctx->mod->enums[sid].name[6] == '_' &&
                ctx->mod->enums[sid].name[7] == '_';
            if (!sym_tpl_opt || !want_inst) return;
            int binding = (int)(cs - ctx->syms);
            RsSym *sym = (RsSym *)cs;
            sym->type = ty;
            sym->struct_id = sid;
            if (sym->decl && sym->decl->kind == RS_STMT_LET) {
                sym->decl->u.let_s.type = ty;
                sym->decl->u.let_s.struct_id = sid;
                RsExpr *init = sym->decl->u.let_s.init;
                contextualize_expr(ctx->mod, init, ty, sid);
                if (init && init->kind == RS_EXPR_TUPLE_INDEX &&
                    init->u.tuple_index.base &&
                    init->u.tuple_index.base->kind == RS_EXPR_VAR) {
                    RsExpr *basev = init->u.tuple_index.base;
                    const RsSym *bs = find_sym(ctx, basev->u.var.name,
                                               basev->u.var.len);
                    size_t idx = init->u.tuple_index.index;
                    if (bs && bs->type == RS_TY_TUPLE && bs->struct_id >= 0 &&
                        (size_t)bs->struct_id < ctx->mod->tuple_count &&
                        idx < ctx->mod->tuples[bs->struct_id].count) {
                        const RsTupleDef *td = &ctx->mod->tuples[bs->struct_id];
                        RsTypeKind nt[RS_MAX_TUPLE];
                        int ns[RS_MAX_TUPLE];
                        RsTypeKind net[RS_MAX_TUPLE];
                        int nes[RS_MAX_TUPLE];
                        size_t nal[RS_MAX_TUPLE], nai[RS_MAX_TUPLE];
                        for (size_t ti = 0; ti < td->count; ti++) {
                            nt[ti] = td->types[ti];
                            ns[ti] = td->struct_ids[ti];
                            net[ti] = td->elem_types[ti];
                            nes[ti] = td->elem_struct_ids[ti];
                            nal[ti] = td->array_lens[ti];
                            nai[ti] = td->array_inner_lens[ti];
                        }
                        nt[idx] = ty;
                        ns[idx] = sid;
                        net[idx] = RS_TY_INFER;
                        nes[idx] = -1;
                        nal[idx] = 0;
                        nai[idx] = 0;
                        int new_tid = rs_intern_tuple_ex(ctx->mod, nt, ns,
                                                         net, nes, nal, nai,
                                                         td->count);
                        RsSym *bsym = (RsSym *)bs;
                        bsym->type = RS_TY_TUPLE;
                        bsym->struct_id = new_tid;
                        basev->type = RS_TY_TUPLE;
                        basev->struct_id = new_tid;
                        if (bsym->decl && bsym->decl->kind == RS_STMT_LET) {
                            bsym->decl->u.let_s.type = RS_TY_TUPLE;
                            bsym->decl->u.let_s.struct_id = new_tid;
                            RsExpr *binit = bsym->decl->u.let_s.init;
                            if (binit) {
                                binit->type = RS_TY_TUPLE;
                                binit->struct_id = new_tid;
                                if (binit->kind == RS_EXPR_TUPLE_LIT &&
                                    idx < binit->u.tuple_lit.elems.count)
                                    contextualize_expr(ctx->mod,
                                        binit->u.tuple_lit.elems.items[idx],
                                        ty, sid);
                            }
                        }
                    }
                }
                init->type = ty;
                init->struct_id = sid;
            }
            e->type = ty;
            e->struct_id = sid;
            if (ctx->fn)
                refine_block_refs(ctx, &ctx->fn->body, binding, ty, sid);
            return;
        }
        RsSym *sym = (RsSym *)cs;
        sym->type = ty;
        sym->struct_id = sid;
        if (ctx->fn && ctx->fn->name_len >= 12 &&
            memcmp(ctx->fn->name, "_rs_closure_", 12) == 0) {
            RsFn *fn = (RsFn *)ctx->fn;
            for (size_t i = 0; i < fn->param_count; i++) {
                if (fn->params[i].name_len == e->u.var.len &&
                    memcmp(fn->params[i].name, e->u.var.name,
                           e->u.var.len) == 0 &&
                    rs_type_is_unresolved(fn->params[i].type)) {
                    fn->params[i].type = ty;
                    fn->params[i].struct_id = sid;
                }
            }
        }
        return;
    }
    contextualize_expr(ctx->mod, e, ty, sid);
}

static bool check_expr_is_mut_place(RsCheckCtx *ctx, const RsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_VAR: {
        const RsSym *sym = find_sym(ctx, e->u.var.name, e->u.var.len);
        if (!sym) return false;
        if (sym->is_mut) return true;
        return sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
               (size_t)sym->struct_id < ctx->mod->ptr_count &&
               ctx->mod->ptrs[sym->struct_id].is_mut;
    }
    case RS_EXPR_FIELD:
        return (e->u.field.base->type == RS_TY_PTR &&
                e->u.field.base->struct_id >= 0 &&
                (size_t)e->u.field.base->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[e->u.field.base->struct_id].is_mut) ||
               check_expr_is_mut_place(ctx, e->u.field.base);
    case RS_EXPR_TUPLE_INDEX:
        return check_expr_is_mut_place(ctx, e->u.tuple_index.base);
    case RS_EXPR_INDEX:
        return (e->u.index.base->type == RS_TY_PTR &&
                e->u.index.base->struct_id >= 0 &&
                (size_t)e->u.index.base->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[e->u.index.base->struct_id].is_mut) ||
               check_expr_is_mut_place(ctx, e->u.index.base);
    case RS_EXPR_BORROW:
        return e->u.borrow.is_mut;
    case RS_EXPR_UNARY:
        if (e->u.unary.op == RS_UN_DEREF) {
            const RsExpr *base = e->u.unary.operand;
            if (base && base->type == RS_TY_PTR && base->struct_id >= 0 &&
                (size_t)base->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[base->struct_id].is_mut)
                return true;
        }
        return check_expr_is_mut_place(ctx, e->u.unary.operand);
    case RS_EXPR_METHOD_CALL: {
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        if ((ml >= 4 && memcmp(mn + ml - 4, "_mut", 4) == 0) ||
            (ml == 4 && memcmp(mn, "lock", 4) == 0) ||
            (ml == 8 && memcmp(mn, "try_lock", 8) == 0) ||
            (ml == 7 && memcmp(mn, "get_mut", 7) == 0) ||
            (ml == 6 && memcmp(mn, "as_mut", 6) == 0) ||
            (ml == 10 && memcmp(mn, "as_pin_mut", 10) == 0) ||
            (ml == 7 && memcmp(mn, "project", 7) == 0))
            return true;
        if (e->u.method_call.recv_is_ref)
            return check_expr_is_mut_place(ctx, e->u.method_call.receiver);
        return false;
    }
    default:
        return false;
    }
}
static void check_pattern_value_mut(RsCheckCtx *ctx, RsTypeKind ty, int sid,
                                    RsExpr *pat, bool bind_mut);

static void push_pattern_binding(RsCheckCtx *ctx, const char *name, size_t len,
                                 bool is_mut, bool is_ref, RsTypeKind ty, int sid,
                                 RsSpan span) {
    if (is_ref) {
        int pid = rs_intern_ptr(ctx->mod, ty, sid, is_mut);
        push_sym_full(ctx, name, len, is_mut, RS_TY_PTR, pid, ty, sid, 0, span);
    } else {
        push_sym(ctx, name, len, is_mut, ty, sid, span);
    }
}

static void check_struct_pattern_fields(RsCheckCtx *ctx, int sid,
                                        RsFieldInit *fields, size_t count,
                                        RsSpan span, bool bind_mut) {
    if (sid < 0 || (size_t)sid >= ctx->mod->struct_count) {
        cf_micro_diag_error_at(span.line, span.col, "invalid struct pattern");
        return;
    }
    const RsStructDef *psd = &ctx->mod->structs[sid];
    for (size_t fi = 0; fi < count; fi++) {
        RsFieldInit *pf = &fields[fi];
        int fid = find_field(ctx->mod, sid, pf->name, pf->name_len);
        if (fid < 0)
            cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                   "struct '%.*s' has no field '%.*s'",
                                   (int)psd->name_len, psd->name,
                                   (int)pf->name_len, pf->name);
        pf->index = (unsigned)fid;
        const RsStructField *sf = &psd->fields[fid];
        RsExpr *pv = pf->value;
        if (pv && pv->kind == RS_EXPR_VAR && sf->type == RS_TY_ARRAY) {
            if (!(pv->u.var.len == 1 && pv->u.var.name[0] == '_')) {
                push_sym_full(ctx, pv->u.var.name, pv->u.var.len,
                              bind_mut || pv->binding_mut,
                              sf->type, sf->struct_id,
                              sf->elem_type, sf->elem_struct_id,
                              sf->array_len, pv->span);
                ctx->syms[ctx->sym_count - 1].array_inner_len =
                    sf->array_inner_len;
            }
            continue;
        }
        check_pattern_value_mut(ctx, sf->type, sf->struct_id, pv, bind_mut);
    }
}

static void check_pattern_value_mut(RsCheckCtx *ctx, RsTypeKind ty, int sid,
                                    RsExpr *pat, bool bind_mut) {
    if (!pat) return;
    if (pat->kind != RS_EXPR_VAR && pat->kind != RS_EXPR_AT_PATTERN &&
        ty == RS_TY_PTR && sid >= 0 && (size_t)sid < ctx->mod->ptr_count) {
        const RsPtrDef *pd = &ctx->mod->ptrs[sid];
        if (pd->elem_type == RS_TY_ENUM || pd->elem_type == RS_TY_STRUCT) {
            ty = pd->elem_type;
            sid = pd->elem_struct_id;
        }
    }
    if (pat->kind == RS_EXPR_BORROW) {
        check_pattern_value_mut(ctx, ty, sid, pat->u.borrow.expr, bind_mut);
        return;
    }
    if (pat->kind == RS_EXPR_BINARY &&
        pat->u.binary.op == RS_BIN_BITOR) {
        check_pattern_value_mut(ctx, ty, sid, pat->u.binary.lhs, bind_mut);
        check_pattern_value_mut(ctx, ty, sid, pat->u.binary.rhs, bind_mut);
        return;
    }
    if (pat->kind == RS_EXPR_AT_PATTERN) {
        const char *nm = pat->u.at_pattern.name;
        size_t nl = pat->u.at_pattern.name_len;
        if (!(nl == 1 && nm[0] == '_'))
            push_sym(ctx, nm, nl, bind_mut || pat->u.at_pattern.is_mut,
                     ty, sid, pat->span);
        check_pattern_value_mut(ctx, ty, sid, pat->u.at_pattern.subpat,
                                bind_mut || pat->u.at_pattern.is_mut);
        return;
    }
    if (pat->kind == RS_EXPR_VAR) {
        if (!(pat->u.var.len == 1 && pat->u.var.name[0] == '_'))
            push_pattern_binding(ctx, pat->u.var.name, pat->u.var.len,
                                 bind_mut || pat->binding_mut,
                                 pat->binding_ref, ty, sid, pat->span);
        return;
    }
    if (pat->kind == RS_EXPR_STRUCT_LIT && ty == RS_TY_STRUCT) {
        check_struct_pattern_fields(ctx, sid, pat->u.struct_lit.fields,
                                    pat->u.struct_lit.field_count, pat->span, bind_mut);
        return;
    }
    if (pat->kind == RS_EXPR_STRUCT_LIT) {
        RS_SHIM(RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK, pat->span);
        for (size_t i = 0; i < pat->u.struct_lit.field_count; i++)
            check_pattern_value_mut(ctx, RS_TY_INFER, -1,
                                    pat->u.struct_lit.fields[i].value, bind_mut);
        return;
    }
    if (pat->kind == RS_EXPR_CALL) {
        const char *mname = pat->u.call.name;
        size_t mlen = pat->u.call.name_len;
        RsExprList args = pat->u.call.args;
        RsSpan sp = pat->span;
        if (!(ty == RS_TY_ENUM && sid >= 0 &&
              (size_t)sid < ctx->mod->enum_count)) {
            if (mlen == 4 && memcmp(mname, "Some", 4) == 0) {
                int oid = rs_find_enum(ctx->mod, "Option", 6);
                if (oid >= 0) { ty = RS_TY_ENUM; sid = oid; }
            } else if (mlen == 2 && memcmp(mname, "Ok", 2) == 0) {
                int rid = rs_find_enum(ctx->mod, "Result", 6);
                if (rid >= 0) { ty = RS_TY_ENUM; sid = rid; }
            } else if (mlen == 3 && memcmp(mname, "Err", 3) == 0) {
                int rid = rs_find_enum(ctx->mod, "Result", 6);
                if (rid >= 0) { ty = RS_TY_ENUM; sid = rid; }
            }
        }
        pat->kind = RS_EXPR_PATH;
        pat->u.path.type_name = (ty == RS_TY_ENUM && sid >= 0 &&
                                 (size_t)sid < ctx->mod->enum_count)
                                    ? ctx->mod->enums[sid].name : "";
        pat->u.path.type_len = (ty == RS_TY_ENUM && sid >= 0 &&
                                (size_t)sid < ctx->mod->enum_count)
                                   ? ctx->mod->enums[sid].name_len : 0;
        pat->u.path.member = mname;
        pat->u.path.member_len = mlen;
        pat->u.path.args = args;
        pat->u.path.is_call = true;
        pat->u.path.is_struct_lit = false;
        pat->u.path.fields = NULL;
        pat->u.path.field_count = 0;
        pat->span = sp;
    }
    if (ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < ctx->mod->struct_count &&
        (pat->kind == RS_EXPR_PATH || pat->kind == RS_EXPR_CALL)) {
        const RsStructDef *psd = &ctx->mod->structs[sid];
        if (pat->kind == RS_EXPR_CALL) {
            const char *mname = pat->u.call.name;
            size_t mlen = pat->u.call.name_len;
            RsExprList args = pat->u.call.args;
            RsSpan sp = pat->span;
            pat->kind = RS_EXPR_PATH;
            pat->u.path.type_name = psd->name;
            pat->u.path.type_len = psd->name_len;
            pat->u.path.member = mname;
            pat->u.path.member_len = mlen;
            pat->u.path.args = args;
            pat->u.path.is_call = true;
            pat->u.path.is_struct_lit = false;
            pat->u.path.fields = NULL;
            pat->u.path.field_count = 0;
            pat->span = sp;
        }
        if (pat->kind == RS_EXPR_PATH && pat->u.path.is_struct_lit) {
            pat->u.path.type_name = psd->name;
            pat->u.path.type_len = psd->name_len;
            pat->type = RS_TY_STRUCT;
            pat->struct_id = sid;
            check_struct_pattern_fields(ctx, sid, pat->u.path.fields,
                                        pat->u.path.field_count, pat->span, bind_mut);
            return;
        }
        bool tuple_struct_pat = pat->kind == RS_EXPR_PATH &&
            pat->u.path.is_call &&
            (pat->u.path.member_len == psd->name_len &&
             memcmp(pat->u.path.member, psd->name, psd->name_len) == 0);
        if (tuple_struct_pat) {
            pat->u.path.type_name = psd->name;
            pat->u.path.type_len = psd->name_len;
            pat->type = RS_TY_STRUCT;
            pat->struct_id = sid;
            for (size_t ai = 0; ai < pat->u.path.args.count &&
                                 ai < psd->field_count; ai++) {
                RsExpr *el = pat->u.path.args.items[ai];
                const RsStructField *sf = &psd->fields[ai];
                if (el->kind == RS_EXPR_VAR) {
                    if (!(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                        push_sym_full(ctx, el->u.var.name, el->u.var.len,
                                      bind_mut || el->binding_mut,
                                      sf->type, sf->struct_id,
                                      sf->elem_type, sf->elem_struct_id,
                                      sf->array_len, el->span);
                        ctx->syms[ctx->sym_count - 1].array_inner_len =
                            sf->array_inner_len;
                    }
                } else {
                    check_pattern_value_mut(ctx, sf->type, sf->struct_id,
                                            el, bind_mut);
                }
            }
            return;
        }
    }
    if (pat->kind == RS_EXPR_PATH &&
        !(ty == RS_TY_ENUM && sid >= 0 &&
          (size_t)sid < ctx->mod->enum_count)) {
        int eid = -1;
        if (pat->u.path.type_len > 0)
            eid = rs_find_enum(ctx->mod, pat->u.path.type_name,
                               pat->u.path.type_len);
        if (eid < 0) {
            int found = -1;
            for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                if (rs_find_enum_variant(&ctx->mod->enums[ei],
                                         pat->u.path.member,
                                         pat->u.path.member_len) >= 0) {
                    if (found >= 0) { found = -2; break; }
                    found = (int)ei;
                }
            }
            if (found >= 0) eid = found;
        }
        if (eid >= 0) { ty = RS_TY_ENUM; sid = eid; }
        else {
            /* Unresolved pattern: still bind any variables nested inside. */
            RS_SHIM(RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK, pat->span);
            if (pat->u.path.is_call) {
                for (size_t ai = 0; ai < pat->u.path.args.count; ai++)
                    check_pattern_value_mut(ctx, RS_TY_INFER, -1,
                                            pat->u.path.args.items[ai], bind_mut);
            }
            pat->type = RS_TY_INFER;
            pat->struct_id = -1;
            return;
        }
    }
    if (pat->kind == RS_EXPR_PATH && ty == RS_TY_ENUM && sid >= 0 &&
        (size_t)sid < ctx->mod->enum_count) {
        const RsEnumDef *ed = &ctx->mod->enums[sid];
        int vid = rs_find_enum_variant(ed, pat->u.path.member, pat->u.path.member_len);
        if (vid < 0) {
            cf_micro_diag_error_at(pat->span.line, pat->span.col,
                                   "enum '%.*s' has no variant '%.*s'",
                                   (int)ed->name_len, ed->name,
                                   (int)pat->u.path.member_len, pat->u.path.member);
            return;
        }
        pat->u.path.type_name = ed->name;
        pat->u.path.type_len = ed->name_len;
        pat->type = RS_TY_ENUM;
        pat->struct_id = sid;
        const RsEnumVariant *ev = &ed->variants[vid];
        if (!ev->has_payload) return;
        if (ev->payload_type == RS_TY_STRUCT && ev->payload_struct_id >= 0 &&
            (size_t)ev->payload_struct_id < ctx->mod->struct_count &&
            (ev->is_struct_variant || ev->field_count > 1)) {
            int psid = ev->payload_struct_id;
            const RsStructDef *psd = &ctx->mod->structs[psid];
            if (pat->u.path.is_struct_lit) {
                check_struct_pattern_fields(ctx, psid, pat->u.path.fields,
                                            pat->u.path.field_count, pat->span, bind_mut);
            } else if (pat->u.path.is_call) {
                for (size_t ai = 0; ai < pat->u.path.args.count && ai < psd->field_count; ai++) {
                    const RsStructField *sf = &psd->fields[ai];
                    check_pattern_value_mut(ctx, sf->type, sf->struct_id,
                                            pat->u.path.args.items[ai], bind_mut);
                }
            }
        } else if (pat->u.path.is_call && pat->u.path.args.count == 1) {
            check_pattern_value_mut(ctx, ev->payload_type, ev->payload_struct_id,
                                    pat->u.path.args.items[0], bind_mut);
        }
        return;
    }
    if (pat->kind == RS_EXPR_TUPLE_LIT) {
        if (ty == RS_TY_TUPLE && sid >= 0 &&
            (size_t)sid < ctx->mod->tuple_count) {
            const RsTupleDef *td = &ctx->mod->tuples[sid];
            for (size_t i = 0; i < pat->u.tuple_lit.elems.count && i < td->count; i++)
                check_pattern_value_mut(ctx, td->types[i], td->struct_ids[i],
                                        pat->u.tuple_lit.elems.items[i], bind_mut);
        } else {
            for (size_t i = 0; i < pat->u.tuple_lit.elems.count; i++)
                check_pattern_value_mut(ctx, RS_TY_INFER, -1,
                                        pat->u.tuple_lit.elems.items[i], bind_mut);
        }
        return;
    }
    if (pat->kind == RS_EXPR_ARRAY_LIT) {
        for (size_t i = 0; i < pat->u.array_lit.elems.count; i++)
            check_pattern_value_mut(ctx, RS_TY_INFER, -1,
                                    pat->u.array_lit.elems.items[i], bind_mut);
        return;
    }
    check_expr(ctx, pat);
}

static bool check_struct_has_index_trait(const RsCheckCtx *ctx, int sid) {
    if (sid < 0 || (size_t)sid >= ctx->mod->struct_count) return false;
    const RsStructDef *sd = &ctx->mod->structs[sid];
    const RsStructDef *tpl = (sd->template_sid >= 0 &&
                              (size_t)sd->template_sid < ctx->mod->struct_count)
                                 ? &ctx->mod->structs[sd->template_sid] : NULL;
    for (size_t i = 0; i < ctx->mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &ctx->mod->trait_impls[i];
        bool type_match =
            (ti->type_len == sd->name_len &&
             memcmp(ti->type_name, sd->name, sd->name_len) == 0) ||
            (tpl && ti->type_len == tpl->name_len &&
             memcmp(ti->type_name, tpl->name, tpl->name_len) == 0);
        if (!type_match)
            continue;
        if ((ti->trait_len >= 5 &&
             memcmp(ti->trait_name + ti->trait_len - 5, "Index", 5) == 0) ||
            (ti->trait_len >= 8 &&
             memcmp(ti->trait_name + ti->trait_len - 8, "IndexMut", 8) == 0))
            return true;
    }
    return false;
}

static void check_index(RsCheckCtx *ctx, RsExpr *e) {
    if (!e) return;
    check_expr(ctx, e);
    bool index_ok = (e->type >= RS_TY_I8 && e->type <= RS_TY_USIZE) ||
                    rs_type_is_unresolved(e->type) ||
                    e->type == RS_TY_STRUCT || e->type == RS_TY_ENUM ||
                    e->type == RS_TY_PTR;
    if (!index_ok)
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

static int find_or_intern_option_enum(RsModule *mod, RsTypeKind ty, int sid) {
    char obuf[128];
    int on = 0;
    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
        on = snprintf(obuf, sizeof(obuf), "Option__%.*s",
                      (int)mod->structs[sid].name_len, mod->structs[sid].name);
    } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        on = snprintf(obuf, sizeof(obuf), "Option__%.*s",
                      (int)mod->enums[sid].name_len, mod->enums[sid].name);
    } else if (ty == RS_TY_TUPLE && sid >= 0) {
        on = snprintf(obuf, sizeof(obuf), "Option__tuple_%d", sid);
    } else if (ty == RS_TY_SLICE && sid >= 0) {
        on = snprintf(obuf, sizeof(obuf), "Option__slice_%d", sid);
    } else if (ty == RS_TY_PTR && sid >= 0) {
        on = snprintf(obuf, sizeof(obuf), "Option__ptr_%d", sid);
    } else if (ty == RS_TY_DYN && sid >= 0) {
        on = snprintf(obuf, sizeof(obuf), "Option__dyn_%d", sid);
    } else {
        on = snprintf(obuf, sizeof(obuf), "Option__%s", rs_type_name(ty));
    }
    if (on <= 0) return -1;
    int oeid = rs_find_enum(mod, obuf, (size_t)on);
    if (oeid >= 0) return oeid;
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
        .payload_type = ty, .payload_struct_id = sid
    };
    oeid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return oeid;
}

static int find_or_intern_option_ptr_enum(RsModule *mod, int pid, bool is_mut) {
    (void)is_mut;
    return find_or_intern_option_enum(mod, RS_TY_PTR, pid);
}
static int find_or_intern_tryfrom_result(RsModule *mod, RsTypeKind ty) {
    char name[64];
    int n = snprintf(name, sizeof(name), "Result__try_from_%s",
                     rs_type_name(ty));
    if (n <= 0) return -1;
    int eid = rs_find_enum(mod, name, (size_t)n);
    if (eid >= 0) return eid;
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
    memcpy(nm, name, (size_t)n + 1);
    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = nm;
    ed.name_len = (size_t)n;
    ed.has_any_payload = true;
    ed.variant_count = 2;
    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
    ed.variants[0] = (RsEnumVariant){
        .name = "Err", .name_len = 3, .has_payload = true,
        .payload_type = RS_TY_I64, .payload_struct_id = -1
    };
    ed.variants[1] = (RsEnumVariant){
        .name = "Ok", .name_len = 2, .has_payload = true,
        .payload_type = ty, .payload_struct_id = -1
    };
    eid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return eid;
}

static int find_or_intern_result_enum(RsModule *mod, RsTypeKind ok_ty,
                                      int ok_sid, RsTypeKind err_ty,
                                      int err_sid) {
    int tpl = rs_find_enum(mod, "Result", 6);
    if (tpl >= 0 && (size_t)tpl < mod->enum_count &&
        mod->enums[tpl].type_param_count == 2) {
        RsTypeKind args[2] = { ok_ty, err_ty };
        int sids[2] = { ok_sid, err_sid };
        RsSpan sp = mod->enums[tpl].span;
        int eid = rs_intern_generic_enum_n(mod, tpl, args, sids, 2, sp);
        if (eid >= 0) return eid;
    }
    char name[96];
    int n = snprintf(name, sizeof(name), "Result__cf_%d_%d_%d_%d",
                     (int)ok_ty, ok_sid, (int)err_ty, err_sid);
    if (n <= 0) return -1;
    int eid = rs_find_enum(mod, name, (size_t)n);
    if (eid >= 0) return eid;
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
    memcpy(nm, name, (size_t)n + 1);
    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = nm;
    ed.name_len = (size_t)n;
    ed.has_any_payload = true;
    ed.variant_count = 2;
    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
    ed.variants[0] = (RsEnumVariant){
        .name = "Err", .name_len = 3, .has_payload = true,
        .payload_type = err_ty, .payload_struct_id = err_sid
    };
    ed.variants[1] = (RsEnumVariant){
        .name = "Ok", .name_len = 2, .has_payload = true,
        .payload_type = ok_ty, .payload_struct_id = ok_sid
    };
    eid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return eid;
}

static int find_or_intern_tryfrom_array_result(RsModule *mod,
                                               RsTypeKind elem_ty, int elem_sid,
                                               size_t len, size_t inner_len) {
    char name[160];
    int n = snprintf(name, sizeof(name), "Result__try_from_array_%d_%d_%zu_%zu",
                     (int)elem_ty, elem_sid, len, inner_len);
    if (n <= 0) return -1;
    int eid = rs_find_enum(mod, name, (size_t)n);
    if (eid >= 0) return eid;
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
    memcpy(nm, name, (size_t)n + 1);
    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = nm;
    ed.name_len = (size_t)n;
    ed.has_any_payload = true;
    ed.variant_count = 2;
    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
    ed.variants[0] = (RsEnumVariant){
        .name = "Err", .name_len = 3, .has_payload = true,
        .payload_type = RS_TY_I64, .payload_struct_id = -1
    };
    ed.variants[1] = (RsEnumVariant){
        .name = "Ok", .name_len = 2, .has_payload = true,
        .payload_type = RS_TY_ARRAY, .payload_struct_id = -1,
        .payload_elem_type = elem_ty, .payload_elem_struct_id = elem_sid,
        .payload_array_len = len, .payload_array_inner_len = inner_len
    };
    eid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return eid;
}

static int intern_hash_map_pair_struct(RsModule *mod, const char *name,
                                       size_t name_len, RsTypeKind kty, int ksid,
                                       RsTypeKind vty, int vsid, RsSpan span) {
    int tpl = rs_intern_opaque_builtin_struct(mod, name, name_len, 2);
    if (tpl < 0) return -1;
    RsTypeKind args[2] = { kty, vty };
    int sids[2] = { ksid, vsid };
    size_t consts[2] = { 0, 0 };
    return rs_intern_generic_struct_n(mod, tpl, args, sids, consts, 2, span);
}

static int intern_hash_map_entry_enum(RsModule *mod, RsTypeKind kty, int ksid,
                                      RsTypeKind vty, int vsid, RsSpan span) {
    char name[128];
    int n = snprintf(name, sizeof(name), "hash_map::Entry__cf_%d_%d_%d_%d",
                     (int)kty, ksid, (int)vty, vsid);
    if (n <= 0) return -1;
    int eid = rs_find_enum(mod, name, (size_t)n);
    if (eid >= 0) return eid;
    int occ = intern_hash_map_pair_struct(mod, "OccupiedEntry", 13,
                                           kty, ksid, vty, vsid, span);
    int vac = intern_hash_map_pair_struct(mod, "VacantEntry", 11,
                                           kty, ksid, vty, vsid, span);
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
    memcpy(nm, name, (size_t)n + 1);
    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = nm;
    ed.name_len = (size_t)n;
    ed.has_any_payload = true;
    ed.variant_count = 2;
    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
    ed.variants[0] = (RsEnumVariant){
        .name = "Occupied", .name_len = 8, .has_payload = true,
        .payload_type = RS_TY_STRUCT, .payload_struct_id = occ
    };
    ed.variants[1] = (RsEnumVariant){
        .name = "Vacant", .name_len = 6, .has_payload = true,
        .payload_type = RS_TY_STRUCT, .payload_struct_id = vac
    };
    eid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return eid;
}

/* Instantiate a single-parameter generic enum template from an inferred
 * payload type (e.g. `Poll::Ready(value)` without an explicit annotation). */
static int intern_generic_enum1(RsModule *mod, int tpl_eid, RsTypeKind arg,
                                int arg_sid, RsTypeKind elem_ty, int elem_sid,
                                size_t arr_len, RsSpan span) {
    if (tpl_eid < 0 || (size_t)tpl_eid >= mod->enum_count) return -1;
    RsEnumDef tpl = mod->enums[tpl_eid];
    if (tpl.is_instance || tpl.type_param_count != 1) return tpl_eid;
    char suffix[192];
    int sn = 0;
    if (arg == RS_TY_STRUCT && arg_sid >= 0 &&
        (size_t)arg_sid < mod->struct_count) {
        sn = snprintf(suffix, sizeof(suffix), "__%.*s",
                      (int)mod->structs[arg_sid].name_len,
                      mod->structs[arg_sid].name);
    } else if (arg == RS_TY_ENUM && arg_sid >= 0 &&
               (size_t)arg_sid < mod->enum_count) {
        sn = snprintf(suffix, sizeof(suffix), "__%.*s",
                      (int)mod->enums[arg_sid].name_len,
                      mod->enums[arg_sid].name);
    } else if (arg == RS_TY_TUPLE && arg_sid >= 0) {
        sn = snprintf(suffix, sizeof(suffix), "__tuple_%d", arg_sid);
    } else if (arg == RS_TY_SLICE && arg_sid >= 0) {
        sn = snprintf(suffix, sizeof(suffix), "__slice_%d", arg_sid);
    } else if (arg == RS_TY_PTR && arg_sid >= 0) {
        sn = snprintf(suffix, sizeof(suffix), "__ptr_%d", arg_sid);
    } else if (arg == RS_TY_DYN && arg_sid >= 0) {
        sn = snprintf(suffix, sizeof(suffix), "__dyn_%d", arg_sid);
    } else {
        sn = snprintf(suffix, sizeof(suffix), "__%s", rs_type_name(arg));
    }
    if (sn <= 0 || (size_t)sn >= sizeof(suffix)) return -1;
    char name[256];
    int nn = snprintf(name, sizeof(name), "%.*s%s",
                      (int)tpl.name_len, tpl.name, suffix);
    if (nn <= 0 || (size_t)nn >= sizeof(name)) return -1;
    int existing = rs_find_enum(mod, name, (size_t)nn);
    if (existing >= 0) return existing;
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    RsEnumDef inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = (const char *)rs_alloc(&mod->arena, (size_t)nn + 1);
    memcpy((char *)inst.name, name, (size_t)nn + 1);
    inst.name_len = (size_t)nn;
    inst.variant_count = tpl.variant_count;
    inst.has_any_payload = tpl.has_any_payload;
    inst.derive_default = tpl.derive_default;
    inst.derive_clone = tpl.derive_clone;
    inst.derive_copy = tpl.derive_copy;
    inst.default_variant = tpl.default_variant;
    inst.span = span;
    inst.is_instance = true;
    inst.from_placeholder = tpl.placeholder;
    inst.template_eid = tpl_eid;
    inst.template_arg_count = 1;
    inst.template_args[0] = arg;
    inst.template_arg_sids[0] = arg_sid;
    if (tpl.variant_count > 0) {
        inst.variants = (RsEnumVariant *)rs_alloc(&mod->arena,
                                                  tpl.variant_count * sizeof(RsEnumVariant));
        for (size_t i = 0; i < tpl.variant_count; i++) {
            inst.variants[i] = tpl.variants[i];
            RsEnumVariant *v = &inst.variants[i];
            if (v->payload_type_param &&
                tpl.type_params[0].len == v->payload_type_param_len &&
                memcmp(tpl.type_params[0].name, v->payload_type_param,
                       v->payload_type_param_len) == 0) {
                v->payload_type = arg;
                v->payload_struct_id = arg_sid;
                if (arg == RS_TY_ARRAY || elem_ty != RS_TY_INFER) {
                    v->payload_elem_type = elem_ty;
                    v->payload_elem_struct_id = elem_sid;
                    v->payload_array_len = arr_len;
                }
                v->payload_type_param = NULL;
                v->payload_type_param_len = 0;
            }
        }
    }
    int idx = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = inst;
    return idx;
}

static int poll_payload_type_of(const RsModule *mod, RsTypeKind ty, int sid,
                                RsTypeKind *out_ty, int *out_sid,
                                RsTypeKind *out_elem, int *out_elem_sid,
                                size_t *out_len) {
    if (ty != RS_TY_ENUM || sid < 0 || (size_t)sid >= mod->enum_count) return 0;
    const RsEnumDef *ed = &mod->enums[sid];
    int tpl = ed->template_eid;
    const RsEnumDef *base = ed;
    if (tpl >= 0 && (size_t)tpl < mod->enum_count) base = &mod->enums[tpl];
    bool is_poll = (base->name_len == 4 && memcmp(base->name, "Poll", 4) == 0) ||
                   (base->name_len > 6 && memcmp(base->name, "Poll__", 6) == 0) ||
                   (ed->name_len == 4 && memcmp(ed->name, "Poll", 4) == 0) ||
                   (ed->name_len > 6 && memcmp(ed->name, "Poll__", 6) == 0);
    if (!is_poll) return 0;
    int rv = rs_find_enum_variant(ed, "Ready", 5);
    if (rv < 0 || !ed->variants[rv].has_payload) return 0;
    const RsEnumVariant *v = &ed->variants[rv];
    if (rs_type_is_unresolved(v->payload_type)) return 0;
    if (out_ty) *out_ty = v->payload_type;
    if (out_sid) *out_sid = v->payload_struct_id;
    if (out_elem) *out_elem = v->payload_elem_type;
    if (out_elem_sid) *out_elem_sid = v->payload_elem_struct_id;
    if (out_len) *out_len = v->payload_array_len;
    return 1;
}

static bool find_poll_ready_payload_expr(const RsExpr *e, RsTypeKind *out_ty,
                                         int *out_sid, RsTypeKind *out_elem,
                                         int *out_elem_sid, size_t *out_len) {
    if (!e) return false;
    if (e->kind == RS_EXPR_PATH && e->u.path.is_call &&
        e->u.path.member_len == 5 &&
        memcmp(e->u.path.member, "Ready", 5) == 0 &&
        e->u.path.args.count >= 1) {
        const RsExpr *a = e->u.path.args.items[0];
        if (!rs_type_is_unresolved(a->type)) {
            *out_ty = a->type;
            *out_sid = a->struct_id;
            *out_elem = a->elem_type;
            *out_elem_sid = a->elem_struct_id;
            *out_len = a->array_len;
            return true;
        }
    }
    if (e->kind == RS_EXPR_IF) {
        if (find_poll_ready_payload_expr(e->u.if_expr.then_blk.tail, out_ty,
                                         out_sid, out_elem, out_elem_sid, out_len))
            return true;
        if (e->u.if_expr.has_else)
            return find_poll_ready_payload_expr(e->u.if_expr.else_blk.tail, out_ty,
                                                out_sid, out_elem, out_elem_sid,
                                                out_len);
    }
    if (e->kind == RS_EXPR_MATCH) {
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            if (find_poll_ready_payload_expr(e->u.match_expr.arms[i].body,
                                             out_ty, out_sid, out_elem,
                                             out_elem_sid, out_len))
                return true;
        }
    }
    return false;
}

static int iter_option_enum(RsModule *mod, RsTypeKind ty, int sid) {
    return find_or_intern_option_enum(mod, ty, sid);
}

static int push_iter_type(RsModule *mod, RsIterDef def) {
    if (def.kind == RS_ITER_RANGE) {
        for (size_t i = 0; i < mod->iter_count; i++) {
            const RsIterDef *d = &mod->iters[i];
            if (d->kind == RS_ITER_RANGE && d->item_type == def.item_type &&
                d->item_sid == def.item_sid)
                return d->struct_id;
        }
    }
    if (mod->struct_count == mod->struct_cap) {
        size_t ncap = mod->struct_cap ? mod->struct_cap * 2 : 4;
        mod->structs = (RsStructDef *)realloc(mod->structs, ncap * sizeof(RsStructDef));
        mod->struct_cap = ncap;
    }
    if (mod->iter_count == mod->iter_cap) {
        size_t ncap = mod->iter_cap ? mod->iter_cap * 2 : 4;
        mod->iters = (RsIterDef *)realloc(mod->iters, ncap * sizeof(RsIterDef));
        mod->iter_cap = ncap;
    }
    int iter_id = (int)mod->iter_count;
    int sid = (int)mod->struct_count;
    char *nm = (char *)rs_alloc(&mod->arena, 40);
    int nlen = snprintf(nm, 40, "__cf_iter_%d", iter_id);
    RsStructDef sd;
    memset(&sd, 0, sizeof(sd));
    sd.name = nm;
    sd.name_len = (size_t)nlen;
    sd.field_count = 1;
    sd.fields = (RsStructField *)rs_alloc(&mod->arena, sizeof(RsStructField));
    sd.fields[0] = (RsStructField){
        .name = "data", .name_len = 4, .type = RS_TY_ARRAY,
        .struct_id = -1, .elem_type = RS_TY_U64, .elem_struct_id = -1,
        .array_len = 64
    };
    sd.iter_def = iter_id + 1;
    def.struct_id = sid;
    mod->structs[mod->struct_count++] = sd;
    mod->iters[mod->iter_count++] = def;
    return sid;
}

int rs_intern_abstract_iter(RsModule *mod, RsTypeKind item_type, int item_sid) {
    for (size_t i = 0; i < mod->iter_count; i++) {
        RsIterDef *d = &mod->iters[i];
        if (d->kind == RS_ITER_ABSTRACT && d->item_type == item_type &&
            d->item_sid == item_sid)
            return d->struct_id;
    }
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_ABSTRACT;
    def.item_type = item_type;
    def.item_sid = item_sid;
    def.option_enum = iter_option_enum(mod, item_type, item_sid);
    return push_iter_type(mod, def);
}

int rs_intern_enumerate_iter(RsModule *mod, RsTypeKind elem_type, int elem_sid,
                             bool is_mut) {
    for (size_t i = 0; i < mod->iter_count; i++) {
        const RsIterDef *d = &mod->iters[i];
        if (d->kind == RS_ITER_ENUMERATE &&
            d->base_elem_type == elem_type && d->base_elem_sid == elem_sid &&
            d->base_mut == is_mut)
            return d->struct_id;
    }
    RsTypeKind second_ty = elem_type;
    int second_sid = elem_sid;
    if (is_mut) {
        second_ty = RS_TY_PTR;
        second_sid = rs_intern_ptr(mod, elem_type, elem_sid, true);
    }
    RsTypeKind ttypes[2] = { RS_TY_USIZE, second_ty };
    int tsids[2] = { -1, second_sid };
    int tid = rs_intern_tuple(mod, ttypes, tsids, 2);
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_ENUMERATE;
    def.item_type = RS_TY_TUPLE;
    def.item_sid = tid;
    def.option_enum = iter_option_enum(mod, RS_TY_TUPLE, tid);
    def.base_elem_type = elem_type;
    def.base_elem_sid = elem_sid;
    def.base_mut = is_mut;
    return push_iter_type(mod, def);
}

static int iter_def_of(const RsModule *mod, int sid) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return -1;
    int id = mod->structs[sid].iter_def;
    return id > 0 && (size_t)(id - 1) < mod->iter_count ? id - 1 : -1;
}

static int append_iter_def(RsModule *mod, RsIterDef def) {
    if (mod->iter_count == mod->iter_cap) {
        size_t ncap = mod->iter_cap ? mod->iter_cap * 2 : 4;
        mod->iters = (RsIterDef *)realloc(mod->iters, ncap * sizeof(RsIterDef));
        mod->iter_cap = ncap;
    }
    int id = (int)mod->iter_count;
    mod->iters[mod->iter_count++] = def;
    return id;
}

static bool opaque_adapter_name(const RsModule *mod, int sid,
                                const char **out_name, size_t *out_len) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return false;
    const RsStructDef *sd = &mod->structs[sid];
    const char *name = sd->name;
    size_t len = sd->name_len;
    if (sd->is_instance && sd->template_sid >= 0 &&
        (size_t)sd->template_sid < mod->struct_count) {
        name = mod->structs[sd->template_sid].name;
        len = mod->structs[sd->template_sid].name_len;
    }
    static const char *const names[] = {
        "Map", "Filter", "FilterMap", "Enumerate", "Rev", "Take", "Skip",
        "Chain", "Scan", "Flatten", "FlatMap", "Peekable", "Cycle", "Fuse",
        "Inspect", "StepBy", "Zip", "Cloned", "Copied", "TakeWhile",
        "SkipWhile", "MapWhile"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        size_t nl = strlen(names[i]);
        if (len == nl && memcmp(name, names[i], nl) == 0) {
            if (out_name) *out_name = names[i];
            if (out_len) *out_len = nl;
            return true;
        }
    }
    return false;
}

static bool ensure_user_iter_def(RsModule *mod, int sid, int *out_def);
static bool ensure_struct_iter_def(RsModule *mod, int sid, int *out_def);
static bool resolve_iter_item_type(RsModule *mod, RsTypeKind ty, int sid,
                                   RsTypeKind *out_ty, int *out_sid, int depth);

static bool derive_opaque_iter_item(RsModule *mod, int sid,
                                    RsTypeKind *out_ty, int *out_sid,
                                    int depth) {
    if (depth > 10) return false;
    const char *name = NULL;
    size_t nlen = 0;
    if (!opaque_adapter_name(mod, sid, &name, &nlen)) return false;
    const RsStructDef *sd = &mod->structs[sid];
    if (sd->template_arg_count == 0) return false;
    RsTypeKind a0t = sd->template_args[0];
    int a0s = sd->template_arg_sids[0];
    bool simple = (nlen == 6 && memcmp(name, "Filter", 6) == 0) ||
                  (nlen == 4 && memcmp(name, "Take", 4) == 0) ||
                  (nlen == 4 && memcmp(name, "Skip", 4) == 0) ||
                  (nlen == 3 && memcmp(name, "Rev", 3) == 0) ||
                  (nlen == 5 && memcmp(name, "Chain", 5) == 0) ||
                  (nlen == 8 && memcmp(name, "Peekable", 8) == 0) ||
                  (nlen == 5 && memcmp(name, "Cycle", 5) == 0) ||
                  (nlen == 4 && memcmp(name, "Fuse", 4) == 0) ||
                  (nlen == 7 && memcmp(name, "Inspect", 7) == 0) ||
                  (nlen == 6 && memcmp(name, "StepBy", 6) == 0) ||
                  (nlen == 6 && memcmp(name, "Cloned", 6) == 0) ||
                  (nlen == 6 && memcmp(name, "Copied", 6) == 0) ||
                  (nlen == 9 && memcmp(name, "TakeWhile", 9) == 0) ||
                  (nlen == 9 && memcmp(name, "SkipWhile", 9) == 0);
    if (simple)
        return resolve_iter_item_type(mod, a0t, a0s, out_ty, out_sid, depth + 1);
    if ((nlen == 3 && memcmp(name, "Map", 3) == 0) ||
        (nlen == 8 && memcmp(name, "MapWhile", 8) == 0)) {
        if (sd->template_arg_count >= 2) {
            RsTypeKind ft = sd->template_args[1];
            int fs = sd->template_arg_sids[1];
            if (ft == RS_TY_PTR && fs >= 0 && (size_t)fs < mod->ptr_count &&
                mod->ptrs[fs].is_fn) {
                *out_ty = mod->ptrs[fs].fn_ret_type;
                *out_sid = mod->ptrs[fs].fn_ret_sid;
                return true;
            }
        }
        return resolve_iter_item_type(mod, a0t, a0s, out_ty, out_sid, depth + 1);
    }
    if (nlen == 9 && memcmp(name, "FilterMap", 9) == 0) {
        RsTypeKind rt = RS_TY_INFER;
        int rsid = -1;
        if (sd->template_arg_count >= 2) {
            RsTypeKind ft = sd->template_args[1];
            int fs = sd->template_arg_sids[1];
            if (ft == RS_TY_PTR && fs >= 0 && (size_t)fs < mod->ptr_count &&
                mod->ptrs[fs].is_fn) {
                rt = mod->ptrs[fs].fn_ret_type;
                rsid = mod->ptrs[fs].fn_ret_sid;
            }
        }
        if (rt == RS_TY_ENUM && rsid >= 0 &&
            (size_t)rsid < mod->enum_count) {
            const RsEnumDef *ed = &mod->enums[rsid];
            int sv = rs_find_enum_variant(ed, "Some", 4);
            if (sv >= 0 && ed->variants[sv].has_payload) {
                *out_ty = ed->variants[sv].payload_type;
                *out_sid = ed->variants[sv].payload_struct_id;
                return true;
            }
        }
        return false;
    }
    if (nlen == 9 && memcmp(name, "Enumerate", 9) == 0) {
        RsTypeKind bt = RS_TY_INFER;
        int bs = -1;
        if (!resolve_iter_item_type(mod, a0t, a0s, &bt, &bs, depth + 1))
            return false;
        RsTypeKind tt[2] = { RS_TY_USIZE, bt };
        int ts[2] = { -1, bs };
        *out_ty = RS_TY_TUPLE;
        *out_sid = rs_intern_tuple(mod, tt, ts, 2);
        return true;
    }
    if (nlen == 3 && memcmp(name, "Zip", 3) == 0) {
        RsTypeKind t0 = RS_TY_INFER, t1 = RS_TY_INFER;
        int s0 = -1, s1 = -1;
        if (sd->template_arg_count < 2 ||
            !resolve_iter_item_type(mod, a0t, a0s, &t0, &s0, depth + 1) ||
            !resolve_iter_item_type(mod, sd->template_args[1],
                                    sd->template_arg_sids[1], &t1, &s1,
                                    depth + 1))
            return false;
        RsTypeKind tt[2] = { t0, t1 };
        int ts[2] = { s0, s1 };
        *out_ty = RS_TY_TUPLE;
        *out_sid = rs_intern_tuple(mod, tt, ts, 2);
        return true;
    }
    if ((nlen == 7 && memcmp(name, "Flatten", 7) == 0) ||
        (nlen == 7 && memcmp(name, "FlatMap", 7) == 0)) {
        RsTypeKind it = RS_TY_INFER;
        int is = -1;
        if (nlen == 7 && memcmp(name, "Flatten", 7) == 0) {
            if (!resolve_iter_item_type(mod, a0t, a0s, &it, &is, depth + 1))
                return false;
        } else {
            if (sd->template_arg_count < 2) return false;
            RsTypeKind ft = sd->template_args[1];
            int fs = sd->template_arg_sids[1];
            if (!(ft == RS_TY_PTR && fs >= 0 && (size_t)fs < mod->ptr_count &&
                  mod->ptrs[fs].is_fn))
                return false;
            it = mod->ptrs[fs].fn_ret_type;
            is = mod->ptrs[fs].fn_ret_sid;
        }
        return resolve_iter_item_type(mod, it, is, out_ty, out_sid, depth + 1);
    }
    return false;
}

static bool resolve_iter_item_type(RsModule *mod, RsTypeKind ty, int sid,
                                   RsTypeKind *out_ty, int *out_sid, int depth) {
    if (depth > 12) return false;
    if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count) {
        *out_ty = mod->slices[sid].elem_type;
        *out_sid = mod->slices[sid].elem_struct_id;
        return true;
    }
    if (ty != RS_TY_STRUCT || sid < 0 ||
        (size_t)sid >= mod->struct_count)
        return false;
    int id = iter_def_of(mod, sid);
    if (id >= 0) {
        *out_ty = mod->iters[id].item_type;
        *out_sid = mod->iters[id].item_sid;
        return true;
    }
    const char *an = NULL;
    size_t anl = 0;
    if (opaque_adapter_name(mod, sid, &an, &anl)) {
        int def = -1;
        if (ensure_struct_iter_def(mod, sid, &def)) {
            *out_ty = mod->iters[def].item_type;
            *out_sid = mod->iters[def].item_sid;
            return true;
        }
        return derive_opaque_iter_item(mod, sid, out_ty, out_sid, depth + 1);
    }
    int def = -1;
    if (ensure_user_iter_def(mod, sid, &def)) {
        *out_ty = mod->iters[def].item_type;
        *out_sid = mod->iters[def].item_sid;
        return true;
    }
    return false;
}

static bool ensure_user_iter_def(RsModule *mod, int sid, int *out_def) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return false;
    int existing = iter_def_of(mod, sid);
    if (existing >= 0) {
        if (out_def) *out_def = existing;
        return mod->iters[existing].kind == RS_ITER_USER;
    }
    const RsStructDef *sd = &mod->structs[sid];
    RsTypeKind ity = RS_TY_INFER;
    int isid = -1;
    bool found = rs_lookup_impl_assoc_type_trait(sd->name, sd->name_len,
                                                 "Iterator", 8,
                                                 "Item", 4, &ity, &isid);
    if (!found) {
        const char *base = sd->name;
        size_t bl = sd->name_len;
        for (size_t i = 0; i + 2 < bl; i++) {
            if (base[i] == '_' && base[i + 1] == '_') {
                base = base + i + 2;
                bl = bl - i - 2;
                break;
            }
        }
        if (bl != sd->name_len)
            found = rs_lookup_impl_assoc_type_trait(base, bl, "Iterator", 8,
                                                    "Item", 4, &ity, &isid);
    }
    if (!found || rs_type_is_unresolved(ity)) return false;
    char nm[1024];
    if (sd->name_len + 6 >= sizeof(nm)) return false;
    memcpy(nm, sd->name, sd->name_len);
    memcpy(nm + sd->name_len, "__next", 6);
    const RsFn *nfn = find_fn(mod, nm, sd->name_len + 6);
    int fnidx = nfn ? (int)(nfn - mod->fns) : -1;
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_USER;
    def.struct_id = sid;
    def.fn_idx = fnidx;
    def.item_type = ity;
    def.item_sid = isid;
    def.option_enum = iter_option_enum(mod, ity, isid);
    int id = append_iter_def(mod, def);
    mod->structs[sid].iter_def = id + 1;
    if (out_def) *out_def = id;
    return true;
}

static void ensure_opaque_iter_def(RsModule *mod, int sid) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return;
    if (mod->structs[sid].iter_def > 0) return;
    const char *an = NULL;
    size_t anl = 0;
    if (!opaque_adapter_name(mod, sid, &an, &anl)) return;
    RsTypeKind ity = RS_TY_INFER;
    int isid = -1;
    if (!derive_opaque_iter_item(mod, sid, &ity, &isid, 0)) return;
    if (rs_type_is_unresolved(ity)) return;
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_ABSTRACT;
    def.struct_id = sid;
    def.item_type = ity;
    def.item_sid = isid;
    def.option_enum = iter_option_enum(mod, ity, isid);
    int id = append_iter_def(mod, def);
    mod->structs[sid].iter_def = id + 1;
}

static bool ensure_struct_iter_def(RsModule *mod, int sid, int *out_def) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return false;
    int existing = iter_def_of(mod, sid);
    if (existing >= 0) {
        if (out_def) *out_def = existing;
        return true;
    }
    int def = -1;
    if (ensure_user_iter_def(mod, sid, &def)) {
        if (out_def) *out_def = def;
        return true;
    }
    ensure_opaque_iter_def(mod, sid);
    existing = iter_def_of(mod, sid);
    if (existing >= 0) {
        if (out_def) *out_def = existing;
        return true;
    }
    return false;
}

static const RsFn *iter_closure(const RsModule *mod, const RsExpr *e) {
    while (e && e->kind == RS_EXPR_CAST) e = e->u.cast.expr;
    if (!e) return NULL;
    if (e->kind == RS_EXPR_VAR)
        return find_fn(mod, e->u.var.name, e->u.var.len);
    if (e->kind == RS_EXPR_PATH && e->u.path.member) {
        const char *tn = e->u.path.type_name;
        size_t tl = e->u.path.type_len;
        const char *mn = e->u.path.member;
        size_t ml = e->u.path.member_len;
        if (!tn || tl == 0 || ml == 0) return NULL;
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (fn->is_test && !mod->test_mode) continue;
            if (fn->name_len < tl + 2 + ml) continue;
            if (memcmp(fn->name + fn->name_len - ml, mn, ml) != 0) continue;
            if (fn->name[fn->name_len - ml - 1] != '_' ||
                fn->name[fn->name_len - ml - 2] != '_')
                continue;
            size_t pos = fn->name_len - ml - 2;
            if (pos < tl || memcmp(fn->name + pos - tl, tn, tl) != 0) continue;
            return fn;
        }
    }
    return NULL;
}

static void check_fn_once(RsModule *mod, RsFn *fn);
static void check_block(RsCheckCtx *ctx, RsBlock *blk);

static int iter_placeholder_option(RsModule *mod) {
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 8;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    char name[64];
    int n = snprintf(name, sizeof(name), "Option__iter_ph_%zu", mod->enum_count);
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
    memcpy(nm, name, (size_t)n + 1);
    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = nm;
    ed.name_len = (size_t)n;
    ed.has_any_payload = true;
    ed.variant_count = 2;
    ed.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
    ed.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };
    ed.variants[1] = (RsEnumVariant){
        .name = "Some", .name_len = 4, .has_payload = true,
        .payload_type = RS_TY_INFER, .payload_struct_id = -1
    };
    int oeid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return oeid;
}

static void iter_option_set_payload(RsModule *mod, int oeid, RsTypeKind ty, int sid) {
    if (oeid < 0 || (size_t)oeid >= mod->enum_count ||
        rs_type_is_unresolved(ty)) return;
    RsEnumDef *ed = &mod->enums[oeid];
    int sv = rs_find_enum_variant(ed, "Some", 4);
    if (sv < 0) return;
    ed->variants[sv].payload_type = ty;
    ed->variants[sv].payload_struct_id = sid;
}

static RsExpr *find_method_arg_expr(const RsExpr *e, const char *rname, size_t rlen,
                                    const char *mname, size_t mlen);

static RsExpr *find_method_arg_block(const RsBlock *b, const char *rname, size_t rlen,
                                     const char *mname, size_t mlen) {
    if (!b) return NULL;
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *s = b->items[i];
        RsExpr *r = NULL;
        switch (s->kind) {
        case RS_STMT_LET: r = find_method_arg_expr(s->u.let_s.init, rname, rlen, mname, mlen); break;
        case RS_STMT_EXPR: r = find_method_arg_expr(s->u.expr, rname, rlen, mname, mlen); break;
        case RS_STMT_RETURN: r = find_method_arg_expr(s->u.ret_expr, rname, rlen, mname, mlen); break;
        case RS_STMT_IF:
            r = find_method_arg_expr(s->u.if_s.cond, rname, rlen, mname, mlen);
            if (!r) r = find_method_arg_block(&s->u.if_s.then_blk, rname, rlen, mname, mlen);
            if (!r) r = find_method_arg_block(&s->u.if_s.else_blk, rname, rlen, mname, mlen);
            break;
        case RS_STMT_WHILE:
            r = find_method_arg_expr(s->u.while_s.cond, rname, rlen, mname, mlen);
            if (!r) r = find_method_arg_block(&s->u.while_s.body, rname, rlen, mname, mlen);
            break;
        case RS_STMT_FOR:
            r = find_method_arg_expr(s->u.for_s.start, rname, rlen, mname, mlen);
            if (!r) r = find_method_arg_expr(s->u.for_s.end, rname, rlen, mname, mlen);
            if (!r) r = find_method_arg_block(&s->u.for_s.body, rname, rlen, mname, mlen);
            break;
        case RS_STMT_LOOP: r = find_method_arg_block(&s->u.loop_s.body, rname, rlen, mname, mlen); break;
        case RS_STMT_BLOCK: r = find_method_arg_block(&s->u.block_s, rname, rlen, mname, mlen); break;
        case RS_STMT_ASSIGN: r = find_method_arg_expr(s->u.assign_s.value, rname, rlen, mname, mlen); break;
        default: break;
        }
        if (r) return r;
    }
    return find_method_arg_expr(b->tail, rname, rlen, mname, mlen);
}

static RsExpr *find_method_arg_expr(const RsExpr *e, const char *rname, size_t rlen,
                                    const char *mname, size_t mlen) {
    if (!e) return NULL;
    switch (e->kind) {
    case RS_EXPR_METHOD_CALL: {
        const RsExpr *recv = e->u.method_call.receiver;
        if (recv && recv->kind == RS_EXPR_VAR &&
            recv->u.var.len == rlen && memcmp(recv->u.var.name, rname, rlen) == 0 &&
            e->u.method_call.name_len == mlen &&
            memcmp(e->u.method_call.name, mname, mlen) == 0 &&
            e->u.method_call.args.count == 1)
            return e->u.method_call.args.items[0];
        RsExpr *r = find_method_arg_expr(recv, rname, rlen, mname, mlen);
        if (r) return r;
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            r = find_method_arg_expr(e->u.method_call.args.items[i], rname, rlen, mname, mlen);
            if (r) return r;
        }
        return NULL;
    }
    case RS_EXPR_CALL: {
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            RsExpr *r = find_method_arg_expr(e->u.call.args.items[i], rname, rlen, mname, mlen);
            if (r) return r;
        }
        return NULL;
    }
    case RS_EXPR_PATH:
        if (e->u.path.is_call)
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                RsExpr *r = find_method_arg_expr(e->u.path.args.items[i], rname, rlen, mname, mlen);
                if (r) return r;
            }
        if (e->u.path.is_struct_lit)
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                RsExpr *r = find_method_arg_expr(e->u.path.fields[i].value, rname, rlen, mname, mlen);
                if (r) return r;
            }
        return NULL;
    case RS_EXPR_IF: {
        RsExpr *r = find_method_arg_expr(e->u.if_expr.cond, rname, rlen, mname, mlen);
        if (r) return r;
        r = find_method_arg_block(&e->u.if_expr.then_blk, rname, rlen, mname, mlen);
        if (r) return r;
        if (e->u.if_expr.has_else)
            return find_method_arg_block(&e->u.if_expr.else_blk, rname, rlen, mname, mlen);
        return NULL;
    }
    case RS_EXPR_UNARY: return find_method_arg_expr(e->u.unary.operand, rname, rlen, mname, mlen);
    case RS_EXPR_BINARY:
        { RsExpr *r = find_method_arg_expr(e->u.binary.lhs, rname, rlen, mname, mlen);
          return r ? r : find_method_arg_expr(e->u.binary.rhs, rname, rlen, mname, mlen); }
    case RS_EXPR_CAST: return find_method_arg_expr(e->u.cast.expr, rname, rlen, mname, mlen);
    case RS_EXPR_BORROW: return find_method_arg_expr(e->u.borrow.expr, rname, rlen, mname, mlen);
    case RS_EXPR_TRY: return find_method_arg_expr(e->u.try_expr.expr, rname, rlen, mname, mlen);
    case RS_EXPR_FIELD: return find_method_arg_expr(e->u.field.base, rname, rlen, mname, mlen);
    case RS_EXPR_INDEX:
        { RsExpr *r = find_method_arg_expr(e->u.index.base, rname, rlen, mname, mlen);
          return r ? r : find_method_arg_expr(e->u.index.index, rname, rlen, mname, mlen); }
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            RsExpr *r = find_method_arg_expr(e->u.array_lit.elems.items[i], rname, rlen, mname, mlen);
            if (r) return r;
        }
        return NULL;
    default: return NULL;
    }
}

static RsExpr *find_some_payload_expr(const RsExpr *e) {
    if (!e) return NULL;
    if (e->kind == RS_EXPR_PATH && e->u.path.is_call &&
        e->u.path.member_len == 4 && memcmp(e->u.path.member, "Some", 4) == 0 &&
        e->u.path.args.count == 1)
        return e->u.path.args.items[0];
    if (e->kind == RS_EXPR_IF) {
        RsExpr *r = e->u.if_expr.then_blk.tail;
        if (r) { r = find_some_payload_expr(r); if (r) return r; }
        if (e->u.if_expr.has_else) {
            r = e->u.if_expr.else_blk.tail;
            if (r) { r = find_some_payload_expr(r); if (r) return r; }
        }
    }
    return NULL;
}

static void iter_patch_closure(RsModule *mod, RsFn *cf, const RsIterDef *base,
                               bool is_scan, RsTypeKind state_ty, int state_sid) {
    size_t call_arity = cf->param_count >= cf->closure_cap_count
                            ? cf->param_count - cf->closure_cap_count : 0;
    size_t pstart = 0;
    if (is_scan && call_arity > 0) {
        if (rs_type_is_unresolved(cf->params[0].type)) {
            cf->params[0].type = state_ty;
            cf->params[0].struct_id = state_sid;
        }
        pstart = 1;
    }
    if (!base) return;
    size_t item_params = call_arity - pstart;
    if (base->item_type == RS_TY_TUPLE && base->item_sid >= 0 &&
        (size_t)base->item_sid < mod->tuple_count &&
        mod->tuples[base->item_sid].count == item_params) {
        const RsTupleDef *td = &mod->tuples[base->item_sid];
        for (size_t i = 0; i < item_params; i++) {
            cf->params[pstart + i].type = td->types[i];
            cf->params[pstart + i].struct_id = td->struct_ids[i];
        }
    } else if (item_params >= 1) {
        cf->params[pstart].type = base->item_type;
        cf->params[pstart].struct_id = base->item_sid;
    }
}

static void patch_closure_item_type(RsModule *mod, RsFn *cf, size_t pstart,
                                    RsTypeKind item_ty, int item_sid) {
    if (!cf) return;
    cf->from_generic_template = false;
    size_t call_arity = cf->param_count >= cf->closure_cap_count
                            ? cf->param_count - cf->closure_cap_count : 0;
    if (pstart > call_arity) return;
    size_t item_params = call_arity - pstart;
    if (item_ty == RS_TY_TUPLE && item_sid >= 0 &&
        (size_t)item_sid < mod->tuple_count &&
        mod->tuples[item_sid].count == item_params) {
        const RsTupleDef *td = &mod->tuples[item_sid];
        cf->checked = false;
        for (size_t i = 0; i < item_params; i++) {
            cf->params[pstart + i].type = td->types[i];
            cf->params[pstart + i].struct_id = td->struct_ids[i];
            cf->params[pstart + i].elem_type = td->elem_types[i];
            cf->params[pstart + i].elem_struct_id = td->elem_struct_ids[i];
            cf->params[pstart + i].array_len = td->array_lens[i];
            cf->params[pstart + i].array_inner_len = td->array_inner_lens[i];
        }
    } else if (item_params >= 1 &&
               rs_type_is_unresolved(cf->params[pstart].type)) {
        cf->params[pstart].type = item_ty;
        cf->params[pstart].struct_id = item_sid;
        cf->checked = false;
    }
}

int rs_intern_slice_iter(RsModule *mod, RsTypeKind elem_ty, int elem_sid,
                         bool is_mut) {
    for (size_t i = 0; i < mod->iter_count; i++) {
        const RsIterDef *d = &mod->iters[i];
        if (d->kind == RS_ITER_SLICE &&
            d->base_elem_type == elem_ty && d->base_elem_sid == elem_sid &&
            d->base_mut == is_mut)
            return (int)i;
    }
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_SLICE;
    def.item_type = elem_ty;
    def.item_sid = elem_sid;
    def.base_elem_type = elem_ty;
    def.base_elem_sid = elem_sid;
    def.base_mut = is_mut;
    def.option_enum = iter_option_enum(mod, elem_ty, elem_sid);
    int sid = push_iter_type(mod, def);
    int iter_id = (int)mod->iter_count - 1;
    (void)sid;
    return iter_id;
}

static bool check_iter_method(RsCheckCtx *ctx, RsExpr *e, const RsExpr *recv) {
    RsModule *mod = ctx->mod;
    RsExpr recv_view;
    if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->ptr_count &&
        mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT &&
        mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
        (size_t)mod->ptrs[recv->struct_id].elem_struct_id < mod->struct_count &&
        mod->structs[mod->ptrs[recv->struct_id].elem_struct_id].iter_def > 0) {
        recv_view = *recv;
        recv_view.type = RS_TY_STRUCT;
        recv_view.struct_id = mod->ptrs[recv->struct_id].elem_struct_id;
        recv = &recv_view;
    }
    e->u.method_call.recv_is_ref = true;
    const char *mn = e->u.method_call.name;
    size_t ml = e->u.method_call.name_len;
    size_t ac = e->u.method_call.args.count;
    if (ac == 1 && ml == 3 && memcmp(mn, "zip", 3) == 0) {
        const RsExpr *arg = e->u.method_call.args.items[0];
        RsTypeKind it1 = RS_TY_INFER, it2 = RS_TY_INFER;
        int sid1 = -1, sid2 = -1;
        if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < mod->slice_count) {
            it1 = mod->slices[recv->struct_id].elem_type;
            sid1 = mod->slices[recv->struct_id].elem_struct_id;
        } else if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                   iter_def_of(mod, recv->struct_id) >= 0) {
            const RsIterDef *d1 = &mod->iters[iter_def_of(mod, recv->struct_id)];
            it1 = d1->item_type;
            sid1 = d1->item_sid;
        }
        if (arg) {
            if (arg->type == RS_TY_SLICE && arg->struct_id >= 0 &&
                (size_t)arg->struct_id < mod->slice_count) {
                it2 = mod->slices[arg->struct_id].elem_type;
                sid2 = mod->slices[arg->struct_id].elem_struct_id;
            } else if (arg->type == RS_TY_STRUCT && arg->struct_id >= 0 &&
                       iter_def_of(mod, arg->struct_id) >= 0) {
                const RsIterDef *d2 = &mod->iters[iter_def_of(mod, arg->struct_id)];
                it2 = d2->item_type;
                sid2 = d2->item_sid;
            } else {
                it2 = arg->type;
                sid2 = arg->struct_id;
            }
        }
        RsTypeKind tt[2] = { it1, it2 };
        int ts[2] = { sid1, sid2 };
        int tuid = rs_intern_tuple(mod, tt, ts, 2);
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_ABSTRACT;
        def.item_type = RS_TY_TUPLE;
        def.item_sid = tuid;
        def.option_enum = iter_option_enum(mod, RS_TY_TUPLE, tuid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (recv->type == RS_TY_ARRAY && ac == 1 &&
        ((ml == 13 && memcmp(mn, "get_unchecked", 13) == 0) ||
         (ml == 17 && memcmp(mn, "get_unchecked_mut", 17) == 0))) {
        e->type = recv->elem_type;
        e->struct_id = recv->elem_struct_id;
        e->elem_type = recv->elem_type;
        e->elem_struct_id = recv->elem_struct_id;
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (recv->type == RS_TY_ARRAY && ac == 0 &&
        ml == 3 && memcmp(mn, "len", 3) == 0) {
        e->type = RS_TY_USIZE;
        e->struct_id = -1;
        return true;
    }
    if (recv->type == RS_TY_ARRAY && ac == 0 &&
        ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
        e->type = RS_TY_BOOL;
        e->struct_id = -1;
        return true;
    }
    if (recv->type == RS_TY_ARRAY && ac == 0 &&
        ((ml == 4 && memcmp(mn, "iter", 4) == 0) ||
         (ml == 8 && memcmp(mn, "iter_mut", 8) == 0))) {
        bool is_mut = ml == 8;
        e->type = RS_TY_SLICE;
        e->elem_type = recv->elem_type;
        e->elem_struct_id = recv->elem_struct_id;
        e->struct_id = rs_intern_slice(mod, recv->elem_type,
                                       recv->elem_struct_id, is_mut);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->struct_count) {
        const RsStructDef *rsd = &mod->structs[recv->struct_id];
        if (rsd->name_len >= 5 && memcmp(rsd->name, "Range", 5) == 0 &&
            (rsd->name_len == 5 || rsd->name[5] == '_' ||
             (rsd->name_len >= 14 &&
              memcmp(rsd->name, "RangeInclusive", 14) == 0)) &&
            rsd->template_arg_count >= 1 && ac == 0 &&
            ml == 4 && memcmp(mn, "next", 4) == 0) {
            RsTypeKind ety = rsd->template_args[0];
            int esid = rsd->template_arg_sids[0];
            e->type = RS_TY_ENUM;
            e->struct_id = find_or_intern_option_enum(mod, ety, esid);
            return true;
        }
    }
    if (recv->type == RS_TY_SLICE && ac == 0 &&
        ((ml == 14 && memcmp(mn, "with_state_ids", 14) == 0) ||
         (ml == 16 && memcmp(mn, "with_pattern_ids", 16) == 0))) {
        RS_SHIM(RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER, e->span);
        if (recv->struct_id >= 0 &&
            (size_t)recv->struct_id < mod->slice_count) {
            const RsSliceDef *sl = &mod->slices[recv->struct_id];
            const char *want = (ml == 14) ? "StateID" : "PatternID";
            size_t want_len = (ml == 14) ? 7 : 9;
            RsTypeKind idt = RS_TY_I64;
            int idsid = -1;
            for (size_t si = 0; si < mod->struct_count; si++) {
                const RsStructDef *sd = &mod->structs[si];
                bool match = (sd->name_len == want_len &&
                              memcmp(sd->name, want, want_len) == 0) ||
                             (sd->name_len > want_len + 2 &&
                              memcmp(sd->name + sd->name_len - want_len, want, want_len) == 0 &&
                              sd->name[sd->name_len - want_len - 2] == '_' &&
                              sd->name[sd->name_len - want_len - 1] == '_');
                if (match) { idt = RS_TY_STRUCT; idsid = (int)si; break; }
            }
            RsTypeKind tt[2] = { idt, sl->elem_type };
            int ts[2] = { idsid, sl->elem_struct_id };
            int tid = rs_intern_tuple(mod, tt, ts, 2);
            int isid = rs_intern_abstract_iter(mod, RS_TY_TUPLE, tid);
            e->type = RS_TY_STRUCT;
            e->struct_id = isid;
            return true;
        }
        e->type = RS_TY_UNKNOWN;
        e->struct_id = -1;
        return true;
    }
    if (recv->type == RS_TY_SLICE &&
        ((ac == 0 && ((ml == 6 && memcmp(mn, "copied", 6) == 0) ||
                      (ml == 6 && memcmp(mn, "cloned", 6) == 0))))) {
        e->type = recv->type;
        e->struct_id = recv->struct_id;
        e->elem_type = recv->elem_type;
        e->elem_struct_id = recv->elem_struct_id;
        return true;
    }
    if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->slice_count &&
        ((ac == 0 && ml == 3 && memcmp(mn, "rev", 3) == 0) ||
         (ac == 1 && ((ml == 4 && memcmp(mn, "take", 4) == 0) ||
                      (ml == 4 && memcmp(mn, "skip", 4) == 0))))) {
        const RsSliceDef *sl = &mod->slices[recv->struct_id];
        int slice_iter = rs_intern_slice_iter(mod, sl->elem_type,
                                              sl->elem_struct_id, sl->is_mut);
        int base_sid = mod->iters[slice_iter].struct_id;
        if (ac == 0) {
            e->type = RS_TY_STRUCT;
            e->struct_id = base_sid;
            e->u.method_call.recv_struct_id = recv->struct_id;
            return true;
        }
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = ml == 4 && memcmp(mn, "take", 4) == 0
                       ? RS_ITER_TAKE : RS_ITER_SKIP;
        def.base1 = slice_iter;
        def.item_type = sl->elem_type;
        def.item_sid = sl->elem_struct_id;
        def.option_enum = iter_option_enum(mod, sl->elem_type, sl->elem_struct_id);
        def.state_type = RS_TY_USIZE;
        def.state_sid = -1;
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->slice_count &&
        ac == 1 && ml == 3 && memcmp(mn, "map", 3) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (cf) {
            const RsSliceDef *sl = &mod->slices[recv->struct_id];
            int slice_iter = rs_intern_slice_iter(mod, sl->elem_type,
                                                  sl->elem_struct_id, sl->is_mut);
            int cfidx = (int)(cf - mod->fns);
            RsIterDef base = mod->iters[slice_iter];
            iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
            check_fn_once(mod, &mod->fns[cfidx]);
            cf = &mod->fns[cfidx];
            RsIterDef def;
            memset(&def, 0, sizeof(def));
            def.kind = RS_ITER_MAP;
            def.base1 = slice_iter;
            def.fn_idx = cfidx;
            def.item_type = cf->ret_type;
            def.item_sid = cf->ret_struct_id;
            def.option_enum = iter_option_enum(mod, def.item_type, def.item_sid);
            e->type = RS_TY_STRUCT;
            e->struct_id = push_iter_type(mod, def);
            e->u.method_call.recv_struct_id = recv->struct_id;
            return true;
        }
    }
    if (recv->type == RS_TY_SLICE && ac == 0 &&
        ml == 9 && memcmp(mn, "enumerate", 9) == 0) {
        if (recv->struct_id < 0 ||
            (size_t)recv->struct_id >= mod->slice_count)
            return false;
        const RsSliceDef *sl = &mod->slices[recv->struct_id];
        e->type = RS_TY_STRUCT;
        e->struct_id = rs_intern_enumerate_iter(mod, sl->elem_type,
                                                sl->elem_struct_id, sl->is_mut);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (recv->type == RS_TY_SLICE && ac == 1 &&
        ((ml == 7 && memcmp(mn, "windows", 7) == 0) ||
         (ml == 6 && memcmp(mn, "chunks", 6) == 0) ||
         (ml == 12 && memcmp(mn, "chunks_exact", 12) == 0) ||
         (ml == 7 && memcmp(mn, "rchunks", 7) == 0))) {
        const RsSliceDef *sl = &mod->slices[recv->struct_id];
        int slid = rs_intern_slice(mod, sl->elem_type, sl->elem_struct_id, false);
        e->type = RS_TY_STRUCT;
        e->struct_id = rs_intern_abstract_iter(mod, RS_TY_SLICE, slid);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ml == 5 && memcmp(mn, "lines", 5) == 0 &&
        recv->type == RS_TY_SLICE) {
        int line_sl = rs_intern_slice(mod, RS_TY_U8, -1, false);
        e->type = RS_TY_STRUCT;
        e->struct_id = rs_intern_abstract_iter(mod, RS_TY_SLICE, line_sl);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ml == 12 && memcmp(mn, "char_indices", 12) == 0 &&
        recv->type == RS_TY_SLICE) {
        RsTypeKind ttypes[2] = { RS_TY_USIZE, RS_TY_U32 };
        int tsids[2] = { -1, -1 };
        int tid = rs_intern_tuple(mod, ttypes, tsids, 2);
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_CHAR_INDICES;
        def.item_type = RS_TY_TUPLE;
        def.item_sid = tid;
        def.option_enum = iter_option_enum(mod, RS_TY_TUPLE, tid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    int rdef = recv->type == RS_TY_STRUCT ? iter_def_of(mod, recv->struct_id) : -1;
    if (rdef < 0 && recv->type == RS_TY_STRUCT && recv->struct_id >= 0) {
        if (ensure_struct_iter_def(mod, recv->struct_id, &rdef)) {
            e->u.method_call.recv_struct_id = recv->struct_id;
        }
    }
    if (rdef < 0) return false;
    const RsIterDef *rd = &mod->iters[rdef];
    if (ac == 0 && ml == 6 && memcmp(mn, "by_ref", 6) == 0) {
        e->type = recv->type;
        e->struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ((ml == 6 && memcmp(mn, "copied", 6) == 0) ||
                    (ml == 6 && memcmp(mn, "cloned", 6) == 0))) {
        e->type = recv->type;
        e->struct_id = recv->struct_id;
        return true;
    }
    if (ac == 1 && ((ml == 4 && memcmp(mn, "take", 4) == 0) ||
                    (ml == 4 && memcmp(mn, "skip", 4) == 0))) {
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = ml == 4 && memcmp(mn, "take", 4) == 0
                       ? RS_ITER_TAKE : RS_ITER_SKIP;
        def.base1 = rdef;
        def.item_type = rd->item_type;
        def.item_sid = rd->item_sid;
        def.option_enum = rd->option_enum;
        def.state_type = RS_TY_USIZE;
        def.state_sid = -1;
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    if (ac == 0 && ml == 9 && memcmp(mn, "enumerate", 9) == 0) {
        RsTypeKind tt[2] = { RS_TY_USIZE, rd->item_type };
        int ts[2] = { -1, rd->item_sid };
        int tid = rs_intern_tuple(mod, tt, ts, 2);
        int sid = rs_intern_abstract_iter(mod, RS_TY_TUPLE, tid);
        e->type = RS_TY_STRUCT;
        e->struct_id = sid;
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ml == 3 && memcmp(mn, "rev", 3) == 0) {
        e->type = recv->type;
        e->struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ml == 7 && memcmp(mn, "collect", 7) == 0) {
        RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
        if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
            (size_t)e->struct_id < mod->struct_count) {
            const RsStructDef *csd = &mod->structs[e->struct_id];
            if (type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec")) {
                e->elem_type = rd->item_type;
                e->elem_struct_id = rd->item_sid;
                e->u.method_call.recv_struct_id = recv->struct_id;
                return true;
            }
        }
        int vec_sid = rs_find_struct(mod, "Vec", 3);
        if (vec_sid >= 0 && mod->structs[vec_sid].type_param_count == 1) {
            int inst = rs_instantiate_generic_struct(mod, vec_sid,
                                                     rd->item_type, rd->item_sid,
                                                     e->span);
            if (inst >= 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = inst;
                e->elem_type = rd->item_type;
                e->elem_struct_id = rd->item_sid;
                e->u.method_call.recv_struct_id = recv->struct_id;
                return true;
            }
        }
        return false;
    }
    if (ac == 0 && ml == 3 && memcmp(mn, "len", 3) == 0) {
        e->type = RS_TY_USIZE;
        e->struct_id = -1;
        return true;
    }
    if (ac == 0 && ((ml == 4 && memcmp(mn, "next", 4) == 0) ||
                    (ml == 9 && memcmp(mn, "next_back", 9) == 0) ||
                    (ml == 3 && memcmp(mn, "min", 3) == 0) ||
                    (ml == 3 && memcmp(mn, "max", 3) == 0))) {
        e->type = RS_TY_ENUM;
        e->struct_id = rd->option_enum;
        return true;
    }
    if (ac == 1 && ml == 3 && memcmp(mn, "nth", 3) == 0) {
        e->type = RS_TY_ENUM;
        e->struct_id = rd->option_enum;
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 1 && ml == 4 && memcmp(mn, "find", 4) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (cf) {
            int cfidx = (int)(cf - mod->fns);
            RsIterDef base = mod->iters[rdef];
            iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
            check_fn_once(mod, &mod->fns[cfidx]);
        }
        e->type = RS_TY_ENUM;
        e->struct_id = rd->option_enum;
        return true;
    }
    if (ac == 1 && (ml == 3 && memcmp(mn, "map", 3) == 0)) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        RsIterDef base = mod->iters[rdef];
        iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
        check_fn_once(mod, &mod->fns[cfidx]);
        cf = &mod->fns[cfidx];
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_MAP;
        def.base1 = rdef;
        def.fn_idx = cfidx;
        def.item_type = cf->ret_type;
        def.item_sid = cf->ret_struct_id;
        def.option_enum = iter_option_enum(mod, def.item_type, def.item_sid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    if (ac == 1 && ml == 6 && memcmp(mn, "filter", 6) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        if (cf->param_count > cf->closure_cap_count)
            patch_closure_item_type(mod, (RsFn *)cf, 0, rd->item_type, rd->item_sid);
        check_fn_once(mod, &mod->fns[cfidx]);
        cf = &mod->fns[cfidx];
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_FILTER;
        def.base1 = rdef;
        def.fn_idx = cfidx;
        def.item_type = rd->item_type;
        def.item_sid = rd->item_sid;
        def.option_enum = rd->option_enum;
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 1 && ((ml == 10 && memcmp(mn, "take_while", 10) == 0) ||
                    (ml == 10 && memcmp(mn, "skip_while", 10) == 0))) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        if (cf->param_count > cf->closure_cap_count)
            patch_closure_item_type(mod, (RsFn *)cf, 0, rd->item_type, rd->item_sid);
        check_fn_once(mod, &mod->fns[cfidx]);
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = ml == 10 && memcmp(mn, "take_while", 10) == 0
                       ? RS_ITER_TAKE_WHILE : RS_ITER_SKIP_WHILE;
        def.base1 = rdef;
        def.fn_idx = cfidx;
        def.item_type = rd->item_type;
        def.item_sid = rd->item_sid;
        def.option_enum = rd->option_enum;
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 1 && ml == 10 && memcmp(mn, "filter_map", 10) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (!cf && e->u.method_call.args.items[0] &&
            e->u.method_call.args.items[0]->kind == RS_EXPR_DEFAULT) {
            RS_SHIM(RS_SHIM_CHECK_ITERATOR_ADAPTER_PLACEHOLDER, e->span);
            e->type = recv->type;
            e->struct_id = recv->struct_id;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            return true;
        }
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        RsIterDef base = mod->iters[rdef];
        bool explicit_ret = mod->fns[cfidx].ret_type == RS_TY_ENUM &&
            mod->fns[cfidx].ret_struct_id >= 0 && !mod->fns[cfidx].inferred_ret;
        int out_ph = explicit_ret ? mod->fns[cfidx].ret_struct_id
                                  : iter_placeholder_option(mod);
        if (!explicit_ret) {
            mod->fns[cfidx].ret_type = RS_TY_ENUM;
            mod->fns[cfidx].ret_struct_id = out_ph;
            mod->fns[cfidx].inferred_ret = false;
        }
        iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
        check_fn_once(mod, &mod->fns[cfidx]);
        cf = &mod->fns[cfidx];
        RsExpr *pe = find_some_payload_expr(cf->body.tail);
        if (pe && !explicit_ret)
            iter_option_set_payload(mod, out_ph, pe->type, pe->struct_id);
        const RsEnumDef *oed = &mod->enums[out_ph];
        int some_v = rs_find_enum_variant(oed, "Some", 4);
        if (some_v < 0) return false;
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_FILTER_MAP;
        def.base1 = rdef;
        def.fn_idx = cfidx;
        def.item_type = oed->variants[some_v].payload_type;
        def.item_sid = oed->variants[some_v].payload_struct_id;
        def.option_enum = iter_option_enum(mod, def.item_type, def.item_sid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    if (ac == 2 && ml == 4 && memcmp(mn, "scan", 4) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[1]);
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        RsExpr *st = e->u.method_call.args.items[0];
        bool bare_none = st && st->kind == RS_EXPR_VAR && st->u.var.len == 4 &&
                         memcmp(st->u.var.name, "None", 4) == 0;
        int state_oeid = -1;
        RsTypeKind state_ty = st->type;
        int state_sid = st->struct_id;
        if (bare_none) {
            state_oeid = iter_placeholder_option(mod);
            state_ty = RS_TY_ENUM;
            state_sid = state_oeid;
            st->kind = RS_EXPR_PATH;
            st->type = RS_TY_ENUM;
            st->struct_id = state_oeid;
            const RsEnumDef *sed = &mod->enums[state_oeid];
            st->u.path.type_name = sed->name;
            st->u.path.type_len = sed->name_len;
            st->u.path.member = "None";
            st->u.path.member_len = 4;
            st->u.path.is_call = false;
            st->u.path.args.count = 0;
            st->u.path.args.items = NULL;
            st->u.path.args.cap = 0;
        }
        RsIterDef base = mod->iters[rdef];
        bool explicit_ret = mod->fns[cfidx].ret_type == RS_TY_ENUM &&
            mod->fns[cfidx].ret_struct_id >= 0 && !mod->fns[cfidx].inferred_ret;
        int out_ph = explicit_ret ? mod->fns[cfidx].ret_struct_id
                                  : iter_placeholder_option(mod);
        if (!explicit_ret) {
            mod->fns[cfidx].ret_type = RS_TY_ENUM;
            mod->fns[cfidx].ret_struct_id = out_ph;
            mod->fns[cfidx].inferred_ret = false;
        }
        iter_patch_closure(mod, &mod->fns[cfidx], &base, true, state_ty, state_sid);
        check_fn_once(mod, &mod->fns[cfidx]);
        cf = &mod->fns[cfidx];
        if (bare_none && cf->param_count > cf->closure_cap_count) {
            const RsParam *sp = &cf->params[0];
            RsExpr *ra = find_method_arg_block(&cf->body, sp->name, sp->name_len,
                                               "replace", 7);
            if (ra) iter_option_set_payload(mod, state_oeid, ra->type, ra->struct_id);
        }
        RsExpr *pe = find_some_payload_expr(cf->body.tail);
        if (pe && !explicit_ret)
            iter_option_set_payload(mod, out_ph, pe->type, pe->struct_id);
        const RsEnumDef *oed = &mod->enums[out_ph];
        int some_v = rs_find_enum_variant(oed, "Some", 4);
        if (some_v < 0) return false;
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_SCAN;
        def.base1 = rdef;
        def.fn_idx = cfidx;
        def.state_type = state_ty;
        def.state_sid = state_sid;
        def.item_type = oed->variants[some_v].payload_type;
        def.item_sid = oed->variants[some_v].payload_struct_id;
        def.option_enum = iter_option_enum(mod, def.item_type, def.item_sid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    if (ac == 1 && ml == 5 && memcmp(mn, "chain", 5) == 0) {
        const RsExpr *other = e->u.method_call.args.items[0];
        int b2 = other->type == RS_TY_STRUCT ? iter_def_of(mod, other->struct_id) : -1;
        if (b2 < 0) return false;
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_CHAIN;
        def.base1 = rdef;
        def.base2 = b2;
        def.item_type = rd->item_type;
        def.item_sid = rd->item_sid;
        def.option_enum = rd->option_enum;
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        return true;
    }
    return false;
}

static bool is_option_result_method_value(const char *tn, size_t tl,
                                          const char *mn, size_t ml) {
    bool is_optres =
        (tl == 6 && (memcmp(tn, "Option", 6) == 0 ||
                     memcmp(tn, "Result", 6) == 0)) ||
        (tl > 8 && (memcmp(tn, "Option__", 8) == 0 ||
                    memcmp(tn, "Result__", 8) == 0));
    if (!is_optres) return false;
    static const char *const methods[] = {
        "ok", "err", "flatten", "transpose", "map", "and_then", "or_else",
        "filter", "is_some", "is_none", "is_ok", "is_err", "is_some_and",
        "is_ok_and", "unwrap", "unwrap_or", "unwrap_or_else",
        "unwrap_or_default", "expect", "as_ref", "as_mut", "take", "replace",
        "clone", "iter", "into_iter", "as_deref"
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        size_t l = strlen(methods[i]);
        if (l == ml && memcmp(methods[i], mn, ml) == 0) return true;
    }
    return false;
}

static void patch_closure_captures_from_ctx(RsCheckCtx *ctx, const RsExpr *e) {
    if (!e || e->kind != RS_EXPR_VAR || e->u.var.len < 12 ||
        memcmp(e->u.var.name, "_rs_closure_", 12) != 0)
        return;
    const RsFn *cf = find_fn(ctx->mod, e->u.var.name, e->u.var.len);
    if (!cf || cf->closure_cap_count == 0) return;
    RsFn *mcf = (RsFn *)cf;
    size_t call_arity = mcf->param_count >= mcf->closure_cap_count
                            ? mcf->param_count - mcf->closure_cap_count : 0;
    for (size_t ci = call_arity; ci < mcf->param_count; ci++) {
        RsParam *cp = &mcf->params[ci];
        if (!rs_type_is_unresolved(cp->type)) continue;
        const RsSym *sym = find_sym(ctx, cp->name, cp->name_len);
        if (sym && !rs_type_is_unresolved(sym->type)) {
            cp->type = sym->type;
            cp->struct_id = sym->struct_id;
            cp->elem_type = sym->elem_type;
            cp->elem_struct_id = sym->elem_struct_id;
            cp->array_len = sym->array_len;
            mcf->checked = false;
        }
    }
}

static const RsFn *find_receiver_method(RsCheckCtx *ctx, const RsExpr *recv,
                                        const char *mname, size_t mlen) {
    if (!recv || !mname) return NULL;
    RsTypeKind rt = recv->type;
    int sid = recv->struct_id;
    for (int depth = 0; depth < 4 && rt == RS_TY_PTR && sid >= 0 &&
                        (size_t)sid < ctx->mod->ptr_count; depth++) {
        const RsPtrDef *pd = &ctx->mod->ptrs[sid];
        rt = pd->elem_type;
        sid = pd->elem_struct_id;
    }
    const char *tn = NULL;
    size_t tl = 0;
    if (rt == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < ctx->mod->struct_count) {
        tn = ctx->mod->structs[sid].name;
        tl = ctx->mod->structs[sid].name_len;
    } else if (rt == RS_TY_ENUM && sid >= 0 &&
               (size_t)sid < ctx->mod->enum_count) {
        tn = ctx->mod->enums[sid].name;
        tl = ctx->mod->enums[sid].name_len;
    }
    if (!tn) return NULL;
    size_t ctl = tl < 800 ? tl : 800;
    size_t ml = mlen < 160 ? mlen : 160;
    if (ctl + 2 + ml >= 1024) return NULL;
    char mangled[1024];
    memcpy(mangled, tn, ctl);
    mangled[ctl] = '_';
    mangled[ctl + 1] = '_';
    memcpy(mangled + ctl + 2, mname, ml);
    return find_fn(ctx->mod, mangled, ctl + 2 + ml);
}

static bool assoc_candidate_arg0_matches(const RsModule *mod, const RsFn *cf,
                                         const RsExpr *arg) {
    if (!arg || cf->param_count < 1) return true;
    RsTypeKind at = arg->type;
    int asid = arg->struct_id;
    RsTypeKind pt = cf->params[0].type;
    int psid = cf->params[0].struct_id;
    if (at == RS_TY_PTR && asid >= 0 && (size_t)asid < mod->ptr_count &&
        pt == RS_TY_STRUCT) {
        at = mod->ptrs[asid].elem_type;
        asid = mod->ptrs[asid].elem_struct_id;
    } else if (pt == RS_TY_PTR && psid >= 0 &&
               (size_t)psid < mod->ptr_count && at == RS_TY_STRUCT) {
        pt = mod->ptrs[psid].elem_type;
        psid = mod->ptrs[psid].elem_struct_id;
    }
    if (rs_type_is_unresolved(at) || rs_type_is_unresolved(pt)) return true;
    if (at != pt) return false;
    if (at == RS_TY_STRUCT || at == RS_TY_ENUM || at == RS_TY_PTR ||
        at == RS_TY_SLICE)
        return asid == psid;
    return true;
}

static void refine_callee_params_from_args(const RsFn *fn,
                                            const RsExprList *args) {
    if (!fn || !args) return;
    RsFn *mfn = (RsFn *)fn;
    for (size_t i = 0; i < args->count && i < fn->param_count; i++) {
        RsParam *pm = &mfn->params[i];
        if (!rs_type_is_unresolved(pm->type)) continue;
        const RsExpr *arg = args->items[i];
        if (!arg || rs_type_is_unresolved(arg->type) ||
            arg->type == RS_TY_VOID || arg->type == RS_TY_UNKNOWN)
            continue;
        pm->type = arg->type;
        pm->struct_id = arg->struct_id;
        pm->elem_type = arg->elem_type;
        pm->elem_struct_id = arg->elem_struct_id;
        pm->array_len = arg->array_len;
        pm->type_param = NULL;
        pm->type_param_len = 0;
    }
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
        e->type = RS_TY_PTR;
        e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, false);
        e->elem_type = RS_TY_U8;
        e->elem_struct_id = -1;
        break;
    case RS_EXPR_AT_PATTERN:
        break;
    case RS_EXPR_VAR: {
        patch_closure_captures_from_ctx(ctx, e);
        const RsSym *s = find_sym(ctx, e->u.var.name, e->u.var.len);
        if (!s) {
            if (e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0 &&
                e->type == RS_TY_ENUM && e->struct_id >= 0 &&
                (size_t)e->struct_id < ctx->mod->enum_count) {
                const RsEnumDef *ed = &ctx->mod->enums[e->struct_id];
                int vid = rs_find_enum_variant(ed, "None", 4);
                if (vid >= 0) {
                    e->kind = RS_EXPR_PATH;
                    e->u.path.type_name = ed->name;
                    e->u.path.type_len = ed->name_len;
                    e->u.path.member = "None";
                    e->u.path.member_len = 4;
                    e->u.path.is_call = false;
                    e->type = RS_TY_ENUM;
                    e->struct_id = (int)e->struct_id;
                    break;
                }
            }
            int cid = rs_find_const(ctx->mod, e->u.var.name, e->u.var.len);
            if (cid >= 0) {
                const RsConstDef *cd = &ctx->mod->consts[cid];
                e->constant = cid + 1;
                e->type = cd->type;
                e->struct_id = cd->struct_id;
                e->elem_type = cd->elem_type;
                e->elem_struct_id = cd->elem_struct_id;
                e->array_len = cd->array_len;
                e->array_inner_len = cd->array_inner_len;
                break;
            }
            if (e->u.var.len == 24 &&
                memcmp(e->u.var.name, "__cf_generic_trait_const", 24) == 0) {
                e->kind = RS_EXPR_INT;
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                e->u.int_lit.val = 0;
                e->u.int_lit.suffix = RS_TY_USIZE;
                break;
            }
            if ((e->u.var.len == 7 && memcmp(e->u.var.name, "Acquire", 7) == 0) ||
                (e->u.var.len == 7 && memcmp(e->u.var.name, "Relaxed", 7) == 0) ||
                (e->u.var.len == 7 && memcmp(e->u.var.name, "Release", 7) == 0) ||
                (e->u.var.len == 6 && memcmp(e->u.var.name, "AcqRel", 6) == 0) ||
                (e->u.var.len == 6 && memcmp(e->u.var.name, "SeqCst", 6) == 0)) {
                e->kind = RS_EXPR_INT;
                e->type = RS_TY_I32;
                e->struct_id = -1;
                e->u.int_lit.val = 0;
                e->u.int_lit.suffix = RS_TY_I32;
                break;
            }
            {
                const RsFn *ffn = find_fn(ctx->mod, e->u.var.name, e->u.var.len);
                if (!ffn) {
                    const RsFn *ctor = resolve_tuple_struct_ctor_expr(
                        ctx->mod, e, RS_TY_INFER, -1, e->span);
                    if (ctor) ffn = ctor;
                }
                if (ffn) {
                    e->type = RS_TY_PTR;
                    e->struct_id = intern_fn_ptr_type(ctx->mod, ffn);
                    break;
                }
            }
            if ((e->u.var.len == 15 &&
                 memcmp(e->u.var.name, "core::mem::take", 15) == 0) ||
                (e->u.var.len == 4 &&
                 memcmp(e->u.var.name, "drop", 4) == 0)) {
                e->type = RS_TY_PTR;
                e->struct_id = -1;
                break;
            }
            if (ctx->fn && ctx->fn->ret_type == RS_TY_ENUM &&
                ctx->fn->ret_struct_id >= 0 &&
                (size_t)ctx->fn->ret_struct_id < ctx->mod->enum_count) {
                const RsEnumDef *red = &ctx->mod->enums[ctx->fn->ret_struct_id];
                int rvid = (rs_find_enum_variant(red, e->u.var.name, e->u.var.len) >= 0)
                    ? rs_find_enum_variant(red, e->u.var.name, e->u.var.len) : -1;
                if (rvid >= 0) {
                    e->kind = RS_EXPR_PATH;
                    e->u.path.type_name = red->name;
                    e->u.path.type_len = red->name_len;
                    e->u.path.member = red->variants[rvid].name;
                    e->u.path.member_len = red->variants[rvid].name_len;
                    e->u.path.is_call = false;
                    e->type = RS_TY_ENUM;
                    e->struct_id = ctx->fn->ret_struct_id;
                    break;
                }
            }
            if (e->u.var.len > 5 &&
                memcmp(e->u.var.name, "_rs_m", 5) == 0) {
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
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
            int found_eid = -1, found_vid = -1;
            if ((e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0) ||
                (e->u.var.len == 4 && memcmp(e->u.var.name, "Some", 4) == 0)) {
                int oeid = rs_find_enum(ctx->mod, "Option", 6);
                if (oeid >= 0) {
                    int vid = rs_find_enum_variant(&ctx->mod->enums[oeid],
                                                   e->u.var.name, e->u.var.len);
                    if (vid >= 0) {
                        found_eid = oeid;
                        found_vid = vid;
                    }
                }
            } else if ((e->u.var.len == 2 && memcmp(e->u.var.name, "Ok", 2) == 0) ||
                       (e->u.var.len == 3 && memcmp(e->u.var.name, "Err", 3) == 0)) {
                int reid = rs_find_enum(ctx->mod, "Result", 6);
                if (reid >= 0) {
                    int vid = rs_find_enum_variant(&ctx->mod->enums[reid],
                                                   e->u.var.name, e->u.var.len);
                    if (vid >= 0) {
                        found_eid = reid;
                        found_vid = vid;
                    }
                }
            }
            for (size_t li = 0; li < ctx->mod->local_import_count && found_eid < 0; li++) {
                const RsLocalImport *imp = &ctx->mod->local_imports[li];
                if ((ctx->fn && imp->module != ctx->fn->module_id) ||
                    imp->alias_len != e->u.var.len ||
                    memcmp(imp->alias, e->u.var.name, e->u.var.len) != 0)
                    continue;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *ed = &ctx->mod->enums[ei];
                    bool hint_ok = ed->name_len >= imp->enum_hint_len &&
                        memcmp(ed->name + ed->name_len - imp->enum_hint_len,
                               imp->enum_hint, imp->enum_hint_len) == 0;
                    if (!hint_ok) continue;
                    int vid = rs_find_enum_variant(ed, imp->variant, imp->variant_len);
                    if (vid >= 0) {
                        found_eid = (int)ei;
                        found_vid = vid;
                        break;
                    }
                }
                if (found_eid >= 0) break;
            }
            if (found_eid < 0) {
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    int vid = rs_find_enum_variant(&ctx->mod->enums[ei],
                                                   e->u.var.name, e->u.var.len);
                    if (vid >= 0) {
                        if (found_eid >= 0 && found_eid != (int)ei) {
                            found_eid = -2;
                            break;
                        }
                        found_eid = (int)ei;
                        found_vid = vid;
                    }
                }
            }
            if (found_eid >= 0) {
                const RsEnumDef *ed = &ctx->mod->enums[found_eid];
                e->kind = RS_EXPR_PATH;
                e->u.path.type_name = ed->name;
                e->u.path.type_len = ed->name_len;
                e->u.path.member = ed->variants[found_vid].name;
                e->u.path.member_len = ed->variants[found_vid].name_len;
                e->u.path.is_call = false;
                e->type = RS_TY_ENUM;
                e->struct_id = found_eid;
                break;
            }
            if ((e->u.var.len == 5 && memcmp(e->u.var.name, "BYTES", 5) == 0) ||
                (e->u.var.len == 5 && memcmp(e->u.var.name, "ALIGN", 5) == 0) ||
                (e->u.var.len == 5 && memcmp(e->u.var.name, "LANES", 5) == 0)) {
                e->kind = RS_EXPR_INT;
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                e->u.int_lit.val = 16;
                e->u.int_lit.suffix = RS_TY_USIZE;
                break;
            }
            if ((e->u.var.len == 3 && memcmp(e->u.var.name, "new", 3) == 0) ||
                (e->u.var.len == 7 && memcmp(e->u.var.name, "default", 7) == 0) ||
                (e->u.var.len == 8 && memcmp(e->u.var.name, "identity", 8) == 0)) {
                e->type = RS_TY_INFER;
                e->struct_id = -1;
                e->moves = false;
                break;
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "undefined variable '%.*s'",
                                   (int)e->u.var.len, e->u.var.name);
        }
        e->binding = s - ctx->syms;
        if (rs_type_is_unresolved(s->type) && !rs_type_is_unresolved(e->type) &&
            e->type != RS_TY_INFER) {
            RsSym *ms = (RsSym *)s;
            ms->type = e->type;
            ms->struct_id = e->struct_id;
            ms->elem_type = e->elem_type;
            ms->elem_struct_id = e->elem_struct_id;
            ms->array_len = e->array_len;
            ms->array_inner_len = e->array_inner_len;
            if (ctx->fn) {
                size_t pi = (size_t)(ms - ctx->syms);
                if (pi < ctx->fn->param_count) {
                    RsFn *mfn = (RsFn *)ctx->fn;
                    RsParam *pm = &mfn->params[pi];
                    pm->type = e->type;
                    pm->struct_id = e->struct_id;
                    pm->elem_type = e->elem_type;
                    pm->elem_struct_id = e->elem_struct_id;
                    pm->array_len = e->array_len;
                    pm->array_inner_len = e->array_inner_len;
                    pm->type_param = NULL;
                    pm->type_param_len = 0;
                }
                refine_block_refs(ctx, &ctx->fn->body, (int)(ms - ctx->syms),
                                  e->type, e->struct_id);
            }
            if (ms->decl && ms->decl->kind == RS_STMT_LET) {
                ms->decl->u.let_s.type = e->type;
                ms->decl->u.let_s.struct_id = e->struct_id;
                ms->decl->u.let_s.elem_type = e->elem_type;
                ms->decl->u.let_s.elem_struct_id = e->elem_struct_id;
                ms->decl->u.let_s.array_len = e->array_len;
                RsExpr *init = ms->decl->u.let_s.init;
                if (init && (rs_type_is_unresolved(init->type) ||
                             init->type == RS_TY_UNKNOWN)) {
                    init->type = e->type;
                    init->struct_id = e->struct_id;
                    init->elem_type = e->elem_type;
                    init->elem_struct_id = e->elem_struct_id;
                    init->array_len = e->array_len;
                }
            }
        }
        e->type = s->type;
        e->struct_id = s->struct_id;
        e->elem_type = s->elem_type;
        e->elem_struct_id = s->elem_struct_id;
        e->array_len = s->array_len;
        e->array_inner_len = s->array_inner_len;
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
        } else if (e->u.unary.op == RS_UN_DEREF &&
                   e->u.unary.operand->type == RS_TY_STRUCT &&
                   e->u.unary.operand->struct_id >= 0 &&
                   (size_t)e->u.unary.operand->struct_id < ctx->mod->struct_count &&
                   type_name_starts_with_ident(
                       ctx->mod->structs[e->u.unary.operand->struct_id].name,
                       ctx->mod->structs[e->u.unary.operand->struct_id].name_len,
                       "Box")) {
            const RsStructDef *bsd =
                &ctx->mod->structs[e->u.unary.operand->struct_id];
            if (bsd->field_count >= 1 && bsd->fields[0].type == RS_TY_DYN &&
                bsd->fields[0].struct_id >= 0) {
                e->type = RS_TY_DYN;
                e->struct_id = bsd->fields[0].struct_id;
            } else if (bsd->template_arg_count >= 1) {
                e->type = bsd->template_args[0];
                e->struct_id = bsd->template_arg_sids[0];
            } else if (bsd->field_count >= 1) {
                e->type = bsd->fields[0].elem_type;
                e->struct_id = bsd->fields[0].elem_struct_id;
            } else {
                e->type = RS_TY_INFER;
                e->struct_id = -1;
            }
        } else if (e->u.unary.operand->type == RS_TY_STRUCT &&
                   (e->u.unary.op == RS_UN_NEG ||
                    e->u.unary.op == RS_UN_DEREF)) {
            const char *m = (e->u.unary.op == RS_UN_NEG) ? "neg" : "deref";
            const RsFn *fn = find_op_fn(ctx, e->u.unary.operand->struct_id, m, 1);
            if (!desugar_op_call(ctx, e, fn, e->u.unary.operand, NULL)) {
                e->type = e->u.unary.operand->type;
                e->struct_id = e->u.unary.operand->struct_id;
            }
        } else if (e->u.unary.op == RS_UN_DEREF &&
                   e->u.unary.operand->type == RS_TY_TUPLE) {
            e->type = e->u.unary.operand->type;
            e->struct_id = e->u.unary.operand->struct_id;
        } else {
            e->type = e->u.unary.operand->type;
            e->struct_id = e->u.unary.operand->struct_id;
            e->elem_type = e->u.unary.operand->elem_type;
            e->elem_struct_id = e->u.unary.operand->elem_struct_id;
            e->array_len = e->u.unary.operand->array_len;
        }
        break;
    case RS_EXPR_BINARY:
        check_expr(ctx, e->u.binary.lhs);
        check_expr(ctx, e->u.binary.rhs);
        bool lhs_opt_tpl = e->u.binary.lhs->type == RS_TY_ENUM &&
            e->u.binary.lhs->struct_id >= 0 &&
            (size_t)e->u.binary.lhs->struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[e->u.binary.lhs->struct_id].name_len == 6 &&
            (memcmp(ctx->mod->enums[e->u.binary.lhs->struct_id].name,
                    "Option", 6) == 0 ||
             memcmp(ctx->mod->enums[e->u.binary.lhs->struct_id].name,
                    "Result", 6) == 0);
        bool rhs_opt_inst = e->u.binary.rhs->type == RS_TY_ENUM &&
            e->u.binary.rhs->struct_id >= 0 &&
            (size_t)e->u.binary.rhs->struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[e->u.binary.rhs->struct_id].name_len > 8 &&
            memcmp(ctx->mod->enums[e->u.binary.rhs->struct_id].name,
                   "Option", 6) == 0 &&
            ctx->mod->enums[e->u.binary.rhs->struct_id].name[6] == '_' &&
            ctx->mod->enums[e->u.binary.rhs->struct_id].name[7] == '_';
        bool rhs_opt_tpl = e->u.binary.rhs->type == RS_TY_ENUM &&
            e->u.binary.rhs->struct_id >= 0 &&
            (size_t)e->u.binary.rhs->struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[e->u.binary.rhs->struct_id].name_len == 6 &&
            (memcmp(ctx->mod->enums[e->u.binary.rhs->struct_id].name,
                    "Option", 6) == 0 ||
             memcmp(ctx->mod->enums[e->u.binary.rhs->struct_id].name,
                    "Result", 6) == 0);
        bool lhs_opt_inst = e->u.binary.lhs->type == RS_TY_ENUM &&
            e->u.binary.lhs->struct_id >= 0 &&
            (size_t)e->u.binary.lhs->struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[e->u.binary.lhs->struct_id].name_len > 8 &&
            memcmp(ctx->mod->enums[e->u.binary.lhs->struct_id].name,
                   "Option", 6) == 0 &&
            ctx->mod->enums[e->u.binary.lhs->struct_id].name[6] == '_' &&
            ctx->mod->enums[e->u.binary.lhs->struct_id].name[7] == '_';
        if (rs_type_is_unresolved(e->u.binary.lhs->type) &&
            !rs_type_is_unresolved(e->u.binary.rhs->type) &&
            e->u.binary.rhs->type != RS_TY_VOID) {
            contextualize_arg(ctx, e->u.binary.lhs, e->u.binary.rhs->type,
                              e->u.binary.rhs->struct_id);
            e->u.binary.lhs->type = e->u.binary.rhs->type;
            e->u.binary.lhs->struct_id = e->u.binary.rhs->struct_id;
            e->u.binary.lhs->elem_type = e->u.binary.rhs->elem_type;
            e->u.binary.lhs->elem_struct_id = e->u.binary.rhs->elem_struct_id;
            e->u.binary.lhs->array_len = e->u.binary.rhs->array_len;
        } else if (rs_type_is_unresolved(e->u.binary.rhs->type) &&
                   !rs_type_is_unresolved(e->u.binary.lhs->type) &&
                   e->u.binary.lhs->type != RS_TY_VOID) {
            contextualize_arg(ctx, e->u.binary.rhs, e->u.binary.lhs->type,
                              e->u.binary.lhs->struct_id);
            e->u.binary.rhs->type = e->u.binary.lhs->type;
            e->u.binary.rhs->struct_id = e->u.binary.lhs->struct_id;
            e->u.binary.rhs->elem_type = e->u.binary.lhs->elem_type;
            e->u.binary.rhs->elem_struct_id = e->u.binary.lhs->elem_struct_id;
            e->u.binary.rhs->array_len = e->u.binary.lhs->array_len;
        } else if (lhs_opt_tpl && rhs_opt_inst) {
            contextualize_arg(ctx, e->u.binary.lhs, e->u.binary.rhs->type,
                              e->u.binary.rhs->struct_id);
            e->u.binary.lhs->type = e->u.binary.rhs->type;
            e->u.binary.lhs->struct_id = e->u.binary.rhs->struct_id;
        } else if (rhs_opt_tpl && lhs_opt_inst) {
            contextualize_arg(ctx, e->u.binary.rhs, e->u.binary.lhs->type,
                              e->u.binary.lhs->struct_id);
            e->u.binary.rhs->type = e->u.binary.lhs->type;
            e->u.binary.rhs->struct_id = e->u.binary.lhs->struct_id;
        }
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
            e->struct_id = -1;
            break;
        default:
            e->type = e->u.binary.lhs->type;
            e->struct_id = e->u.binary.lhs->struct_id;
            e->elem_type = e->u.binary.lhs->elem_type;
            e->elem_struct_id = e->u.binary.lhs->elem_struct_id;
            e->array_len = e->u.binary.lhs->array_len;
            e->array_inner_len = e->u.binary.lhs->array_inner_len;
            break;
        }
        break;
    case RS_EXPR_CAST:
        check_expr(ctx, e->u.cast.expr);
        if (e->u.cast.target == RS_TY_DYN &&
            e->u.cast.target_struct_id >= 0 &&
            (size_t)e->u.cast.target_struct_id < ctx->mod->dyn_count) {
            const RsDynDef *dd = &ctx->mod->dyns[e->u.cast.target_struct_id];
            if (rs_find_trait(ctx->mod, dd->trait_name, dd->trait_len) < 0 &&
                !is_builtin_trait_name_mangled(dd->trait_name, dd->trait_len)) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown trait '%.*s' in dyn Trait",
                                       (int)dd->trait_len, dd->trait_name);
            }
        }
        e->type = e->u.cast.target;
        e->struct_id = e->u.cast.target_struct_id;
        break;
    case RS_EXPR_SIZEOF:
        e->type = RS_TY_USIZE;
        break;
    case RS_EXPR_DEFAULT:
        break;
    case RS_EXPR_RANGE: {
        if (e->u.range_expr.lo) check_expr(ctx, e->u.range_expr.lo);
        if (e->u.range_expr.hi) check_expr(ctx, e->u.range_expr.hi);
        if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
            (size_t)e->struct_id < ctx->mod->struct_count) {
            const RsStructDef *rsd = &ctx->mod->structs[e->struct_id];
            if (rsd->iter_def == 0 && rsd->field_count >= 2 &&
                rsd->name_len >= 5 && memcmp(rsd->name, "Range", 5) == 0)
                break;
        }
        RsTypeKind it = RS_TY_I64;
        if (e->u.range_expr.hi &&
            e->u.range_expr.hi->type != RS_TY_INFER)
            it = e->u.range_expr.hi->type;
        else if (e->u.range_expr.lo &&
                 e->u.range_expr.lo->type != RS_TY_INFER)
            it = e->u.range_expr.lo->type;
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_RANGE;
        def.item_type = it;
        def.item_sid = -1;
        def.option_enum = iter_option_enum(ctx->mod, it, -1);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(ctx->mod, def);
        break;
    }
    case RS_EXPR_CALL: {
        if (!e->u.call.callee_expr && check_simd_intrinsic(ctx, e)) break;
        if (!e->u.call.callee_expr && e->u.call.name_len == 18 &&
            memcmp(e->u.call.name, "__cf_str_from_utf8", 18) == 0 &&
            e->u.call.args.count == 1) {
            check_expr(ctx, e->u.call.args.items[0]);
            int sl = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
            int ue_sid = -1;
            for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                const RsStructDef *sd = &ctx->mod->structs[si];
                if (sd->name_len >= 8 &&
                    memcmp(sd->name + sd->name_len - 8, "Utf8Error", 8) == 0) {
                    ue_sid = (int)si;
                    break;
                }
            }
            RsTypeKind ety = ue_sid >= 0 ? RS_TY_STRUCT : RS_TY_UNKNOWN;
            e->type = RS_TY_ENUM;
            e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_SLICE, sl,
                                                      ety, ue_sid);
            break;
        }
        if (!e->u.call.callee_expr && e->u.call.name_len == 12 &&
            memcmp(e->u.call.name, "__cf_from_fn", 12) == 0 &&
            e->u.call.args.count == 1) {
            check_expr(ctx, e->u.call.args.items[0]);
            const RsFn *cf = iter_closure(ctx->mod, e->u.call.args.items[0]);
            if (cf) {
                int cfidx = (int)(cf - ctx->mod->fns);
                if (cf->inferred_ret && !cf->checked)
                    check_fn_once(ctx->mod, &ctx->mod->fns[cfidx]);
                cf = &ctx->mod->fns[cfidx];
                RsTypeKind ret = cf->ret_type;
                int retsid = cf->ret_struct_id;
                RsTypeKind it = RS_TY_INFER;
                int isid = -1;
                if (ret == RS_TY_ENUM && retsid >= 0 &&
                    (size_t)retsid < ctx->mod->enum_count) {
                    const RsEnumDef *red = &ctx->mod->enums[retsid];
                    int sv = rs_find_enum_variant(red, "Some", 4);
                    if (sv >= 0 && red->variants[sv].has_payload) {
                        it = red->variants[sv].payload_type;
                        isid = red->variants[sv].payload_struct_id;
                    }
                }
                RsIterDef def;
                memset(&def, 0, sizeof(def));
                def.kind = RS_ITER_FROM_FN;
                def.fn_idx = cfidx;
                def.item_type = it;
                def.item_sid = isid;
                def.option_enum = (ret == RS_TY_ENUM && retsid >= 0)
                                      ? retsid : iter_option_enum(ctx->mod, it, isid);
                e->type = RS_TY_STRUCT;
                e->struct_id = push_iter_type(ctx->mod, def);
                break;
            }
            e->type = rs_type_unknown(ctx->mod, e->span,
                                      RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER,
                                      "from_fn closure type unknown");
            e->struct_id = -1;
            break;
        }
        if (e->u.call.callee_expr) {
            check_expr(ctx, e->u.call.callee_expr);
            for (size_t i = 0; i < e->u.call.args.count; i++)
                check_expr(ctx, e->u.call.args.items[i]);
            const RsExpr *ce = e->u.call.callee_expr;
            e->type = ce->type;
            e->struct_id = ce->struct_id;
            if (ce->type == RS_TY_DYN && ce->struct_id >= 0 &&
                (size_t)ce->struct_id < ctx->mod->dyn_count &&
                ctx->mod->dyns[ce->struct_id].is_fn) {
                const RsDynDef *dd = &ctx->mod->dyns[ce->struct_id];
                for (size_t ai = 0; ai < e->u.call.args.count &&
                                   ai < dd->fn_arg_count; ai++) {
                    contextualize_arg(ctx, e->u.call.args.items[ai],
                                      dd->fn_arg_types[ai],
                                      dd->fn_arg_sids[ai]);
                }
                e->type = dd->fn_ret_type;
                e->struct_id = dd->fn_ret_sid;
                break;
            }
            if (e->type == RS_TY_PTR) {
                if (ce->struct_id >= 0 &&
                    (size_t)ce->struct_id < ctx->mod->ptr_count &&
                    ctx->mod->ptrs[ce->struct_id].is_fn) {
                    const RsPtrDef *fpd = &ctx->mod->ptrs[ce->struct_id];
                    for (size_t ai = 0; ai < e->u.call.args.count &&
                                       ai < fpd->fn_arg_count; ai++) {
                        contextualize_arg(ctx, e->u.call.args.items[ai],
                                          fpd->fn_arg_types[ai],
                                          fpd->fn_arg_sids[ai]);
                    }
                    e->type = fpd->fn_ret_type;
                    e->struct_id = fpd->fn_ret_sid;
                } else {
                    e->type = RS_TY_INFER;
                }
            }
            break;
        }
        const RsFn *fn = find_fn(ctx->mod, e->u.call.name, e->u.call.name_len);
        if (!fn && e->u.call.name_len > 0 &&
            !find_sym(ctx, e->u.call.name, e->u.call.name_len)) {
            for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                const RsFn *cf = &ctx->mod->fns[fi];
                if (cf->name_len <= e->u.call.name_len + 2) continue;
                if (cf->name[cf->name_len - e->u.call.name_len - 2] != '_' ||
                    cf->name[cf->name_len - e->u.call.name_len - 1] != '_')
                    continue;
                if (memcmp(cf->name + cf->name_len - e->u.call.name_len,
                           e->u.call.name, e->u.call.name_len) != 0)
                    continue;
                if (ctx->fn && cf->module_id != ctx->fn->module_id) continue;
                fn = cf;
                RS_SHIM(RS_SHIM_CHECK_LOCAL_CALLABLE, e->span);
                break;
            }
        }
        if (fn) {
            bool defer_closure = false;
            if (fn->name_len >= 12 &&
                memcmp(fn->name, "_rs_closure_", 12) == 0) {
                for (size_t pi = 0; pi < fn->param_count; pi++)
                    if (rs_type_is_unresolved(fn->params[pi].type) ||
                        fn->params[pi].type == RS_TY_UNKNOWN) {
                        defer_closure = true;
                        break;
                    }
            }
            if (fn->inferred_ret && !fn->checked && !defer_closure)
                check_fn_once(ctx->mod, (RsFn *)fn);
            if (e->u.call.args.count != fn->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "function '%.*s' expects %zu argument(s), got %zu",
                                       (int)fn->name_len, fn->name,
                                       fn->param_count, e->u.call.args.count);
            }
            for (size_t i = 0; i < e->u.call.args.count; i++) {
                RsExpr *arg = e->u.call.args.items[i];
                if (i < fn->param_count)
                    contextualize_arg(ctx, arg, fn->params[i].type,
                                      fn->params[i].struct_id);
                check_expr(ctx, arg);
                if (arg->kind == RS_EXPR_TUPLE_LIT &&
                    i < fn->param_count &&
                    fn->params[i].type == RS_TY_TUPLE &&
                    fn->params[i].struct_id >= 0) {
                    arg->struct_id = fn->params[i].struct_id;
                }
            }
            refine_callee_params_from_args(fn, &e->u.call.args);
            if (fn->inferred_ret && !fn->checked &&
                fn->name_len >= 12 &&
                memcmp(fn->name, "_rs_closure_", 12) == 0) {
                bool still_unresolved = false;
                for (size_t pi = 0; pi < fn->param_count; pi++)
                    if (rs_type_is_unresolved(fn->params[pi].type) ||
                        fn->params[pi].type == RS_TY_UNKNOWN) {
                        still_unresolved = true;
                        break;
                    }
                if (!still_unresolved)
                    check_fn_once(ctx->mod, (RsFn *)fn);
            }
            e->callee = fn;
            e->type = fn->ret_type;
            e->struct_id = fn->ret_struct_id;
        } else {
            for (size_t i = 0; i < e->u.call.args.count; i++)
                check_expr(ctx, e->u.call.args.items[i]);
        }
        if (fn) {
        } else if (!e->u.call.callee_expr && e->u.call.name_len > 0 &&
                   find_sym(ctx, e->u.call.name, e->u.call.name_len)) {
            RS_SHIM(RS_SHIM_CHECK_LOCAL_CALLABLE, e->span);
            const RsSym *sym = find_sym(ctx, e->u.call.name,
                                        e->u.call.name_len);
            RsExpr *ce = rs_new_expr(&ctx->mod->arena, RS_EXPR_VAR, e->span);
            ce->u.var.name = e->u.call.name;
            ce->u.var.len = e->u.call.name_len;
            ce->binding = (unsigned)(sym - ctx->syms);
            ce->type = sym->type;
            ce->struct_id = sym->struct_id;
            ce->elem_type = sym->elem_type;
            ce->elem_struct_id = sym->elem_struct_id;
            ce->array_len = sym->array_len;
            e->u.call.callee_expr = ce;
            e->type = sym->type;
            e->struct_id = sym->struct_id;
            e->elem_type = sym->elem_type;
            e->elem_struct_id = sym->elem_struct_id;
            e->array_len = sym->array_len;
            if (sym->type == RS_TY_DYN && sym->struct_id >= 0 &&
                (size_t)sym->struct_id < ctx->mod->dyn_count &&
                ctx->mod->dyns[sym->struct_id].is_fn) {
                const RsDynDef *dd = &ctx->mod->dyns[sym->struct_id];
                for (size_t ai = 0; ai < e->u.call.args.count &&
                                   ai < dd->fn_arg_count; ai++)
                    contextualize_arg(ctx, e->u.call.args.items[ai],
                                      dd->fn_arg_types[ai],
                                      dd->fn_arg_sids[ai]);
                e->type = dd->fn_ret_type;
                e->struct_id = dd->fn_ret_sid;
            } else if (sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
                       (size_t)sym->struct_id < ctx->mod->ptr_count &&
                       ctx->mod->ptrs[sym->struct_id].is_fn) {
                const RsPtrDef *fpd = &ctx->mod->ptrs[sym->struct_id];
                for (size_t ai = 0; ai < e->u.call.args.count &&
                                   ai < fpd->fn_arg_count; ai++)
                    contextualize_arg(ctx, e->u.call.args.items[ai],
                                      fpd->fn_arg_types[ai],
                                      fpd->fn_arg_sids[ai]);
                e->type = fpd->fn_ret_type;
                e->struct_id = fpd->fn_ret_sid;
            }
        } else if (e->u.call.name_len == 4 &&
                   memcmp(e->u.call.name, "once", 4) == 0 &&
                   e->u.call.args.count == 1) {
            const RsExpr *arg = e->u.call.args.items[0];
            RsIterDef def;
            memset(&def, 0, sizeof(def));
            def.kind = RS_ITER_ONCE;
            def.item_type = arg->type;
            def.item_sid = arg->struct_id;
            def.option_enum = iter_option_enum(ctx->mod, def.item_type, def.item_sid);
            e->type = RS_TY_STRUCT;
            e->struct_id = push_iter_type(ctx->mod, def);
        } else if (e->u.call.args.count == 1 &&
                   e->u.call.name_len == 11 &&
                   memcmp(e->u.call.name, "__cf_repeat", 11) == 0) {
            const RsExpr *arg = e->u.call.args.items[0];
            RsIterDef def;
            memset(&def, 0, sizeof(def));
            def.kind = RS_ITER_REPEAT;
            def.item_type = arg->type;
            def.item_sid = arg->struct_id;
            def.option_enum = iter_option_enum(ctx->mod, def.item_type, def.item_sid);
            e->type = RS_TY_STRUCT;
            e->struct_id = push_iter_type(ctx->mod, def);
        } else if (e->u.call.args.count == 1 &&
                   ((e->u.call.name_len == 4 &&
                     memcmp(e->u.call.name, "Some", 4) == 0) ||
                    (e->u.call.name_len == 2 &&
                     memcmp(e->u.call.name, "Ok", 2) == 0) ||
                    (e->u.call.name_len == 3 &&
                     memcmp(e->u.call.name, "Err", 3) == 0))) {
            const RsExpr *arg = e->u.call.args.items[0];
            const char *mname = e->u.call.name;
            size_t mlen = e->u.call.name_len;
            int eid;
            if (mlen == 4) {
                eid = find_or_intern_option_enum(ctx->mod, arg->type,
                                                 arg->struct_id);
            } else if (mlen == 2) {
                eid = find_or_intern_result_enum(ctx->mod, arg->type,
                                                 arg->struct_id,
                                                 RS_TY_INFER, -1);
            } else {
                eid = find_or_intern_result_enum(ctx->mod, RS_TY_INFER, -1,
                                                 arg->type, arg->struct_id);
            }
            if (eid >= 0 && (size_t)eid < ctx->mod->enum_count) {
                const RsEnumDef *ed = &ctx->mod->enums[eid];
                RsExprList args = e->u.call.args;
                e->kind = RS_EXPR_PATH;
                e->u.path.type_name = ed->name;
                e->u.path.type_len = ed->name_len;
                e->u.path.member = mname;
                e->u.path.member_len = mlen;
                e->u.path.is_call = true;
                e->u.path.args = args;
                e->type = RS_TY_ENUM;
                e->struct_id = eid;
            }
        } else if (e->u.call.name_len == 16 &&
                   memcmp(e->u.call.name, "__cf_std_env_var", 16) == 0 &&
                   e->u.call.args.count == 1) {
            RS_SHIM(RS_SHIM_CHECK_STD_ENV_VAR, e->span);
            int str_sid = rs_find_struct(ctx->mod, "String", 6);
            int err_pid = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
            int rid = find_or_intern_result_enum(ctx->mod, RS_TY_STRUCT, str_sid,
                                                 RS_TY_PTR, err_pid);
            e->type = RS_TY_ENUM;
            e->struct_id = rid;
        } else if (e->u.call.name_len == 21 &&
                   memcmp(e->u.call.name, "__cf_generic_trait_fn", 21) == 0) {
            e->type = RS_TY_INFER;
            e->struct_id = -1;
        } else if (e->u.call.name_len >= 20 &&
                   memcmp(e->u.call.name, "__cf_builtin_generic", 20) == 0) {
            e->type = RS_TY_UNKNOWN;
            e->struct_id = -1;
        } else if (e->u.call.name_len >= 17 &&
                   memcmp(e->u.call.name, "__cf_turbofish_fn", 17) == 0) {
            e->type = RS_TY_UNKNOWN;
            e->struct_id = -1;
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
        } else if (e->u.call.name_len == 8 &&
                   memcmp(e->u.call.name, "block_on", 8) == 0 &&
                   e->u.call.args.count == 1) {
            const RsExpr *a0 = e->u.call.args.items[0];
            e->type = a0->type;
            e->struct_id = a0->struct_id;
            e->elem_type = a0->elem_type;
            e->elem_struct_id = a0->elem_struct_id;
            e->array_len = a0->array_len;
        } else if (e->u.call.name_len == 7 &&
                   memcmp(e->u.call.name, "poll_fn", 7) == 0 &&
                   e->u.call.args.count == 1) {
            RS_SHIM(RS_SHIM_CHECK_FUTURE_POLL_FN, e->span);
            RsExpr *arg = e->u.call.args.items[0];
            const RsFn *cf = (arg && arg->kind == RS_EXPR_VAR)
                ? find_fn(ctx->mod, arg->u.var.name, arg->u.var.len) : NULL;
            RsTypeKind out_ty = RS_TY_UNKNOWN;
            int out_sid = -1;
            RsTypeKind out_elem = RS_TY_INFER;
            int out_elem_sid = -1;
            size_t out_len = 0;
            bool have = false;
            if (cf) {
                size_t call_arity = cf->param_count >= cf->closure_cap_count
                                        ? cf->param_count - cf->closure_cap_count : 0;
                RsFn *mcf = (RsFn *)cf;
                if (call_arity == 1 &&
                    rs_type_is_unresolved(cf->params[0].type)) {
                    mcf->params[0].type = RS_TY_PTR;
                    mcf->params[0].struct_id =
                        rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
                }
                if (cf->inferred_ret && !cf->checked)
                    check_fn_once(ctx->mod, mcf);
                cf = find_fn(ctx->mod, arg->u.var.name, arg->u.var.len);
                if (cf) {
                    have = poll_payload_type_of(ctx->mod, cf->ret_type,
                                                cf->ret_struct_id, &out_ty,
                                                &out_sid, &out_elem,
                                                &out_elem_sid, &out_len) != 0;
                    if (!have)
                        have = find_poll_ready_payload_expr(cf->body.tail,
                                                            &out_ty, &out_sid,
                                                            &out_elem,
                                                            &out_elem_sid,
                                                            &out_len);
                }
            }
            e->type = have ? out_ty : RS_TY_UNKNOWN;
            e->struct_id = have ? out_sid : -1;
            e->elem_type = out_elem;
            e->elem_struct_id = out_elem_sid;
            e->array_len = out_len;
        } else if (e->u.call.args.count == 0 &&
                   ((e->u.call.name_len == 6 &&
                     memcmp(e->u.call.name, "stdout", 6) == 0) ||
                    (e->u.call.name_len == 6 &&
                     memcmp(e->u.call.name, "stderr", 6) == 0) ||
                    (e->u.call.name_len == 5 &&
                     memcmp(e->u.call.name, "stdin", 5) == 0))) {
            RS_SHIM(RS_SHIM_CHECK_STD_IO_STREAM, e->span);
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
        } else if (e->u.call.name_len > 5 &&
                   memcmp(e->u.call.name, "cfrt_", 5) == 0) {
            const char *n = e->u.call.name;
            size_t nl = e->u.call.name_len;
            if ((nl == 12 && memcmp(n, "cfrt_buf_new", 12) == 0) ||
                (nl == 13 && memcmp(n, "cfrt_buf_data", 13) == 0) ||
                (nl == 12 && memcmp(n, "cfrt_buf_get", 12) == 0) ||
                (nl == 20 && memcmp(n, "cfrt_omap_u64_create", 20) == 0) ||
                (nl == 13 && memcmp(n, "cfrt_omap_get", 13) == 0) ||
                (nl == 13 && memcmp(n, "cfrt_omap_set", 13) == 0) ||
                (nl == 16 && memcmp(n, "cfrt_omap_key_at", 16) == 0) ||
                (nl == 16 && memcmp(n, "cfrt_omap_val_at", 16) == 0) ||
                (nl == 17 && memcmp(n, "cfrt_fiber_create", 17) == 0) ||
                (nl == 17 && memcmp(n, "cfrt_fiber_resume", 17) == 0) ||
                (nl == 16 && memcmp(n, "cfrt_fiber_yield", 16) == 0)) {
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
            } else if ((nl == 13 && memcmp(n, "cfrt_buf_free", 13) == 0) ||
                       (nl == 14 && memcmp(n, "cfrt_buf_clear", 14) == 0) ||
                       (nl == 13 && memcmp(n, "cfrt_buf_push", 13) == 0) ||
                       (nl == 14 && memcmp(n, "cfrt_omap_free", 14) == 0) ||
                       (nl == 15 && memcmp(n, "cfrt_fiber_free", 15) == 0)) {
                e->type = RS_TY_VOID;
            } else if ((nl == 12 && memcmp(n, "cfrt_buf_len", 12) == 0) ||
                       (nl == 12 && memcmp(n, "cfrt_buf_cap", 12) == 0) ||
                       (nl == 15 && memcmp(n, "cfrt_omap_count", 15) == 0) ||
                       (nl == 15 && memcmp(n, "cfrt_utf8_count", 15) == 0)) {
                e->type = RS_TY_USIZE;
            } else if (nl == 13 && memcmp(n, "cfrt_str_hash", 13) == 0) {
                e->type = RS_TY_U64;
            } else if ((nl == 12 && memcmp(n, "cfrt_buf_pop", 12) == 0) ||
                       (nl == 17 && memcmp(n, "cfrt_str_contains", 17) == 0) ||
                       (nl == 15 && memcmp(n, "cfrt_fiber_done", 15) == 0)) {
                e->type = RS_TY_I32;
            } else {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown cfrt runtime function '%.*s'",
                                       (int)nl, n);
            }
        } else if (((e->u.call.name_len == 4 &&
                     memcmp(e->u.call.name, "null", 4) == 0) ||
                    (e->u.call.name_len == 8 &&
                     memcmp(e->u.call.name, "null_mut", 8) == 0)) &&
                   e->u.call.args.count == 0) {
            RS_SHIM(RS_SHIM_CHECK_STD_PTR_NULL, e->span);
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1,
                                         e->u.call.name_len == 8);
        } else if (e->u.call.name_len == 8 &&
                   memcmp(e->u.call.name, "dangling", 8) == 0 &&
                   e->u.call.args.count <= 1) {
            RS_SHIM(RS_SHIM_CHECK_STD_PTR_NULL, e->span);
            for (size_t i = 0; i < e->u.call.args.count; i++)
                check_expr(ctx, e->u.call.args.items[i]);
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
        } else if ((e->u.call.name_len == 4 &&
                    memcmp(e->u.call.name, "drop", 4) == 0) ||
                   (e->u.call.name_len == 13 &&
                    memcmp(e->u.call.name, "drop_in_place", 13) == 0)) {
            e->type = RS_TY_VOID;
            e->struct_id = -1;
        } else if ((e->u.call.name_len == 9 &&
                    memcmp(e->u.call.name, "spin_loop", 9) == 0 &&
                    e->u.call.args.count == 0) ||
                   (e->u.call.name_len == 5 &&
                    memcmp(e->u.call.name, "fence", 5) == 0) ||
                   (e->u.call.name_len == 14 &&
                    memcmp(e->u.call.name, "compiler_fence", 14) == 0)) {
            RS_SHIM(RS_SHIM_CHECK_PLACEHOLDER_TYPES, e->span);
            e->kind = RS_EXPR_DEFAULT;
            memset(&e->u, 0, sizeof(e->u));
            e->type = RS_TY_VOID;
            e->struct_id = -1;
        } else if (e->u.call.name_len == 9 &&
                   memcmp(e->u.call.name, "black_box", 9) == 0 &&
                   e->u.call.args.count >= 1) {
            RsExpr *arg = e->u.call.args.items[0];
            RsSpan sp = e->span;
            *e = *arg;
            e->span = sp;
        } else if (!is_hls_helper(e->u.call.name, e->u.call.name_len)) {
            bool transparent_wrapper = false;
            const char *cn = e->u.call.name;
            size_t cl = e->u.call.name_len;
            if ((cl == 8 && memcmp(cn, "Wrapping", 8) == 0) ||
                (cl == 16 && memcmp(cn, "AssertUnwindSafe", 16) == 0) ||
                (cl == 12 && memcmp(cn, "ManuallyDrop", 12) == 0) ||
                (cl == 11 && memcmp(cn, "MaybeUninit", 11) == 0) ||
                (cl == 7 && memcmp(cn, "Reverse", 7) == 0) ||
                (cl == 10 && memcmp(cn, "Saturating", 10) == 0) ||
                (cl == 7 && memcmp(cn, "NonNull", 7) == 0)) {
                transparent_wrapper = true;
            }
            if (transparent_wrapper && e->u.call.args.count >= 1) {
                RS_SHIM(RS_SHIM_CHECK_TRANSPARENT_WRAPPERS, e->span);
                RsExpr *arg = e->u.call.args.items[0];
                RsSpan sp = e->span;
                *e = *arg;
                e->span = sp;
                break;
            }
            if (cl == 12 && memcmp(cn, "catch_unwind", 12) == 0 &&
                e->u.call.args.count >= 1) {
                e->type = e->u.call.args.items[0]->type;
                e->struct_id = e->u.call.args.items[0]->struct_id;
                break;
            }
            if (ctx->fn && ctx->fn->ret_type == RS_TY_ENUM &&
                ctx->fn->ret_struct_id >= 0 &&
                (size_t)ctx->fn->ret_struct_id < ctx->mod->enum_count) {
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
            if ((e->u.call.name_len == 21 &&
                 memcmp(e->u.call.name, "unreachable_unchecked", 21) == 0) ||
                (e->u.call.name_len == 11 &&
                 memcmp(e->u.call.name, "unreachable", 11) == 0)) {
                RS_SHIM(RS_SHIM_CHECK_PLACEHOLDER_TYPES, e->span);
                if (ctx->fn && !rs_type_is_unresolved(ctx->fn->ret_type)) {
                    e->type = ctx->fn->ret_type;
                    e->struct_id = ctx->fn->ret_struct_id;
                } else {
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                }
                break;
            }
            if (cl > 5 && memcmp(cn, "_rs_m", 5) == 0) {
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            if (ctx->fn)
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "undefined function '%.*s' in '%.*s'",
                                       (int)e->u.call.name_len, e->u.call.name,
                                       (int)ctx->fn->name_len, ctx->fn->name);
            else
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "undefined function '%.*s' in constant '%.*s'",
                                       (int)e->u.call.name_len, e->u.call.name,
                                       (int)ctx->const_name_len, ctx->const_name ? ctx->const_name : "");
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
            const RsExpr *tt = e->u.if_expr.then_blk.tail;
            if (tt && !rs_type_is_unresolved(tt->type) && tt->type != RS_TY_VOID)
                contextualize_expr(ctx->mod, e->u.if_expr.else_blk.tail,
                                   tt->type, tt->struct_id);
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
        if (sid >= 0 && (size_t)sid < ctx->mod->struct_count) {
            const RsStructDef *tpl = &ctx->mod->structs[sid];
            if (tpl->type_param_count > 0 && !tpl->is_instance &&
                tpl->type_param_count <= 8) {
                RsTypeKind targs[8];
                int tsids[8];
                size_t tcargs[8] = {0};
                bool inferred = true;
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    targs[k] = RS_TY_UNKNOWN;
                    tsids[k] = -1;
                    if (tpl->type_params[k].is_const) {
                        targs[k] = RS_TY_USIZE;
                        continue;
                    }
                    bool found = false;
                    for (size_t fi = 0; fi < e->u.struct_lit.field_count && !found; fi++) {
                        RsFieldInit *initf = &e->u.struct_lit.fields[fi];
                        for (size_t tf = 0; tf < tpl->field_count; tf++) {
                            const RsStructField *sf = &tpl->fields[tf];
                            if (sf->name_len != initf->name_len ||
                                memcmp(sf->name, initf->name, sf->name_len) != 0)
                                continue;
                            if (sf->type_param &&
                                sf->type_param_len == tpl->type_params[k].len &&
                                memcmp(sf->type_param, tpl->type_params[k].name,
                                       sf->type_param_len) == 0) {
                                check_expr(ctx, initf->value);
                                if (!rs_type_is_unresolved(initf->value->type)) {
                                    targs[k] = initf->value->type;
                                    tsids[k] = initf->value->struct_id;
                                    found = true;
                                }
                            }
                            break;
                        }
                    }
                    if (!found) inferred = false;
                }
                if (inferred) {
                    int inst = rs_intern_generic_struct_n(ctx->mod, sid, targs,
                                                          tsids, tcargs,
                                                          tpl->type_param_count,
                                                          e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->struct_count) {
                        sid = inst;
                        e->struct_id = inst;
                        e->u.struct_lit.struct_id = inst;
                        e->u.struct_lit.name = ctx->mod->structs[inst].name;
                        e->u.struct_lit.name_len = ctx->mod->structs[inst].name_len;
                    }
                }
            }
        }
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            RsFieldInit *fi = &e->u.struct_lit.fields[i];
            int fid = find_field(ctx->mod, sid, fi->name, fi->name_len);
            if (fid < 0) {
                const RsStructDef *sd2 = (sid >= 0 && (size_t)sid < ctx->mod->struct_count)
                                              ? &ctx->mod->structs[sid] : NULL;
                cf_micro_diag_error_at(fi->span.line, fi->span.col,
                                       "struct '%.*s' has no field '%.*s' (sid=%d fields=%zu first=%.*s)",
                                       (int)e->u.struct_lit.name_len, e->u.struct_lit.name,
                                       (int)fi->name_len, fi->name, sid,
                                       sd2 ? sd2->field_count : 0,
                                       sd2 && sd2->field_count ? (int)sd2->fields[0].name_len : 0,
                                       sd2 && sd2->field_count ? sd2->fields[0].name : "");
            }
            fi->index = fid;
            if (sid >= 0 && (size_t)sid < ctx->mod->struct_count) {
                const RsStructField *sf = &ctx->mod->structs[sid].fields[fid];
                contextualize_expr(ctx->mod, fi->value, sf->type, sf->struct_id);
                if (fi->value && fi->value->kind == RS_EXPR_VAR &&
                    sf->type == RS_TY_STRUCT && sf->struct_id >= 0 &&
                    (size_t)sf->struct_id < ctx->mod->struct_count) {
                    const RsSym *vs = find_sym(ctx, fi->value->u.var.name,
                                               fi->value->u.var.len);
                    if (vs && vs->type == RS_TY_STRUCT &&
                        vs->struct_id >= 0 &&
                        (size_t)vs->struct_id < ctx->mod->struct_count &&
                        vs->struct_id != sf->struct_id) {
                        refine_local_by_name(ctx, fi->value->u.var.name,
                                             fi->value->u.var.len,
                                             sf->type, sf->struct_id);
                    }
                }
            }
            if (sid >= 0 && (size_t)sid < ctx->mod->struct_count &&
                fi->value->kind == RS_EXPR_VAR &&
                fi->value->u.var.len == 11 &&
                memcmp(fi->value->u.var.name, "PhantomData", 11) == 0) {
                const RsStructField *sf = &ctx->mod->structs[sid].fields[fid];
                fi->value->kind = RS_EXPR_STRUCT_LIT;
                fi->value->u.struct_lit.struct_id = sf->struct_id;
                fi->value->u.struct_lit.field_count = 0;
                fi->value->u.struct_lit.fields = NULL;
                fi->value->type = sf->type;
                fi->value->struct_id = sf->struct_id;
                continue;
            }
            check_expr(ctx, fi->value);
        }
        e->type = RS_TY_STRUCT;
        e->struct_id = sid;
        break;
    }
    case RS_EXPR_FIELD: {
        check_expr(ctx, e->u.field.base);
        if (e->u.field.base->type == RS_TY_INFER ||
            e->u.field.base->type == RS_TY_UNKNOWN) {
            if (e->u.field.base->type == RS_TY_INFER)
                RS_SHIM(RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, e->span);
            e->type = e->u.field.base->type;
            e->struct_id = -1;
            e->elem_type = e->u.field.base->type;
            e->elem_struct_id = -1;
            break;
        }
        int sid = e->u.field.base->struct_id;
        if (e->u.field.base->type == RS_TY_PTR &&
            sid >= 0 && (size_t)sid < ctx->mod->ptr_count &&
            ctx->mod->ptrs[sid].elem_type == RS_TY_STRUCT &&
            ctx->mod->ptrs[sid].elem_struct_id >= 0) {
            sid = ctx->mod->ptrs[sid].elem_struct_id;
        } else if (e->u.field.base->type != RS_TY_STRUCT) {
            RS_SHIM(RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, e->span);
            e->type = RS_TY_UNKNOWN;
            e->struct_id = -1;
            e->elem_type = RS_TY_UNKNOWN;
            e->elem_struct_id = -1;
            break;
        }
        int fid = find_field(ctx->mod, sid, e->u.field.name, e->u.field.name_len);
        if (fid < 0 && sid >= 0 && (size_t)sid < ctx->mod->struct_count) {
            const RsStructDef *bsd = &ctx->mod->structs[sid];
            if (bsd->name_len >= 3 && memcmp(bsd->name, "Box", 3) == 0 &&
                bsd->field_count >= 1 &&
                bsd->fields[0].elem_type == RS_TY_STRUCT &&
                bsd->fields[0].elem_struct_id >= 0 &&
                (size_t)bsd->fields[0].elem_struct_id < ctx->mod->struct_count) {
                sid = bsd->fields[0].elem_struct_id;
                fid = find_field(ctx->mod, sid, e->u.field.name, e->u.field.name_len);
            }
        }
        if (fid < 0 && sid >= 0 && (size_t)sid < ctx->mod->struct_count) {
            const char *dn = ctx->mod->structs[sid].name;
            size_t dl = ctx->mod->structs[sid].name_len;
            char dm[192];
            memcpy(dm, dn, dl < 180 ? dl : 180);
            dm[dl < 180 ? dl : 180] = '_';
            dm[(dl < 180 ? dl : 180) + 1] = '_';
            memcpy(dm + (dl < 180 ? dl : 180) + 2, "deref", 5);
            size_t dml = (dl < 180 ? dl : 180) + 2 + 5;
            const RsFn *dfn = find_fn(ctx->mod, dm, dml);
            if (dfn && dfn->param_count >= 1) {
                RsTypeKind dt = dfn->ret_type;
                int dsid = dfn->ret_struct_id;
                if (dt == RS_TY_PTR && dsid >= 0 &&
                    (size_t)dsid < ctx->mod->ptr_count) {
                    const RsPtrDef *pd = &ctx->mod->ptrs[dsid];
                    dt = pd->elem_type;
                    dsid = pd->elem_struct_id;
                }
                if (dt == RS_TY_STRUCT && dsid >= 0 &&
                    (size_t)dsid < ctx->mod->struct_count) {
                    int dfid = find_field(ctx->mod, dsid, e->u.field.name,
                                          e->u.field.name_len);
                    if (dfid >= 0) {
                        RsExpr *dcall = rs_new_expr(&ctx->mod->arena,
                                                    RS_EXPR_METHOD_CALL, e->span);
                        dcall->u.method_call.receiver = e->u.field.base;
                        dcall->u.method_call.name = "deref";
                        dcall->u.method_call.name_len = 5;
                        dcall->u.method_call.recv_struct_id = sid;
                        dcall->u.method_call.recv_is_ref = dfn->params[0].is_ref;
                        dcall->callee = dfn;
                        dcall->type = dfn->ret_type;
                        dcall->struct_id = dfn->ret_struct_id;
                        e->u.field.base = dcall;
                        sid = dsid;
                        fid = dfid;
                    }
                }
            }
        }
        if (fid < 0) {
            const RsStructDef *sd = (sid >= 0 && (size_t)sid < ctx->mod->struct_count)
                                        ? &ctx->mod->structs[sid] : NULL;
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "struct '%.*s' has no field '%.*s'",
                                   sd ? (int)sd->name_len : 0, sd ? sd->name : "",
                                   (int)e->u.field.name_len, e->u.field.name);
            break;
        }
        e->u.field.index = fid;
        const RsStructField *sf = &ctx->mod->structs[sid].fields[fid];
        e->type = sf->type;
        e->struct_id = sf->struct_id;
        e->elem_type = sf->elem_type;
        e->elem_struct_id = sf->elem_struct_id;
        e->array_len = sf->array_len;
        e->array_inner_len = sf->array_inner_len;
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
        if (e->u.array_lit.elems.count > 0) {
            const RsExpr *first = e->u.array_lit.elems.items[0];
            if (first->kind == RS_EXPR_ARRAY_LIT && first->type == RS_TY_ARRAY &&
                first->array_len > 0) {
                size_t inner_len = first->array_len;
                bool all_rows = true;
                for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
                    const RsExpr *row = e->u.array_lit.elems.items[i];
                    if (row->kind != RS_EXPR_ARRAY_LIT ||
                        row->type != RS_TY_ARRAY ||
                        row->array_len != inner_len ||
                        row->u.array_lit.elems.count != inner_len) {
                        all_rows = false;
                        break;
                    }
                }
                if (all_rows) {
                    size_t outer = e->u.array_lit.elems.count;
                    size_t total = outer * inner_len;
                    RsExpr **flat = (RsExpr **)rs_alloc(&ctx->mod->arena,
                                                        total * sizeof(RsExpr *));
                    size_t fi = 0;
                    for (size_t i = 0; i < outer; i++) {
                        const RsExpr *row = e->u.array_lit.elems.items[i];
                        for (size_t j = 0; j < inner_len; j++)
                            flat[fi++] = row->u.array_lit.elems.items[j];
                    }
                    e->u.array_lit.elems.items = flat;
                    e->u.array_lit.elems.count = total;
                    e->u.array_lit.elems.cap = total;
                    e->array_len = total;
                    e->array_inner_len = inner_len;
                    e->elem_type = first->elem_type;
                    e->elem_struct_id = first->elem_struct_id;
                    e->struct_id = -1;
                }
            }
        }
        break;
    case RS_EXPR_ARRAY_REPEAT:
        check_expr(ctx, e->u.array_repeat.val);
        e->type = RS_TY_ARRAY;
        e->array_len = e->u.array_repeat.count;
        e->elem_type = e->u.array_repeat.val->type;
        e->elem_struct_id = e->u.array_repeat.val->struct_id;
        break;
    case RS_EXPR_VEC_LIT: {
        RsTypeKind ety = RS_TY_INFER;
        int esid = -1;
        if (e->struct_id >= 0 && (size_t)e->struct_id < ctx->mod->struct_count) {
            const RsStructDef *vsd = &ctx->mod->structs[e->struct_id];
            if (vsd->template_arg_count >= 1) {
                ety = vsd->template_args[0];
                esid = vsd->template_arg_sids[0];
            }
        }
        if (e->u.vec_lit.is_repeat) {
            check_expr(ctx, e->u.vec_lit.repeat_val);
            check_expr(ctx, e->u.vec_lit.repeat_count);
            if (rs_type_is_unresolved(ety)) {
                ety = e->u.vec_lit.repeat_val->type;
                esid = e->u.vec_lit.repeat_val->struct_id;
            } else {
                contextualize_expr(ctx->mod, e->u.vec_lit.repeat_val, ety, esid);
                check_expr(ctx, e->u.vec_lit.repeat_val);
            }
        } else {
            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++) {
                if (i == 0 || rs_type_is_unresolved(ety)) {
                    check_expr(ctx, e->u.vec_lit.elems.items[i]);
                    if (rs_type_is_unresolved(ety)) {
                        ety = e->u.vec_lit.elems.items[i]->type;
                        esid = e->u.vec_lit.elems.items[i]->struct_id;
                    }
                } else {
                    contextualize_expr(ctx->mod, e->u.vec_lit.elems.items[i], ety, esid);
                    check_expr(ctx, e->u.vec_lit.elems.items[i]);
                }
            }
        }
        if (rs_type_is_unresolved(ety)) {
            ety = RS_TY_I64;
            esid = -1;
        }
        int vec_sid = rs_find_struct(ctx->mod, "Vec", 3);
        if (e->struct_id >= 0 && (size_t)e->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[e->struct_id].name_len >= 3 &&
            memcmp(ctx->mod->structs[e->struct_id].name, "Vec", 3) == 0)
            vec_sid = e->struct_id;
        if (vec_sid >= 0 && ctx->mod->structs[vec_sid].type_param_count == 1) {
            int inst = rs_instantiate_generic_struct(ctx->mod, vec_sid, ety, esid,
                                                     e->span);
            if (inst >= 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = inst;
                e->elem_type = ety;
                e->elem_struct_id = esid;
                break;
            }
        }
        e->type = RS_TY_STRUCT;
        e->struct_id = vec_sid;
        break;
    }
    case RS_EXPR_INDEX:
        check_expr(ctx, e->u.index.base);
        check_index(ctx, e->u.index.index);
        check_index(ctx, e->u.index.hi);
        bool base_builtin_container = false;
        if (e->u.index.base->type == RS_TY_STRUCT &&
            e->u.index.base->struct_id >= 0 &&
            (size_t)e->u.index.base->struct_id < ctx->mod->struct_count) {
            const RsStructDef *bcsd = &ctx->mod->structs[e->u.index.base->struct_id];
            base_builtin_container =
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "Vec") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "VecDeque") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "String") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "HashMap") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "BTreeMap") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "Box") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "Arc") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "Rc") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "Mutex") ||
                type_name_starts_with_ident(bcsd->name, bcsd->name_len, "RefCell");
        }
        if (e->u.index.base->type == RS_TY_STRUCT && !e->u.index.is_range &&
            !base_builtin_container) {
            const RsFn *fn = find_op_fn(ctx, e->u.index.base->struct_id, "index", 2);
            if (desugar_op_call(ctx, e, fn, e->u.index.base, e->u.index.index)) {
                if (e->type == RS_TY_PTR && e->struct_id >= 0 &&
                    (size_t)e->struct_id < ctx->mod->ptr_count) {
                    const RsPtrDef *ipd = &ctx->mod->ptrs[e->struct_id];
                    e->elem_type = ipd->elem_type;
                    e->elem_struct_id = ipd->elem_struct_id;
                    e->type = ipd->elem_type;
                    e->struct_id = ipd->elem_struct_id;
                }
                break;
            }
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
        if (base_ty == RS_TY_PTR && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->ptr_count) {
            RsTypeKind pety = ctx->mod->ptrs[base_sid].elem_type;
            if (rs_type_is_unresolved(pety)) {
                RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                e->type = pety;
                e->struct_id = -1;
                break;
            }
            if (pety == RS_TY_STRUCT) {
                /* Auto-deref through &mut Vec<T>/&Vec<T> style places. */
                base_ty = RS_TY_STRUCT;
                base_sid = ctx->mod->ptrs[base_sid].elem_struct_id;
            } else if (pety == RS_TY_ARRAY) {
                RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                base_ty = RS_TY_ARRAY;
                base_sid = -1;
                base_ety = RS_TY_UNKNOWN;
                base_esid = -1;
            }
        }
        if (base_ty == RS_TY_STRUCT && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->struct_count) {
            const RsStructDef *bsd = &ctx->mod->structs[base_sid];
            bool wrapper =
                type_name_starts_with_ident(bsd->name, bsd->name_len, "Box") ||
                type_name_starts_with_ident(bsd->name, bsd->name_len, "Arc") ||
                type_name_starts_with_ident(bsd->name, bsd->name_len, "Rc") ||
                type_name_starts_with_ident(bsd->name, bsd->name_len, "RefCell") ||
                type_name_starts_with_ident(bsd->name, bsd->name_len, "Mutex");
            if (wrapper && bsd->template_arg_count >= 1) {
                RsTypeKind ity = bsd->template_args[0];
                int isid = bsd->template_arg_sids[0];
                if (ity == RS_TY_ARRAY) {
                    base_ty = RS_TY_ARRAY;
                    base_ety = bsd->template_arg_elem_types[0];
                    base_esid = bsd->template_arg_elem_sids[0];
                } else if (ity == RS_TY_SLICE && isid >= 0 &&
                           (size_t)isid < ctx->mod->slice_count) {
                    base_ty = RS_TY_SLICE;
                    base_sid = isid;
                    base_ety = ctx->mod->slices[isid].elem_type;
                    base_esid = ctx->mod->slices[isid].elem_struct_id;
                }
            }
        }
        if (e->u.index.implicit_for && base_ty == RS_TY_STRUCT &&
            base_sid >= 0 && (size_t)base_sid < ctx->mod->struct_count &&
            ctx->mod->structs[base_sid].iter_def > 0) {
            int iid = ctx->mod->structs[base_sid].iter_def - 1;
            if ((size_t)iid < ctx->mod->iter_count) {
                e->type = ctx->mod->iters[iid].item_type;
                e->struct_id = ctx->mod->iters[iid].item_sid;
                break;
            }
        }
        if (base_ty == RS_TY_STRUCT && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->struct_count) {
            const RsStructDef *vbsd = &ctx->mod->structs[base_sid];
            bool vec_like =
                type_name_starts_with_ident(vbsd->name, vbsd->name_len, "Vec") ||
                type_name_starts_with_ident(vbsd->name, vbsd->name_len, "VecDeque");
            if (vec_like && vbsd->template_arg_count >= 1 &&
                !rs_type_is_unresolved(vbsd->template_args[0])) {
                RsTypeKind ity = vbsd->template_args[0];
                int isid = vbsd->template_arg_sids[0];
                if (e->u.index.is_range) {
                    bool range_mut = check_expr_is_mut_place(ctx, e->u.index.base);
                    e->type = RS_TY_SLICE;
                    e->elem_type = ity;
                    e->elem_struct_id = isid;
                    e->struct_id = rs_intern_slice(ctx->mod, ity, isid, range_mut);
                } else {
                    e->type = ity;
                    e->struct_id = isid;
                    e->elem_type = ity;
                    e->elem_struct_id = isid;
                }
                break;
            }
        }
        if (base_ty != RS_TY_ARRAY && base_ty != RS_TY_SLICE) {
            bool container_struct = false;
            if (base_ty == RS_TY_STRUCT && base_sid >= 0 &&
                (size_t)base_sid < ctx->mod->struct_count) {
                const char *bn = ctx->mod->structs[base_sid].name;
                size_t bl = ctx->mod->structs[base_sid].name_len;
                static const char *const cprefixes[] = {
                    "Box", "Vec", "Arc", "Rc", "String", "VecDeque",
                    "HashMap", "BTreeMap", "Mutex", "RefCell"
                };
                for (size_t ci = 0;
                     ci < sizeof(cprefixes) / sizeof(cprefixes[0]); ci++) {
                    if (type_name_starts_with_ident(bn, bl, cprefixes[ci])) {
                        container_struct = true;
                        break;
                    }
                }
            }
            bool index_trait = base_ty == RS_TY_STRUCT &&
                check_struct_has_index_trait(ctx, base_sid);
            if (e->u.index.implicit_for || container_struct || index_trait ||
                base_ty == RS_TY_INFER || base_ty == RS_TY_UNKNOWN) {
                if (!e->u.index.implicit_for)
                    RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                e->type = rs_type_is_unresolved(base_ty) ? base_ty : RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "indexing non-array/slice value");
        }
        bool row_of_2d = base_ty == RS_TY_ARRAY &&
                         e->u.index.base->array_inner_len > 0;
        bool implicit_ref = false;
        bool implicit_mut = false;
        if (e->u.index.implicit_for && base_ety == RS_TY_STRUCT) {
            const RsExpr *ib = e->u.index.base;
            if (ib->kind == RS_EXPR_METHOD_CALL) {
                const char *mn = ib->u.method_call.name;
                size_t ml = ib->u.method_call.name_len;
                implicit_ref = true;
                implicit_mut = (ml >= 4 && memcmp(mn + ml - 4, "_mut", 4) == 0);
            } else if (base_ty == RS_TY_PTR || ib->type == RS_TY_PTR) {
                int pid = (base_ty == RS_TY_PTR) ? base_sid : ib->struct_id;
                implicit_ref = true;
                if (pid >= 0 && (size_t)pid < ctx->mod->ptr_count)
                    implicit_mut = ctx->mod->ptrs[pid].is_mut;
            } else if (base_ty == RS_TY_SLICE) {
                implicit_ref = true;
                if (base_sid >= 0 && (size_t)base_sid < ctx->mod->slice_count)
                    implicit_mut = ctx->mod->slices[base_sid].is_mut;
            }
        }
        if (e->u.index.is_range) {
            bool range_mut = false;
            if (base_ty == RS_TY_SLICE && base_sid >= 0 &&
                (size_t)base_sid < ctx->mod->slice_count)
                range_mut = ctx->mod->slices[base_sid].is_mut;
            else if (base_ty == RS_TY_ARRAY)
                range_mut = check_expr_is_mut_place(ctx, e->u.index.base);
            e->type = RS_TY_SLICE;
            e->elem_type = base_ety;
            e->elem_struct_id = base_esid;
            e->struct_id = rs_intern_slice(ctx->mod, e->elem_type, e->elem_struct_id, range_mut);
        } else if (row_of_2d) {
            e->type = RS_TY_ARRAY;
            e->elem_type = base_ety;
            e->elem_struct_id = base_esid;
            e->array_len = e->u.index.base->array_inner_len;
            e->array_inner_len = 0;
            e->struct_id = -1;
        } else if (implicit_ref) {
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, base_ety, base_esid, implicit_mut);
            e->elem_type = base_ety;
            e->elem_struct_id = base_esid;
        } else {
            e->type = base_ety;
            e->struct_id = base_esid;
        }
        break;
    case RS_EXPR_PATH: {
        if (e->u.path.is_call && e->u.path.args.count >= 1) {
            const char *wt = e->u.path.type_name;
            size_t wl = e->u.path.type_len;
            bool wrapper =
                (wl == 8 && memcmp(wt, "Wrapping", 8) == 0) ||
                (wl == 16 && memcmp(wt, "AssertUnwindSafe", 16) == 0) ||
                (wl == 12 && memcmp(wt, "ManuallyDrop", 12) == 0) ||
                (wl == 11 && memcmp(wt, "MaybeUninit", 11) == 0) ||
                (wl == 7 && memcmp(wt, "Reverse", 7) == 0) ||
                (wl == 10 && memcmp(wt, "Saturating", 10) == 0) ||
                (wl == 7 && memcmp(wt, "NonNull", 7) == 0);
            if (wrapper) {
                RS_SHIM(RS_SHIM_CHECK_TRANSPARENT_WRAPPERS, e->span);
                RsExpr *arg = e->u.path.args.items[0];
                check_expr(ctx, arg);
                RsSpan sp = e->span;
                *e = *arg;
                e->span = sp;
                break;
            }
        }
        int eid = rs_find_enum(ctx->mod, e->u.path.type_name, e->u.path.type_len);
        if (e->u.path.is_struct_lit && eid >= 0) {
            int vid = rs_find_enum_variant(&ctx->mod->enums[eid],
                                           e->u.path.member, e->u.path.member_len);
            if (vid < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum '%.*s' has no variant '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            const RsEnumVariant *ev = &ctx->mod->enums[eid].variants[vid];
            if (!ev->is_struct_variant || ev->payload_type != RS_TY_STRUCT ||
                ev->payload_struct_id < 0 ||
                (size_t)ev->payload_struct_id >= ctx->mod->struct_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "enum variant '%.*s::%.*s' is not a struct variant",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
            }
            const RsStructDef *psd = &ctx->mod->structs[ev->payload_struct_id];
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                RsFieldInit *fi = &e->u.path.fields[i];
                int fid = -1;
                for (size_t k = 0; k < psd->field_count; k++) {
                    if (psd->fields[k].name_len == fi->name_len &&
                        memcmp(psd->fields[k].name, fi->name, fi->name_len) == 0) {
                        fid = (int)k;
                        break;
                    }
                }
                if (fid < 0) {
                    cf_micro_diag_error_at(fi->span.line, fi->span.col,
                                           "variant '%.*s::%.*s' has no field '%.*s'",
                                           (int)e->u.path.type_len, e->u.path.type_name,
                                           (int)e->u.path.member_len, e->u.path.member,
                                           (int)fi->name_len, fi->name);
                }
                fi->index = (unsigned)fid;
                check_expr(ctx, fi->value);
            }
            e->type = RS_TY_ENUM;
            e->struct_id = eid;
            break;
        }
        if (e->u.path.is_call &&
            ((e->u.path.member_len == 9 && memcmp(e->u.path.member, "max_value", 9) == 0) ||
             (e->u.path.member_len == 9 && memcmp(e->u.path.member, "min_value", 9) == 0))) {
            RsTypeKind pty = rs_parse_type_name(e->u.path.type_name, e->u.path.type_len);
            if (pty != RS_TY_INFER) {
                for (size_t ai = 0; ai < e->u.path.args.count; ai++)
                    check_expr(ctx, e->u.path.args.items[ai]);
                bool is_max = (e->u.path.member[1] == 'a');
                const char *tn = e->u.path.type_name;
                size_t tl = e->u.path.type_len;
                RsTypeKind rty = pty;
                int64_t val = 0;
                if (tl == 2 && !memcmp(tn, "u8", 2)) { rty = RS_TY_U8; val = is_max ? 255 : 0; }
                else if (tl == 3 && !memcmp(tn, "u16", 3)) { rty = RS_TY_U16; val = is_max ? 65535 : 0; }
                else if (tl == 3 && !memcmp(tn, "u32", 3)) { rty = RS_TY_U32; val = is_max ? 4294967295LL : 0; }
                else if (tl == 3 && !memcmp(tn, "u64", 3)) { rty = RS_TY_U64; val = is_max ? (int64_t)UINT64_MAX : 0; }
                else if (tl == 5 && !memcmp(tn, "usize", 5)) { rty = RS_TY_USIZE; val = is_max ? (int64_t)UINT64_MAX : 0; }
                else if (tl == 2 && !memcmp(tn, "i8", 2)) { rty = RS_TY_I8; val = is_max ? 127 : -128; }
                else if (tl == 3 && !memcmp(tn, "i16", 3)) { rty = RS_TY_I16; val = is_max ? 32767 : -32768; }
                else if (tl == 3 && !memcmp(tn, "i32", 3)) { rty = RS_TY_I32; val = is_max ? 2147483647LL : -2147483648LL; }
                else if (tl == 3 && !memcmp(tn, "i64", 3)) { rty = RS_TY_I64; val = is_max ? INT64_MAX : INT64_MIN; }
                else if (tl == 5 && !memcmp(tn, "isize", 5)) { rty = RS_TY_ISIZE; val = is_max ? INT64_MAX : INT64_MIN; }
                else if (tl == 4 && !memcmp(tn, "char", 4)) { rty = RS_TY_U32; val = is_max ? 0x10FFFF : 0; }
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONSTANTS, e->span);
                e->kind = RS_EXPR_INT;
                memset(&e->u, 0, sizeof(e->u));
                e->type = rty;
                e->struct_id = -1;
                e->u.int_lit.val = val;
                e->u.int_lit.suffix = rty;
                break;
            }
        }
        bool shared_assoc_value =
            !e->u.path.is_call &&
            ((e->u.path.type_len == 3 &&
              memcmp(e->u.path.type_name, "Arc", 3) == 0) ||
             (e->u.path.type_len > 5 &&
              memcmp(e->u.path.type_name, "Arc__", 5) == 0) ||
             (e->u.path.type_len == 4 &&
              memcmp(e->u.path.type_name, "Weak", 4) == 0) ||
             (e->u.path.type_len > 6 &&
              memcmp(e->u.path.type_name, "Weak__", 6) == 0) ||
             (e->u.path.type_len == 2 &&
              memcmp(e->u.path.type_name, "Rc", 2) == 0) ||
             (e->u.path.type_len > 4 &&
              memcmp(e->u.path.type_name, "Rc__", 4) == 0));
        if (shared_assoc_value &&
            e->u.path.member_len == 4 &&
            memcmp(e->u.path.member, "from", 4) == 0) {
            RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
            e->type = RS_TY_PTR;
            e->struct_id = -1;
            break;
        }
        int trait_id = rs_find_trait(ctx->mod, e->u.path.type_name,
                                     e->u.path.type_len);
        if (trait_id < 0 &&
            is_known_builtin_trait(e->u.path.type_name, e->u.path.type_len)) {
            RS_SHIM(RS_SHIM_CHECK_BUILTIN_TRAITS, e->span);
            if (e->u.path.is_call) {
                for (size_t i = 0; i < e->u.path.args.count; i++)
                    check_expr(ctx, e->u.path.args.items[i]);
                if (e->u.path.args.count == 1) {
                    RsExpr *arg = e->u.path.args.items[0];
                    RsSpan sp = e->span;
                    *e = *arg;
                    e->span = sp;
                } else {
                    RsExpr *d = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT, e->span);
                    d->struct_id = -1;
                    *e = *d;
                }
            } else {
                RsExpr *d = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT, e->span);
                d->type = RS_TY_PTR;
                d->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
                *e = *d;
            }
            break;
        }
        if (trait_id >= 0) {
            const RsTraitDef *td = &ctx->mod->traits[trait_id];
            const RsTraitMethodSig *sig = find_trait_method(ctx->mod, trait_id,
                                                            e->u.path.member,
                                                            e->u.path.member_len);
            if (!sig) {
                if (!e->u.path.is_call) {
                    RsExpr *d = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT, e->span);
                    d->struct_id = -1;
                    *e = *d;
                    break;
                }
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "trait '%.*s' has no method '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
                break;
            }
            if (e->u.path.is_call) {
                if (e->u.path.args.count != sig->param_count) {
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "function '%.*s::%.*s' expects %zu argument(s), got %zu",
                                           (int)e->u.path.type_len, e->u.path.type_name,
                                           (int)e->u.path.member_len, e->u.path.member,
                                           sig->param_count, e->u.path.args.count);
                }
                for (size_t i = 0; i < e->u.path.args.count; i++)
                    check_expr(ctx, e->u.path.args.items[i]);
            }
            e->type = sig->ret_type;
            e->struct_id = sig->ret_struct_id;
            break;
        }
        if (e->u.path.is_call && eid >= 0) {
            int vid = rs_find_enum_variant(&ctx->mod->enums[eid],
                                           e->u.path.member, e->u.path.member_len);
            if (vid >= 0) {
                const RsEnumVariant *ev = &ctx->mod->enums[eid].variants[vid];
                bool ev_payload = ev->has_payload;
                bool ev_uses_param = false;
                if (ev->payload_type_param && ctx->mod->enums[eid].type_param_count == 1) {
                    const RsTypeParam *tp = &ctx->mod->enums[eid].type_params[0];
                    ev_uses_param = tp->len == ev->payload_type_param_len &&
                        memcmp(tp->name, ev->payload_type_param,
                               ev->payload_type_param_len) == 0;
                }
                RsTypeKind ev_payload_ty = ev->payload_type;
                int ev_payload_sid = ev->payload_struct_id;
                if (!ev_payload) {
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "enum variant '%.*s::%.*s' takes no payload",
                                           (int)e->u.path.type_len, e->u.path.type_name,
                                           (int)e->u.path.member_len, e->u.path.member);
                }
                size_t expected = ev->field_count > 1 ? ev->field_count : 1;
                if (e->u.path.args.count != expected) {
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "enum variant '%.*s::%.*s' expects %zu payload argument(s), got %zu",
                                           (int)e->u.path.type_len, e->u.path.type_name,
                                           (int)e->u.path.member_len, e->u.path.member,
                                           expected, e->u.path.args.count);
                }
                for (size_t ai = 0; ai < e->u.path.args.count; ai++) {
                    RsExpr *arg = e->u.path.args.items[ai];
                    contextualize_expr(ctx->mod, arg, ev_payload_ty,
                                       ev_payload_sid);
                    check_expr(ctx, arg);
                }
                bool templ = ctx->mod->enums[eid].type_param_count > 0 &&
                             !ctx->mod->enums[eid].is_instance;
                if (templ && ev_uses_param && e->u.path.args.count >= 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    int inst = intern_generic_enum1(ctx->mod, eid, a0->type,
                                                    a0->struct_id, a0->elem_type,
                                                    a0->elem_struct_id, a0->array_len,
                                                    e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->enum_count) {
                        e->u.path.type_name = ctx->mod->enums[inst].name;
                        e->u.path.type_len = ctx->mod->enums[inst].name_len;
                        eid = inst;
                    }
                } else if (templ && !ev_payload && vid >= 0 &&
                           ctx->mod->enums[eid].name_len == 4 &&
                           memcmp(ctx->mod->enums[eid].name, "Poll", 4) == 0) {
                    int inst = intern_generic_enum1(ctx->mod, eid, RS_TY_VOID, -1,
                                                    RS_TY_INFER, -1, 0, e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->enum_count) {
                        e->u.path.type_name = ctx->mod->enums[inst].name;
                        e->u.path.type_len = ctx->mod->enums[inst].name_len;
                        eid = inst;
                    }
                }
                e->type = RS_TY_ENUM;
                e->struct_id = eid;
                break;
            }
            /* Not a variant: fall through to an associated function on the
             * enum type (e.g. Shift::forward(...)). */
        }
        if (e->u.path.is_call) {
            {
                size_t ptl = e->u.path.type_len < 400 ? e->u.path.type_len : 400;
                size_t pml = e->u.path.member_len < 80 ? e->u.path.member_len : 80;
                if (ptl + 2 + pml < sizeof(char) * 512) {
                    char pm[512];
                    memcpy(pm, e->u.path.type_name, ptl);
                    pm[ptl] = '_'; pm[ptl + 1] = '_';
                    memcpy(pm + ptl + 2, e->u.path.member, pml);
                    const RsFn *pf = find_fn(ctx->mod, pm, ptl + 2 + pml);
                    if (!pf) {
                        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                            const RsFn *cf = &ctx->mod->fns[fi];
                            if (cf->name_len <= ptl + 2 + 2 + pml) continue;
                            if (memcmp(cf->name, e->u.path.type_name, ptl) != 0 ||
                                cf->name[ptl] != '_' || cf->name[ptl + 1] != '_')
                                continue;
                            if (cf->name[cf->name_len - pml - 2] != '_' ||
                                cf->name[cf->name_len - pml - 1] != '_' ||
                                memcmp(cf->name + cf->name_len - pml,
                                       e->u.path.member, pml) != 0)
                                continue;
                            pf = cf;
                            break;
                        }
                    }
                    if (pf) {
                        for (size_t i = 0; i < e->u.path.args.count &&
                                           i < pf->param_count; i++)
                            contextualize_arg(ctx, e->u.path.args.items[i],
                                              pf->params[i].type,
                                              pf->params[i].struct_id);
                    }
                }
            }
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                check_expr(ctx, e->u.path.args.items[i]);
            }
            RsTypeKind bytes_prim = rs_parse_type_name(e->u.path.type_name,
                                                       e->u.path.type_len);
            if (bytes_prim != RS_TY_INFER &&
                bytes_prim >= RS_TY_I8 && bytes_prim <= RS_TY_U128 &&
                e->u.path.args.count == 1 &&
                e->u.path.member_len == 13 &&
                (memcmp(e->u.path.member, "from_le_bytes", 13) == 0 ||
                 memcmp(e->u.path.member, "from_be_bytes", 13) == 0 ||
                 memcmp(e->u.path.member, "from_ne_bytes", 13) == 0)) {
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                e->type = bytes_prim;
                e->struct_id = -1;
                break;
            }
            {
                RsTypeKind prim = rs_parse_type_name(e->u.path.type_name,
                                                     e->u.path.type_len);
                if (prim != RS_TY_INFER &&
                    e->u.path.member_len == 9 &&
                    memcmp(e->u.path.member, "from_bits", 9) == 0 &&
                    e->u.path.args.count == 1) {
                    RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                    e->type = prim;
                    e->struct_id = -1;
                    break;
                }
            }
            {
                RsTypeKind prim = rs_parse_type_name(e->u.path.type_name,
                                                     e->u.path.type_len);
                if (prim != RS_TY_INFER &&
                    ((e->u.path.member_len == 4 &&
                      memcmp(e->u.path.member, "from", 4) == 0) ||
                     (e->u.path.member_len == 8 &&
                      memcmp(e->u.path.member, "try_from", 8) == 0))) {
                    RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                    if (e->u.path.member_len == 8) {
                        int rid = find_or_intern_tryfrom_result(ctx->mod, prim);
                        e->type = RS_TY_ENUM;
                        e->struct_id = rid;
                    } else {
                        e->type = prim;
                        e->struct_id = -1;
                    }
                    break;
                }
            }
            {
                RsTypeKind prim = rs_parse_type_name(e->u.path.type_name,
                                                     e->u.path.type_len);
                if (prim >= RS_TY_I8 && prim <= RS_TY_F64 &&
                    e->u.path.is_call && e->u.path.member_len == 14 &&
                    memcmp(e->u.path.member, "from_str_radix", 14) == 0) {
                    RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_result_enum(
                        ctx->mod, prim, -1, RS_TY_PTR, -1);
                    break;
                }
            }
            if (e->u.path.type_len == 4 &&
                memcmp(e->u.path.type_name, "char", 4) == 0 &&
                e->u.path.is_call && e->u.path.args.count >= 1 &&
                ((e->u.path.member_len == 8 &&
                  memcmp(e->u.path.member, "from_u32", 8) == 0) ||
                 (e->u.path.member_len == 10 &&
                  memcmp(e->u.path.member, "from_digit", 10) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_U32, -1);
                break;
            }
            if (e->u.path.member_len == 8 &&
                memcmp(e->u.path.member, "try_from", 8) == 0 &&
                ((e->u.path.type_len == 5 &&
                  memcmp(e->u.path.type_name, "array", 5) == 0) ||
                 (e->u.path.type_len == 5 &&
                  memcmp(e->u.path.type_name, "slice", 5) == 0) ||
                 (e->u.path.type_len == 5 &&
                  memcmp(e->u.path.type_name, "tuple", 5) == 0) ||
                 (e->u.path.type_len == 19 &&
                  memcmp(e->u.path.type_name, "__cf_qualified_type", 19) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_ARRAY_CONVERSIONS, e->span);
                if (e->explicit_type_count > 0 &&
                    e->explicit_types[0] == RS_TY_ARRAY) {
                    int rid = find_or_intern_tryfrom_array_result(
                        ctx->mod, e->elem_type, e->elem_struct_id,
                        e->array_len, e->array_inner_len);
                    e->type = RS_TY_ENUM;
                    e->struct_id = rid;
                } else {
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                }
                break;
            }
            if (e->u.path.type_len == 1 && e->u.path.type_name[0] == '_') {
                if (e->u.path.args.count >= 1) {
                    RsExpr *arg = e->u.path.args.items[0];
                    RsSpan sp = e->span;
                    *e = *arg;
                    e->span = sp;
                    break;
                }
                RsExpr *d = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT, e->span);
                d->type = RS_TY_INFER;
                d->struct_id = -1;
                *e = *d;
                break;
            }
            bool shared_path =
                (e->u.path.type_len == 3 &&
                 memcmp(e->u.path.type_name, "Arc", 3) == 0) ||
                (e->u.path.type_len > 5 &&
                 memcmp(e->u.path.type_name, "Arc__", 5) == 0) ||
                (e->u.path.type_len == 4 &&
                 memcmp(e->u.path.type_name, "Weak", 4) == 0) ||
                (e->u.path.type_len > 6 &&
                 memcmp(e->u.path.type_name, "Weak__", 6) == 0) ||
                (e->u.path.type_len == 2 &&
                 memcmp(e->u.path.type_name, "Rc", 2) == 0) ||
                (e->u.path.type_len > 4 &&
                 memcmp(e->u.path.type_name, "Rc__", 4) == 0) ||
                (e->u.path.type_len == 5 &&
                 memcmp(e->u.path.type_name, "Mutex", 5) == 0) ||
                (e->u.path.type_len > 7 &&
                 memcmp(e->u.path.type_name, "Mutex__", 7) == 0) ||
                (e->u.path.type_len == 7 &&
                 memcmp(e->u.path.type_name, "RefCell", 7) == 0) ||
                (e->u.path.type_len == 4 &&
                 memcmp(e->u.path.type_name, "Cell", 4) == 0) ||
                (e->u.path.type_len > 6 &&
                 memcmp(e->u.path.type_name, "Cell__", 6) == 0) ||
                (e->u.path.type_len > 7 &&
                 memcmp(e->u.path.type_name, "Shared__", 8) == 0) ||
                (e->u.path.type_len == 10 &&
                 memcmp(e->u.path.type_name, "UnsafeCell", 10) == 0) ||
                (e->u.path.type_len > 12 &&
                 memcmp(e->u.path.type_name, "UnsafeCell__", 12) == 0);
            if (shared_path)
                RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
            if (shared_path &&
                e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0 &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                RsSpan sp = e->span;
                *e = *arg;
                e->span = sp;
                break;
            }
            if (shared_path &&
                ((e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0) ||
                 (e->u.path.member_len == 6 && memcmp(e->u.path.member, "uninit", 6) == 0) ||
                 (e->u.path.member_len == 6 && memcmp(e->u.path.member, "zeroed", 6) == 0)) &&
                e->u.path.args.count == 0) {
                e->type = RS_TY_INFER;
                e->struct_id = -1;
                e->kind = RS_EXPR_DEFAULT;
                memset(&e->u, 0, sizeof(e->u));
                break;
            }
            if (shared_path &&
                e->u.path.member_len == 9 &&
                memcmp(e->u.path.member, "downgrade", 9) == 0) {
                e->type = RS_TY_INFER;
                e->struct_id = -1;
                break;
            }
            if (shared_path && e->u.path.member_len == 6 &&
                memcmp(e->u.path.member, "ptr_eq", 6) == 0) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (shared_path && e->u.path.member_len == 10 &&
                memcmp(e->u.path.member, "try_unwrap", 10) == 0) {
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_INFER, -1,
                                                          RS_TY_INFER, -1);
                break;
            }
            if (shared_path &&
                ((e->u.path.member_len == 6 &&
                  memcmp(e->u.path.member, "as_ptr", 6) == 0) ||
                 (e->u.path.member_len == 8 &&
                  memcmp(e->u.path.member, "into_raw", 8) == 0) ||
                 (e->u.path.member_len == 10 &&
                  memcmp(e->u.path.member, "as_mut_ptr", 10) == 0) ||
                 (e->u.path.member_len == 8 &&
                  memcmp(e->u.path.member, "from_raw", 8) == 0))) {
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1,
                                             e->u.path.member_len == 10);
                break;
            }
            if (shared_path && e->u.path.member_len == 5 &&
                memcmp(e->u.path.member, "clone", 5) == 0 &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                RsTypeKind aty = arg->type;
                int asid = arg->struct_id;
                if (aty == RS_TY_PTR && asid >= 0 &&
                    (size_t)asid < ctx->mod->ptr_count) {
                    aty = ctx->mod->ptrs[asid].elem_type;
                    asid = ctx->mod->ptrs[asid].elem_struct_id;
                }
                e->type = aty;
                e->struct_id = asid;
                break;
            }
            if (shared_path &&
                ((e->u.path.member_len == 12 &&
                  memcmp(e->u.path.member, "strong_count", 12) == 0) ||
                 (e->u.path.member_len == 10 &&
                  memcmp(e->u.path.member, "weak_count", 10) == 0))) {
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                break;
            }
            bool box_path = (e->u.path.type_len == 3 &&
                             memcmp(e->u.path.type_name, "Box", 3) == 0) ||
                            (e->u.path.type_len > 5 &&
                             memcmp(e->u.path.type_name, "Box__", 5) == 0);
            if (box_path)
                RS_SHIM(RS_SHIM_CHECK_BOX_ASSOCIATED, e->span);
            if (box_path &&
                ((e->u.path.member_len == 3 &&
                  memcmp(e->u.path.member, "new", 3) == 0) ||
                 (e->u.path.member_len == 3 &&
                  memcmp(e->u.path.member, "pin", 3) == 0) ||
                 (e->u.path.member_len == 4 &&
                  memcmp(e->u.path.member, "from", 4) == 0)) &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                int box_tpl = rs_find_struct(ctx->mod, "Box", 3);
                int bsid = e->u.path.type_len == 3
                               ? rs_intern_generic_struct1(ctx->mod, box_tpl, arg->type,
                                                           arg->struct_id, e->span)
                               : rs_find_struct(ctx->mod, e->u.path.type_name,
                                                e->u.path.type_len);
                if (bsid < 0)
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "Box prelude type is unavailable");
                e->type = RS_TY_STRUCT;
                e->struct_id = bsid;
                break;
            }
            if (box_path &&
                e->u.path.member_len == 8 && memcmp(e->u.path.member, "into_raw", 8) == 0 &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                if (arg->type != RS_TY_STRUCT || arg->struct_id < 0 ||
                    (size_t)arg->struct_id >= ctx->mod->struct_count)
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "Box::into_raw expects a Box");
                const RsStructField *hf = &ctx->mod->structs[arg->struct_id].fields[0];
                RsTypeKind elem_ty = hf->elem_type;
                int elem_sid = hf->elem_struct_id;
                if (elem_ty == RS_TY_INFER) {
                    elem_ty = RS_TY_U8;
                    elem_sid = -1;
                }
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, elem_ty,
                                             elem_sid, true);
                break;
            }
            const char *pcm = e->u.path.member;
            size_t pcml = e->u.path.member_len;
            bool prelude_ctor =
                (pcml == 3 && memcmp(pcm, "new", 3) == 0) ||
                (pcml == 4 && memcmp(pcm, "from", 4) == 0) ||
                (pcml == 9 && memcmp(pcm, "from_iter", 9) == 0) ||
                (pcml == 9 && memcmp(pcm, "from_elem", 9) == 0) ||
                (pcml == 13 && memcmp(pcm, "with_capacity", 13) == 0) ||
                (pcml == 11 && memcmp(pcm, "with_hasher", 11) == 0) ||
                (pcml == 23 && memcmp(pcm, "with_capacity_and_hasher", 23) == 0);
            if (prelude_ctor) {
                static const char *const containers[] = {
                    "Vec", "String", "VecDeque", "HashMap", "BTreeMap"
                };
                const char *ctn = NULL;
                size_t ctl = 0;
                for (size_t ci = 0; ci < sizeof(containers) / sizeof(containers[0]); ci++) {
                    size_t cl = strlen(containers[ci]);
                    if ((e->u.path.type_len == cl &&
                         memcmp(e->u.path.type_name, containers[ci], cl) == 0) ||
                        (e->u.path.type_len > cl + 2 &&
                         memcmp(e->u.path.type_name, containers[ci], cl) == 0 &&
                         e->u.path.type_name[cl] == '_' &&
                         e->u.path.type_name[cl + 1] == '_')) {
                        ctn = containers[ci];
                        ctl = cl;
                        break;
                    }
                }
                if (ctn) {
                    RS_SHIM(RS_SHIM_CHECK_CONTAINER_CONSTRUCTORS, e->span);
                    int csid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                              e->u.path.type_len);
                    if (csid < 0)
                        csid = rs_find_struct(ctx->mod, ctn, ctl);
                    if (csid >= 0 && (size_t)csid < ctx->mod->struct_count) {
                        RsSpan sp = e->span;
                        const char *nm = ctx->mod->structs[csid].name;
                        size_t nml = ctx->mod->structs[csid].name_len;
                        e->kind = RS_EXPR_STRUCT_LIT;
                        memset(&e->u.struct_lit, 0, sizeof(e->u.struct_lit));
                        e->u.struct_lit.name = nm;
                        e->u.struct_lit.name_len = nml;
                        e->u.struct_lit.struct_id = csid;
                        e->u.struct_lit.field_count = 0;
                        e->type = RS_TY_STRUCT;
                        e->struct_id = csid;
                        e->span = sp;
                        break;
                    }
                }
            }
            if (box_path &&
                e->u.path.member_len == 8 && memcmp(e->u.path.member, "from_raw", 8) == 0 &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                if (arg->type != RS_TY_PTR || arg->struct_id < 0 ||
                    (size_t)arg->struct_id >= ctx->mod->ptr_count)
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "Box::from_raw expects a raw pointer");
                const RsPtrDef *pd = &ctx->mod->ptrs[arg->struct_id];
                int box_tpl = rs_find_struct(ctx->mod, "Box", 3);
                int bsid = rs_intern_generic_struct1(ctx->mod, box_tpl, pd->elem_type,
                                                     pd->elem_struct_id, e->span);
                if (bsid < 0)
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "Box prelude type is unavailable");
                RsFieldInit *fi = (RsFieldInit *)rs_alloc(&ctx->mod->arena,
                                                           sizeof(RsFieldInit));
                fi->name = "handle";
                fi->name_len = 6;
                fi->value = arg;
                fi->span = e->span;
                fi->index = 0;
                e->kind = RS_EXPR_STRUCT_LIT;
                memset(&e->u.struct_lit, 0, sizeof(e->u.struct_lit));
                e->u.struct_lit.name = ctx->mod->structs[bsid].name;
                e->u.struct_lit.name_len = ctx->mod->structs[bsid].name_len;
                e->u.struct_lit.struct_id = bsid;
                e->u.struct_lit.fields = fi;
                e->u.struct_lit.field_count = 1;
                e->type = RS_TY_STRUCT;
                e->struct_id = bsid;
                break;
            }
            if (e->u.path.type_len == 6 &&
                memcmp(e->u.path.type_name, "Layout", 6) == 0 &&
                e->u.path.member_len == 15 &&
                memcmp(e->u.path.member, "from_size_align", 15) == 0 &&
                e->u.path.args.count == 2) {
                for (size_t ai = 0; ai < e->u.path.args.count; ai++)
                    check_expr(ctx, e->u.path.args.items[ai]);
                int lsid = rs_find_struct(ctx->mod, "Layout", 6);
                if (lsid < 0)
                    lsid = rs_intern_opaque_builtin_struct(ctx->mod, "Layout", 6, 0);
                int esid = rs_find_struct(ctx->mod, "LayoutErr", 9);
                if (esid < 0)
                    esid = rs_intern_opaque_builtin_struct(ctx->mod, "LayoutErr", 9, 0);
                int rid = find_or_intern_result_enum(ctx->mod, RS_TY_STRUCT, lsid,
                                                     RS_TY_STRUCT, esid);
                e->type = RS_TY_ENUM;
                e->struct_id = rid;
                break;
            }
            char mangled[1024];
            size_t tlen = e->u.path.type_len < 800 ? e->u.path.type_len : 800;
            size_t mlen = e->u.path.member_len < 160 ? e->u.path.member_len : 160;
            memcpy(mangled, e->u.path.type_name, tlen);
            mangled[tlen] = '_';
            mangled[tlen + 1] = '_';
            memcpy(mangled + tlen + 2, e->u.path.member, mlen);
            size_t flen = tlen + 2 + mlen;
            const RsFn *fn = find_fn(ctx->mod, mangled, flen);
            if (!fn) {
                /* Generic impl methods are instantiated per concrete struct
                 * instantiation. When called through the bare generic type
                 * (`Rect::auto()` or `Teddy::new()`), pick a matching
                 * instantiation with the right arity. */
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                const char *tt = e->u.path.type_name;
                size_t ttl = e->u.path.type_len;
                const char *mem = e->u.path.member;
                size_t meml = e->u.path.member_len;
                const RsFn *fallback = NULL;
                for (int pass = 0; pass < 2 && !fn; pass++) {
                    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                        const RsFn *cf = &ctx->mod->fns[fi];
                        if (cf->param_count != e->u.path.args.count) continue;
                        if (cf->name_len <= ttl + 2 + 2 + meml) continue;
                        if (memcmp(cf->name, tt, ttl) != 0 ||
                            cf->name[ttl] != '_' || cf->name[ttl + 1] != '_')
                            continue;
                        if (cf->name[cf->name_len - meml - 2] != '_' ||
                            cf->name[cf->name_len - meml - 1] != '_' ||
                            memcmp(cf->name + cf->name_len - meml, mem, meml) != 0)
                            continue;
                        if (pass == 0 && strstr(cf->name, "__0__")) continue;
                        if (!fallback) fallback = cf;
                        if (e->u.path.args.count == 0 ||
                            assoc_candidate_arg0_matches(ctx->mod, cf,
                                                         e->u.path.args.items[0])) {
                            fn = cf;
                            break;
                        }
                    }
                }
                if (!fn) fn = fallback;
            }
            if (!fn && e->u.path.args.count >= 1) {
                const RsExpr *a0 = e->u.path.args.items[0];
                const char *sn = NULL;
                size_t snl = 0;
                if (a0 && a0->type == RS_TY_STRUCT && a0->struct_id >= 0 &&
                    (size_t)a0->struct_id < ctx->mod->struct_count) {
                    sn = ctx->mod->structs[a0->struct_id].name;
                    snl = ctx->mod->structs[a0->struct_id].name_len;
                } else if (a0 && a0->type == RS_TY_ENUM && a0->struct_id >= 0 &&
                           (size_t)a0->struct_id < ctx->mod->enum_count) {
                    sn = ctx->mod->enums[a0->struct_id].name;
                    snl = ctx->mod->enums[a0->struct_id].name_len;
                }
                if (sn && snl > 0 && snl < 800 && mlen < 160 &&
                    snl + 2 + mlen < 1024) {
                    char cm[1024];
                    memcpy(cm, sn, snl);
                    cm[snl] = '_'; cm[snl + 1] = '_';
                    memcpy(cm + snl + 2, e->u.path.member, mlen);
                    const RsFn *afn = find_fn(ctx->mod, cm, snl + 2 + mlen);
                    if (afn && afn->param_count == e->u.path.args.count)
                        fn = afn;
                }
            }
            if (!fn) {
                /* If the receiver names a concrete instantiation of a generic
                 * type whose impl method was instantiated for another type
                 * argument (often a placeholder), reuse the matching generic
                 * impl instantiation. */
                const char *base = NULL;
                size_t base_len = 0;
                int csid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                          e->u.path.type_len);
                if (csid >= 0 && (size_t)csid < ctx->mod->struct_count) {
                    int tsid = ctx->mod->structs[csid].template_sid;
                    if (tsid < 0 && ctx->mod->structs[csid].type_param_count > 0)
                        tsid = csid;
                    if (tsid >= 0 && (size_t)tsid < ctx->mod->struct_count) {
                        base = ctx->mod->structs[tsid].name;
                        base_len = ctx->mod->structs[tsid].name_len;
                    }
                } else {
                    int ceid = rs_find_enum(ctx->mod, e->u.path.type_name,
                                            e->u.path.type_len);
                    if (ceid >= 0 && (size_t)ceid < ctx->mod->enum_count) {
                        int teid = ctx->mod->enums[ceid].template_eid;
                        if (teid < 0 && ctx->mod->enums[ceid].type_param_count > 0)
                            teid = ceid;
                        if (teid >= 0 && (size_t)teid < ctx->mod->enum_count) {
                            base = ctx->mod->enums[teid].name;
                            base_len = ctx->mod->enums[teid].name_len;
                        }
                    }
                }
                const char *mem = e->u.path.member;
                size_t meml = e->u.path.member_len;
                if (base && base_len + 2 + 2 + meml < 400) {
                    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                        const RsFn *cf = &ctx->mod->fns[fi];
                        if (cf->name_len <= base_len + 2 + 2 + meml) continue;
                        if (memcmp(cf->name, base, base_len) != 0 ||
                            cf->name[base_len] != '_' || cf->name[base_len + 1] != '_')
                            continue;
                        if (cf->name[cf->name_len - meml - 2] != '_' ||
                            cf->name[cf->name_len - meml - 1] != '_' ||
                            memcmp(cf->name + cf->name_len - meml, mem, meml) != 0)
                            continue;
                        if (!cf->checked && cf->type_param_count > 0) continue;
                        fn = cf;
                        break;
                    }
                }
            }
            if (!fn) {
                /* Generic methods inside generic impl instantiations are only
                 * recorded, not parsed into callable bodies. When their
                 * receiver is a concrete struct, synthesize a zero/default
                 * value of that Self type so checking can continue. */
                RS_SHIM(RS_SHIM_CHECK_PLACEHOLDER_TYPES, e->span);
                bool generic_method = false;
                for (size_t gi = 0; gi < ctx->mod->generic_method_count; gi++) {
                    const RsGenericMethod *gm = &ctx->mod->generic_methods[gi];
                    if (gm->type_len == e->u.path.type_len &&
                        gm->method_len == e->u.path.member_len &&
                        memcmp(gm->type_name, e->u.path.type_name,
                               gm->type_len) == 0 &&
                        memcmp(gm->method_name, e->u.path.member,
                               gm->method_len) == 0) {
                        generic_method = true;
                        break;
                    }
                }
                if (generic_method) {
                    int gsid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                              e->u.path.type_len);
                    if (gsid >= 0 && (size_t)gsid < ctx->mod->struct_count) {
                        const char *tn = ctx->mod->structs[gsid].name;
                        size_t tl = ctx->mod->structs[gsid].name_len;
                        RsSpan sp = e->span;
                        e->kind = RS_EXPR_STRUCT_LIT;
                        memset(&e->u.struct_lit, 0, sizeof(e->u.struct_lit));
                        e->u.struct_lit.name = tn;
                        e->u.struct_lit.name_len = tl;
                        e->u.struct_lit.struct_id = gsid;
                        e->u.struct_lit.field_count = 0;
                        e->type = RS_TY_STRUCT;
                        e->struct_id = gsid;
                        e->span = sp;
                        break;
                    }
                    int geid = rs_find_enum(ctx->mod, e->u.path.type_name,
                                            e->u.path.type_len);
                    if (geid >= 0 && (size_t)geid < ctx->mod->enum_count) {
                        RsSpan sp = e->span;
                        e->kind = RS_EXPR_DEFAULT;
                        memset(&e->u, 0, sizeof(e->u));
                        e->type = RS_TY_ENUM;
                        e->struct_id = geid;
                        e->span = sp;
                        break;
                    }
                }
                {
                    int tsid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                              e->u.path.type_len);
                    if (tsid >= 0 && (size_t)tsid < ctx->mod->struct_count) {
                        RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                        const char *tn = ctx->mod->structs[tsid].name;
                        size_t tl = ctx->mod->structs[tsid].name_len;
                        RsSpan sp = e->span;
                        e->kind = RS_EXPR_STRUCT_LIT;
                        memset(&e->u.struct_lit, 0, sizeof(e->u.struct_lit));
                        e->u.struct_lit.name = tn;
                        e->u.struct_lit.name_len = tl;
                        e->u.struct_lit.struct_id = tsid;
                        e->u.struct_lit.field_count = 0;
                        e->type = RS_TY_STRUCT;
                        e->struct_id = tsid;
                        e->span = sp;
                        break;
                    }
                }
                {
                    int geid = rs_find_enum(ctx->mod, e->u.path.type_name,
                                            e->u.path.type_len);
                    if (geid >= 0 && (size_t)geid < ctx->mod->enum_count) {
                        RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                        RsSpan sp = e->span;
                        e->kind = RS_EXPR_DEFAULT;
                        memset(&e->u, 0, sizeof(e->u));
                        e->type = RS_TY_ENUM;
                        e->struct_id = geid;
                        e->span = sp;
                        break;
                    }
                }
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "undefined associated function '%.*s::%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member);
                break;
            }
            if (e->u.path.args.count != fn->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "function '%.*s::%.*s' expects %zu argument(s), got %zu",
                                       (int)e->u.path.type_len, e->u.path.type_name,
                                       (int)e->u.path.member_len, e->u.path.member,
                                       fn->param_count, e->u.path.args.count);
            }
            if (fn->param_count == 1 && e->u.path.args.count == 1 &&
                e->u.path.member_len == 4 &&
                memcmp(e->u.path.member, "from", 4) == 0) {
                const RsExpr *a0 = e->u.path.args.items[0];
                const RsParam *p0 = &fn->params[0];
                bool exact = a0->type == p0->type &&
                    ((a0->type != RS_TY_STRUCT && a0->type != RS_TY_ENUM &&
                      a0->type != RS_TY_PTR && a0->type != RS_TY_SLICE &&
                      a0->type != RS_TY_ARRAY) ||
                     a0->struct_id == p0->struct_id);
                if (!exact && !rs_type_is_unresolved(a0->type) &&
                    !rs_type_is_unresolved(p0->type)) {
                    int tsid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                              e->u.path.type_len);
                    if (tsid >= 0 && (size_t)tsid < ctx->mod->struct_count &&
                        ctx->mod->structs[tsid].field_count == 1) {
                        e->callee = NULL;
                        e->type = RS_TY_STRUCT;
                        e->struct_id = tsid;
                        break;
                    }
                }
            }
            refine_callee_params_from_args(fn, &e->u.path.args);
            e->callee = fn;
            e->type = fn->ret_type;
            e->struct_id = fn->ret_struct_id;
        } else {
            {
                size_t ftl = e->u.path.type_len < 200 ? e->u.path.type_len : 200;
                size_t fml = e->u.path.member_len < 80 ? e->u.path.member_len : 80;
                if (ftl + 2 + fml < 300) {
                    char fm[300];
                    memcpy(fm, e->u.path.type_name, ftl);
                    fm[ftl] = '_'; fm[ftl + 1] = '_';
                    memcpy(fm + ftl + 2, e->u.path.member, fml);
                    const RsFn *ffn = find_fn(ctx->mod, fm, ftl + 2 + fml);
                    if (!ffn) {
                        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                            const RsFn *cf = &ctx->mod->fns[fi];
                            if (cf->name_len <= ftl + 2 + 2 + fml) continue;
                            if (memcmp(cf->name, e->u.path.type_name, ftl) != 0 ||
                                cf->name[ftl] != '_' || cf->name[ftl + 1] != '_')
                                continue;
                            if (cf->name[cf->name_len - fml - 2] != '_' ||
                                cf->name[cf->name_len - fml - 1] != '_' ||
                                memcmp(cf->name + cf->name_len - fml,
                                       e->u.path.member, fml) != 0)
                                continue;
                            ffn = cf;
                            break;
                        }
                    }
                    if (ffn) {
                        e->kind = RS_EXPR_VAR;
                        e->u.var.name = ffn->name;
                        e->u.var.len = ffn->name_len;
                        e->type = RS_TY_PTR;
                        e->struct_id = intern_fn_ptr_type(ctx->mod, ffn);
                        break;
                    }
                }
            }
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
                e->constant = cid + 1;
                e->type = cd->type;
                e->struct_id = cd->struct_id;
                e->elem_type = cd->elem_type;
                e->elem_struct_id = cd->elem_struct_id;
                e->array_len = cd->array_len;
                e->array_inner_len = cd->array_inner_len;
                break;
            }
            if ((e->u.path.member_len == 5 &&
                 memcmp(e->u.path.member, "BYTES", 5) == 0) ||
                (e->u.path.member_len == 4 &&
                 memcmp(e->u.path.member, "BITS", 4) == 0)) {
                int sbytes = rs_core_simd_type_bytes(e->u.path.type_name,
                                                     e->u.path.type_len);
                if (sbytes > 0) {
                    bool bits = e->u.path.member_len == 4;
                    e->kind = RS_EXPR_INT;
                    e->type = RS_TY_USIZE;
                    e->struct_id = -1;
                    e->u.int_lit.val = bits ? sbytes * 8 : sbytes;
                    e->u.int_lit.suffix = RS_TY_USIZE;
                    break;
                }
            }
            if (e->u.path.member_len == 4 && memcmp(e->u.path.member, "BITS", 4) == 0) {
                const char *tn = e->u.path.type_name;
                size_t tl = e->u.path.type_len;
                RsTypeKind pty = RS_TY_INFER;
                int64_t val = 0;
                if (tl == 2 && !memcmp(tn, "u8", 2)) { pty = RS_TY_U32; val = 8; }
                else if (tl == 3 && !memcmp(tn, "u16", 3)) { pty = RS_TY_U32; val = 16; }
                else if (tl == 3 && !memcmp(tn, "u32", 3)) { pty = RS_TY_U32; val = 32; }
                else if (tl == 3 && !memcmp(tn, "u64", 3)) { pty = RS_TY_U32; val = 64; }
                else if (tl == 5 && !memcmp(tn, "usize", 5)) { pty = RS_TY_U32; val = 64; }
                else if (tl == 2 && !memcmp(tn, "i8", 2)) { pty = RS_TY_U32; val = 8; }
                else if (tl == 3 && !memcmp(tn, "i16", 3)) { pty = RS_TY_U32; val = 16; }
                else if (tl == 3 && !memcmp(tn, "i32", 3)) { pty = RS_TY_U32; val = 32; }
                else if (tl == 3 && !memcmp(tn, "i64", 3)) { pty = RS_TY_U32; val = 64; }
                else if (tl == 5 && !memcmp(tn, "isize", 5)) { pty = RS_TY_U32; val = 64; }
                else if (tl == 4 && !memcmp(tn, "char", 4)) { pty = RS_TY_U32; val = 32; }
                if (pty != RS_TY_INFER) {
                    e->kind = RS_EXPR_INT;
                    e->type = pty;
                    e->struct_id = -1;
                    e->u.int_lit.val = val;
                    e->u.int_lit.suffix = pty;
                    break;
                }
            }
            {
                RsTypeKind pty = rs_parse_type_name(e->u.path.type_name,
                                                    e->u.path.type_len);
                const char *mn = e->u.path.member;
                size_t ml = e->u.path.member_len;
                bool float_const =
                    (ml == 3 && memcmp(mn, "NAN", 3) == 0) ||
                    (ml == 8 && memcmp(mn, "INFINITY", 8) == 0) ||
                    (ml == 12 && memcmp(mn, "NEG_INFINITY", 12) == 0) ||
                    (ml == 7 && memcmp(mn, "EPSILON", 7) == 0) ||
                    (ml == 12 && memcmp(mn, "MIN_POSITIVE", 12) == 0) ||
                    (ml == 12 && memcmp(mn, "MAX_DIGITS10", 12) == 0) ||
                    (ml == 12 && memcmp(mn, "MIN_DIGITS10", 12) == 0) ||
                    (ml == 15 && memcmp(mn, "MIN_10_EXP", 10) == 0);
                if (float_const && (pty == RS_TY_F32 || pty == RS_TY_F64)) {
                    RS_SHIM(RS_SHIM_CHECK_FLOAT_CONSTANTS, e->span);
                    e->kind = RS_EXPR_FLOAT;
                    e->type = pty;
                    e->struct_id = -1;
                    e->u.float_lit.val = 0.0;
                    e->u.float_lit.suffix = pty;
                    break;
                }
            }
            if ((e->u.path.member_len == 3 && memcmp(e->u.path.member, "MIN", 3) == 0) ||
                (e->u.path.member_len == 3 && memcmp(e->u.path.member, "MAX", 3) == 0)) {
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONSTANTS, e->span);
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
                else if (tl == 4 && !memcmp(tn, "char", 4)) { pty = RS_TY_U32; val = is_max ? 0x10FFFF : 0; }
                if (pty != RS_TY_INFER) {
                    e->kind = RS_EXPR_INT;
                    e->type = pty;
                    e->struct_id = -1;
                    e->u.int_lit.val = val;
                    e->u.int_lit.suffix = pty;
                    break;
                }
            }
            if (e->u.path.type_len == 8 &&
                memcmp(e->u.path.type_name, "Ordering", 8) == 0) {
                RS_SHIM(RS_SHIM_CHECK_ORDERING_CONSTANTS, e->span);
                const char *mn = e->u.path.member;
                size_t ml = e->u.path.member_len;
                if ((ml == 7 && memcmp(mn, "Relaxed", 7) == 0) ||
                    (ml == 7 && memcmp(mn, "Acquire", 7) == 0) ||
                    (ml == 7 && memcmp(mn, "Release", 7) == 0) ||
                    (ml == 6 && memcmp(mn, "AcqRel", 6) == 0) ||
                    (ml == 6 && memcmp(mn, "SeqCst", 6) == 0)) {
                    e->kind = RS_EXPR_INT;
                    e->type = RS_TY_I32;
                    e->struct_id = -1;
                    e->u.int_lit.val = 0;
                    e->u.int_lit.suffix = RS_TY_I32;
                    break;
                }
            }
            if (e->u.path.type_len == 4 &&
                memcmp(e->u.path.type_name, "char", 4) == 0 &&
                e->u.path.member_len == 15 &&
                memcmp(e->u.path.member, "UNICODE_VERSION", 15) == 0) {
                RsTypeKind tt[3] = { RS_TY_U8, RS_TY_U8, RS_TY_U8 };
                int tids[3] = { -1, -1, -1 };
                int tid = rs_intern_tuple(ctx->mod, tt, tids, 3);
                RsExpr *te = rs_new_expr(&ctx->mod->arena, RS_EXPR_TUPLE_LIT, e->span);
                te->type = RS_TY_TUPLE;
                te->struct_id = tid;
                int64_t vals[3] = { 18, 0, 0 };
                for (int vi = 0; vi < 3; vi++) {
                    RsExpr *ve = rs_new_expr(&ctx->mod->arena, RS_EXPR_INT, e->span);
                    ve->type = RS_TY_U8;
                    ve->struct_id = -1;
                    ve->u.int_lit.val = vals[vi];
                    ve->u.int_lit.suffix = RS_TY_U8;
                    rs_expr_list_push(&ctx->mod->arena, &te->u.tuple_lit.elems, ve);
                }
                *e = *te;
                break;
            }
            if (e->u.path.member_len == 7 &&
                memcmp(e->u.path.member, "default", 7) == 0) {
                int dsid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                          e->u.path.type_len);
                if (dsid >= 0 && (size_t)dsid < ctx->mod->struct_count) {
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    RsSpan sp = e->span;
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_STRUCT;
                    e->struct_id = dsid;
                    e->span = sp;
                    break;
                }
                int deid = rs_find_enum(ctx->mod, e->u.path.type_name,
                                        e->u.path.type_len);
                if (deid >= 0 && (size_t)deid < ctx->mod->enum_count) {
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    RsSpan sp = e->span;
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_ENUM;
                    e->struct_id = deid;
                    e->span = sp;
                    break;
                }
            }
            if (rs_parse_type_name(e->u.path.type_name, e->u.path.type_len) != RS_TY_INFER ||
                (e->u.path.type_len == 4 &&
                 memcmp(e->u.path.type_name, "char", 4) == 0)) {
                e->type = RS_TY_PTR;
                e->struct_id = -1;
                break;
            }
            int eid = rs_find_enum(ctx->mod, e->u.path.type_name, e->u.path.type_len);
            if (eid < 0) {
                /* Associated const of a known struct that was not recorded
                 * (e.g. a const in a generic impl). Leave an explicit
                 * placeholder so the surrounding expected type can fill it. */
                int msid = rs_find_struct(ctx->mod, e->u.path.type_name,
                                          e->u.path.type_len);
                bool const_like = e->u.path.member_len > 0;
                for (size_t ci = 0; ci < e->u.path.member_len && const_like; ci++) {
                    char ch = e->u.path.member[ci];
                    if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                          ch == '_'))
                        const_like = false;
                }
                if (msid >= 0 && const_like) {
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_INFER;
                    e->struct_id = -1;
                    break;
                }
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown enum '%.*s'",
                                       (int)e->u.path.type_len, e->u.path.type_name);
            }
            if (rs_find_enum_variant(&ctx->mod->enums[eid],
                                     e->u.path.member, e->u.path.member_len) < 0) {
                if (!e->u.path.is_call &&
                    is_option_result_method_value(e->u.path.type_name,
                                                  e->u.path.type_len,
                                                  e->u.path.member,
                                                  e->u.path.member_len)) {
                    /* Associated function used as a value (e.g. Result::ok
                     * passed to Option::map). Represent as an opaque function
                     * value; method adapters handle it generically below. */
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    e->type = RS_TY_PTR;
                    e->struct_id = -1;
                    break;
                }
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
        {
            RsExpr *sj = e->u.match_expr.subject;
            if (sj && sj->type == RS_TY_PTR && sj->struct_id >= 0 &&
                (size_t)sj->struct_id < ctx->mod->ptr_count) {
                const RsPtrDef *mpd = &ctx->mod->ptrs[sj->struct_id];
                if (mpd->elem_type == RS_TY_ENUM || mpd->elem_type == RS_TY_STRUCT) {
                    e->u.match_expr.subject_ref = true;
                    RsExpr *dr = rs_new_expr(&ctx->mod->arena, RS_EXPR_UNARY, sj->span);
                    dr->u.unary.op = RS_UN_DEREF;
                    dr->u.unary.operand = sj;
                    dr->type = mpd->elem_type;
                    dr->struct_id = mpd->elem_struct_id;
                    e->u.match_expr.subject = dr;
                }
            }
        }
        RsTypeKind res_ty = RS_TY_INFER;
        int res_sid = -1;
        RsTypeKind res_ety = RS_TY_INFER;
        int res_esid = -1;
        size_t res_alen = 0, res_ainner = 0;
        bool subject_mut = check_expr_is_mut_place(ctx, e->u.match_expr.subject);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            RsMatchArm *arm = &e->u.match_expr.arms[i];
            size_t saved = ctx->sym_count;
            for (size_t j = 0; j < arm->pat_count; j++) {
                RsMatchPat *pat = &arm->pats[j];
                if (!pat->is_wildcard) {
                    bool pat_done = false;
                    if (pat->lo && pat->lo->kind == RS_EXPR_AT_PATTERN) {
                        check_pattern_value_mut(ctx,
                                                e->u.match_expr.subject->type,
                                                e->u.match_expr.subject->struct_id,
                                                pat->lo, subject_mut);
                        pat_done = true;
                    }
                    if (pat->lo && e->u.match_expr.subject->type != RS_TY_ENUM &&
                        pat->lo->kind == RS_EXPR_PATH &&
                        pat->lo->u.path.type_len > 0) {
                        int peid = rs_find_enum(ctx->mod, pat->lo->u.path.type_name,
                                                pat->lo->u.path.type_len);
                        if (peid >= 0) {
                            check_pattern_value_mut(ctx, RS_TY_ENUM, peid, pat->lo, subject_mut);
                            pat_done = true;
                        }
                    }
                    if (pat->lo && e->u.match_expr.subject->type == RS_TY_ENUM &&
                        e->u.match_expr.subject->struct_id >= 0 &&
                        (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
                        const RsEnumDef *sed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
                        if (pat->lo->kind == RS_EXPR_CALL &&
                            pat->lo->u.call.args.count == 1 &&
                            pat->lo->u.call.args.items[0]->kind == RS_EXPR_VAR) {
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
                                pat->bind_mut = bvar->binding_mut;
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
                    if (pat->lo && pat->lo->kind == RS_EXPR_VAR &&
                        e->u.match_expr.subject->type == RS_TY_ENUM &&
                        e->u.match_expr.subject->struct_id >= 0 &&
                        (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
                        const RsEnumDef *sed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
                        int uvid = rs_find_enum_variant(sed, pat->lo->u.var.name,
                                                        pat->lo->u.var.len);
                        if (uvid >= 0) {
                            pat->lo->kind = RS_EXPR_PATH;
                            pat->lo->u.path.type_name = sed->name;
                            pat->lo->u.path.type_len = sed->name_len;
                            pat->lo->u.path.member = sed->variants[uvid].name;
                            pat->lo->u.path.member_len = sed->variants[uvid].name_len;
                            pat->lo->u.path.is_call = false;
                            pat->lo->type = RS_TY_ENUM;
                            pat->lo->struct_id = e->u.match_expr.subject->struct_id;
                        }
                    }
                    if (pat->lo && pat->lo->kind == RS_EXPR_PATH &&
                        e->u.match_expr.subject->type == RS_TY_ENUM &&
                        e->u.match_expr.subject->struct_id >= 0 &&
                        (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
                        const RsEnumDef *sed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
                        int vid = rs_find_enum_variant(sed, pat->lo->u.path.member,
                                                       pat->lo->u.path.member_len);
                        if (vid >= 0) {
                            pat->lo->u.path.type_name = sed->name;
                            pat->lo->u.path.type_len = sed->name_len;
                            pat->lo->type = RS_TY_ENUM;
                            pat->lo->struct_id = e->u.match_expr.subject->struct_id;
                            const RsEnumVariant *ev = &sed->variants[vid];
                            if (!pat->bind_name) pat_done = true;
                            if (ev->has_payload && ev->payload_type == RS_TY_STRUCT &&
                                ev->payload_struct_id >= 0 &&
                                (size_t)ev->payload_struct_id < ctx->mod->struct_count &&
                                (ev->is_struct_variant || ev->field_count > 1)) {
                                const RsStructDef *psd = &ctx->mod->structs[ev->payload_struct_id];
                                pat->bind_name = NULL;
                                pat->bind_len = 0;
                                if (pat->lo->u.path.is_struct_lit) {
                                    for (size_t fi = 0; fi < pat->lo->u.path.field_count; fi++) {
                                        RsFieldInit *pf = &pat->lo->u.path.fields[fi];
                                        int fid = -1;
                                        for (size_t k = 0; k < psd->field_count; k++) {
                                            if (psd->fields[k].name_len == pf->name_len &&
                                                memcmp(psd->fields[k].name, pf->name, pf->name_len) == 0) {
                                                fid = (int)k;
                                                break;
                                            }
                                        }
                                        if (fid < 0)
                                            cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                                                   "variant '%.*s' has no field '%.*s'",
                                                                   (int)pat->lo->u.path.member_len,
                                                                   pat->lo->u.path.member,
                                                                   (int)pf->name_len, pf->name);
                                        pf->index = (unsigned)fid;
                                        const RsStructField *sf = &psd->fields[fid];
                                        check_pattern_value_mut(ctx, sf->type, sf->struct_id, pf->value, subject_mut);
                                    }
                                } else if (pat->lo->u.path.is_call) {
                                    for (size_t ai = 0; ai < pat->lo->u.path.args.count &&
                                                         ai < psd->field_count; ai++) {
                                        RsExpr *el = pat->lo->u.path.args.items[ai];
                                        const RsStructField *sf = &psd->fields[ai];
                                        check_pattern_value_mut(ctx, sf->type, sf->struct_id, el, subject_mut);
                                    }
                                }
                            } else if (ev->has_payload && pat->lo->u.path.is_call &&
                                       pat->lo->u.path.args.count == 1 &&
                                       pat->lo->u.path.args.items[0]->kind != RS_EXPR_VAR) {
                                check_pattern_value_mut(ctx, ev->payload_type,
                                                        ev->payload_struct_id,
                                                        pat->lo->u.path.args.items[0], subject_mut);
                                pat->bind_name = NULL;
                                pat->bind_len = 0;
                            }
                        }
                    }
                    if (!pat_done && pat->bind_name && pat->lo &&
                        pat->lo->kind == RS_EXPR_PATH) {
                        if (e->u.match_expr.subject->type == RS_TY_ENUM &&
                            e->u.match_expr.subject->struct_id >= 0 &&
                            (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count &&
                            ((pat->lo->u.path.type_len == 6 && !memcmp(pat->lo->u.path.type_name, "Option", 6)) ||
                             (pat->lo->u.path.type_len == 6 && !memcmp(pat->lo->u.path.type_name, "Result", 6)))) {
                            const RsEnumDef *sed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
                            if (rs_find_enum_variant(sed, pat->lo->u.path.member, pat->lo->u.path.member_len) >= 0) {
                                pat->lo->u.path.type_name = sed->name;
                                pat->lo->u.path.type_len = sed->name_len;
                                pat->lo->type = RS_TY_ENUM;
                                pat->lo->struct_id = e->u.match_expr.subject->struct_id;
                            }
                        }
                        int eid = rs_find_enum(ctx->mod, pat->lo->u.path.type_name, pat->lo->u.path.type_len);
                        if (eid < 0 && e->u.match_expr.subject->type != RS_TY_ENUM) {
                            if (!(pat->bind_len == 1 && pat->bind_name[0] == '_'))
                                push_pattern_binding(ctx, pat->bind_name, pat->bind_len,
                                                     subject_mut || pat->bind_mut,
                                                     pat->bind_ref || e->u.match_expr.subject_ref,
                                                     RS_TY_INFER, -1, pat->lo->span);
                            pat_done = true;
                            eid = -2;
                        }
                        if (eid == -2) {
                            /* Already handled as an approximate enum pattern. */
                        } else {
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
                            push_pattern_binding(ctx, pat->bind_name, pat->bind_len,
                                                 subject_mut || pat->bind_mut,
                                                 pat->bind_ref || e->u.match_expr.subject_ref,
                                                 ev->payload_type, ev->payload_struct_id,
                                                 pat->lo->span);
                        }
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_ARRAY_LIT &&
                               (e->u.match_expr.subject->type == RS_TY_ARRAY ||
                                e->u.match_expr.subject->type == RS_TY_SLICE ||
                                (e->u.match_expr.subject->type == RS_TY_PTR &&
                                 e->u.match_expr.subject->struct_id >= 0 &&
                                 (size_t)e->u.match_expr.subject->struct_id < ctx->mod->ptr_count &&
                                 (ctx->mod->ptrs[e->u.match_expr.subject->struct_id].elem_type == RS_TY_ARRAY ||
                                  ctx->mod->ptrs[e->u.match_expr.subject->struct_id].elem_type == RS_TY_SLICE)))) {
                        RsTypeKind sty = e->u.match_expr.subject->type;
                        int ssid = e->u.match_expr.subject->struct_id;
                        if (sty == RS_TY_PTR) {
                            sty = ctx->mod->ptrs[ssid].elem_type;
                            ssid = ctx->mod->ptrs[ssid].elem_struct_id;
                        }
                        RsTypeKind ety = e->u.match_expr.subject->elem_type;
                        int esid = e->u.match_expr.subject->elem_struct_id;
                        if (sty == RS_TY_SLICE && ssid >= 0 &&
                            (size_t)ssid < ctx->mod->slice_count) {
                            const RsSliceDef *sd = &ctx->mod->slices[ssid];
                            ety = sd->elem_type;
                            esid = sd->elem_struct_id;
                        }
                        for (size_t k = 0; k < pat->lo->u.array_lit.elems.count; k++) {
                            RsExpr *el = pat->lo->u.array_lit.elems.items[k];
                            if (el->kind == RS_EXPR_VAR) {
                                if (!(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                                    push_sym(ctx, el->u.var.name, el->u.var.len, subject_mut,
                                             ety, esid, el->span);
                                }
                            } else {
                                check_expr(ctx, el);
                            }
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_TUPLE_LIT &&
                               e->u.match_expr.subject->type == RS_TY_TUPLE &&
                               e->u.match_expr.subject->struct_id >= 0 &&
                               (size_t)e->u.match_expr.subject->struct_id < ctx->mod->tuple_count) {
                        const RsTupleDef *td = &ctx->mod->tuples[e->u.match_expr.subject->struct_id];
                        for (size_t k = 0; k < pat->lo->u.tuple_lit.elems.count && k < td->count; k++) {
                            RsExpr *el = pat->lo->u.tuple_lit.elems.items[k];
                            check_pattern_value_mut(ctx, td->types[k], td->struct_ids[k], el, subject_mut);
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_TUPLE_LIT) {
                        for (size_t k = 0; k < pat->lo->u.tuple_lit.elems.count; k++)
                            check_pattern_value_mut(ctx, RS_TY_INFER, -1,
                                                    pat->lo->u.tuple_lit.elems.items[k], subject_mut);
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_STRUCT_LIT &&
                               e->u.match_expr.subject->type == RS_TY_STRUCT &&
                               e->u.match_expr.subject->struct_id >= 0 &&
                               (size_t)e->u.match_expr.subject->struct_id < ctx->mod->struct_count) {
                        int psid = e->u.match_expr.subject->struct_id;
                        const RsStructDef *psd = &ctx->mod->structs[psid];
                        for (size_t fi = 0; fi < pat->lo->u.struct_lit.field_count; fi++) {
                            RsFieldInit *pf = &pat->lo->u.struct_lit.fields[fi];
                            int fid = find_field(ctx->mod, psid, pf->name, pf->name_len);
                            if (fid < 0)
                                cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                                       "struct '%.*s' has no field '%.*s'",
                                                       (int)psd->name_len, psd->name,
                                                       (int)pf->name_len, pf->name);
                            pf->index = (unsigned)fid;
                            const RsStructField *sf = &psd->fields[fid];
                            check_pattern_value_mut(ctx, sf->type, sf->struct_id, pf->value, subject_mut);
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_VAR) {
                        if (!(pat->lo->u.var.len == 1 &&
                              pat->lo->u.var.name[0] == '_')) {
                            push_pattern_binding(ctx, pat->lo->u.var.name,
                                                 pat->lo->u.var.len,
                                                 subject_mut || pat->lo->binding_mut,
                                                 pat->lo->binding_ref || e->u.match_expr.subject_ref,
                                                 e->u.match_expr.subject->type,
                                                 e->u.match_expr.subject->struct_id,
                                                 pat->lo->span);
                        }
                    } else if (!pat_done) {
                        /* Subject type may be approximated (e.g. generic return
                         * types). Still bind variables nested in constructor
                         * patterns instead of evaluating them as expressions. */
                        if (pat->lo && (pat->lo->kind == RS_EXPR_PATH ||
                                        pat->lo->kind == RS_EXPR_CALL ||
                                        pat->lo->kind == RS_EXPR_STRUCT_LIT ||
                                        pat->lo->kind == RS_EXPR_BORROW))
                            RS_SHIM(RS_SHIM_CHECK_PATTERN_BINDING_FALLBACK, pat->lo->span);
                        if (pat->lo && (pat->lo->kind == RS_EXPR_PATH ||
                                        pat->lo->kind == RS_EXPR_CALL ||
                                        pat->lo->kind == RS_EXPR_STRUCT_LIT ||
                                        pat->lo->kind == RS_EXPR_BORROW))
                            check_pattern_value_mut(ctx,
                                                    e->u.match_expr.subject->type,
                                                    e->u.match_expr.subject->struct_id,
                                                    pat->lo, subject_mut);
                        else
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
                res_ety = arm->body->elem_type;
                res_esid = arm->body->elem_struct_id;
                res_alen = arm->body->array_len;
                res_ainner = arm->body->array_inner_len;
            }
        }
        if (e->u.match_expr.subject->type == RS_TY_ENUM &&
            e->u.match_expr.subject->struct_id >= 0 &&
            (size_t)e->u.match_expr.subject->struct_id < ctx->mod->enum_count) {
            const RsEnumDef *ed = &ctx->mod->enums[e->u.match_expr.subject->struct_id];
            bool has_wild = false;
            bool saw_foreign_path = false;
            bool covered[64];
            memset(covered, 0, sizeof(covered));
            for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
                const RsMatchArm *arm = &e->u.match_expr.arms[i];
                if (arm->guard) continue;
                for (size_t j = 0; j < arm->pat_count; j++) {
                    const RsMatchPat *pat = &arm->pats[j];
                    if (pat->is_wildcard ||
                        (pat->lo && pat->lo->kind == RS_EXPR_VAR)) {
                        has_wild = true;
                        break;
                    }
                    if (pat->lo && pat->lo->kind == RS_EXPR_PATH) {
                        int vid = rs_find_enum_variant(ed, pat->lo->u.path.member,
                                                       pat->lo->u.path.member_len);
                        if (vid >= 0 && vid < 64) covered[vid] = true;
                        else if (pat->lo->u.path.type_len > 0 &&
                                 !(pat->lo->u.path.type_len == ed->name_len &&
                                   memcmp(pat->lo->u.path.type_name, ed->name,
                                          ed->name_len) == 0))
                            saw_foreign_path = true;
                    }
                }
                if (has_wild) break;
            }
            if (!has_wild && saw_foreign_path)
                RS_SHIM(RS_SHIM_CHECK_MATCH_EXHAUSTIVENESS_SKIP, e->span);
            if (!has_wild && !saw_foreign_path) {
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
        if (res_ty == RS_TY_TUPLE && res_sid >= 0 &&
            (size_t)res_sid < ctx->mod->tuple_count) {
            RsTupleDef td = ctx->mod->tuples[res_sid];
            bool changed = false;
            for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {
                const RsExpr *body = e->u.match_expr.arms[ai].body;
                if (!body || body->type != RS_TY_TUPLE || body->struct_id < 0 ||
                    (size_t)body->struct_id >= ctx->mod->tuple_count)
                    continue;
                const RsTupleDef *ot = &ctx->mod->tuples[body->struct_id];
                if (ot->count != td.count) continue;
                for (size_t k = 0; k < td.count; k++) {
                    bool take = false;
                    if (rs_type_is_unresolved(td.types[k]) &&
                        !rs_type_is_unresolved(ot->types[k])) {
                        take = true;
                    } else if (td.types[k] == ot->types[k] &&
                               type_meta_has_unresolved(ctx->mod, td.types[k],
                                                        td.struct_ids[k], 0) &&
                               !type_meta_has_unresolved(ctx->mod, ot->types[k],
                                                         ot->struct_ids[k], 0)) {
                        take = true;
                    }
                    if (take) {
                        td.types[k] = ot->types[k];
                        td.struct_ids[k] = ot->struct_ids[k];
                        td.elem_types[k] = ot->elem_types[k];
                        td.elem_struct_ids[k] = ot->elem_struct_ids[k];
                        td.array_lens[k] = ot->array_lens[k];
                        td.array_inner_lens[k] = ot->array_inner_lens[k];
                        changed = true;
                    }
                }
            }
            if (changed)
                res_sid = rs_intern_tuple_ex(ctx->mod, td.types, td.struct_ids,
                                             td.elem_types, td.elem_struct_ids,
                                             td.array_lens, td.array_inner_lens,
                                             td.count);
            for (size_t ai = 0; ai < e->u.match_expr.arm_count; ai++) {
                RsExpr *body = e->u.match_expr.arms[ai].body;
                if (body && body->type == RS_TY_TUPLE)
                    contextualize_expr(ctx->mod, body, RS_TY_TUPLE, res_sid);
            }
        }
        e->type = res_ty == RS_TY_INFER ? RS_TY_VOID : res_ty;
        e->struct_id = res_sid;
        e->elem_type = res_ety;
        e->elem_struct_id = res_esid;
        e->array_len = res_alen;
        e->array_inner_len = res_ainner;
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        check_expr(ctx, e->u.method_call.receiver);
        RsExpr *mrecv = e->u.method_call.receiver;
        if (e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "debug_set", 9) == 0) ||
             (e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "debug_tuple", 11) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "debug_list", 10) == 0) ||
             (e->u.method_call.name_len == 12 &&
              memcmp(e->u.method_call.name, "debug_struct", 12) == 0) ||
             (e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "debug_map", 9) == 0))) {
            e->type = mrecv->type;
            e->struct_id = mrecv->struct_id;
            e->elem_type = mrecv->elem_type;
            e->elem_struct_id = mrecv->elem_struct_id;
            break;
        }
        if (e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 5 &&
              memcmp(e->u.method_call.name, "entry", 5) == 0) ||
             (e->u.method_call.name_len == 7 &&
              memcmp(e->u.method_call.name, "entries", 7) == 0))) {
            bool map_container_recv = false;
            if (mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
                (size_t)mrecv->struct_id < ctx->mod->struct_count) {
                const RsStructDef *esd = &ctx->mod->structs[mrecv->struct_id];
                map_container_recv =
                    type_name_starts_with_ident(esd->name, esd->name_len, "HashMap") ||
                    type_name_starts_with_ident(esd->name, esd->name_len, "BTreeMap");
            }
            if (!map_container_recv) {
                check_expr(ctx, e->u.method_call.args.items[0]);
                e->type = mrecv->type;
                e->struct_id = mrecv->struct_id;
                e->elem_type = mrecv->elem_type;
                e->elem_struct_id = mrecv->elem_struct_id;
                break;
            }
        }
        if (e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 6 &&
            memcmp(e->u.method_call.name, "finish", 6) == 0 &&
            ctx->fn && !rs_type_is_unresolved(ctx->fn->ret_type)) {
            e->type = ctx->fn->ret_type;
            e->struct_id = ctx->fn->ret_struct_id;
            break;
        }
        if (mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            !find_receiver_method(ctx, mrecv, e->u.method_call.name,
                                  e->u.method_call.name_len) &&
            ((e->u.method_call.name_len == 4 &&
              memcmp(e->u.method_call.name, "next", 4) == 0) ||
             (e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "next_back", 9) == 0))) {
            const RsStructDef *osd = &ctx->mod->structs[mrecv->struct_id];
            if (osd->template_arg_count >= 2 &&
                (type_name_has_prefix_ident(osd->name, osd->name_len, "Drain") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "IntoIter") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "Iter") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "IterMut") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "Keys") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "Values") ||
                 type_name_has_prefix_ident(osd->name, osd->name_len, "ValuesMut"))) {
                RsTypeKind ot = RS_TY_TUPLE;
                int osid = -1;
                bool only_key = type_name_starts_with_ident(osd->name, osd->name_len, "Keys");
                bool only_val = type_name_starts_with_ident(osd->name, osd->name_len, "Values") ||
                                type_name_starts_with_ident(osd->name, osd->name_len, "ValuesMut");
                bool iter_ref = type_name_starts_with_ident(osd->name, osd->name_len, "Iter") ||
                                type_name_starts_with_ident(osd->name, osd->name_len, "IterMut");
                bool iter_mut = type_name_starts_with_ident(osd->name, osd->name_len, "IterMut") ||
                                type_name_starts_with_ident(osd->name, osd->name_len, "ValuesMut");
                RsTypeKind val_ty = osd->template_args[1];
                int val_sid = osd->template_arg_sids[1];
                if (iter_ref || only_val) {
                    int pid = rs_intern_ptr(ctx->mod, val_ty, val_sid, iter_mut);
                    val_ty = RS_TY_PTR;
                    val_sid = pid;
                }
                if (only_key) {
                    ot = osd->template_args[0];
                    osid = osd->template_arg_sids[0];
                } else if (only_val) {
                    ot = val_ty;
                    osid = val_sid;
                } else {
                    RsTypeKind tt[2] = { osd->template_args[0], val_ty };
                    int ts[2] = { osd->template_arg_sids[0], val_sid };
                    osid = rs_intern_tuple(ctx->mod, tt, ts, 2);
                    ot = RS_TY_TUPLE;
                }
                int oeid = find_or_intern_option_enum(ctx->mod, ot, osid);
                e->type = RS_TY_ENUM;
                e->struct_id = oeid;
                break;
            }
        }
        if (mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *osd = &ctx->mod->structs[mrecv->struct_id];
            const char *om = e->u.method_call.name;
            size_t oml = e->u.method_call.name_len;
            size_t oac = e->u.method_call.args.count;
            bool oe_get = oac == 0 &&
                          ((oml == 3 && memcmp(om, "get", 3) == 0) ||
                           (oml == 7 && memcmp(om, "get_mut", 7) == 0) ||
                           (oml == 8 && memcmp(om, "into_mut", 8) == 0));
            bool oe_remove_entry = oac == 0 && oml == 12 &&
                                   memcmp(om, "remove_entry", 12) == 0;
            bool oe_remove = oac == 0 && oml == 6 &&
                             memcmp(om, "remove", 6) == 0;
            bool oe_key = oac == 0 && oml == 3 && memcmp(om, "key", 3) == 0;
            bool ve_insert = oac == 1 && oml == 6 &&
                             memcmp(om, "insert", 6) == 0;
            if (ve_insert && osd->template_arg_count >= 2 &&
                type_name_has_prefix_ident(osd->name, osd->name_len,
                                           "VacantEntry")) {
                RsTypeKind vt = osd->template_args[1];
                int vsid = osd->template_arg_sids[1];
                contextualize_expr(ctx->mod, e->u.method_call.args.items[0],
                                   vt, vsid);
                check_expr(ctx, e->u.method_call.args.items[0]);
                int pid = rs_intern_ptr(ctx->mod, vt, vsid, true);
                e->type = RS_TY_PTR;
                e->struct_id = pid;
                e->elem_type = vt;
                e->elem_struct_id = vsid;
                break;
            }
            if (oe_get || oe_remove_entry || oe_remove || oe_key) {
                if (osd->template_arg_count >= 2 &&
                    type_name_has_prefix_ident(osd->name, osd->name_len,
                                               "OccupiedEntry")) {
                    RsTypeKind kt = osd->template_args[0];
                    int ksid = osd->template_arg_sids[0];
                    RsTypeKind vt = osd->template_args[1];
                    int vsid = osd->template_arg_sids[1];
                    e->u.method_call.recv_is_ref = oe_get || oe_key;
                    if (oe_get) {
                        bool is_mut = oml != 3;
                        int pid = rs_intern_ptr(ctx->mod, vt, vsid, is_mut);
                        e->type = RS_TY_PTR;
                        e->struct_id = pid;
                        e->elem_type = vt;
                        e->elem_struct_id = vsid;
                    } else if (oe_remove_entry) {
                        RsTypeKind tt[2] = { kt, vt };
                        int ts[2] = { ksid, vsid };
                        e->type = RS_TY_TUPLE;
                        e->struct_id = rs_intern_tuple(ctx->mod, tt, ts, 2);
                    } else if (oe_remove) {
                        e->type = vt;
                        e->struct_id = vsid;
                    } else {
                        int pid = rs_intern_ptr(ctx->mod, kt, ksid, false);
                        e->type = RS_TY_PTR;
                        e->struct_id = pid;
                        e->elem_type = kt;
                        e->elem_struct_id = ksid;
                    }
                    break;
                }
            }
            if (oe_key && osd->template_arg_count >= 2 &&
                type_name_has_prefix_ident(osd->name, osd->name_len,
                                           "VacantEntry")) {
                RsTypeKind kt = osd->template_args[0];
                int ksid = osd->template_arg_sids[0];
                int pid = rs_intern_ptr(ctx->mod, kt, ksid, false);
                e->u.method_call.recv_is_ref = true;
                e->type = RS_TY_PTR;
                e->struct_id = pid;
                e->elem_type = kt;
                e->elem_struct_id = ksid;
                break;
            }
        }
        if (e->u.method_call.args.count == 0) {
            const char *pmn = e->u.method_call.name;
            size_t pml = e->u.method_call.name_len;
            if (pml == 4 && memcmp(pmn, "into", 4) == 0) {
                if (rs_type_is_unresolved(e->type) ||
                    e->type == RS_TY_INFER || e->type == RS_TY_VOID) {
                    RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                    e->type = rs_type_unknown(ctx->mod, e->span,
                                              RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS,
                                              "conversion result type unknown");
                    e->struct_id = -1;
                }
                break;
            }
            if (pml == 7 && memcmp(pmn, "upgrade", 7) == 0) {
                RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                e->u.method_call.recv_is_ref = true;
                int oeid = iter_placeholder_option(ctx->mod);
                e->type = RS_TY_ENUM;
                e->struct_id = oeid;
                break;
            }
            bool has_real_projection_method =
                find_receiver_method(ctx, mrecv, pmn, pml) != NULL;
            if (!has_real_projection_method &&
                !(mrecv->type == RS_TY_ENUM && pml == 6 &&
                  (memcmp(pmn, "as_mut", 6) == 0 ||
                   memcmp(pmn, "as_ref", 6) == 0)) &&
                ((pml == 6 && memcmp(pmn, "as_mut", 6) == 0) ||
                (pml == 6 && memcmp(pmn, "as_ref", 6) == 0) ||
                (pml == 10 && memcmp(pmn, "as_pin_mut", 10) == 0) ||
                (pml == 10 && memcmp(pmn, "as_pin_ref", 10) == 0) ||
                (pml == 7 && memcmp(pmn, "get_mut", 7) == 0) ||
                (pml == 7 && memcmp(pmn, "get_ref", 7) == 0))) {
                if (pml == 6 && memcmp(pmn, "as_mut", 6) == 0 &&
                    mrecv->type == RS_TY_ENUM &&
                    mrecv->struct_id >= 0 &&
                    (size_t)mrecv->struct_id < ctx->mod->enum_count) {
                    const RsEnumDef *oed = &ctx->mod->enums[mrecv->struct_id];
                    int sv = rs_find_enum_variant(oed, "Some", 4);
                    int ov = rs_find_enum_variant(oed, "Ok", 2);
                    if (sv >= 0 && ov < 0) {
                        int pid = rs_intern_ptr(ctx->mod,
                                                oed->variants[sv].payload_type,
                                                oed->variants[sv].payload_struct_id,
                                                true);
                        int oeid = find_or_intern_option_ptr_enum(ctx->mod, pid,
                                                                  true);
                        RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                        e->u.method_call.recv_is_ref = true;
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        break;
                    }
                }
                if (pml == 7 && memcmp(pmn, "get_mut", 7) == 0 &&
                    mrecv->type == RS_TY_PTR && mrecv->struct_id >= 0 &&
                    (size_t)mrecv->struct_id < ctx->mod->ptr_count) {
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                    int ppid = rs_intern_ptr(ctx->mod, RS_TY_PTR, mrecv->struct_id, true);
                    e->type = RS_TY_PTR;
                    e->struct_id = ppid;
                    e->elem_type = RS_TY_PTR;
                    e->elem_struct_id = mrecv->struct_id;
                    break;
                }
                if ((pml == 6 && (memcmp(pmn, "as_ref", 6) == 0 ||
                                  memcmp(pmn, "as_mut", 6) == 0))) {
                    RsTypeKind crt = mrecv->type;
                    int crsid = mrecv->struct_id;
                    if (crt == RS_TY_PTR && crsid >= 0 &&
                        (size_t)crsid < ctx->mod->ptr_count) {
                        crt = ctx->mod->ptrs[crsid].elem_type;
                        crsid = ctx->mod->ptrs[crsid].elem_struct_id;
                    }
                    if (crt == RS_TY_STRUCT && crsid >= 0 &&
                        (size_t)crsid < ctx->mod->struct_count) {
                        const RsStructDef *csd = &ctx->mod->structs[crsid];
                        bool cont =
                            type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                            type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque");
                        if (cont && csd->template_arg_count >= 1 &&
                            !rs_type_is_unresolved(csd->template_args[0])) {
                            RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                            RsTypeKind cety = csd->template_args[0];
                            int cesid = csd->template_arg_sids[0];
                            bool is_mut = memcmp(pmn, "as_mut", 6) == 0;
                            e->u.method_call.recv_is_ref = true;
                            e->type = RS_TY_SLICE;
                            e->elem_type = cety;
                            e->elem_struct_id = cesid;
                            e->struct_id = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                            break;
                        }
                    }
                }
                RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                e->u.method_call.recv_is_ref = true;
                if (rs_type_is_unresolved(mrecv->type)) {
                    e->type = mrecv->type;
                    e->struct_id = -1;
                    e->elem_type = mrecv->type;
                    e->elem_struct_id = -1;
                } else {
                    e->type = mrecv->type;
                    e->struct_id = mrecv->struct_id;
                    e->elem_type = mrecv->elem_type;
                    e->elem_struct_id = mrecv->elem_struct_id;
                    e->array_len = mrecv->array_len;
                }
                break;
            }
        }
        if (mrecv->type == RS_TY_ENUM && mrecv->struct_id >= 0 &&
            e->u.method_call.args.count >= 1 &&
            ((e->u.method_call.name_len == 2 && memcmp(e->u.method_call.name, "or", 2) == 0) ||
             (e->u.method_call.name_len == 3 && memcmp(e->u.method_call.name, "and", 3) == 0))) {
            contextualize_expr(ctx->mod, e->u.method_call.args.items[0],
                               mrecv->type, mrecv->struct_id);
        }
        if (e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 7 &&
              memcmp(e->u.method_call.name, "sort_by", 7) == 0) ||
             (e->u.method_call.name_len == 16 &&
              memcmp(e->u.method_call.name, "sort_unstable_by", 16) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "sort_by_key", 10) == 0) ||
             (e->u.method_call.name_len == 19 &&
              memcmp(e->u.method_call.name, "sort_unstable_by_key", 19) == 0))) {
            RsTypeKind rt = mrecv->type;
            int rsid = mrecv->struct_id;
            if (rt == RS_TY_PTR && rsid >= 0 &&
                (size_t)rsid < ctx->mod->ptr_count) {
                rt = ctx->mod->ptrs[rsid].elem_type;
                rsid = ctx->mod->ptrs[rsid].elem_struct_id;
            }
            RsTypeKind ety = RS_TY_INFER;
            int esid = -1;
            if (rt == RS_TY_SLICE && rsid >= 0 &&
                (size_t)rsid < ctx->mod->slice_count) {
                ety = ctx->mod->slices[rsid].elem_type;
                esid = ctx->mod->slices[rsid].elem_struct_id;
            } else if (rt == RS_TY_ARRAY) {
                ety = mrecv->elem_type;
                esid = mrecv->elem_struct_id;
            } else if (rt == RS_TY_STRUCT && rsid >= 0 &&
                       (size_t)rsid < ctx->mod->struct_count &&
                       ctx->mod->structs[rsid].template_arg_count >= 1) {
                ety = ctx->mod->structs[rsid].template_args[0];
                esid = ctx->mod->structs[rsid].template_arg_sids[0];
            }
            if (!rs_type_is_unresolved(ety)) {
                const RsFn *cf = iter_closure(ctx->mod,
                                              e->u.method_call.args.items[0]);
                if (cf) {
                    RsFn *mcf = (RsFn *)cf;
                    size_t call_arity = mcf->param_count >= mcf->closure_cap_count
                                            ? mcf->param_count - mcf->closure_cap_count : 0;
                    for (size_t pi = 0; pi < call_arity; pi++) {
                        if (rs_type_is_unresolved(mcf->params[pi].type) ||
                            mcf->params[pi].type == RS_TY_UNKNOWN) {
                            mcf->params[pi].type = ety;
                            mcf->params[pi].struct_id = esid;
                        }
                    }
                    mcf->from_generic_template = false;
                }
                check_expr(ctx, e->u.method_call.args.items[0]);
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
        }
        bool scan_bare_none = e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "scan", 4) == 0 &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.args.items[0]->kind == RS_EXPR_VAR &&
            e->u.method_call.args.items[0]->u.var.len == 4 &&
            memcmp(e->u.method_call.args.items[0]->u.var.name, "None", 4) == 0;
        /* Contextualize enum-variant arguments (e.g. Some(cx)) against the
         * method signature before checking expressions. */
        {
            RsTypeKind rt = mrecv->type;
            int rsid = mrecv->struct_id;
            if (rt == RS_TY_PTR && rsid >= 0 &&
                (size_t)rsid < ctx->mod->ptr_count) {
                const RsPtrDef *pd = &ctx->mod->ptrs[rsid];
                if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_ENUM) {
                    rt = pd->elem_type;
                    rsid = pd->elem_struct_id;
                }
            }
            const char *ctn = NULL;
            size_t ctl = 0;
            if (rt == RS_TY_STRUCT && rsid >= 0 &&
                (size_t)rsid < ctx->mod->struct_count) {
                ctn = ctx->mod->structs[rsid].name;
                ctl = ctx->mod->structs[rsid].name_len;
            } else if (rt == RS_TY_ENUM && rsid >= 0 &&
                       (size_t)rsid < ctx->mod->enum_count) {
                ctn = ctx->mod->enums[rsid].name;
                ctl = ctx->mod->enums[rsid].name_len;
            }
            if (ctn && ctl < 160) {
                char cm[320];
                size_t ml = e->u.method_call.name_len < 120 ? e->u.method_call.name_len : 120;
                memcpy(cm, ctn, ctl);
                cm[ctl] = '_';
                cm[ctl + 1] = '_';
                memcpy(cm + ctl + 2, e->u.method_call.name, ml);
                const RsFn *cfn = find_fn(ctx->mod, cm, ctl + 2 + ml);
                if (cfn && e->u.method_call.args.count + 1 <= cfn->param_count) {
                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++) {
                        const RsParam *p = &cfn->params[ai + 1];
                        contextualize_arg(ctx, e->u.method_call.args.items[ai],
                                          p->type, p->struct_id);
                    }
                }
            }
        }
        if (e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "is_some_and", 11) == 0) ||
             (e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "is_ok_and", 9) == 0)) &&
            mrecv->type == RS_TY_ENUM && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->enum_count) {
            const RsEnumDef *ced = &ctx->mod->enums[mrecv->struct_id];
            const char *vname = e->u.method_call.name_len == 11 ? "Some" : "Ok";
            size_t vlen = e->u.method_call.name_len == 11 ? 4 : 2;
            int vid = rs_find_enum_variant(ced, vname, vlen);
            const RsFn *cf = iter_closure(ctx->mod, e->u.method_call.args.items[0]);
            if (vid >= 0 && cf && cf->param_count > cf->closure_cap_count) {
                patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                        ced->variants[vid].payload_type,
                                        ced->variants[vid].payload_struct_id);
            }
        }
        if (mrecv->type == RS_TY_ENUM && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->enum_count &&
            e->u.method_call.args.count >= 1) {
            const RsEnumDef *ced = &ctx->mod->enums[mrecv->struct_id];
            int some_v = rs_find_enum_variant(ced, "Some", 4);
            int ok_v = rs_find_enum_variant(ced, "Ok", 2);
            int pv = some_v >= 0 ? some_v : ok_v;
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            size_t argi = (ml == 6 && memcmp(mn, "map_or", 6) == 0) ? 1 : 0;
            int err_v = rs_find_enum_variant(ced, "Err", 3);
            bool takes_payload_arg =
                (ml == 3 && memcmp(mn, "map", 3) == 0) ||
                (ml == 8 && memcmp(mn, "and_then", 8) == 0) ||
                (ml == 6 && memcmp(mn, "filter", 6) == 0) ||
                (ml == 6 && memcmp(mn, "map_or", 6) == 0) ||
                (ml == 11 && memcmp(mn, "is_some_and", 11) == 0) ||
                (ml == 9 && memcmp(mn, "is_ok_and", 9) == 0);
            bool takes_err_arg =
                ok_v >= 0 && some_v < 0 && err_v >= 0 &&
                ((ml == 14 && memcmp(mn, "unwrap_or_else", 14) == 0) ||
                 (ml == 7 && memcmp(mn, "or_else", 7) == 0));
            int closure_variant = takes_payload_arg ? pv
                                 : takes_err_arg ? err_v : -1;
            if (closure_variant >= 0 && argi < e->u.method_call.args.count) {
                const RsFn *cf = iter_closure(ctx->mod,
                                              e->u.method_call.args.items[argi]);
                if (cf && cf->param_count > cf->closure_cap_count) {
                    patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                        ced->variants[closure_variant].payload_type,
                        ced->variants[closure_variant].payload_struct_id);
                }
            }
        }
        if ((mrecv->type == RS_TY_SLICE || mrecv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count >= 1) {
            RsTypeKind ety = RS_TY_INFER;
            int esid = -1;
            if (mrecv->type == RS_TY_SLICE && mrecv->struct_id >= 0 &&
                (size_t)mrecv->struct_id < ctx->mod->slice_count) {
                ety = ctx->mod->slices[mrecv->struct_id].elem_type;
                esid = ctx->mod->slices[mrecv->struct_id].elem_struct_id;
            } else if (mrecv->type == RS_TY_ARRAY) {
                ety = mrecv->elem_type;
                esid = mrecv->elem_struct_id;
            }
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            bool takes_item = (ml == 9 && memcmp(mn, "rposition", 9) == 0) ||
                (ml == 8 && memcmp(mn, "position", 8) == 0) ||
                (ml == 3 && memcmp(mn, "any", 3) == 0) ||
                (ml == 3 && memcmp(mn, "all", 3) == 0) ||
                (ml == 8 && memcmp(mn, "for_each", 8) == 0) ||
                (ml == 4 && memcmp(mn, "find", 4) == 0) ||
                (ml == 6 && memcmp(mn, "filter", 6) == 0) ||
                (ml == 3 && memcmp(mn, "map", 3) == 0) ||
                (ml == 6 && memcmp(mn, "retain", 6) == 0) ||
                (ml == 10 && memcmp(mn, "retain_mut", 10) == 0);
            if (takes_item && !rs_type_is_unresolved(ety)) {
                const RsFn *cf = iter_closure(ctx->mod,
                                              e->u.method_call.args.items[0]);

                if (cf && cf->param_count > cf->closure_cap_count) {
                    patch_closure_item_type(ctx->mod, (RsFn *)cf, 0, ety, esid);
                }
            }
        }
        if (e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 6 &&
              memcmp(e->u.method_call.name, "retain", 6) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "retain_mut", 10) == 0))) {
            RsTypeKind crecv_ty = mrecv->type;
            int crecv_sid = mrecv->struct_id;
            if (crecv_ty == RS_TY_PTR && crecv_sid >= 0 &&
                (size_t)crecv_sid < ctx->mod->ptr_count) {
                crecv_ty = ctx->mod->ptrs[crecv_sid].elem_type;
                crecv_sid = ctx->mod->ptrs[crecv_sid].elem_struct_id;
            }
            if (crecv_ty == RS_TY_STRUCT && crecv_sid >= 0 &&
                (size_t)crecv_sid < ctx->mod->struct_count) {
                const RsStructDef *csd = &ctx->mod->structs[crecv_sid];
                bool is_seq =
                    type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                    type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque");
                if (is_seq && csd->template_arg_count >= 1 &&
                    !rs_type_is_unresolved(csd->template_args[0])) {
                    const RsFn *cf = iter_closure(ctx->mod,
                                                  e->u.method_call.args.items[0]);
                    if (cf && cf->param_count > cf->closure_cap_count) {
                        bool is_mut = (e->u.method_call.name_len == 10);
                        int pid = rs_intern_ptr(ctx->mod, csd->template_args[0],
                                                csd->template_arg_sids[0], is_mut);
                        patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                                RS_TY_PTR, pid);
                    }
                }
            }
        }
        if (e->u.method_call.args.count >= 1) {
            RsTypeKind srecv_ty = mrecv->type;
            int srecv_sid = mrecv->struct_id;
            if (srecv_ty == RS_TY_PTR && srecv_sid >= 0 &&
                (size_t)srecv_sid < ctx->mod->ptr_count) {
                srecv_ty = ctx->mod->ptrs[srecv_sid].elem_type;
                srecv_sid = ctx->mod->ptrs[srecv_sid].elem_struct_id;
            }
            if (srecv_ty == RS_TY_STRUCT && srecv_sid >= 0 &&
                (size_t)srecv_sid < ctx->mod->struct_count) {
                const RsStructDef *rsd = &ctx->mod->structs[srecv_sid];
                RsTypeKind ity = RS_TY_INFER;
                int isid = -1;
                bool found_item = rs_lookup_impl_assoc_type_trait(rsd->name, rsd->name_len,
                                                                  "Iterator", 8,
                                                                  "Item", 4, &ity, &isid);
                if (found_item && !rs_type_is_unresolved(ity)) {
                    const char *mn = e->u.method_call.name;
                    size_t ml = e->u.method_call.name_len;
                    bool takes_item =
                        (ml == 9 && memcmp(mn, "rposition", 9) == 0) ||
                        (ml == 8 && memcmp(mn, "position", 8) == 0) ||
                        (ml == 3 && memcmp(mn, "any", 3) == 0) ||
                        (ml == 3 && memcmp(mn, "all", 3) == 0) ||
                        (ml == 8 && memcmp(mn, "for_each", 8) == 0) ||
                        (ml == 4 && memcmp(mn, "find", 4) == 0) ||
                        (ml == 6 && memcmp(mn, "filter", 6) == 0) ||
                        (ml == 3 && memcmp(mn, "map", 3) == 0) ||
                        (ml == 10 && memcmp(mn, "filter_map", 10) == 0);
                    if (takes_item) {
                        const RsFn *cf = iter_closure(ctx->mod,
                                                      e->u.method_call.args.items[0]);
                        if (cf && cf->param_count > cf->closure_cap_count) {
                            patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                                    ity, isid);
                        }
                    }
                }
            }
        }
        if ((mrecv->type == RS_TY_SLICE || mrecv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "rfold", 5) == 0) {
            const RsFn *cf = iter_closure(ctx->mod,
                                          e->u.method_call.args.items[1]);
            if (cf && cf->ret_type == RS_TY_TUPLE && cf->ret_struct_id >= 0 &&
                (size_t)cf->ret_struct_id < ctx->mod->tuple_count) {
                const RsTupleDef *rtd = &ctx->mod->tuples[cf->ret_struct_id];
                contextualize_expr(ctx->mod, e->u.method_call.args.items[0],
                                   cf->ret_type, cf->ret_struct_id);
                size_t call_arity = cf->param_count >= cf->closure_cap_count
                                        ? cf->param_count - cf->closure_cap_count : 0;
                if (call_arity >= 1 && call_arity - 1 <= rtd->count) {
                    RsFn *mcf = (RsFn *)cf;
                    for (size_t pi = 0; pi + 1 < call_arity && pi < rtd->count; pi++) {
                        mcf->params[pi].type = rtd->types[pi];
                        mcf->params[pi].struct_id = rtd->struct_ids[pi];
                    }
                    RsTypeKind ity = mrecv->type == RS_TY_SLICE
                        ? (mrecv->struct_id >= 0 &&
                           (size_t)mrecv->struct_id < ctx->mod->slice_count
                               ? ctx->mod->slices[mrecv->struct_id].elem_type
                               : mrecv->elem_type)
                        : mrecv->elem_type;
                    int isid = mrecv->type == RS_TY_SLICE
                        ? (mrecv->struct_id >= 0 &&
                           (size_t)mrecv->struct_id < ctx->mod->slice_count
                               ? ctx->mod->slices[mrecv->struct_id].elem_struct_id
                               : mrecv->elem_struct_id)
                        : mrecv->elem_struct_id;
                    if (call_arity >= 1) {
                        mcf->params[call_arity - 1].type = RS_TY_U32;
                        mcf->params[call_arity - 1].struct_id = -1;
                        (void)ity; (void)isid;
                    }
                }
            }
        }
        if ((mrecv->type == RS_TY_SLICE || mrecv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 16 &&
            memcmp(e->u.method_call.name, "binary_search_by", 16) == 0) {
            RsTypeKind ety = mrecv->elem_type;
            int esid = mrecv->elem_struct_id;
            if (mrecv->type == RS_TY_SLICE && mrecv->struct_id >= 0 &&
                (size_t)mrecv->struct_id < ctx->mod->slice_count) {
                ety = ctx->mod->slices[mrecv->struct_id].elem_type;
                esid = ctx->mod->slices[mrecv->struct_id].elem_struct_id;
            }
            const RsFn *cf = iter_closure(ctx->mod,
                                          e->u.method_call.args.items[0]);
            if (cf && cf->param_count > cf->closure_cap_count) {
                patch_closure_item_type(ctx->mod, (RsFn *)cf, 0, ety, esid);
                check_fn_once(ctx->mod, (RsFn *)cf);
            }
        }
        if (((mrecv->type == RS_TY_SLICE || mrecv->type == RS_TY_ARRAY) ||
             (mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
              (size_t)mrecv->struct_id < ctx->mod->struct_count)) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 20 &&
            memcmp(e->u.method_call.name, "binary_search_by_key", 20) == 0) {
            RsTypeKind ety = mrecv->elem_type;
            int esid = mrecv->elem_struct_id;
            if (mrecv->type == RS_TY_SLICE && mrecv->struct_id >= 0 &&
                (size_t)mrecv->struct_id < ctx->mod->slice_count) {
                ety = ctx->mod->slices[mrecv->struct_id].elem_type;
                esid = ctx->mod->slices[mrecv->struct_id].elem_struct_id;
            } else if (mrecv->type == RS_TY_STRUCT) {
                const RsStructDef *bsd = &ctx->mod->structs[mrecv->struct_id];
                if (bsd->template_arg_count >= 1) {
                    ety = bsd->template_args[0];
                    esid = bsd->template_arg_sids[0];
                }
            }
            const RsFn *cf = iter_closure(ctx->mod,
                                          e->u.method_call.args.items[1]);
            if (cf && cf->param_count > cf->closure_cap_count &&
                !rs_type_is_unresolved(ety)) {
                patch_closure_item_type(ctx->mod, (RsFn *)cf, 0, ety, esid);
                check_fn_once(ctx->mod, (RsFn *)cf);
            }
        }
        if (mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "push", 4) == 0) {
            const RsStructDef *psd = &ctx->mod->structs[mrecv->struct_id];
            if (psd->template_arg_count >= 1) {
                RsTypeKind ety = psd->template_args[0];
                int esid = psd->template_arg_sids[0];
                if (!rs_type_is_unresolved(ety))
                    contextualize_expr(ctx->mod,
                                       e->u.method_call.args.items[0],
                                       ety, esid);
            }
        }
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (i == 0 && scan_bare_none) continue;
            check_expr(ctx, e->u.method_call.args.items[i]);
        }
        const char *tname = NULL;
        size_t tlen = 0;
        RsExpr *recv = e->u.method_call.receiver;
        bool recv_unresolved_ptr = recv->type == RS_TY_PTR &&
            recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            rs_type_is_unresolved(ctx->mod->ptrs[recv->struct_id].elem_type);
        if (check_iter_method(ctx, e, recv)) break;
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 1) {
            const char *smn = e->u.method_call.name;
            size_t sml = e->u.method_call.name_len;
            if ((sml == 9 && memcmp(smn, "rposition", 9) == 0) ||
                (sml == 8 && memcmp(smn, "position", 8) == 0)) {
                int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_USIZE, -1);
                e->type = RS_TY_ENUM;
                e->struct_id = oeid;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            if ((sml == 3 && memcmp(smn, "any", 3) == 0) ||
                (sml == 3 && memcmp(smn, "all", 3) == 0)) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (sml == 8 && memcmp(smn, "for_each", 8) == 0) {
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
        }
        {
            const char *amn = e->u.method_call.name;
            size_t aml = e->u.method_call.name_len;
            size_t aac = e->u.method_call.args.count;
            bool ptr_recv = recv->type == RS_TY_PTR;
            bool scalar_recv = recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64;
            bool ptr_agg_recv = ptr_recv && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count &&
                (ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT ||
                 ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_ENUM);
            bool ptr_has_real_method = ptr_agg_recv &&
                find_receiver_method(ctx, recv, amn, aml) != NULL;
            bool atomic_recv = (ptr_recv && !ptr_has_real_method) || scalar_recv;
            if (ptr_recv && aml == 7 && memcmp(amn, "is_null", 7) == 0 && aac == 0) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (ptr_recv && !ptr_agg_recv && aml == 7 &&
                memcmp(amn, "get_mut", 7) == 0 && aac == 0 &&
                !find_receiver_method(ctx, recv, amn, aml)) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                int ppid = rs_intern_ptr(ctx->mod, recv->type, recv->struct_id, true);
                e->type = RS_TY_PTR;
                e->struct_id = ppid;
                e->elem_type = recv->type;
                e->elem_struct_id = recv->struct_id;
                break;
            }
            if (ptr_recv && aml == 3 && memcmp(amn, "get", 3) == 0 && aac == 0 &&
                !find_receiver_method(ctx, recv, amn, aml)) {
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                break;
            }
            RsTypeKind atomic_t = recv->type;
            int atomic_sid = recv->struct_id;
            if (ptr_recv && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count) {
                atomic_t = ctx->mod->ptrs[recv->struct_id].elem_type;
                atomic_sid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            }
            if (atomic_recv && aml == 4 && memcmp(amn, "load", 4) == 0 &&
                aac <= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = atomic_t;
                e->struct_id = atomic_sid;
                break;
            }
            if (atomic_recv && aml == 5 && memcmp(amn, "store", 5) == 0 &&
                aac >= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            if (atomic_recv && aml == 4 && memcmp(amn, "swap", 4) == 0 &&
                aac >= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = atomic_t;
                e->struct_id = atomic_sid;
                break;
            }
            if (scalar_recv && aml >= 5 && memcmp(amn, "fetch_", 6) == 0 && aac >= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                break;
            }
            bool cas = aml == 16 && memcmp(amn, "compare_exchange", 16) == 0;
            bool casw = aml == 21 && memcmp(amn, "compare_exchange_weak", 21) == 0;
            if (atomic_recv && (cas || casw) && aac >= 2) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_result_enum(ctx->mod, atomic_t,
                                                          atomic_sid, atomic_t,
                                                          atomic_sid);
                break;
            }
        }
        if (e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "assume_init", 11) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "into_inner", 10) == 0) ||
             (e->u.method_call.name_len == 15 &&
              memcmp(e->u.method_call.name, "assume_init_ref", 15) == 0) ||
             (e->u.method_call.name_len == 15 &&
              memcmp(e->u.method_call.name, "assume_init_mut", 15) == 0))) {
            e->type = recv->type;
            e->struct_id = recv->struct_id;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            e->array_len = recv->array_len;
            break;
        }
        if (e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "clone", 5) == 0 &&
            (recv->type == RS_TY_STRUCT || recv->type == RS_TY_ENUM ||
             recv->type == RS_TY_PTR || recv->type == RS_TY_SLICE ||
             recv->type == RS_TY_ARRAY || recv->type == RS_TY_INFER ||
             (recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64))) {
            e->u.method_call.recv_struct_id = recv->struct_id;
            e->type = recv->type;
            e->struct_id = recv->struct_id;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            e->array_len = recv->array_len;
            if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count) {
                const RsPtrDef *pd = &ctx->mod->ptrs[recv->struct_id];
                if (pd->elem_type != RS_TY_DYN &&
                    !rs_type_is_unresolved(pd->elem_type)) {
                    /* Method lookup picks `Clone for T` over `Clone for &T`
                     * when T is sized and cloneable, returning T by value. */
                    e->type = pd->elem_type;
                    e->struct_id = pd->elem_struct_id;
                    e->elem_type = RS_TY_INFER;
                    e->elem_struct_id = -1;
                    e->array_len = 0;
                    e->array_inner_len = 0;
                }
            }
            break;
        }
        int dyn_sid = -1;
        if (recv->type == RS_TY_DYN &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->dyn_count) {
            dyn_sid = recv->struct_id;
        } else if (recv->type == RS_TY_PTR &&
                   recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_DYN &&
                   ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
                   (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id <
                       ctx->mod->dyn_count) {
            dyn_sid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
        } else if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *bsd = &ctx->mod->structs[recv->struct_id];
            if (bsd->field_count == 1 && bsd->fields[0].type == RS_TY_DYN &&
                bsd->name_len >= 5 && memcmp(bsd->name, "Box__", 5) == 0 &&
                bsd->fields[0].struct_id >= 0 &&
                (size_t)bsd->fields[0].struct_id < ctx->mod->dyn_count) {
                dyn_sid = bsd->fields[0].struct_id;
            }
        }
        if (dyn_sid >= 0) {
            const RsDynDef *dd = &ctx->mod->dyns[dyn_sid];
            int tid = rs_find_trait(ctx->mod, dd->trait_name, dd->trait_len);
            if (tid < 0 && is_builtin_trait_name_mangled(dd->trait_name, dd->trait_len))
                break;
            if (tid < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown trait '%.*s' in dyn Trait",
                                       (int)dd->trait_len, dd->trait_name);
            }
            const RsTraitDef *td = &ctx->mod->traits[tid];
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            const RsTraitMethodSig *sig = find_trait_method(ctx->mod, tid, mn, ml);
            if (!sig && trait_inherits_builtin_any(ctx->mod, td, 0)) {
                bool handled = true;
                if (ml == 7 && memcmp(mn, "type_id", 7) == 0 &&
                    e->u.method_call.args.count == 0) {
                    RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                    e->type = RS_TY_U64;
                    e->struct_id = -1;
                } else if ((((ml == 12 && memcmp(mn, "downcast_ref", 12) == 0) ||
                             (ml == 12 && memcmp(mn, "downcast_mut", 12) == 0))) &&
                           e->u.method_call.args.count == 0) {
                    RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                    bool is_mut = memcmp(mn, "downcast_mut", 12) == 0;
                    RsTypeKind pty = RS_TY_UNKNOWN;
                    int psid = -1;
                    if (e->explicit_type_count > 0) {
                        pty = e->explicit_types[0];
                        psid = e->explicit_sids[0];
                    }
                    if (rs_type_is_unresolved(pty)) {
                        pty = RS_TY_U8;
                        psid = -1;
                    }
                    int pid = rs_intern_ptr(ctx->mod, pty, psid, is_mut);
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_option_ptr_enum(ctx->mod, pid, is_mut);
                } else if ((ml == 22 && memcmp(mn, "downcast_ref_unchecked", 22) == 0) ||
                           (ml == 22 && memcmp(mn, "downcast_mut_unchecked", 22) == 0)) {
                    RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                    RsTypeKind pty = RS_TY_UNKNOWN;
                    int psid = -1;
                    if (e->explicit_type_count > 0) {
                        pty = e->explicit_types[0];
                        psid = e->explicit_sids[0];
                    }
                    if (rs_type_is_unresolved(pty)) {
                        pty = RS_TY_U8;
                        psid = -1;
                    }
                    bool is_mut = ml > 9 && mn[9] == 'm';
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, pty, psid, is_mut);
                } else if (ml == 2 && memcmp(mn, "is", 2) == 0 &&
                           e->u.method_call.args.count == 0) {
                    RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                } else {
                    handled = false;
                }
                if (handled) break;
            }
            if (!sig) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "trait '%.*s' has no method '%.*s'",
                                       (int)td->name_len, td->name, (int)ml, mn);
            }
            if (e->u.method_call.args.count + 1 != sig->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "method '%.*s' expects %zu argument(s), got %zu",
                                       (int)ml, mn,
                                       sig->param_count > 0 ? sig->param_count - 1 : 0,
                                       e->u.method_call.args.count);
            }
            {
                RsTypeKind rty = sig->ret_type;
                int rsid = sig->ret_struct_id;
                RsTypeKind rety = RS_TY_INFER;
                int resid = -1;
                size_t ralen = 0, rainner = 0;
                rs_subst_dyn_assoc_type(ctx->mod, &rty, &rsid,
                                        &rety, &resid, &ralen, &rainner,
                                        dyn_sid, 0);
                e->type = rty;
                e->struct_id = rsid;
                e->elem_type = rety;
                e->elem_struct_id = resid;
                e->array_len = ralen;
                e->array_inner_len = rainner;
            }
            break;
        }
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
            if (ml == 5 && memcmp(mn, "count", 5) == 0) {
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                break;
            }
            if (ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (ml == 9 && memcmp(mn, "to_string", 9) == 0 &&
                e->u.method_call.args.count == 0) {
                int ssid = rs_find_struct(ctx->mod, "String", 6);
                if (ssid >= 0) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = ssid;
                    break;
                }
            }
            if ((ml == 8 && memcmp(mn, "as_bytes", 8) == 0) ||
                (ml == 12 && memcmp(mn, "as_bytes_mut", 12) == 0)) {
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            if ((ml == 6 && memcmp(mn, "to_vec", 6) == 0) ||
                (ml == 8 && memcmp(mn, "to_owned", 8) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                int vec_sid = rs_find_struct(ctx->mod, "Vec", 3);
                if (vec_sid >= 0 && ctx->mod->structs[vec_sid].type_param_count == 1) {
                    int inst = rs_instantiate_generic_struct(ctx->mod, vec_sid,
                                                             sl->elem_type,
                                                             sl->elem_struct_id,
                                                             e->span);
                    if (inst >= 0) {
                        e->type = RS_TY_STRUCT;
                        e->struct_id = inst;
                        e->elem_type = sl->elem_type;
                        e->elem_struct_id = sl->elem_struct_id;
                        break;
                    }
                }
            }
            if ((ml == 5 && memcmp(mn, "first", 5) == 0) ||
                (ml == 4 && memcmp(mn, "last", 4) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                int oeid = find_or_intern_option_enum(ctx->mod, sl->elem_type,
                                                      sl->elem_struct_id);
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
            if ((ml == 4 && memcmp(mn, "next", 4) == 0) ||
                (ml == 9 && memcmp(mn, "next_back", 9) == 0)) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                RsTypeKind item_ty = sl->elem_type;
                int item_sid = sl->elem_struct_id;
                if (item_ty == RS_TY_STRUCT || item_ty == RS_TY_ENUM) {
                    int pid = rs_intern_ptr(ctx->mod, item_ty, item_sid,
                                            sl->is_mut);
                    item_ty = RS_TY_PTR;
                    item_sid = pid;
                }
                int oeid = find_or_intern_option_enum(ctx->mod, item_ty,
                                                      item_sid);
                if (oeid >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = oeid;
                    break;
                }
            }
        }
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "chars", 5) == 0) {
            e->type = RS_TY_SLICE;
            e->elem_type = RS_TY_U32;
            e->elem_struct_id = -1;
            e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U32, -1, false);
            break;
        }
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "rfold", 5) == 0) {
            const RsFn *cf = iter_closure(ctx->mod,
                                          e->u.method_call.args.items[1]);
            if (cf && cf->ret_type == RS_TY_TUPLE && cf->ret_struct_id >= 0 &&
                (size_t)cf->ret_struct_id < ctx->mod->tuple_count) {
                e->type = cf->ret_type;
                e->struct_id = cf->ret_struct_id;
            } else {
                e->type = e->u.method_call.args.items[0]->type;
                e->struct_id = e->u.method_call.args.items[0]->struct_id;
            }
            e->u.method_call.recv_is_ref = true;
            break;
        }
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            ((e->u.method_call.args.count == 1 &&
              e->u.method_call.name_len == 13 &&
              memcmp(e->u.method_call.name, "binary_search", 13) == 0) ||
             (e->u.method_call.args.count == 1 &&
              e->u.method_call.name_len == 16 &&
              memcmp(e->u.method_call.name, "binary_search_by", 16) == 0) ||
             (e->u.method_call.args.count == 2 &&
              e->u.method_call.name_len == 20 &&
              memcmp(e->u.method_call.name, "binary_search_by_key", 20) == 0))) {
            e->type = RS_TY_ENUM;
            e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_USIZE, -1,
                                                      RS_TY_USIZE, -1);
            e->u.method_call.recv_is_ref = true;
            break;
        }
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 16 &&
            memcmp(e->u.method_call.name, "is_char_boundary", 16) == 0) {
            e->type = RS_TY_BOOL;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_ARRAY &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 3 &&
            memcmp(e->u.method_call.name, "map", 3) == 0) {
            const RsFn *cf = iter_closure(ctx->mod, e->u.method_call.args.items[0]);

            if (cf) {
                int cfidx = (int)(cf - ctx->mod->fns);
                if (cf->inferred_ret && !cf->checked)
                    check_fn_once(ctx->mod, &ctx->mod->fns[cfidx]);
                cf = &ctx->mod->fns[cfidx];
                if (!rs_type_is_unresolved(cf->ret_type)) {
                    e->type = RS_TY_ARRAY;
                    e->elem_type = cf->ret_type;
                    e->elem_struct_id = cf->ret_struct_id;
                    e->array_len = recv->array_len;
                    e->struct_id = -1;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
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
            const RsExpr *garg = e->u.method_call.args.items[0];
            if (garg && garg->kind == RS_EXPR_RANGE) {
                int sl_id = recv->struct_id;
                if (is_mut) {
                    sl_id = rs_intern_slice(ctx->mod, sl->elem_type,
                                            sl->elem_struct_id, true);
                }
                int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_SLICE, sl_id);
                e->type = RS_TY_ENUM;
                e->struct_id = oeid;
                break;
            }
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
        if ((recv->type == RS_TY_SLICE || recv_unresolved_ptr) &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "split_at", 8) == 0) ||
             (e->u.method_call.name_len == 12 &&
              memcmp(e->u.method_call.name, "split_at_mut", 12) == 0))) {
            RsTypeKind tt[2] = {
                recv_unresolved_ptr ? RS_TY_UNKNOWN : RS_TY_SLICE,
                recv_unresolved_ptr ? RS_TY_UNKNOWN : RS_TY_SLICE
            };
            int ts[2] = { recv->struct_id, recv->struct_id };
            if (recv_unresolved_ptr) { ts[0] = -1; ts[1] = -1; }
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
        {
            /* Autoderef for method lookup: follow pointer and transparent
             * wrapper layers (Arc/Rc/Box/RefCell/Mutex) to a concrete
             * aggregate, then prefer a real method on that type. */
            RsTypeKind dt = recv->type;
            int dsid = recv->struct_id;
            bool changed = true;
            int depth = 0;
            while (changed && depth++ < 8) {
                changed = false;
                if (dt == RS_TY_PTR && dsid >= 0 &&
                    (size_t)dsid < ctx->mod->ptr_count) {
                    dt = ctx->mod->ptrs[dsid].elem_type;
                    dsid = ctx->mod->ptrs[dsid].elem_struct_id;
                    changed = true;
                } else if (dt == RS_TY_STRUCT && dsid >= 0 &&
                           (size_t)dsid < ctx->mod->struct_count &&
                           ctx->mod->structs[dsid].template_arg_count >= 1) {
                    const RsStructDef *wsd = &ctx->mod->structs[dsid];
                    bool wrapper =
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Arc") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Rc") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Box") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RefCell") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Mutex");
                    if (wrapper) {
                        dt = wsd->template_args[0];
                        dsid = wsd->template_arg_sids[0];
                        changed = true;
                    }
                }
            }
            if ((dt == RS_TY_STRUCT || dt == RS_TY_ENUM) && dsid >= 0 &&
                (size_t)dsid < (dt == RS_TY_STRUCT ? ctx->mod->struct_count
                                                  : ctx->mod->enum_count) &&
                (dt != recv->type || dsid != recv->struct_id)) {
                RsExpr view = *recv;
                view.type = dt;
                view.struct_id = dsid;
                const RsFn *wfn = find_receiver_method(ctx, &view,
                                                       e->u.method_call.name,
                                                       e->u.method_call.name_len);
                if (wfn && wfn->type_param_count == 0 &&
                    wfn->param_count == e->u.method_call.args.count + 1) {
                    e->callee = wfn;
                    e->type = wfn->ret_type;
                    e->struct_id = wfn->ret_struct_id;
                    break;
                }
            }
        }
        if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT &&
            ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
            (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id < ctx->mod->struct_count) {
            const char *amn = e->u.method_call.name;
            size_t aml = e->u.method_call.name_len;
            bool containerish =
                (aml == 3 && memcmp(amn, "len", 3) == 0) ||
                (aml == 8 && memcmp(amn, "is_empty", 8) == 0) ||
                (aml == 4 && memcmp(amn, "iter", 4) == 0) ||
                (aml == 8 && memcmp(amn, "iter_mut", 8) == 0) ||
                (aml == 9 && memcmp(amn, "into_iter", 9) == 0) ||
                (aml == 8 && memcmp(amn, "as_slice", 8) == 0) ||
                (aml == 12 && (memcmp(amn, "as_slice_mut", 12) == 0 ||
                               memcmp(amn, "as_mut_slice", 12) == 0)) ||
                (aml == 7 && (memcmp(amn, "windows", 7) == 0 ||
                              memcmp(amn, "rchunks", 7) == 0)) ||
                (aml == 6 && memcmp(amn, "chunks", 6) == 0) ||
                (aml == 12 && memcmp(amn, "chunks_exact", 12) == 0) ||
                (aml == 5 && memcmp(amn, "drain", 5) == 0);
            if (containerish) {
                RsExpr view = *recv;
                view.type = RS_TY_STRUCT;
                view.struct_id = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
                recv = &view;
                e->u.method_call.recv_is_ref = true;
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *csd = &ctx->mod->structs[recv->struct_id];
            bool is_map_container =
                type_name_starts_with_ident(csd->name, csd->name_len, "HashMap") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "BTreeMap");
            RsTypeKind cety = RS_TY_INFER;
            int cesid = -1;
            bool has_elem = false;
            size_t elem_arg = is_map_container ? 1 : 0;
            if (csd->template_arg_count > elem_arg) {
                cety = csd->template_args[elem_arg];
                cesid = csd->template_arg_sids[elem_arg];
                has_elem = !rs_type_is_unresolved(cety);
            }
            const char *cmn = e->u.method_call.name;
            size_t cml = e->u.method_call.name_len;
            bool is_container =
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Slab") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "HashMap") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "BTreeMap") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Box") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Arc") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Rc");
            if (is_map_container && has_elem &&
                e->u.method_call.args.count == 0 &&
                csd->template_arg_count >= 2 &&
                ((cml == 4 && memcmp(cmn, "iter", 4) == 0) ||
                 (cml == 8 && memcmp(cmn, "iter_mut", 8) == 0) ||
                 (cml == 9 && memcmp(cmn, "into_iter", 9) == 0) ||
                 (cml == 5 && memcmp(cmn, "drain", 5) == 0) ||
                 (cml == 4 && memcmp(cmn, "keys", 4) == 0) ||
                 (cml == 6 && memcmp(cmn, "values", 6) == 0) ||
                 (cml == 9 && memcmp(cmn, "values_mut", 9) == 0))) {
                RsTypeKind kt = csd->template_args[0];
                int ksid = csd->template_arg_sids[0];
                if (!rs_type_is_unresolved(kt)) {
                    RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                    const char *itname = "Iter";
                    size_t itlen = 4;
                    if (cml == 8 && memcmp(cmn, "iter_mut", 8) == 0) {
                        itname = "IterMut"; itlen = 7;
                    } else if (cml == 9 && memcmp(cmn, "into_iter", 9) == 0) {
                        itname = "IntoIter"; itlen = 8;
                    } else if (cml == 5 && memcmp(cmn, "drain", 5) == 0) {
                        itname = "Drain"; itlen = 5;
                    } else if (cml == 4 && memcmp(cmn, "keys", 4) == 0) {
                        itname = "Keys"; itlen = 4;
                    } else if (cml == 6 && memcmp(cmn, "values", 6) == 0) {
                        itname = "Values"; itlen = 6;
                    } else if (cml == 9 && memcmp(cmn, "values_mut", 9) == 0) {
                        itname = "ValuesMut"; itlen = 9;
                    }
                    int isid = intern_hash_map_pair_struct(ctx->mod, itname, itlen,
                                                           kt, ksid, cety, cesid,
                                                           e->span);
                    e->u.method_call.recv_is_ref = true;
                    e->type = RS_TY_STRUCT;
                    e->struct_id = isid;
                    break;
                }
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                cml == 16 && memcmp(cmn, "into_boxed_slice", 16) == 0 &&
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec")) {
                int box_sid = rs_find_struct(ctx->mod, "Box", 3);
                if (box_sid >= 0 && ctx->mod->structs[box_sid].type_param_count == 1) {
                    int sl_id = rs_intern_slice(ctx->mod, cety, cesid, false);
                    int inst = rs_instantiate_generic_struct(ctx->mod, box_sid,
                                                             RS_TY_SLICE, sl_id,
                                                             e->span);
                    if (inst >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                        e->type = RS_TY_STRUCT;
                        e->struct_id = inst;
                        break;
                    }
                }
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                cml == 6 && memcmp(cmn, "to_vec", 6) == 0 &&
                (type_name_starts_with_ident(csd->name, csd->name_len, "Box") ||
                 type_name_starts_with_ident(csd->name, csd->name_len, "Arc") ||
                 type_name_starts_with_ident(csd->name, csd->name_len, "Rc"))) {
                RsTypeKind ety = cety;
                int esid = cesid;
                if (ety == RS_TY_SLICE && esid >= 0 &&
                    (size_t)esid < ctx->mod->slice_count) {
                    ety = ctx->mod->slices[esid].elem_type;
                    esid = ctx->mod->slices[esid].elem_struct_id;
                }
                int vec_tpl = rs_find_struct(ctx->mod, "Vec", 3);
                if (vec_tpl >= 0 && ctx->mod->structs[vec_tpl].type_param_count == 1) {
                    int inst = rs_instantiate_generic_struct(ctx->mod, vec_tpl,
                                                             ety, esid, e->span);
                    if (inst >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                        e->type = RS_TY_STRUCT;
                        e->struct_id = inst;
                        break;
                    }
                }
            }
            if (is_container && e->u.method_call.args.count == 0 &&
                cml == 14 && memcmp(cmn, "into_boxed_str", 14) == 0 &&
                type_name_starts_with_ident(csd->name, csd->name_len, "String")) {
                int box_sid = rs_find_struct(ctx->mod, "Box", 3);
                if (box_sid >= 0 && ctx->mod->structs[box_sid].type_param_count == 1) {
                    int sl_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
                    int inst = rs_instantiate_generic_struct(ctx->mod, box_sid,
                                                             RS_TY_SLICE, sl_id,
                                                             e->span);
                    if (inst >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                        e->type = RS_TY_STRUCT;
                        e->struct_id = inst;
                        break;
                    }
                }
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 8 && memcmp(cmn, "as_slice", 8) == 0) ||
                 (cml == 12 && memcmp(cmn, "as_slice_mut", 12) == 0) ||
                 (cml == 12 && memcmp(cmn, "as_mut_slice", 12) == 0) ||
                 (cml == 6 && memcmp(cmn, "as_ref", 6) == 0) ||
                 (cml == 6 && memcmp(cmn, "as_mut", 6) == 0) ||
                 (cml == 4 && memcmp(cmn, "iter", 4) == 0) ||
                 (cml == 8 && memcmp(cmn, "iter_mut", 8) == 0) ||
                 (cml == 9 && memcmp(cmn, "into_iter", 9) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 12 && memcmp(cmn, "as_mut_slice", 12) == 0) ||
                              (cml == 8 && memcmp(cmn, "iter_mut", 8) == 0) ||
                              (cml == 6 && memcmp(cmn, "as_mut", 6) == 0) ||
                              (cml == 12 && memcmp(cmn, "as_slice_mut", 12) == 0);
                e->type = RS_TY_SLICE;
                e->elem_type = cety;
                e->elem_struct_id = cesid;
                e->struct_id = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 6 && memcmp(cmn, "as_ptr", 6) == 0) ||
                 (cml == 10 && memcmp(cmn, "as_mut_ptr", 10) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = cml == 10;
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, cety, cesid, is_mut);
                e->elem_type = cety;
                e->elem_struct_id = cesid;
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 1 &&
                ((cml == 8 && memcmp(cmn, "split_at", 8) == 0) ||
                 (cml == 12 && memcmp(cmn, "split_at_mut", 12) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = cml == 12;
                int sl_id = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                RsTypeKind tt[2] = { RS_TY_SLICE, RS_TY_SLICE };
                int ts[2] = { sl_id, sl_id };
                e->type = RS_TY_TUPLE;
                e->struct_id = rs_intern_tuple(ctx->mod, tt, ts, 2);
                break;
            }
            if (is_map_container && has_elem && cml == 5 &&
                memcmp(cmn, "entry", 5) == 0 &&
                e->u.method_call.args.count == 1 &&
                csd->template_arg_count >= 2) {
                RsTypeKind kt = csd->template_args[0];
                int ksid = csd->template_arg_sids[0];
                if (!rs_type_is_unresolved(kt)) {
                    RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                    e->u.method_call.recv_is_ref = true;
                    e->type = RS_TY_ENUM;
                    e->struct_id = intern_hash_map_entry_enum(ctx->mod, kt, ksid,
                                                              cety, cesid,
                                                              e->span);
                    break;
                }
            }
            if (is_container && has_elem && e->u.method_call.args.count == 1 &&
                ((cml == 3 && memcmp(cmn, "get", 3) == 0) ||
                 (cml == 7 && memcmp(cmn, "get_mut", 7) == 0) ||
                 (cml == 13 && memcmp(cmn, "get_unchecked", 13) == 0) ||
                 (cml == 17 && memcmp(cmn, "get_unchecked_mut", 17) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 7 || cml == 17);
                bool optional = (cml == 3 || cml == 7);
                int pid = rs_intern_ptr(ctx->mod, cety, cesid, is_mut);
                if (optional) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_option_ptr_enum(ctx->mod, pid, is_mut);
                } else {
                    e->type = RS_TY_PTR;
                    e->struct_id = pid;
                    e->elem_type = cety;
                    e->elem_struct_id = cesid;
                }
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 10 && memcmp(cmn, "split_last", 10) == 0) ||
                 (cml == 11 && memcmp(cmn, "split_first", 11) == 0) ||
                 (cml == 14 && memcmp(cmn, "split_last_mut", 14) == 0) ||
                 (cml == 15 && memcmp(cmn, "split_first_mut", 15) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 14 || cml == 15);
                int pid = rs_intern_ptr(ctx->mod, cety, cesid, is_mut);
                int slid = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                RsTypeKind tt[2] = { RS_TY_PTR, RS_TY_SLICE };
                int ts[2] = { pid, slid };
                int tid = rs_intern_tuple(ctx->mod, tt, ts, 2);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_TUPLE, tid);
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 5 && memcmp(cmn, "first", 5) == 0) ||
                 (cml == 4 && memcmp(cmn, "last", 4) == 0) ||
                 (cml == 9 && memcmp(cmn, "first_mut", 9) == 0) ||
                 (cml == 8 && memcmp(cmn, "last_mut", 8) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 9 || cml == 8);
                int pid = rs_intern_ptr(ctx->mod, cety, cesid, is_mut);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_ptr_enum(ctx->mod, pid, is_mut);
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 3 && memcmp(cmn, "pop", 3) == 0) ||
                 (cml == 8 && memcmp(cmn, "pop_back", 8) == 0) ||
                 (cml == 9 && memcmp(cmn, "pop_front", 9) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_enum(ctx->mod, cety, cesid);
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 1 &&
                cml == 5 && memcmp(cmn, "drain", 5) == 0) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->type = RS_TY_SLICE;
                e->elem_type = cety;
                e->elem_struct_id = cesid;
                e->struct_id = rs_intern_slice(ctx->mod, cety, cesid, true);
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (is_container && has_elem && e->u.method_call.args.count == 1 &&
                ((cml == 7 && memcmp(cmn, "windows", 7) == 0) ||
                 (cml == 6 && memcmp(cmn, "chunks", 6) == 0) ||
                 (cml == 12 && memcmp(cmn, "chunks_exact", 12) == 0) ||
                 (cml == 7 && memcmp(cmn, "rchunks", 7) == 0) ||
                 (cml == 10 && memcmp(cmn, "chunks_mut", 10) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 10);
                int slid = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                e->type = RS_TY_STRUCT;
                e->struct_id = rs_intern_abstract_iter(ctx->mod, RS_TY_SLICE, slid);
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (is_container && has_elem &&
                ((e->u.method_call.args.count == 1 &&
                  ((cml == 13 && memcmp(cmn, "binary_search", 13) == 0) ||
                   (cml == 16 && memcmp(cmn, "binary_search_by", 16) == 0))) ||
                 (e->u.method_call.args.count == 2 &&
                  cml == 20 && memcmp(cmn, "binary_search_by_key", 20) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_USIZE, -1,
                                                          RS_TY_USIZE, -1);
                break;
            }
            if (is_container && e->u.method_call.args.count >= 1 &&
                ((cml == 4 && memcmp(cmn, "push", 4) == 0) ||
                 (cml == 9 && memcmp(cmn, "push_back", 9) == 0) ||
                 (cml == 10 && memcmp(cmn, "push_front", 10) == 0)) &&
                (csd->template_arg_count >= 1 || csd->type_param_count >= 1)) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool empty_vec_init = false;
                if (e->u.method_call.receiver &&
                    e->u.method_call.receiver->kind == RS_EXPR_VAR) {
                    const RsSym *vs = find_sym(ctx,
                        e->u.method_call.receiver->u.var.name,
                        e->u.method_call.receiver->u.var.len);
                    if (vs && vs->decl && vs->decl->kind == RS_STMT_LET) {
                        const RsExpr *vi = vs->decl->u.let_s.init;
                        if (vi && vi->kind == RS_EXPR_VEC_LIT &&
                            !vi->u.vec_lit.is_repeat &&
                            vi->u.vec_lit.elems.count == 0)
                            empty_vec_init = true;
                    }
                }
                if ((!csd->is_instance || !has_elem || empty_vec_init) &&
                    e->u.method_call.receiver &&
                    e->u.method_call.receiver->kind == RS_EXPR_VAR) {
                    const RsExpr *arg = e->u.method_call.args.items[0];
                    int tpl_sid = csd->is_instance ? csd->template_sid
                                                   : recv->struct_id;
                    if (tpl_sid >= 0 &&
                        (size_t)tpl_sid < ctx->mod->struct_count &&
                        ctx->mod->structs[tpl_sid].type_param_count == 1 &&
                        !rs_type_is_unresolved(arg->type)) {
                        int nsid = rs_intern_generic_struct1(ctx->mod, tpl_sid,
                                                             arg->type, arg->struct_id,
                                                             e->span);
                        if (nsid >= 0) {
                            refine_local_binding_type(ctx,
                                e->u.method_call.receiver, RS_TY_STRUCT, nsid);
                            const RsSym *rs2 = find_sym(ctx,
                                e->u.method_call.receiver->u.var.name,
                                e->u.method_call.receiver->u.var.len);
                            if (rs2 && rs2->decl && rs2->decl->kind == RS_STMT_LET) {
                                RsExpr *vi = rs2->decl->u.let_s.init;
                                if (vi && vi->kind == RS_EXPR_VEC_LIT) {
                                    vi->type = RS_TY_STRUCT;
                                    vi->struct_id = nsid;
                                }
                            }
                            recv = e->u.method_call.receiver;
                        }
                    }
                }
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
        }
        if (e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 7 &&
              memcmp(e->u.method_call.name, "project", 7) == 0) ||
             (e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "project_ref", 11) == 0))) {
            bool is_proj_ref = e->u.method_call.name_len == 11;
            if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0) {
                int pid = rs_intern_ptr(ctx->mod, RS_TY_STRUCT,
                                        recv->struct_id, !is_proj_ref);
                e->type = RS_TY_PTR;
                e->struct_id = pid;
                e->elem_type = RS_TY_STRUCT;
                e->elem_struct_id = recv->struct_id;
            } else {
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                e->array_len = recv->array_len;
            }
            break;
        }
        if (recv->type == RS_TY_PTR &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 3 && memcmp(e->u.method_call.name, "add", 3) == 0) ||
             (e->u.method_call.name_len == 6 && memcmp(e->u.method_call.name, "offset", 6) == 0)) &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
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
        if ((recv->type == RS_TY_F32 || recv->type == RS_TY_F64) &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 7 &&
            memcmp(e->u.method_call.name, "to_bits", 7) == 0) {
            RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
            e->type = recv->type == RS_TY_F64 ? RS_TY_U64 : RS_TY_U32;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_U32 &&
            e->u.method_call.name_len == 11 &&
            memcmp(e->u.method_call.name, "encode_utf8", 11) == 0 &&
            e->u.method_call.args.count == 1) {
            const RsExpr *dst = e->u.method_call.args.items[0];
            RsTypeKind dty = dst->type;
            int dsid = dst->struct_id;
            if (dty == RS_TY_PTR && dsid >= 0 &&
                (size_t)dsid < ctx->mod->ptr_count) {
                dty = ctx->mod->ptrs[dsid].elem_type;
                dsid = ctx->mod->ptrs[dsid].elem_struct_id;
            }
            if (dty != RS_TY_SLICE || dsid < 0 ||
                (size_t)dsid >= ctx->mod->slice_count) {
                dty = RS_TY_SLICE;
                dsid = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
            }
            {
                int usid = rs_intern_slice(ctx->mod, RS_TY_U8, -1, true);
                int upid = rs_intern_ptr(ctx->mod, RS_TY_SLICE, usid, true);
                contextualize_arg(ctx, (RsExpr *)dst, RS_TY_PTR, upid);
                ((RsExpr *)dst)->type = RS_TY_SLICE;
                ((RsExpr *)dst)->struct_id = usid;
                e->type = RS_TY_SLICE;
                e->struct_id = usid;
                e->elem_type = RS_TY_U8;
                e->elem_struct_id = -1;
            }
            break;
        }
        if (recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128 &&
            e->u.method_call.args.count == 0) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if (ml >= 4 && memcmp(mn, "as_", 3) == 0) {
                RsTypeKind cty = rs_parse_type_name(mn + 3, ml - 3);
                if (cty != RS_TY_INFER) {
                    e->type = cty;
                    e->struct_id = -1;
                    break;
                }
            }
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
            if (ml == 11 &&
                (memcmp(mn, "to_le_bytes", 11) == 0 ||
                 memcmp(mn, "to_be_bytes", 11) == 0 ||
                 memcmp(mn, "to_ne_bytes", 11) == 0)) {
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                size_t nbytes = 8;
                if (recv->type == RS_TY_U8 || recv->type == RS_TY_I8)
                    nbytes = 1;
                else if (recv->type == RS_TY_U16 || recv->type == RS_TY_I16)
                    nbytes = 2;
                else if (recv->type == RS_TY_U32 || recv->type == RS_TY_I32)
                    nbytes = 4;
                else if (recv->type == RS_TY_U128 || recv->type == RS_TY_I128)
                    nbytes = 16;
                e->type = RS_TY_ARRAY;
                e->elem_type = RS_TY_U8;
                e->elem_struct_id = -1;
                e->array_len = nbytes;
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
                (ml == 12 && memcmp(mn, "rotate_right", 12) == 0) ||
                (ml == 19 && memcmp(mn, "wrapping_add_signed", 19) == 0) ||
                (ml == 21 && (memcmp(mn, "wrapping_add_unsigned", 21) == 0 ||
                              memcmp(mn, "saturating_add_signed", 21) == 0)) ||
                (ml == 23 && memcmp(mn, "saturating_add_unsigned", 23) == 0);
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
                ((ml == 11 && (memcmp(mn, "checked_add", 11) == 0 ||
                               memcmp(mn, "checked_sub", 11) == 0 ||
                               memcmp(mn, "checked_mul", 11) == 0 ||
                               memcmp(mn, "checked_div", 11) == 0 ||
                               memcmp(mn, "checked_rem", 11) == 0 ||
                               memcmp(mn, "checked_shl", 11) == 0 ||
                               memcmp(mn, "checked_shr", 11) == 0)));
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
        if (recv->type == RS_TY_ENUM && e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 3 &&
            memcmp(e->u.method_call.name, "get", 3) == 0) {
            e->u.method_call.name = "clone";
            e->u.method_call.name_len = 5;
            e->u.method_call.recv_struct_id = recv->struct_id;
            e->type = recv->type;
            e->struct_id = recv->struct_id;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            break;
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
                int none_v = rs_find_enum_variant(ed, "None", 4);
                if (ac == 0 && ml == 4 && memcmp(mn, "take", 4) == 0 && some_v >= 0 && none_v >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = recv->struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ac == 1 && ml == 7 && memcmp(mn, "replace", 7) == 0 && some_v >= 0 && none_v >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = recv->struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ac == 0 && ((ml == 6 && memcmp(mn, "as_ref", 6) == 0) ||
                                (ml == 6 && memcmp(mn, "as_mut", 6) == 0))) {
                    bool is_mut = ml == 6 && memcmp(mn, "as_mut", 6) == 0;
                    if (some_v >= 0 && ok_v < 0) {
                        RsTypeKind pty = ed->variants[some_v].payload_type;
                        int psid = ed->variants[some_v].payload_struct_id;
                        int pid = rs_intern_ptr(ctx->mod, pty, psid, is_mut);
                        int oeid = find_or_intern_option_ptr_enum(ctx->mod, pid,
                                                                  is_mut);
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                    } else {
                        e->type = RS_TY_ENUM;
                        e->struct_id = recv->struct_id;
                    }
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (pv >= 0 && ac == 1 && ml == 14 && memcmp(mn, "unwrap_or_else", 14) == 0) {
                    e->type = ed->variants[pv].payload_type;
                    e->struct_id = ed->variants[pv].payload_struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (some_v >= 0 && ac == 1 && ml == 11 && memcmp(mn, "is_some_and", 11) == 0) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ok_v >= 0 && some_v < 0 && ac == 1 && ml == 9 &&
                    memcmp(mn, "is_ok_and", 9) == 0) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ac == 1 && ml == 3 && memcmp(mn, "and", 3) == 0) {
                    const RsExpr *other = e->u.method_call.args.items[0];
                    if (other->type == RS_TY_ENUM && other->struct_id >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = other->struct_id;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
                if (some_v >= 0 && ac == 2 && ml == 6 && memcmp(mn, "map_or", 6) == 0) {
                    const RsExpr *def_e = e->u.method_call.args.items[0];
                    const RsExpr *fn_e = e->u.method_call.args.items[1];
                    const RsFn *cf = (fn_e && fn_e->kind == RS_EXPR_VAR)
                        ? find_fn(ctx->mod, fn_e->u.var.name, fn_e->u.var.len)
                        : NULL;
                    if (cf && cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, (RsFn *)cf);
                    if (cf && !rs_type_is_unresolved(cf->ret_type) &&
                        cf->ret_type != RS_TY_VOID) {
                        e->type = cf->ret_type;
                        e->struct_id = cf->ret_struct_id;
                        RsTypeKind old_ty = def_e->type;
                        int old_sid = def_e->struct_id;
                        contextualize_expr(ctx->mod, (RsExpr *)def_e,
                                           e->type, e->struct_id);
                        if (def_e->type != old_ty || def_e->struct_id != old_sid ||
                            def_e->kind == RS_EXPR_RANGE)
                            check_expr(ctx, (RsExpr *)def_e);
                    } else {
                        e->type = def_e->type;
                        e->struct_id = def_e->struct_id;
                    }
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ok_v >= 0 && some_v < 0 && ac == 1 && ml == 7 &&
                    memcmp(mn, "map_err", 7) == 0) {
                    int err_v = rs_find_enum_variant(ed, "Err", 3);
                    const RsFn *cf = iter_closure(ctx->mod,
                                                  e->u.method_call.args.items[0]);
                    if (cf && err_v >= 0) {
                        if (cf->param_count > cf->closure_cap_count)
                            patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                ed->variants[err_v].payload_type,
                                ed->variants[err_v].payload_struct_id);
                        if (cf->inferred_ret && !cf->checked)
                            check_fn_once(ctx->mod, (RsFn *)cf);
                    }
                    int eid = recv->struct_id;
                    if (cf && !rs_type_is_unresolved(cf->ret_type) &&
                        cf->ret_type != RS_TY_VOID && err_v >= 0 &&
                        !(cf->ret_type == ed->variants[err_v].payload_type &&
                          cf->ret_struct_id == ed->variants[err_v].payload_struct_id))
                        eid = find_or_intern_result_enum(
                            ctx->mod, ed->variants[ok_v].payload_type,
                            ed->variants[ok_v].payload_struct_id,
                            cf->ret_type, cf->ret_struct_id);
                    e->type = RS_TY_ENUM;
                    e->struct_id = eid;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (pv >= 0 && ac == 1 && ml == 3 && memcmp(mn, "map", 3) == 0) {
                    const RsExpr *fn_e = e->u.method_call.args.items[0];
                    const RsFn *cf = (fn_e && fn_e->kind == RS_EXPR_VAR)
                        ? find_fn(ctx->mod, fn_e->u.var.name, fn_e->u.var.len)
                        : NULL;
                    if (cf && cf->param_count > cf->closure_cap_count &&
                        rs_type_is_unresolved(cf->params[0].type)) {
                        RsFn *mcf = (RsFn *)cf;
                        mcf->params[0].type = ed->variants[pv].payload_type;
                        mcf->params[0].struct_id =
                            ed->variants[pv].payload_struct_id;
                    }
                    if (cf && cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, (RsFn *)cf);
                    if (cf && !rs_type_is_unresolved(cf->ret_type) &&
                        cf->ret_type != RS_TY_VOID) {
                        int err_v = rs_find_enum_variant(ed, "Err", 3);
                        int oeid = (ok_v >= 0 && some_v < 0 && err_v >= 0)
                            ? find_or_intern_result_enum(
                                  ctx->mod, cf->ret_type, cf->ret_struct_id,
                                  ed->variants[err_v].payload_type,
                                  ed->variants[err_v].payload_struct_id)
                            : find_or_intern_option_enum(ctx->mod,
                                                         cf->ret_type,
                                                         cf->ret_struct_id);
                        if (oeid >= 0) {
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                            e->u.method_call.recv_struct_id = recv->struct_id;
                            break;
                        }
                    }
                    if (fn_e && fn_e->kind == RS_EXPR_PATH &&
                        !fn_e->u.path.is_call) {
                        int oeid = find_or_intern_option_enum(ctx->mod,
                                                              RS_TY_UNKNOWN, -1);
                        if (oeid >= 0) {
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                            e->u.method_call.recv_struct_id = recv->struct_id;
                            break;
                        }
                    }
                }
                if (some_v >= 0 && none_v >= 0 && ac == 1 && ml == 8 && memcmp(mn, "and_then", 8) == 0) {
                    const RsExpr *fn_e = e->u.method_call.args.items[0];
                    const RsFn *cf = (fn_e && fn_e->kind == RS_EXPR_VAR)
                        ? find_fn(ctx->mod, fn_e->u.var.name, fn_e->u.var.len)
                        : NULL;
                    if (cf && cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, (RsFn *)cf);
                    if (cf && cf->ret_type == RS_TY_ENUM && cf->ret_struct_id >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = cf->ret_struct_id;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
                if (some_v >= 0 && none_v >= 0 &&
                    ((ml == 2 && memcmp(mn, "or", 2) == 0 && ac == 1) ||
                     (ml == 7 && memcmp(mn, "or_else", 7) == 0 && ac == 1) ||
                     (ml == 6 && memcmp(mn, "filter", 6) == 0 && ac == 1))) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = recv->struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (pv >= 0 && ac == 0 && ml == 17 && memcmp(mn, "unwrap_or_default", 17) == 0) {
                    e->type = ed->variants[pv].payload_type;
                    e->struct_id = ed->variants[pv].payload_struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (ok_v >= 0 && some_v < 0 && ac == 0 && ml == 2 && memcmp(mn, "ok", 2) == 0) {
                    int oeid = find_or_intern_option_enum(ctx->mod, ed->variants[ok_v].payload_type,
                                                          ed->variants[ok_v].payload_struct_id);
                    if (oeid >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
                if (pv >= 0 && ((ml == 6 && memcmp(mn, "unwrap", 6) == 0 && ac == 0) ||
                                (ml == 6 && memcmp(mn, "expect", 6) == 0 && ac == 1) ||
                                (ml == 9 && memcmp(mn, "unwrap_or", 9) == 0 && ac == 1))) {
                    e->type = ed->variants[pv].payload_type;
                    e->struct_id = ed->variants[pv].payload_struct_id;
                    e->elem_type = ed->variants[pv].payload_elem_type;
                    e->elem_struct_id = ed->variants[pv].payload_elem_struct_id;
                    e->array_len = ed->variants[pv].payload_array_len;
                    e->array_inner_len = ed->variants[pv].payload_array_inner_len;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                int err_v = rs_find_enum_variant(ed, "Err", 3);
                if (err_v >= 0 &&
                    ((ml == 10 && memcmp(mn, "unwrap_err", 10) == 0 && ac == 0 && ok_v >= 0) ||
                     (ml == 10 && memcmp(mn, "expect_err", 10) == 0 && ac == 1))) {
                    e->type = ed->variants[err_v].payload_type;
                    e->struct_id = ed->variants[err_v].payload_struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
        }
        if (recv->type == RS_TY_SLICE && recv->elem_type == RS_TY_U8) {
            char sm[1024];
            size_t sml = e->u.method_call.name_len < 800
                             ? e->u.method_call.name_len : 800;
            memcpy(sm, "str__", 5);
            memcpy(sm + 5, e->u.method_call.name, sml);
            const RsFn *sfn = find_fn(ctx->mod, sm, 5 + sml);
            if (sfn && sfn->param_count > 0) {
                if (e->u.method_call.args.count + 1 != sfn->param_count) {
                    cf_micro_diag_error_at(e->span.line, e->span.col,
                                           "method 'str::%.*s' expects %zu argument(s), got %zu",
                                           (int)e->u.method_call.name_len,
                                           e->u.method_call.name,
                                           sfn->param_count - 1,
                                           e->u.method_call.args.count);
                }
                for (size_t ai = 0; ai < e->u.method_call.args.count &&
                                   ai + 1 < sfn->param_count; ai++) {
                    contextualize_arg(ctx, e->u.method_call.args.items[ai],
                                      sfn->params[ai + 1].type,
                                      sfn->params[ai + 1].struct_id);
                    check_expr(ctx, e->u.method_call.args.items[ai]);
                }
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = sfn->params[0].is_ref;
                e->callee = sfn;
                e->type = sfn->ret_type;
                e->struct_id = sfn->ret_struct_id;
                break;
            }
        }
        bool recv_ptr_aggregate = recv->type == RS_TY_PTR &&
            recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            (ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT ||
             ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_ENUM);
        const char *pmn = e->u.method_call.name;
        size_t pml = e->u.method_call.name_len;
        size_t pac = e->u.method_call.args.count;
        bool ptr_has_real_method = recv_ptr_aggregate &&
            find_receiver_method(ctx, recv, pmn, pml) != NULL;
        if (recv->type == RS_TY_PTR && !ptr_has_real_method) {
            RsTypeKind tgt_t = recv->elem_type;
            int tgt_sid = recv->elem_struct_id;
            if (recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count) {
                tgt_t = ctx->mod->ptrs[recv->struct_id].elem_type;
                tgt_sid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            }
            if ((pml == 4 && memcmp(pmn, "load", 4) == 0) ||
                (pml == 4 && memcmp(pmn, "swap", 4) == 0)) {
                e->type = tgt_t;
                e->struct_id = tgt_sid;
                break;
            }
            if (pml == 7 && memcmp(pmn, "get_mut", 7) == 0) {
                e->type = tgt_t;
                e->struct_id = tgt_sid;
                break;
            }
            if ((pml == 5 && memcmp(pmn, "store", 5) == 0) ||
                (pml == 3 && memcmp(pmn, "set", 3) == 0)) {
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            if (((pml == 16 && memcmp(pmn, "compare_exchange", 16) == 0) ||
                 (pml == 21 && memcmp(pmn, "compare_exchange_weak", 21) == 0)) &&
                pac >= 2) {
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_result_enum(
                    ctx->mod, tgt_t, tgt_sid, tgt_t, tgt_sid);
                break;
            }
            if (pac == 0 &&
                ((pml == 4 && memcmp(pmn, "take", 4) == 0) ||
                 (pml == 3 && memcmp(pmn, "get", 3) == 0) ||
                 (pml == 10 && memcmp(pmn, "into_inner", 10) == 0))) {
                e->type = tgt_t;
                e->struct_id = tgt_sid;
                break;
            }
            if (pml == 7 && memcmp(pmn, "replace", 7) == 0 && pac == 1) {
                e->type = tgt_t;
                e->struct_id = tgt_sid;
                break;
            }
        }
        if (recv->type == RS_TY_PTR && e->u.method_call.args.count == 0) {
            const char *pmn = e->u.method_call.name;
            size_t pml = e->u.method_call.name_len;
            if ((pml == 4 && memcmp(pmn, "cast", 4) == 0) ||
                (pml == 8 && memcmp(pmn, "cast_mut", 8) == 0) ||
                (pml == 10 && memcmp(pmn, "cast_const", 10) == 0)) {
                RsTypeKind tty = recv->elem_type;
                int tsid = recv->elem_struct_id;
                if (recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->ptr_count) {
                    const RsPtrDef *rpd = &ctx->mod->ptrs[recv->struct_id];
                    tty = rpd->elem_type;
                    tsid = rpd->elem_struct_id;
                }
                if (pml == 4 && e->explicit_type_count > 0) {
                    tty = e->explicit_types[0];
                    tsid = e->explicit_sids[0];
                }
                bool is_mut = pml == 8;
                if (pml == 4 && recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->ptr_count)
                    is_mut = ctx->mod->ptrs[recv->struct_id].is_mut;
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, tty, tsid, is_mut);
                e->elem_type = tty;
                e->elem_struct_id = tsid;
                break;
            }
            if ((pml == 4 && memcmp(pmn, "addr", 4) == 0) ||
                (pml == 17 && memcmp(pmn, "expose_provenance", 17) == 0)) {
                e->type = RS_TY_USIZE;
                e->struct_id = -1;
                break;
            }
            if (pml == 7 && memcmp(pmn, "is_null", 7) == 0) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
        }
        {
            const char *cmn = e->u.method_call.name;
            size_t cml = e->u.method_call.name_len;
            if (e->u.method_call.args.count == 1 &&
                !find_receiver_method(ctx, recv, cmn, cml)) {
                bool is_cmp = cml == 3 && memcmp(cmn, "cmp", 3) == 0;
                bool is_pcmp = cml == 11 && memcmp(cmn, "partial_cmp", 11) == 0;
                bool is_boolcmp =
                    (cml == 2 && memcmp(cmn, "eq", 2) == 0) ||
                    (cml == 2 && memcmp(cmn, "ne", 2) == 0) ||
                    (cml == 2 && memcmp(cmn, "lt", 2) == 0) ||
                    (cml == 2 && memcmp(cmn, "le", 2) == 0) ||
                    (cml == 2 && memcmp(cmn, "gt", 2) == 0) ||
                    (cml == 2 && memcmp(cmn, "ge", 2) == 0);
                if (is_cmp || is_pcmp || is_boolcmp) {
                    if (is_boolcmp) {
                        e->type = RS_TY_BOOL;
                        e->struct_id = -1;
                    } else {
                        int ord_id = rs_find_enum(ctx->mod, "Ordering", 8);
                        if (ord_id >= 0) {
                            e->type = RS_TY_ENUM;
                            e->struct_id = is_cmp ? ord_id :
                                find_or_intern_option_enum(ctx->mod, RS_TY_ENUM,
                                                           ord_id);
                        } else {
                            e->type = RS_TY_UNKNOWN;
                            e->struct_id = -1;
                        }
                    }
                    e->u.method_call.recv_is_ref = true;
                    break;
                }
            }
        }
        if ((recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) ||
            recv->type == RS_TY_INFER || recv->type == RS_TY_UNKNOWN ||
            (recv->type == RS_TY_PTR && !recv_ptr_aggregate) ||
            recv_unresolved_ptr ||
            recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) {
            if (e->u.method_call.name_len == 3 &&
                memcmp(e->u.method_call.name, "fmt", 3) == 0 &&
                e->u.method_call.args.count == 1) {
                int feid = -1;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *fed = &ctx->mod->enums[ei];
                    if (fed->name_len >= 13 &&
                        memcmp(fed->name, "Result__()__ptr", 15) == 0) {
                        feid = (int)ei;
                        break;
                    }
                }
                if (feid < 0) {
                    int ep = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
                    feid = find_or_intern_result_enum(ctx->mod, RS_TY_VOID, -1,
                                                      RS_TY_PTR, ep);
                }
                e->type = RS_TY_ENUM;
                e->struct_id = feid;
                break;
            }
            if (recv->type == RS_TY_INFER || recv->type == RS_TY_UNKNOWN ||
                recv_unresolved_ptr) {
                if (recv->type == RS_TY_INFER)
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                const char *im = e->u.method_call.name;
                size_t iml = e->u.method_call.name_len;
                if ((iml >= 3 && memcmp(im, "is_", 3) == 0) ||
                    (iml >= 4 && memcmp(im, "has_", 4) == 0))
                    e->type = RS_TY_BOOL;
                else if ((iml == 3 && memcmp(im, "len", 3) == 0) ||
                         (iml == 5 && memcmp(im, "count", 5) == 0) ||
                         (iml == 8 && memcmp(im, "capacity", 8) == 0))
                    e->type = RS_TY_USIZE;
                else if (iml == 6 && memcmp(im, "finish", 6) == 0 &&
                         ctx->fn &&
                         !rs_type_is_unresolved(ctx->fn->ret_type)) {
                    e->type = ctx->fn->ret_type;
                    e->struct_id = ctx->fn->ret_struct_id;
                } else if ((iml == 11 && memcmp(im, "debug_tuple", 11) == 0) ||
                           (iml == 10 && memcmp(im, "debug_list", 10) == 0) ||
                           (iml == 12 && memcmp(im, "debug_struct", 12) == 0) ||
                           (iml == 9 && memcmp(im, "debug_map", 9) == 0) ||
                           (iml == 5 && memcmp(im, "field", 5) == 0) ||
                           (iml == 5 && memcmp(im, "entry", 5) == 0) ||
                           (iml == 7 && memcmp(im, "entries", 7) == 0) ||
                           (iml == 9 && memcmp(im, "write_str", 9) == 0) ||
                           (iml == 9 && memcmp(im, "write_fmt", 9) == 0) ||
                           (iml == 3 && memcmp(im, "pad", 3) == 0)) {
                    e->type = recv->type;
                    e->struct_id = recv->struct_id;
                } else {
                    e->type = recv_unresolved_ptr ? RS_TY_UNKNOWN : recv->type;
                    e->struct_id = -1;
                }
            } else {
                e->type = recv->type;
                e->struct_id = recv->struct_id;
            }
            if (recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) {
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                e->array_len = recv->array_len;
            }
            break;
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
        } else {
            RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
            e->type = RS_TY_UNKNOWN;
            e->struct_id = -1;
            break;
        }
        char mangled[1024];
        size_t ctlen = tlen < 800 ? tlen : 800;
        size_t mlen = e->u.method_call.name_len < 160 ? e->u.method_call.name_len : 160;
        memcpy(mangled, tname, ctlen);
        mangled[ctlen] = '_';
        mangled[ctlen + 1] = '_';
        memcpy(mangled + ctlen + 2, e->u.method_call.name, mlen);
        size_t flen = ctlen + 2 + mlen;
        const RsFn *fn = find_fn(ctx->mod, mangled, flen);
        if (!fn || fn->param_count == 0) {
            static const char *const k_deref[2] = { "deref_mut", "deref" };
            const char *wdn = e->u.method_call.name;
            size_t wdl = e->u.method_call.name_len;
            bool want_mut_recv =
                (wdl >= 4 && memcmp(wdn + wdl - 4, "_mut", 4) == 0) ||
                (wdl == 15 && memcmp(wdn, "copy_from_slice", 15) == 0) ||
                (wdl == 16 && memcmp(wdn, "clone_from_slice", 16) == 0) ||
                (wdl == 15 && memcmp(wdn, "swap_with_slice", 15) == 0) ||
                (wdl == 11 && memcmp(wdn, "rotate_left", 11) == 0) ||
                (wdl == 12 && memcmp(wdn, "rotate_right", 12) == 0) ||
                (wdl == 4 && memcmp(wdn, "swap", 4) == 0);
            int deref_order[2] = { want_mut_recv ? 0 : 1, want_mut_recv ? 1 : 0 };
            for (int doi = 0; doi < 2 && (!fn || fn->param_count == 0); doi++) {
                int di = deref_order[doi];
                size_t dnl = strlen(k_deref[di]);
                char dm[1024];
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
                    } else if (ac == 1 && ((ml == 8 && memcmp(mn, "split_at", 8) == 0) ||
                                           (ml == 12 && memcmp(mn, "split_at_mut", 12) == 0))) {
                        RsTypeKind tt[2] = { RS_TY_SLICE, RS_TY_SLICE };
                        int ts[2] = { dsid, dsid };
                        rty = RS_TY_TUPLE;
                        rsid = rs_intern_tuple(ctx->mod, tt, ts, 2);
                        matched = true;
                    } else if (ac == 1 && ((ml == 15 && memcmp(mn, "copy_from_slice", 15) == 0) ||
                                           (ml == 15 && memcmp(mn, "swap_with_slice", 15) == 0) ||
                                           (ml == 16 && memcmp(mn, "clone_from_slice", 16) == 0) ||
                                           (ml == 11 && memcmp(mn, "rotate_left", 11) == 0) ||
                                           (ml == 12 && memcmp(mn, "rotate_right", 12) == 0))) {
                        rty = RS_TY_VOID; rsid = -1; matched = true;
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
            RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
            if (e->u.method_call.args.count == 0 &&
                e->u.method_call.name_len == 3 &&
                memcmp(e->u.method_call.name, "rev", 3) == 0 &&
                recv->type == RS_TY_STRUCT && recv->struct_id >= 0) {
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                e->array_len = recv->array_len;
                break;
            }
            bool derived_clone = e->u.method_call.args.count == 0 &&
                e->u.method_call.name_len == 5 &&
                memcmp(e->u.method_call.name, "clone", 5) == 0 &&
                ((recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                  (size_t)recv->struct_id < ctx->mod->struct_count &&
                  ctx->mod->structs[recv->struct_id].derive_clone) ||
                 (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                  (size_t)recv->struct_id < ctx->mod->enum_count &&
                  ctx->mod->enums[recv->struct_id].derive_clone));
            if (derived_clone) {
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = false;
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                e->array_len = recv->array_len;
                break;
            }
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if ((ml == 6 && memcmp(mn, "borrow", 6) == 0) ||
                (ml == 10 && memcmp(mn, "borrow_mut", 10) == 0) ||
                (ml == 4 && memcmp(mn, "lock", 4) == 0) ||
                (ml == 8 && memcmp(mn, "try_lock", 8) == 0) ||
                (ml == 4 && memcmp(mn, "read", 4) == 0) ||
                (ml == 5 && memcmp(mn, "write", 5) == 0) ||
                (ml == 6 && memcmp(mn, "unwrap", 6) == 0) ||
                (ml == 6 && memcmp(mn, "expect", 6) == 0) ||
                (ml == 9 && memcmp(mn, "unwrap_or", 9) == 0)) {
                e->u.method_call.name = "clone";
                e->u.method_call.name_len = 5;
                if ((e->u.method_call.receiver->type >= RS_TY_BOOL &&
                     e->u.method_call.receiver->type <= RS_TY_F64) ||
                    e->u.method_call.receiver->type == RS_TY_VOID ||
                    e->u.method_call.receiver->type == RS_TY_INFER ||
                    e->u.method_call.receiver->type == RS_TY_UNKNOWN) {
                    e->type = rs_type_unknown(ctx->mod, e->span,
                                              RS_SHIM_CHECK_METHOD_FALLBACK,
                                              "method fallback result unknown");
                    e->struct_id = -1;
                } else {
                    e->type = recv->type;
                    e->struct_id = recv->struct_id;
                    e->elem_type = recv->elem_type;
                    e->elem_struct_id = recv->elem_struct_id;
                    e->array_len = recv->array_len;
                }
                break;
            }
            RsTypeKind rk = RS_TY_VOID;
            if ((ml >= 3 && memcmp(mn, "is_", 3) == 0) ||
                (ml >= 4 && memcmp(mn, "has_", 4) == 0))
                rk = RS_TY_BOOL;
            else if ((ml == 3 && memcmp(mn, "len", 3) == 0) ||
                     (ml == 5 && memcmp(mn, "count", 5) == 0) ||
                     (ml == 8 && memcmp(mn, "capacity", 8) == 0))
                rk = RS_TY_USIZE;
            RsExpr *d = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT, e->span);
            d->type = rk;
            d->struct_id = -1;
            *e = *d;
            break;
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
        RsTypeKind types[RS_MAX_TUPLE];
        int sids[RS_MAX_TUPLE];
        RsTypeKind etypes[RS_MAX_TUPLE];
        int esids[RS_MAX_TUPLE];
        size_t alens[RS_MAX_TUPLE];
        size_t ainners[RS_MAX_TUPLE];
        size_t n = e->u.tuple_lit.elems.count;
        if (n > RS_MAX_TUPLE) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "too many tuple elements (max %d)",
                                   RS_MAX_TUPLE);
        }
        if (n == 0) {
            e->type = RS_TY_VOID;
            e->struct_id = -1;
            break;
        }
        for (size_t i = 0; i < n; i++) {
            RsExpr *el = e->u.tuple_lit.elems.items[i];
            check_expr(ctx, el);
            types[i] = el->type;
            sids[i] = el->struct_id;
            if (el->type == RS_TY_ARRAY) {
                etypes[i] = el->elem_type;
                esids[i] = el->elem_struct_id;
                alens[i] = el->array_len;
                ainners[i] = el->array_inner_len;
            } else {
                etypes[i] = RS_TY_INFER;
                esids[i] = -1;
                alens[i] = 0;
                ainners[i] = 0;
            }
        }
        e->type = RS_TY_TUPLE;
        e->struct_id = rs_intern_tuple_ex(ctx->mod, types, sids, etypes, esids,
                                          alens, ainners, n);
        break;
    }
    case RS_EXPR_TUPLE_INDEX: {
        check_expr(ctx, e->u.tuple_index.base);
        RsTypeKind bty = e->u.tuple_index.base->type;
        int tidx_sid = e->u.tuple_index.base->struct_id;
        if (bty == RS_TY_PTR && tidx_sid >= 0 &&
            (size_t)tidx_sid < ctx->mod->ptr_count) {
            const RsPtrDef *pd = &ctx->mod->ptrs[tidx_sid];
            if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_TUPLE ||
                pd->elem_type == RS_TY_ENUM) {
                bty = pd->elem_type;
                tidx_sid = pd->elem_struct_id;
            }
        }
        if (bty == RS_TY_STRUCT && tidx_sid >= 0 &&
            (size_t)tidx_sid < ctx->mod->struct_count) {
            int sid = tidx_sid;
            const RsStructDef *sd = &ctx->mod->structs[sid];
            size_t idx = e->u.tuple_index.index;
            if (idx >= sd->field_count || sd->fields[idx].name[0] != '_') {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "tuple index %zu out of range (len %zu)",
                                       idx, sd->field_count);
            }
            const RsStructField *sf = &sd->fields[idx];
            e->type = sf->type;
            e->struct_id = sf->struct_id;
            e->elem_type = sf->elem_type;
            e->elem_struct_id = sf->elem_struct_id;
            e->array_len = sf->array_len;
            e->array_inner_len = sf->array_inner_len;
            break;
        }
        if (bty != RS_TY_TUPLE || tidx_sid < 0 ||
            (size_t)tidx_sid >= ctx->mod->tuple_count) {
            /* Generic/placeholder return types are often approximated; keep
             * destructuring usable instead of rejecting the index. */
            RS_SHIM(RS_SHIM_CHECK_TUPLE_INDEX_FALLBACK, e->span);
            e->type = rs_type_is_unresolved(bty) ? bty : RS_TY_INFER;
            e->struct_id = -1;
            break;
        }
        int tid = tidx_sid;
        const RsTupleDef *td = &ctx->mod->tuples[tid];
        if (e->u.tuple_index.index >= td->count) {
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "tuple index %zu out of range (len %zu)",
                                   e->u.tuple_index.index, td->count);
        }
        e->type = td->types[e->u.tuple_index.index];
        e->struct_id = td->struct_ids[e->u.tuple_index.index];
        e->elem_type = td->elem_types[e->u.tuple_index.index];
        e->elem_struct_id = td->elem_struct_ids[e->u.tuple_index.index];
        e->array_len = td->array_lens[e->u.tuple_index.index];
        e->array_inner_len = td->array_inner_lens[e->u.tuple_index.index];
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
    case RS_EXPR_AWAIT: {
        check_expr(ctx, e->u.await_expr.expr);
        const RsExpr *inner = e->u.await_expr.expr;
        e->type = inner->type;
        e->struct_id = inner->struct_id;
        e->elem_type = inner->elem_type;
        e->elem_struct_id = inner->elem_struct_id;
        e->array_len = inner->array_len;
        break;
    }
    case RS_EXPR_TRY: {
        check_expr(ctx, e->u.try_expr.expr);
        if (e->u.try_expr.expr->type != RS_TY_ENUM ||
            e->u.try_expr.expr->struct_id < 0 ||
            (size_t)e->u.try_expr.expr->struct_id >= ctx->mod->enum_count) {
            e->u.try_expr.ok_variant = 0;
            if (e->u.try_expr.expr->type == RS_TY_UNKNOWN) {
                e->type = RS_TY_UNKNOWN;
            } else {
                e->type = rs_type_unknown(ctx->mod, e->span,
                                          RS_SHIM_CHECK_PLACEHOLDER_TYPES,
                                          "try operator on unresolved enum");
            }
            e->struct_id = -1;
            break;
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
}

static void refine_local_binding_type(RsCheckCtx *ctx, RsExpr *e,
                                      RsTypeKind ty, int sid) {
    if (!e) return;
    if (e->kind == RS_EXPR_VAR && e->binding < ctx->sym_count) {
        RsSym *sym = &ctx->syms[e->binding];
        sym->type = ty;
        sym->struct_id = sid;
        if (sym->decl && sym->decl->kind == RS_STMT_LET) {
            sym->decl->u.let_s.type = ty;
            sym->decl->u.let_s.struct_id = sid;
            RsExpr *init = sym->decl->u.let_s.init;
            if (init && (rs_type_is_unresolved(init->type) ||
                         init->type == RS_TY_UNKNOWN ||
                         (init->kind == RS_EXPR_STRUCT_LIT &&
                          init->struct_id != sid)))
                contextualize_expr(ctx->mod, init, ty, sid);
        }
        e->type = ty;
        e->struct_id = sid;
    }
}

static void infer_unresolved_assignment(RsCheckCtx *ctx, RsStmt *s) {
    if (s->binding >= ctx->sym_count) return;
    RsExpr *val = s->u.assign_s.value;
    if (!val || rs_type_is_unresolved(val->type) || val->type == RS_TY_VOID)
        return;
    RsSym *sym = &ctx->syms[s->binding];
    if (!rs_type_is_unresolved(sym->type)) return;
    sym->type = val->type;
    sym->struct_id = val->struct_id;
    sym->elem_type = val->elem_type;
    sym->elem_struct_id = val->elem_struct_id;
    sym->array_len = val->array_len;
    if (sym->decl && sym->decl->kind == RS_STMT_LET) {
        sym->decl->u.let_s.type = val->type;
        sym->decl->u.let_s.struct_id = val->struct_id;
        sym->decl->u.let_s.elem_type = val->elem_type;
        sym->decl->u.let_s.elem_struct_id = val->elem_struct_id;
        sym->decl->u.let_s.array_len = val->array_len;
    }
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
            if (ty != RS_TY_INFER)
                contextualize_expr(ctx->mod, s->u.let_s.init, ty, sid);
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
        if (ty == RS_TY_INFER) {
            ty = rs_type_unknown(ctx->mod, s->span, RS_SHIM_CHECK_LET_UNKNOWN,
                                 "let binding type unresolved");
        }
        s->u.let_s.type = ty;
        s->u.let_s.struct_id = sid;
        s->u.let_s.elem_type = ety;
        s->u.let_s.elem_struct_id = esid;
        s->u.let_s.array_len = alen;
        bool bind_mut = s->u.let_s.is_mut;
        if (!bind_mut && s->u.let_s.init) {
            const RsExpr *init = s->u.let_s.init;
            if (init->type == RS_TY_PTR && init->struct_id >= 0 &&
                (size_t)init->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[init->struct_id].is_mut)
                bind_mut = true;
            else if (check_expr_is_mut_place(ctx, init))
                bind_mut = true;
            if (bind_mut) RS_SHIM(RS_SHIM_CHECK_LET_MUT_FROM_PROJ, s->span);
        }
        push_sym_full(ctx, s->u.let_s.name, s->u.let_s.name_len,
                      bind_mut, ty, sid, ety, esid, alen, s->span);
        ctx->syms[ctx->sym_count - 1].decl = s;
        break;
    }
    case RS_STMT_ASSIGN: {
        if (s->u.assign_s.generic_target) {
            RsExpr *tgt = s->u.assign_s.target;
            check_expr(ctx, tgt);
            bool has_deref = false;
            const RsExpr *root = tgt;
            for (;;) {
                if (root->kind == RS_EXPR_FIELD) root = root->u.field.base;
                else if (root->kind == RS_EXPR_TUPLE_INDEX) root = root->u.tuple_index.base;
                else if (root->kind == RS_EXPR_INDEX) root = root->u.index.base;
                else if (root->kind == RS_EXPR_UNARY &&
                         root->u.unary.op == RS_UN_DEREF) {
                    has_deref = true;
                    root = root->u.unary.operand;
                } else break;
            }
            if (root->kind == RS_EXPR_VAR) {
                s->binding = root->binding;
                if (!has_deref) {
                    const RsSym *sym = &ctx->syms[root->binding];
                    bool indirect_mut = rs_type_is_unresolved(sym->type) ||
                        (sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
                         (size_t)sym->struct_id < ctx->mod->ptr_count &&
                         ctx->mod->ptrs[sym->struct_id].is_mut);
                    if (!sym->is_mut && !indirect_mut &&
                        !check_expr_is_mut_place(ctx, tgt)) {
                        cf_micro_diag_error_at(s->span.line, s->span.col,
                                               "cannot assign to immutable variable '%.*s'",
                                               (int)root->u.var.len, root->u.var.name);
                    }
                }
            }
            {
                RsTypeKind vty = tgt->type;
                int vsid = tgt->struct_id;
                if (vty == RS_TY_PTR && vsid >= 0 &&
                    (size_t)vsid < ctx->mod->ptr_count) {
                    const RsPtrDef *pd = &ctx->mod->ptrs[vsid];
                    if (pd->elem_type == RS_TY_ENUM || pd->elem_type == RS_TY_STRUCT) {
                        vty = pd->elem_type;
                        vsid = pd->elem_struct_id;
                    }
                }
                if (vty == RS_TY_ENUM || vty == RS_TY_STRUCT)
                    contextualize_expr(ctx->mod, s->u.assign_s.value, vty, vsid);
            }
            check_expr(ctx, s->u.assign_s.value);
            if (!has_deref && tgt->kind == RS_EXPR_VAR)
                infer_unresolved_assignment(ctx, s);
            break;
        }
        if (s->u.assign_s.is_deref) {
            RsExpr *ptr = s->u.assign_s.deref_target;
            check_expr(ctx, ptr);
            if (ptr->type == RS_TY_TUPLE) {
                check_expr(ctx, s->u.assign_s.value);
                break;
            }
            if (ptr->type == RS_TY_PTR &&
                (ptr->struct_id < 0 || (size_t)ptr->struct_id >= ctx->mod->ptr_count ||
                 !ctx->mod->ptrs[ptr->struct_id].is_mut))
                cf_micro_diag_error_at(s->span.line, s->span.col, "expected mutable pointer");
            RsTypeKind vty = ptr->type;
            int vsid = ptr->struct_id;
            if (ptr->type == RS_TY_PTR && ptr->struct_id >= 0 &&
                (size_t)ptr->struct_id < ctx->mod->ptr_count) {
                const RsPtrDef *pd = &ctx->mod->ptrs[ptr->struct_id];
                vty = pd->elem_type;
                vsid = pd->elem_struct_id;
            } else if (ptr->type == RS_TY_STRUCT && ptr->struct_id >= 0 &&
                       (size_t)ptr->struct_id < ctx->mod->struct_count) {
                const RsFn *dfn = find_op_fn(ctx, ptr->struct_id, "deref", 1);
                if (dfn) {
                    vty = dfn->ret_type;
                    vsid = dfn->ret_struct_id;
                    if (vty == RS_TY_PTR && vsid >= 0 &&
                        (size_t)vsid < ctx->mod->ptr_count) {
                        const RsPtrDef *dpd = &ctx->mod->ptrs[vsid];
                        vty = dpd->elem_type;
                        vsid = dpd->elem_struct_id;
                    }
                }
            }
            if (vty == RS_TY_ENUM || vty == RS_TY_STRUCT)
                contextualize_expr(ctx->mod, s->u.assign_s.value,
                                   vty, vsid);
            check_expr(ctx, s->u.assign_s.value);
            break;
        }
        const RsSym *sym = find_sym(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
        if (!sym) {
            int gcid = rs_find_const(ctx->mod, s->u.assign_s.name,
                                     s->u.assign_s.name_len);
            if (gcid < 0) {
                for (size_t ci = 0; ci < ctx->mod->const_count; ci++) {
                    const RsConstDef *cd = &ctx->mod->consts[ci];
                    if (cd->name_len > s->u.assign_s.name_len + 2 &&
                        memcmp(cd->name + cd->name_len - s->u.assign_s.name_len - 2,
                               "__", 2) == 0 &&
                        memcmp(cd->name + cd->name_len - s->u.assign_s.name_len,
                               s->u.assign_s.name, s->u.assign_s.name_len) == 0) {
                        gcid = (int)ci;
                        break;
                    }
                }
            }
            if (gcid >= 0) {
                const RsConstDef *gcd = &ctx->mod->consts[gcid];
                RsTypeKind vty = gcd->type;
                int vsid = gcd->struct_id;
                if (vty == RS_TY_ENUM || vty == RS_TY_STRUCT)
                    contextualize_expr(ctx->mod, s->u.assign_s.value, vty, vsid);
                check_expr(ctx, s->u.assign_s.value);
                s->u.assign_s.global_assign = true;
                break;
            }
            cf_micro_diag_error_at(s->span.line, s->span.col,
                                   "undefined variable '%.*s'",
                                   (int)s->u.assign_s.name_len, s->u.assign_s.name);
        }
        s->binding = sym - ctx->syms;
        bool indirect_mut = rs_type_is_unresolved(sym->type) ||
            (sym->type == RS_TY_SLICE && sym->struct_id >= 0 &&
             (size_t)sym->struct_id < ctx->mod->slice_count &&
             ctx->mod->slices[sym->struct_id].is_mut) ||
            (sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
             (size_t)sym->struct_id < ctx->mod->ptr_count &&
             ctx->mod->ptrs[sym->struct_id].is_mut);
        if (s->u.assign_s.field || s->u.assign_s.index || s->u.assign_s.op != RS_ASSIGN_EQ) {
            bool is_mut_slice_idx = (s->u.assign_s.index && !s->u.assign_s.field &&
                                     sym->type == RS_TY_SLICE && sym->struct_id >= 0 &&
                                     (size_t)sym->struct_id < ctx->mod->slice_count &&
                                     ctx->mod->slices[sym->struct_id].is_mut);
            if (!is_mut_slice_idx && !indirect_mut &&
                (!sym->is_mut || (s->u.assign_s.index && sym->type == RS_TY_SLICE))) {
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "cannot assign to immutable variable '%.*s'",
                                       (int)s->u.assign_s.name_len, s->u.assign_s.name);
            }
        }
        int assign_struct_id = sym->struct_id;
        bool assign_tuple_field = false;
        if (s->u.assign_s.field && sym->type == RS_TY_TUPLE &&
            sym->struct_id >= 0 && (size_t)sym->struct_id < ctx->mod->tuple_count) {
            const char *fn = s->u.assign_s.field;
            size_t fl = s->u.assign_s.field_len;
            size_t pos = 0;
            if (pos < fl && fn[pos] == '_') pos++;
            unsigned idx = 0;
            bool ok = pos < fl;
            while (pos < fl) {
                if (fn[pos] < '0' || fn[pos] > '9') { ok = false; break; }
                idx = idx * 10 + (unsigned)(fn[pos] - '0');
                pos++;
            }
            if (ok && idx < ctx->mod->tuples[sym->struct_id].count) {
                s->u.assign_s.field_index = idx;
                assign_tuple_field = true;
            }
        }
        if (s->u.assign_s.field && !assign_tuple_field) {
            bool unresolved_field_base = rs_type_is_unresolved(sym->type) ||
                (sym->type == RS_TY_PTR && assign_struct_id >= 0 &&
                 (size_t)assign_struct_id < ctx->mod->ptr_count &&
                 rs_type_is_unresolved(ctx->mod->ptrs[assign_struct_id].elem_type));
            if (unresolved_field_base) {
                RS_SHIM(RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, s->span);
                s->u.assign_s.field_index = 0;
            } else {
                if (sym->type == RS_TY_PTR && assign_struct_id >= 0 &&
                    (size_t)assign_struct_id < ctx->mod->ptr_count &&
                    ctx->mod->ptrs[assign_struct_id].elem_type == RS_TY_STRUCT) {
                    assign_struct_id = ctx->mod->ptrs[assign_struct_id].elem_struct_id;
                } else if (sym->type != RS_TY_STRUCT) {
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "field assignment on non-struct variable '%.*s'",
                                           (int)s->u.assign_s.name_len, s->u.assign_s.name);
                }
                int fid = find_field(ctx->mod, assign_struct_id, s->u.assign_s.field, s->u.assign_s.field_len);
                if (fid < 0 && assign_struct_id >= 0 &&
                    (size_t)assign_struct_id < ctx->mod->struct_count) {
                    const RsStructDef *bsd = &ctx->mod->structs[assign_struct_id];
                    if (bsd->name_len >= 3 && memcmp(bsd->name, "Box", 3) == 0 &&
                        bsd->field_count >= 1 &&
                        bsd->fields[0].elem_type == RS_TY_STRUCT &&
                        bsd->fields[0].elem_struct_id >= 0 &&
                        (size_t)bsd->fields[0].elem_struct_id < ctx->mod->struct_count) {
                        assign_struct_id = bsd->fields[0].elem_struct_id;
                        fid = find_field(ctx->mod, assign_struct_id,
                                         s->u.assign_s.field, s->u.assign_s.field_len);
                    }
                }
                if (fid < 0) {
                    const RsStructDef *sd = &ctx->mod->structs[assign_struct_id];
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "struct '%.*s' has no field '%.*s'",
                                           (int)sd->name_len, sd->name,
                                           (int)s->u.assign_s.field_len, s->u.assign_s.field);
                }
                s->u.assign_s.field_index = fid;
            }
        }
        if (s->u.assign_s.index) {
            if (s->u.assign_s.field) {
                unsigned fid = s->u.assign_s.field_index;
                RsTypeKind fty = ctx->mod->structs[assign_struct_id].fields[fid].type;
                if (fty != RS_TY_ARRAY && fty != RS_TY_SLICE &&
                    !rs_type_is_unresolved(fty) && fty != RS_TY_PTR &&
                    fty != RS_TY_STRUCT) {
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "index assignment on non-array/slice field '%.*s'",
                                           (int)s->u.assign_s.field_len, s->u.assign_s.field);
                }
            } else if (sym->type != RS_TY_ARRAY && sym->type != RS_TY_SLICE &&
                       !rs_type_is_unresolved(sym->type) && sym->type != RS_TY_PTR &&
                       sym->type != RS_TY_STRUCT) {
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
        if (assign_tuple_field && !s->u.assign_s.index &&
            s->u.assign_s.op == RS_ASSIGN_EQ) {
            const RsTupleDef *td = &ctx->mod->tuples[sym->struct_id];
            unsigned idx = s->u.assign_s.field_index;
            if (idx < td->count)
                contextualize_expr(ctx->mod, s->u.assign_s.value,
                                   td->types[idx], td->struct_ids[idx]);
        }
        if (s->u.assign_s.field && !assign_tuple_field &&
            !s->u.assign_s.index &&
            s->u.assign_s.op == RS_ASSIGN_EQ &&
            assign_struct_id >= 0 &&
            (size_t)assign_struct_id < ctx->mod->struct_count) {
            unsigned fid = s->u.assign_s.field_index;
            if (fid < ctx->mod->structs[assign_struct_id].field_count) {
                const RsStructField *sf =
                    &ctx->mod->structs[assign_struct_id].fields[fid];
                RsTypeKind vty = sf->type;
                int vsid = sf->struct_id;
                if (vty == RS_TY_PTR && vsid >= 0 &&
                    (size_t)vsid < ctx->mod->ptr_count &&
                    (ctx->mod->ptrs[vsid].elem_type == RS_TY_STRUCT ||
                     ctx->mod->ptrs[vsid].elem_type == RS_TY_ENUM)) {
                    vty = ctx->mod->ptrs[vsid].elem_type;
                    vsid = ctx->mod->ptrs[vsid].elem_struct_id;
                }
                if (vty == RS_TY_ENUM || vty == RS_TY_STRUCT)
                    contextualize_expr(ctx->mod, s->u.assign_s.value, vty, vsid);
            }
        }
        check_expr(ctx, s->u.assign_s.value);
        if (!s->u.assign_s.is_deref && !s->u.assign_s.field &&
            !s->u.assign_s.index && !s->u.assign_s.target &&
            s->u.assign_s.op == RS_ASSIGN_EQ) {
            RsExpr *val = s->u.assign_s.value;
            bool sym_opt_tpl = sym->type == RS_TY_ENUM &&
                sym->struct_id >= 0 &&
                (size_t)sym->struct_id < ctx->mod->enum_count &&
                ctx->mod->enums[sym->struct_id].name_len == 6 &&
                (memcmp(ctx->mod->enums[sym->struct_id].name, "Option", 6) == 0 ||
                 memcmp(ctx->mod->enums[sym->struct_id].name, "Result", 6) == 0);
            bool val_opt_inst = val && val->type == RS_TY_ENUM &&
                val->struct_id >= 0 &&
                (size_t)val->struct_id < ctx->mod->enum_count &&
                ctx->mod->enums[val->struct_id].name_len > 8 &&
                memcmp(ctx->mod->enums[val->struct_id].name, "Option", 6) == 0 &&
                ctx->mod->enums[val->struct_id].name[6] == '_' &&
                ctx->mod->enums[val->struct_id].name[7] == '_';
            bool sym_vec_empty = sym->type == RS_TY_STRUCT &&
                sym->struct_id >= 0 &&
                (size_t)sym->struct_id < ctx->mod->struct_count &&
                type_name_starts_with_ident(ctx->mod->structs[sym->struct_id].name,
                                           ctx->mod->structs[sym->struct_id].name_len,
                                           "Vec") &&
                sym->decl && sym->decl->kind == RS_STMT_LET &&
                sym->decl->u.let_s.init &&
                sym->decl->u.let_s.init->kind == RS_EXPR_VEC_LIT &&
                !sym->decl->u.let_s.init->u.vec_lit.is_repeat &&
                sym->decl->u.let_s.init->u.vec_lit.elems.count == 0;
            bool val_vec = val && val->type == RS_TY_STRUCT &&
                val->struct_id >= 0 &&
                (size_t)val->struct_id < ctx->mod->struct_count &&
                type_name_starts_with_ident(ctx->mod->structs[val->struct_id].name,
                                           ctx->mod->structs[val->struct_id].name_len,
                                           "Vec");
            if ((sym_opt_tpl && val_opt_inst) || (sym_vec_empty && val_vec)) {
                RsTypeKind vt = val->type;
                int vsid = val->struct_id;
                RsSym *msym = (RsSym *)sym;
                msym->type = vt;
                msym->struct_id = vsid;
                if (msym->decl && msym->decl->kind == RS_STMT_LET) {
                    msym->decl->u.let_s.type = vt;
                    msym->decl->u.let_s.struct_id = vsid;
                    if (msym->decl->u.let_s.init)
                        contextualize_expr(ctx->mod, msym->decl->u.let_s.init,
                                           vt, vsid);
                }
            } else {
                infer_unresolved_assignment(ctx, s);
            }
        }
        break;
    }
    case RS_STMT_EXPR:
        check_expr(ctx, s->u.expr);
        break;
    case RS_STMT_RETURN:
        if (s->u.ret_expr) {
            if (ctx->fn)
                contextualize_expr(ctx->mod, s->u.ret_expr,
                                   ctx->fn->ret_type, ctx->fn->ret_struct_id);
            check_expr(ctx, s->u.ret_expr);
        }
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
    case RS_STMT_BLOCK:
        check_block(ctx, &s->u.block_s);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
}

static void check_block(RsCheckCtx *ctx, RsBlock *blk) {
    size_t saved = ctx->sym_count;
    for (size_t i = 0; i < blk->count; i++) {
        check_stmt(ctx, blk->items[i]);
    }
    if (blk->tail) {
        if (ctx->fn && blk == &ctx->fn->body) {
            contextualize_expr(ctx->mod, blk->tail,
                               ctx->fn->ret_type, ctx->fn->ret_struct_id);
            if (blk->tail->kind == RS_EXPR_VAR &&
                !rs_type_is_unresolved(ctx->fn->ret_type))
                refine_local_by_name(ctx, blk->tail->u.var.name,
                                     blk->tail->u.var.len,
                                     ctx->fn->ret_type,
                                     ctx->fn->ret_struct_id);
        }
        check_expr(ctx, blk->tail);
    }
    ctx->sym_count = saved;
}

static void retype_returns_block(RsModule *mod, const RsBlock *blk,
                                 RsTypeKind ty, int sid);

static void retype_returns_expr(RsModule *mod, RsExpr *e,
                                RsTypeKind ty, int sid) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_IF:
        retype_returns_block(mod, &e->u.if_expr.then_blk, ty, sid);
        if (e->u.if_expr.has_else)
            retype_returns_block(mod, &e->u.if_expr.else_blk, ty, sid);
        break;
    case RS_EXPR_MATCH:
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
            retype_returns_expr(mod, e->u.match_expr.arms[i].body, ty, sid);
        break;
    default: break;
    }
}

static bool is_template_option_result(RsModule *mod, RsTypeKind ty, int sid) {
    if (ty != RS_TY_ENUM || sid < 0 || (size_t)sid >= mod->enum_count)
        return false;
    const RsEnumDef *ed = &mod->enums[sid];
    return (ed->name_len == 6 && (memcmp(ed->name, "Option", 6) == 0 ||
                                  memcmp(ed->name, "Result", 6) == 0));
}

static bool concrete_return_type(RsModule *mod, const RsExpr *e,
                                 RsTypeKind *rty, int *rsid) {
    if (!e) return false;
    RsTypeKind ty = e->type;
    int sid = e->struct_id;
    if (rs_type_is_unresolved(ty) || ty == RS_TY_VOID)
        return false;
    if (is_template_option_result(mod, ty, sid))
        return false;
    *rty = ty;
    *rsid = sid;
    return true;
}

static void find_concrete_return_expr(RsModule *mod, const RsExpr *e,
                                      RsTypeKind *rty, int *rsid, bool *found);

static void find_concrete_return_block(RsModule *mod, const RsBlock *blk,
                                       RsTypeKind *rty, int *rsid, bool *found) {
    if (!blk || *found) return;
    for (size_t i = 0; i < blk->count && !*found; i++) {
        const RsStmt *st = blk->items[i];
        if (!st) continue;
        switch (st->kind) {
        case RS_STMT_RETURN:
            if (concrete_return_type(mod, st->u.ret_expr, rty, rsid))
                *found = true;
            break;
        case RS_STMT_LET:
            find_concrete_return_expr(mod, st->u.let_s.init, rty, rsid, found);
            break;
        case RS_STMT_ASSIGN:
            find_concrete_return_expr(mod, st->u.assign_s.value, rty, rsid, found);
            break;
        case RS_STMT_EXPR:
            find_concrete_return_expr(mod, st->u.expr, rty, rsid, found);
            break;
        case RS_STMT_IF:
            find_concrete_return_expr(mod, st->u.if_s.cond, rty, rsid, found);
            find_concrete_return_block(mod, &st->u.if_s.then_blk, rty, rsid, found);
            if (st->u.if_s.has_else)
                find_concrete_return_block(mod, &st->u.if_s.else_blk, rty, rsid, found);
            break;
        case RS_STMT_WHILE:
            find_concrete_return_expr(mod, st->u.while_s.cond, rty, rsid, found);
            find_concrete_return_block(mod, &st->u.while_s.body, rty, rsid, found);
            break;
        case RS_STMT_FOR:
            find_concrete_return_expr(mod, st->u.for_s.start, rty, rsid, found);
            find_concrete_return_expr(mod, st->u.for_s.end, rty, rsid, found);
            find_concrete_return_block(mod, &st->u.for_s.body, rty, rsid, found);
            break;
        case RS_STMT_LOOP:
            find_concrete_return_block(mod, &st->u.loop_s.body, rty, rsid, found);
            break;
        case RS_STMT_BLOCK:
            find_concrete_return_block(mod, &st->u.block_s, rty, rsid, found);
            break;
        default:
            break;
        }
    }
    if (!*found && blk->tail) {
        if (concrete_return_type(mod, blk->tail, rty, rsid)) {
            *found = true;
            return;
        }
        find_concrete_return_expr(mod, blk->tail, rty, rsid, found);
    }
}

static void find_concrete_return_expr(RsModule *mod, const RsExpr *e,
                                      RsTypeKind *rty, int *rsid, bool *found) {
    if (!e || *found) return;
    switch (e->kind) {
    case RS_EXPR_IF:
        find_concrete_return_expr(mod, e->u.if_expr.cond, rty, rsid, found);
        find_concrete_return_block(mod, &e->u.if_expr.then_blk, rty, rsid, found);
        if (e->u.if_expr.has_else)
            find_concrete_return_block(mod, &e->u.if_expr.else_blk, rty, rsid, found);
        break;
    case RS_EXPR_MATCH:
        find_concrete_return_expr(mod, e->u.match_expr.subject, rty, rsid, found);
        for (size_t i = 0; i < e->u.match_expr.arm_count && !*found; i++) {
            find_concrete_return_expr(mod, e->u.match_expr.arms[i].guard, rty, rsid, found);
            find_concrete_return_expr(mod, e->u.match_expr.arms[i].body, rty, rsid, found);
        }
        break;
    case RS_EXPR_CALL:
        find_concrete_return_expr(mod, e->u.call.callee_expr, rty, rsid, found);
        for (size_t i = 0; i < e->u.call.args.count && !*found; i++)
            find_concrete_return_expr(mod, e->u.call.args.items[i], rty, rsid, found);
        break;
    case RS_EXPR_METHOD_CALL:
        find_concrete_return_expr(mod, e->u.method_call.receiver, rty, rsid, found);
        for (size_t i = 0; i < e->u.method_call.args.count && !*found; i++)
            find_concrete_return_expr(mod, e->u.method_call.args.items[i], rty, rsid, found);
        break;
    case RS_EXPR_UNARY:
        find_concrete_return_expr(mod, e->u.unary.operand, rty, rsid, found);
        break;
    case RS_EXPR_BINARY:
        find_concrete_return_expr(mod, e->u.binary.lhs, rty, rsid, found);
        find_concrete_return_expr(mod, e->u.binary.rhs, rty, rsid, found);
        break;
    case RS_EXPR_CAST:
        find_concrete_return_expr(mod, e->u.cast.expr, rty, rsid, found);
        break;
    case RS_EXPR_FIELD:
        find_concrete_return_expr(mod, e->u.field.base, rty, rsid, found);
        break;
    case RS_EXPR_INDEX:
        find_concrete_return_expr(mod, e->u.index.base, rty, rsid, found);
        find_concrete_return_expr(mod, e->u.index.index, rty, rsid, found);
        find_concrete_return_expr(mod, e->u.index.hi, rty, rsid, found);
        break;
    case RS_EXPR_TUPLE_INDEX:
        find_concrete_return_expr(mod, e->u.tuple_index.base, rty, rsid, found);
        break;
    case RS_EXPR_BORROW:
        find_concrete_return_expr(mod, e->u.borrow.expr, rty, rsid, found);
        break;
    case RS_EXPR_TRY:
        find_concrete_return_expr(mod, e->u.try_expr.expr, rty, rsid, found);
        break;
    case RS_EXPR_AWAIT:
        find_concrete_return_expr(mod, e->u.await_expr.expr, rty, rsid, found);
        break;
    case RS_EXPR_ASSERT:
        find_concrete_return_expr(mod, e->u.assert_expr.cond, rty, rsid, found);
        break;
    case RS_EXPR_RANGE:
        find_concrete_return_expr(mod, e->u.range_expr.lo, rty, rsid, found);
        find_concrete_return_expr(mod, e->u.range_expr.hi, rty, rsid, found);
        break;
    case RS_EXPR_AT_PATTERN:
        find_concrete_return_expr(mod, e->u.at_pattern.subpat, rty, rsid, found);
        break;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count && !*found; i++)
            find_concrete_return_expr(mod, e->u.array_lit.elems.items[i], rty, rsid, found);
        break;
    case RS_EXPR_ARRAY_REPEAT:
        find_concrete_return_expr(mod, e->u.array_repeat.val, rty, rsid, found);
        break;
    case RS_EXPR_VEC_LIT:
        for (size_t i = 0; i < e->u.vec_lit.elems.count && !*found; i++)
            find_concrete_return_expr(mod, e->u.vec_lit.elems.items[i], rty, rsid, found);
        find_concrete_return_expr(mod, e->u.vec_lit.repeat_val, rty, rsid, found);
        find_concrete_return_expr(mod, e->u.vec_lit.repeat_count, rty, rsid, found);
        break;
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count && !*found; i++)
            find_concrete_return_expr(mod, e->u.tuple_lit.elems.items[i], rty, rsid, found);
        break;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count && !*found; i++)
            find_concrete_return_expr(mod, e->u.struct_lit.fields[i].value, rty, rsid, found);
        break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call)
            for (size_t i = 0; i < e->u.path.args.count && !*found; i++)
                find_concrete_return_expr(mod, e->u.path.args.items[i], rty, rsid, found);
        if (e->u.path.is_struct_lit)
            for (size_t i = 0; i < e->u.path.field_count && !*found; i++)
                find_concrete_return_expr(mod, e->u.path.fields[i].value, rty, rsid, found);
        break;
    default:
        break;
    }
}

static void retype_returns_block(RsModule *mod, const RsBlock *blk,
                                 RsTypeKind ty, int sid) {
    if (!blk) return;
    for (size_t i = 0; i < blk->count; i++) {
        RsStmt *st = blk->items[i];
        if (!st) continue;
        switch (st->kind) {
        case RS_STMT_RETURN:
            if (st->u.ret_expr)
                contextualize_expr(mod, st->u.ret_expr, ty, sid);
            break;
        case RS_STMT_IF:
            retype_returns_block(mod, &st->u.if_s.then_blk, ty, sid);
            if (st->u.if_s.has_else)
                retype_returns_block(mod, &st->u.if_s.else_blk, ty, sid);
            break;
        case RS_STMT_WHILE:
            retype_returns_block(mod, &st->u.while_s.body, ty, sid);
            break;
        case RS_STMT_FOR:
            retype_returns_block(mod, &st->u.for_s.body, ty, sid);
            break;
        case RS_STMT_LOOP:
            retype_returns_block(mod, &st->u.loop_s.body, ty, sid);
            break;
        case RS_STMT_BLOCK:
            retype_returns_block(mod, &st->u.block_s, ty, sid);
            break;
        case RS_STMT_EXPR:
            retype_returns_expr(mod, st->u.expr, ty, sid);
            break;
        default: break;
        }
    }
    retype_returns_expr(mod, blk->tail, ty, sid);
    if (blk->tail) contextualize_expr(mod, blk->tail, ty, sid);
}

static void check_fn_once(RsModule *mod, RsFn *fn) {
    if (fn->checked) return;
    fn->checked = true;
    if (fn->module_id >= 0 && !rs_module_crate_active(fn->module_id))
        return;
    RsCheckCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod = mod;
    ctx.fn = fn;
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        bool can_mut = p->is_mut;
        if (p->type == RS_TY_SLICE && p->struct_id >= 0 &&
            (size_t)p->struct_id < mod->slice_count) {
            const RsSliceDef *sd = &mod->slices[p->struct_id];
            push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                          p->struct_id, sd->elem_type, sd->elem_struct_id, 0, p->span);
        } else {
            push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                          p->struct_id, p->elem_type, p->elem_struct_id,
                          p->array_len, p->span);
            ctx.syms[ctx.sym_count - 1].array_inner_len = p->array_inner_len;
        }
    }
    int saved_ctor_mod = s_ctor_module_id;
    const char *saved_ctor_path = s_ctor_source_path;
    const char *saved_ctor_source = s_ctor_source;
    s_ctor_module_id = fn->module_id;
    s_ctor_source_path = fn->source_path;
    s_ctor_source = fn->source;
    check_block(&ctx, &fn->body);
    if (fn->inferred_ret) {
        bool keep_abstract_iter = fn->ret_type == RS_TY_STRUCT &&
            fn->ret_struct_id >= 0 &&
            (size_t)fn->ret_struct_id < mod->struct_count &&
            mod->structs[fn->ret_struct_id].iter_def > 0;
        if (keep_abstract_iter) {
            int ider = mod->structs[fn->ret_struct_id].iter_def - 1;
            if (ider < 0 || (size_t)ider >= mod->iter_count ||
                mod->iters[ider].kind != RS_ITER_ABSTRACT)
                keep_abstract_iter = false;
        }
        const RsExpr *tail = fn->body.tail;
        bool tail_iter_struct = tail && tail->type == RS_TY_STRUCT &&
            tail->struct_id >= 0 &&
            (size_t)tail->struct_id < mod->struct_count &&
            mod->structs[tail->struct_id].iter_def > 0;
        if (keep_abstract_iter && !tail_iter_struct) {
            /* Keep the explicit `impl Iterator<Item = ...>` signature when
             * the body is lowered through an opaque adapter. */
        } else if (!fn->body.tail) {
            fn->ret_type = RS_TY_VOID;
            fn->ret_struct_id = -1;
        } else if (fn->body.tail->type == RS_TY_VOID) {
            fn->ret_type = RS_TY_VOID;
            fn->ret_struct_id = -1;
        } else if (!rs_type_is_unresolved(fn->body.tail->type)) {
            RsTypeKind rty = fn->body.tail->type;
            int rsid = fn->body.tail->struct_id;
            if (is_template_option_result(mod, rty, rsid)) {
                RsTypeKind found_ty = RS_TY_INFER;
                int found_sid = -1;
                bool found = false;
                find_concrete_return_block(mod, &fn->body, &found_ty, &found_sid,
                                           &found);
                if (found) { rty = found_ty; rsid = found_sid; }
            }
            fn->ret_type = rty;
            fn->ret_struct_id = rsid;
            if (fn->ret_type == RS_TY_ENUM && fn->ret_struct_id >= 0)
                retype_returns_block(mod, &fn->body, fn->ret_type,
                                     fn->ret_struct_id);
            if (fn->ret_type == RS_TY_ENUM && fn->ret_struct_id >= 0 &&
                (size_t)fn->ret_struct_id < mod->enum_count) {
                RsEnumDef *red = &mod->enums[fn->ret_struct_id];
                for (size_t vi = 0; vi < red->variant_count; vi++) {
                    RsEnumVariant *v = &red->variants[vi];
                    if (v->has_payload &&
                        rs_type_is_unresolved(v->payload_type)) {
                        v->payload_type = RS_TY_VOID;
                        v->payload_struct_id = -1;
                    }
                }
            }
        }
    }
    s_ctor_module_id = saved_ctor_mod;
    s_ctor_source_path = saved_ctor_path;
    s_ctor_source = saved_ctor_source;
}

static void check_trait_impls(RsModule *mod) {
    /* Verify every `impl Trait for Type` covers all required trait methods. */
    for (size_t i = 0; i < mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &mod->trait_impls[i];
        if (is_known_builtin_trait(ti->trait_name, ti->trait_len))
            continue;
        int tid = rs_find_trait(mod, ti->trait_name, ti->trait_len);
        if (tid < 0) {
            cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                   "unknown trait '%.*s'",
                                   (int)ti->trait_len, ti->trait_name);
        }
        const RsTraitDef *td = &mod->traits[tid];
        for (size_t m = 0; m < td->method_count; m++) {
            const RsTraitMethodSig *sig = &td->methods[m];
            char mangled[1024];
            size_t tlen = ti->type_len < 400 ? ti->type_len : 400;
            size_t mlen = sig->name_len < 80 ? sig->name_len : 80;
            memcpy(mangled, ti->type_name, tlen);
            mangled[tlen] = '_';
            mangled[tlen + 1] = '_';
            memcpy(mangled + tlen + 2, sig->name, mlen);
            const RsFn *fn = find_fn(mod, mangled, tlen + 2 + mlen);
            bool is_generic_method = false;
            for (size_t gi = 0; gi < mod->generic_method_count; gi++) {
                const RsGenericMethod *gm = &mod->generic_methods[gi];
                if (gm->type_len == tlen && gm->method_len == mlen &&
                    memcmp(gm->type_name, ti->type_name, tlen) == 0 &&
                    memcmp(gm->method_name, sig->name, mlen) == 0) {
                    is_generic_method = true;
                    break;
                }
            }
            if (is_generic_method) continue;
            if (!fn) {
                if (sig->has_default_body) continue;
                cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                       "impl '%.*s' for '%.*s' is missing method '%.*s'",
                                       (int)ti->trait_len, ti->trait_name,
                                       (int)ti->type_len, ti->type_name,
                                       (int)sig->name_len, sig->name);
                continue;
            }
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
}

static void check_consts_for_crate(RsModule *mod, int crate) {
    for (size_t i = 0; i < mod->const_count; i++) {
        if (!rs_module_crate_active(mod->consts[i].module_id)) continue;
        if (crate >= 0 && rs_module_crate_index(mod->consts[i].module_id) != crate)
            continue;
        RsCheckCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        ctx.const_name = mod->consts[i].name;
        ctx.const_name_len = mod->consts[i].name_len;
        if (mod->consts[i].source_path && mod->consts[i].source)
            cf_micro_diag_set_source("rust", mod->consts[i].source_path,
                                     mod->consts[i].source);
        RsConstDef *cd = &mod->consts[i];
        if (cd->type == RS_TY_ARRAY && cd->value) {
            if (cd->value->kind == RS_EXPR_ARRAY_LIT) {
                for (size_t ei = 0; ei < cd->value->u.array_lit.elems.count; ei++)
                    contextualize_expr(mod, cd->value->u.array_lit.elems.items[ei],
                                       cd->elem_type, cd->elem_struct_id);
            } else if (cd->value->kind == RS_EXPR_ARRAY_REPEAT) {
                contextualize_expr(mod, cd->value->u.array_repeat.val,
                                   cd->elem_type, cd->elem_struct_id);
            }
        } else if (cd->type == RS_TY_STRUCT || cd->type == RS_TY_ENUM ||
                   cd->type == RS_TY_SLICE || cd->type == RS_TY_PTR ||
                   cd->type == RS_TY_TUPLE ||
                   (cd->type >= RS_TY_I8 && cd->type <= RS_TY_F64)) {
            contextualize_expr(mod, cd->value, cd->type, cd->struct_id);
        }
        check_expr(&ctx, cd->value);
    }
}

static void check_fns_for_crate(RsModule *mod, int crate, int pass) {
    for (size_t step = 0; step < mod->fn_count; step++) {
        size_t i = pass == 1 ? mod->fn_count - 1 - step : step;
        RsFn *fn = &mod->fns[i];
        if (fn->is_test && !mod->test_mode) continue;
        if (!rs_module_crate_active(fn->module_id)) continue;
        if (crate >= 0 && rs_module_crate_index(fn->module_id) != crate)
            continue;
        if (pass == 0 && fn->name_len >= 12 &&
            memcmp(fn->name, "_rs_closure_", 12) == 0)
            continue;
        if (fn->source_path && fn->source)
            cf_micro_diag_set_source("rust", fn->source_path, fn->source);
        check_fn_once(mod, fn);
    }
}

void rs_check_module_begin(RsModule *mod) {
    check_trait_impls(mod);
}

void rs_check_crate(RsModule *mod, int crate) {
    check_consts_for_crate(mod, crate);
    check_fns_for_crate(mod, crate, 0);
    check_fns_for_crate(mod, crate, 1);
}

void rs_check_module(RsModule *mod) {
    check_trait_impls(mod);
    check_consts_for_crate(mod, -1);
    check_fns_for_crate(mod, -1, 0);
    check_fns_for_crate(mod, -1, 1);
}
