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

static bool type_name_starts_with_ident(const char *name, size_t len,
                                        const char *prefix) {
    size_t pl = strlen(prefix);
    if (pl == 0 || len < pl) return false;
    if (memcmp(name, prefix, pl) == 0 &&
        (len == pl || (len > pl + 1 && name[pl] == '_' && name[pl + 1] == '_')))
        return true;
    for (size_t i = 0; i + 2 + pl <= len; i++) {
        if (name[i] == '_' && name[i + 1] == '_' &&
            memcmp(name + i + 2, prefix, pl) == 0) {
            size_t end = i + 2 + pl;
            if (end == len ||
                (end + 1 < len && name[end] == '_' && name[end + 1] == '_'))
                return true;
        }
    }
    return false;
}

static bool is_hls_helper(const char *name, size_t len) {
    return (len == 11 && !memcmp(name, "cf_q8_8_mul", 11)) ||
           (len == 13 && !memcmp(name, "cf_q16_16_mul", 13)) ||
           (len == 14 && !memcmp(name, "cf_q15_sat_add", 14));
}

static void check_block(RsCheckCtx *ctx, RsBlock *blk);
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
        const RsStructDef *tsd = &mod->structs[sid];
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
        check_pattern_value_mut(ctx, sf->type, sf->struct_id, pf->value, bind_mut);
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
    char obuf[96];
    int on = snprintf(obuf, sizeof(obuf), "Option__%s__%d",
                      is_mut ? "ptr_mut" : "ptr", pid);
    int oeid = (on > 0) ? rs_find_enum(mod, obuf, (size_t)on) : -1;
    if (oeid >= 0 || on <= 0) return oeid;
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
    return oeid;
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
    char name[96];
    int n = snprintf(name, sizeof(name), "Option__iter_%d_%d", (int)ty, sid);
    if (n <= 0) return -1;
    int oeid = rs_find_enum(mod, name, (size_t)n);
    if (oeid >= 0) return oeid;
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
    ed.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };
    ed.variants[1] = (RsEnumVariant){
        .name = "Some", .name_len = 4, .has_payload = true,
        .payload_type = ty, .payload_struct_id = sid
    };
    oeid = (int)mod->enum_count;
    mod->enums[mod->enum_count++] = ed;
    return oeid;
}

static int push_iter_type(RsModule *mod, RsIterDef def) {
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

static int iter_def_of(const RsModule *mod, int sid) {
    if (sid < 0 || (size_t)sid >= mod->struct_count) return -1;
    int id = mod->structs[sid].iter_def;
    return id > 0 && (size_t)(id - 1) < mod->iter_count ? id - 1 : -1;
}

static const RsFn *iter_closure(const RsModule *mod, const RsExpr *e) {
    if (!e || e->kind != RS_EXPR_VAR) return NULL;
    return find_fn(mod, e->u.var.name, e->u.var.len);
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

static bool check_iter_method(RsCheckCtx *ctx, RsExpr *e, const RsExpr *recv) {
    RsModule *mod = ctx->mod;
    e->u.method_call.recv_is_ref = true;
    const char *mn = e->u.method_call.name;
    size_t ml = e->u.method_call.name_len;
    size_t ac = e->u.method_call.args.count;
    if (recv->type == RS_TY_SLICE && ac == 0 &&
        ((ml == 14 && memcmp(mn, "with_state_ids", 14) == 0) ||
         (ml == 16 && memcmp(mn, "with_pattern_ids", 16) == 0))) {
        RS_SHIM(RS_SHIM_CHECK_ITERATOR_INDEX_ADAPTER, e->span);
        e->type = RS_TY_UNKNOWN;
        e->struct_id = -1;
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
    if (rdef < 0) return false;
    const RsIterDef *rd = &mod->iters[rdef];
    if (ac == 0 && ml == 3 && memcmp(mn, "rev", 3) == 0) {
        e->type = recv->type;
        e->struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ml == 4 && memcmp(mn, "next", 4) == 0) {
        e->type = RS_TY_ENUM;
        e->struct_id = rd->option_enum;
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
    if (ac == 1 && ml == 10 && memcmp(mn, "filter_map", 10) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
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
        const RsSym *s = find_sym(ctx, e->u.var.name, e->u.var.len);
        if (!s) {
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
            if ((e->u.var.len == 15 &&
                 memcmp(e->u.var.name, "core::mem::take", 15) == 0) ||
                (e->u.var.len == 4 &&
                 memcmp(e->u.var.name, "drop", 4) == 0) ||
                find_fn(ctx->mod, e->u.var.name, e->u.var.len)) {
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
        if (e->u.call.callee_expr) {
            check_expr(ctx, e->u.call.callee_expr);
            for (size_t i = 0; i < e->u.call.args.count; i++)
                check_expr(ctx, e->u.call.args.items[i]);
            const RsExpr *ce = e->u.call.callee_expr;
            e->type = ce->type;
            e->struct_id = ce->struct_id;
            if (e->type == RS_TY_PTR) e->type = RS_TY_INFER;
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
            if (fn->inferred_ret && !fn->checked)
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
                    contextualize_expr(ctx->mod, arg, fn->params[i].type,
                                       fn->params[i].struct_id);
                check_expr(ctx, arg);
                if (arg->kind == RS_EXPR_TUPLE_LIT &&
                    i < fn->param_count &&
                    fn->params[i].type == RS_TY_TUPLE &&
                    fn->params[i].struct_id >= 0) {
                    arg->struct_id = fn->params[i].struct_id;
                }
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
            e->type = RS_TY_SLICE;
            e->elem_type = base_ety;
            e->elem_struct_id = base_esid;
            e->struct_id = rs_intern_slice(ctx->mod, e->elem_type, e->elem_struct_id, false);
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
                    if (ev_payload_ty == RS_TY_ENUM || ev_payload_ty == RS_TY_STRUCT)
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
                            contextualize_expr(ctx->mod, e->u.path.args.items[i],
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
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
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
                e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0 &&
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
                /* Generic impl methods are instantiated per concrete struct
                 * instantiation. When called through the bare generic type
                 * (`Rect::auto()`) pick any matching instantiation. */
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                const char *tt = e->u.path.type_name;
                size_t ttl = e->u.path.type_len;
                const char *mem = e->u.path.member;
                size_t meml = e->u.path.member_len;
                for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                    const RsFn *cf = &ctx->mod->fns[fi];
                    if (cf->name_len <= ttl + 2 + 2 + meml) continue;
                    if (memcmp(cf->name, tt, ttl) != 0 ||
                        cf->name[ttl] != '_' || cf->name[ttl + 1] != '_')
                        continue;
                    if (cf->name[cf->name_len - meml - 2] != '_' ||
                        cf->name[cf->name_len - meml - 1] != '_' ||
                        memcmp(cf->name + cf->name_len - meml, mem, meml) != 0)
                        continue;
                    fn = cf;
                    break;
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
                        e->struct_id = -1;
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
                    if (cd->name_len <= ttl + 2 + 2 + meml) continue;
                    if (memcmp(cd->name, tt, ttl) != 0 ||
                        cd->name[ttl] != '_' || cd->name[ttl + 1] != '_')
                        continue;
                    if (cd->name[cd->name_len - meml - 2] != '_' ||
                        cd->name[cd->name_len - meml - 1] != '_' ||
                        memcmp(cd->name + cd->name_len - meml, mem, meml) != 0)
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
                            check_pattern_value_mut(ctx, RS_TY_INFER, -1, pat->lo, subject_mut);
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
        e->type = res_ty == RS_TY_INFER ? RS_TY_VOID : res_ty;
        e->struct_id = res_sid;
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        check_expr(ctx, e->u.method_call.receiver);
        RsExpr *mrecv = e->u.method_call.receiver;
        if (e->u.method_call.args.count == 0) {
            const char *pmn = e->u.method_call.name;
            size_t pml = e->u.method_call.name_len;
            if (pml == 4 && memcmp(pmn, "into", 4) == 0) {
                RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                e->type = rs_type_unknown(ctx->mod, e->span,
                                          RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS,
                                          "conversion result type unknown");
                e->struct_id = -1;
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
            if ((pml == 6 && memcmp(pmn, "as_mut", 6) == 0) ||
                (pml == 6 && memcmp(pmn, "as_ref", 6) == 0) ||
                (pml == 10 && memcmp(pmn, "as_pin_mut", 10) == 0) ||
                (pml == 10 && memcmp(pmn, "as_pin_ref", 10) == 0) ||
                (pml == 7 && memcmp(pmn, "get_mut", 7) == 0) ||
                (pml == 7 && memcmp(pmn, "get_ref", 7) == 0)) {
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
                        contextualize_expr(ctx->mod, e->u.method_call.args.items[ai],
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
            if (vid >= 0 && cf && cf->param_count > cf->closure_cap_count &&
                rs_type_is_unresolved(cf->params[0].type)) {
                RsFn *mcf = (RsFn *)cf;
                mcf->params[0].type = ced->variants[vid].payload_type;
                mcf->params[0].struct_id = ced->variants[vid].payload_struct_id;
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
        {
            const char *amn = e->u.method_call.name;
            size_t aml = e->u.method_call.name_len;
            size_t aac = e->u.method_call.args.count;
            bool ptr_recv = recv->type == RS_TY_PTR;
            bool scalar_recv = recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64;
            if (ptr_recv && aml == 7 && memcmp(amn, "is_null", 7) == 0 && aac == 0) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (ptr_recv && aml == 7 && memcmp(amn, "get_mut", 7) == 0 && aac == 0) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                int ppid = rs_intern_ptr(ctx->mod, recv->type, recv->struct_id, true);
                e->type = RS_TY_PTR;
                e->struct_id = ppid;
                e->elem_type = recv->type;
                e->elem_struct_id = recv->struct_id;
                break;
            }
            if ((ptr_recv || scalar_recv) && aml == 4 && memcmp(amn, "load", 4) == 0 &&
                aac <= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                break;
            }
            if ((ptr_recv || scalar_recv) && aml == 5 && memcmp(amn, "store", 5) == 0 &&
                aac >= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            if ((ptr_recv || scalar_recv) && aml == 4 && memcmp(amn, "swap", 4) == 0 &&
                aac >= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = recv->type;
                e->struct_id = recv->struct_id;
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
            if ((ptr_recv || scalar_recv) && (cas || casw) && aac >= 2) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_result_enum(ctx->mod, recv->type,
                                                          recv->struct_id, recv->type,
                                                          recv->struct_id);
                break;
            }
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
            break;
        }
        int dyn_sid = -1;
        if (recv->type == RS_TY_DYN &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->dyn_count) {
            dyn_sid = recv->struct_id;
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
            e->type = sig->ret_type;
            e->struct_id = sig->ret_struct_id;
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
            if (is_container && has_elem && e->u.method_call.args.count == 0 &&
                ((cml == 8 && memcmp(cmn, "as_slice", 8) == 0) ||
                 (cml == 12 && memcmp(cmn, "as_slice_mut", 12) == 0) ||
                 (cml == 12 && memcmp(cmn, "as_mut_slice", 12) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                bool is_mut = (cml == 12);
                e->type = RS_TY_SLICE;
                e->elem_type = cety;
                e->elem_struct_id = cesid;
                e->struct_id = rs_intern_slice(ctx->mod, cety, cesid, is_mut);
                break;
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
            if (is_container && cml == 4 && memcmp(cmn, "push", 4) == 0 &&
                e->u.method_call.args.count >= 1 &&
                csd->template_arg_count >= 1) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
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
        if ((recv->type == RS_TY_F32 || recv->type == RS_TY_F64) &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 7 &&
            memcmp(e->u.method_call.name, "to_bits", 7) == 0) {
            RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
            e->type = recv->type == RS_TY_F64 ? RS_TY_U64 : RS_TY_U32;
            e->struct_id = -1;
            break;
        }
        if (recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128 &&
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
                    e->type = RS_TY_ENUM;
                    e->struct_id = recv->struct_id;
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
                    } else {
                        e->type = def_e->type;
                        e->struct_id = def_e->struct_id;
                    }
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
                if (pv >= 0 && ac == 1 && ml == 3 && memcmp(mn, "map", 3) == 0) {
                    const RsExpr *fn_e = e->u.method_call.args.items[0];
                    const RsFn *cf = (fn_e && fn_e->kind == RS_EXPR_VAR)
                        ? find_fn(ctx->mod, fn_e->u.var.name, fn_e->u.var.len)
                        : NULL;
                    if (cf && cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, (RsFn *)cf);
                    if (cf && !rs_type_is_unresolved(cf->ret_type) &&
                        cf->ret_type != RS_TY_VOID) {
                        int oeid = find_or_intern_option_enum(ctx->mod, cf->ret_type, cf->ret_struct_id);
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
        bool recv_ptr_aggregate = recv->type == RS_TY_PTR &&
            recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            (ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT ||
             ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_ENUM);
        if ((recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) ||
            recv->type == RS_TY_INFER || recv->type == RS_TY_UNKNOWN ||
            (recv->type == RS_TY_PTR && !recv_ptr_aggregate) ||
            recv_unresolved_ptr ||
            recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) {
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
                else
                    e->type = recv_unresolved_ptr ? RS_TY_UNKNOWN : recv->type;
                e->struct_id = -1;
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
        if (ty == RS_TY_INFER || ty == RS_TY_VOID) {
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
        if (s->u.assign_s.field) {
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
        check_expr(ctx, s->u.assign_s.value);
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
        if (ctx->fn)
            contextualize_expr(ctx->mod, blk->tail,
                               ctx->fn->ret_type, ctx->fn->ret_struct_id);
check_expr(ctx, blk->tail);
    }
    ctx->sym_count = saved;
}

static void check_fn_once(RsModule *mod, RsFn *fn) {
    if (fn->checked) return;
    fn->checked = true;
    if (fn->module_id >= 0 && rs_module_crate_trusted(fn->module_id))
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
            push_sym(&ctx, p->name, p->name_len, can_mut, p->type, p->struct_id, p->span);
        }
    }
    check_block(&ctx, &fn->body);
    if (fn->inferred_ret && fn->body.tail &&
        !rs_type_is_unresolved(fn->body.tail->type) &&
        fn->body.tail->type != RS_TY_VOID) {
        fn->ret_type = fn->body.tail->type;
        fn->ret_struct_id = fn->body.tail->struct_id;
    }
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
        check_expr(&ctx, mod->consts[i].value);
    }
}

static void check_fns_for_crate(RsModule *mod, int crate, int pass) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        RsFn *fn = &mod->fns[i];
        if (fn->is_test && !mod->test_mode) continue;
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
