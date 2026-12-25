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
    bool is_ref;
    bool is_thread_local;
} RsSym;

typedef struct {
    RsModule *mod;
    const RsFn *fn;
    const char *const_name;
    size_t const_name_len;
    RsSym syms[256];
    size_t sym_count;
    /* Method calls on generic-instance receivers recorded for
     * deferred re-resolution: a later statement may refine the
     * receiver's instance (e.g. Vec<_> element type from push()),
     * changing which impl the call should dispatch to. */
    struct {
        RsExpr *e;
        int sid;
    } deferred[32];
    unsigned deferred_count;
} RsCheckCtx;

static void push_sym_full(RsCheckCtx *ctx, const char *name, size_t len,
                          bool is_mut, RsTypeKind type, int struct_id,
                          RsTypeKind elem_type, int elem_struct_id,
                          size_t array_len, RsSpan span) {
    if (ctx->sym_count >= 256) {
        cf_micro_diag_error_at(span.line, span.col, "too many local bindings in scope");
    }
    ctx->syms[ctx->sym_count++] = (RsSym){
        .name = name, .len = len, .is_mut = is_mut, .type = type,
        .struct_id = struct_id, .elem_type = elem_type,
        .elem_struct_id = elem_struct_id, .array_len = array_len,
        .array_inner_len = 0, .decl = NULL, .is_ref = false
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

/* Parameter/argument compatibility used to pick between overloaded
 * associated functions (`Type::from` for several source types). */
static bool call_param_matches(const RsParam *pm, RsTypeKind at, int asid) {
    RsTypeKind pt = pm->type;
    int psid = pm->struct_id;
    if (pm->is_ref && at == RS_TY_PTR && asid >= 0)
        return true; /* the expected argument is a reference to `pt` */
    if (rs_type_is_unresolved(pt) || rs_type_is_unresolved(at)) return true;
    if (pt != at) return false;
    if ((pt == RS_TY_STRUCT || pt == RS_TY_ENUM || pt == RS_TY_PTR ||
         pt == RS_TY_SLICE || pt == RS_TY_TUPLE) &&
        psid >= 0 && asid >= 0 && psid != asid)
        return false;
    return true;
}

static const RsFn *find_overloaded_assoc_fn(RsModule *mod,
                                            const char *type_name,
                                            size_t type_len,
                                            const char *member,
                                            size_t member_len,
                                            RsTypeKind *ats, int *asids,
                                            size_t ac,
                                            const RsFn *preferred) {
    const RsFn *best = NULL;
    int best_score = -1;
    for (size_t fi = 0; fi < mod->fn_count; fi++) {
        const RsFn *cf = &mod->fns[fi];
        if (cf->type_param_count > 0) continue;
        if (cf->name_len <= type_len + 2 + member_len) continue;
        if (memcmp(cf->name, type_name, type_len) != 0 ||
            cf->name[type_len] != '_' || cf->name[type_len + 1] != '_')
            continue;
        if (cf->name[cf->name_len - member_len - 2] != '_' ||
            cf->name[cf->name_len - member_len - 1] != '_' ||
            memcmp(cf->name + cf->name_len - member_len, member, member_len) != 0)
            continue;
        if (cf->param_count != ac) continue;
        int score = 0;
        bool ok = true;
        for (size_t ai = 0; ai < ac; ai++) {
            if (!call_param_matches(&cf->params[ai], ats[ai], asids[ai])) {
                ok = false;
                break;
            }
            if (!rs_type_is_unresolved(ats[ai])) score++;
        }
        if (!ok) continue;
        if (cf == preferred) return cf;
        if (score > best_score) {
            best_score = score;
            best = cf;
        }
    }
    return best;
}

static const RsFn *find_fn(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->is_test && !mod->test_mode) continue;
        if (fn->type_param_count > 0) continue;
        if (fn->name_len == len && memcmp(fn->name, name, len) == 0) return fn;
    }
    return NULL;
}

/* Like find_fn but also returns generic templates (for qualified-name
 * resolution, which instantiates them with explicit arguments). */
static const RsFn *find_fn_incl_generic(const RsModule *mod, const char *name,
                                        size_t len) {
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

/* Pattern field lookup: numeric names index tuple-style fields. */
static int find_pattern_field(const RsModule *mod, int sid, const char *name,
                              size_t len) {
    int fid = find_field(mod, sid, name, len);
    if (fid >= 0 || len == 0 || sid < 0 ||
        (size_t)sid >= mod->struct_count)
        return fid;
    unsigned nidx = 0;
    for (size_t ni = 0; ni < len; ni++) {
        if (name[ni] < '0' || name[ni] > '9') return -1;
        nidx = nidx * 10 + (unsigned)(name[ni] - '0');
    }
    return nidx < mod->structs[sid].field_count ? (int)nidx : -1;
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

static bool is_synthetic_ref_guard(const char *name, size_t len) {
    if (!name || len < 3) return false;
    if (len >= 5 && memcmp(name, "_rs_m", 5) == 0) return false;
    return type_name_starts_with_ident(name, len, "Ref") ||
           type_name_starts_with_ident(name, len, "RefMut");
}

static bool type_path_is_ident(const char *name, size_t len,
                               const char *ident) {
    if (!name || !len) return false;
    const char *base = name;
    size_t bl = len;
    for (size_t i = 0; i + 1 < len; i++) {
        if (name[i] == ':' && name[i + 1] == ':') {
            base = name + i + 2;
            bl = len - i - 2;
            i = 0;
        }
    }
    size_t start = 0;
    if (bl > 5 && memcmp(base, "_rs_m", 5) == 0) {
        for (size_t i = 5; i + 1 < bl; i++) {
            if (base[i] == '_' && base[i + 1] == '_') {
                start = i + 2;
                break;
            }
        }
    }
    for (size_t i = start; i + 1 < bl; i++) {
        if (base[i] == '_' && base[i + 1] == '_') {
            bl = i;
            break;
        }
    }
    base += start;
    bl -= start;
    size_t il = strlen(ident);
    return bl == il && memcmp(base, ident, il) == 0;
}

static bool primitive_intrinsic_method(const char *mn, size_t ml) {
    return (ml == 11 && (memcmp(mn, "checked_add", 11) == 0 ||
                         memcmp(mn, "checked_sub", 11) == 0 ||
                         memcmp(mn, "checked_mul", 11) == 0 ||
                         memcmp(mn, "checked_div", 11) == 0 ||
                         memcmp(mn, "checked_rem", 11) == 0 ||
                         memcmp(mn, "checked_shl", 11) == 0 ||
                         memcmp(mn, "checked_shr", 11) == 0)) ||
        (ml == 12 && (memcmp(mn, "wrapping_add", 12) == 0 ||
                      memcmp(mn, "wrapping_sub", 12) == 0 ||
                      memcmp(mn, "wrapping_mul", 12) == 0 ||
                      memcmp(mn, "wrapping_div", 12) == 0 ||
                      memcmp(mn, "wrapping_rem", 12) == 0 ||
                      memcmp(mn, "wrapping_shl", 12) == 0 ||
                      memcmp(mn, "wrapping_shr", 12) == 0 ||
                      memcmp(mn, "wrapping_neg", 12) == 0 ||
                      memcmp(mn, "rotate_right", 12) == 0)) ||
        (ml == 14 && (memcmp(mn, "saturating_add", 14) == 0 ||
                      memcmp(mn, "saturating_sub", 14) == 0)) ||
        (ml == 11 && memcmp(mn, "rotate_left", 11) == 0) ||
        (ml == 19 && memcmp(mn, "wrapping_add_signed", 19) == 0) ||
        (ml == 21 && (memcmp(mn, "wrapping_add_unsigned", 21) == 0 ||
                      memcmp(mn, "saturating_add_signed", 21) == 0)) ||
        (ml == 23 && memcmp(mn, "saturating_add_unsigned", 23) == 0) ||
        (ml == 3 && (memcmp(mn, "pow", 3) == 0 ||
                     memcmp(mn, "abs", 3) == 0 ||
                     memcmp(mn, "min", 3) == 0 ||
                     memcmp(mn, "max", 3) == 0)) ||
        (ml == 5 && (memcmp(mn, "clamp", 5) == 0 ||
                     memcmp(mn, "ilog2", 5) == 0 ||
                     memcmp(mn, "ilog10", 5) == 0 ||
                     memcmp(mn, "ilog", 4) == 0)) ||
        (ml == 6 && memcmp(mn, "signum", 6) == 0) ||
        (ml == 10 && (memcmp(mn, "count_ones", 10) == 0 ||
                      memcmp(mn, "swap_bytes", 10) == 0 ||
                      memcmp(mn, "div_euclid", 10) == 0 ||
                      memcmp(mn, "rem_euclid", 10) == 0)) ||
        (ml == 13 && (memcmp(mn, "leading_zeros", 13) == 0 ||
                      memcmp(mn, "trailing_ones", 13) == 0)) ||
        (ml == 14 && memcmp(mn, "trailing_zeros", 14) == 0) ||
        (ml == 12 && memcmp(mn, "leading_ones", 12) == 0) ||
        (ml == 17 && memcmp(mn, "next_power_of_two", 17) == 0);
}

static bool check_expr_is_thread_local(RsCheckCtx *ctx, const RsExpr *e) {
    if (!e || e->kind != RS_EXPR_VAR) return false;
    if (e->constant > 0 &&
        (size_t)e->constant <= ctx->mod->const_count)
        return ctx->mod->consts[e->constant - 1].is_thread_local;
    const RsSym *sym = find_sym(ctx, e->u.var.name, e->u.var.len);
    if (sym && sym->is_thread_local) return true;
    int cid = rs_find_const(ctx->mod, e->u.var.name, e->u.var.len);
    return cid >= 0 && ctx->mod->consts[cid].is_thread_local;
}

static bool check_duration_receiver(const RsModule *mod, RsTypeKind ty,
                                    int sid, int *out_sid) {
    if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count) {
        ty = mod->ptrs[sid].elem_type;
        sid = mod->ptrs[sid].elem_struct_id;
    }
    if (ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < mod->struct_count &&
        type_name_starts_with_ident(mod->structs[sid].name,
                                    mod->structs[sid].name_len, "Duration")) {
        if (out_sid) *out_sid = sid;
        return true;
    }
    return false;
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

static void patch_closure_item_type(RsModule *mod, RsFn *cf, size_t pstart,
                                    RsTypeKind item_ty, int item_sid);
static void contextualize_expr(RsModule *mod, RsExpr *e, RsTypeKind ty,
                                int sid) {
    if (!e) return;
    /* Record the expected type on calls so generic resolution

     * can bind return type parameters from context. */

    if ((e->kind == RS_EXPR_CALL ||

         (e->kind == RS_EXPR_PATH && e->u.path.is_call)) &&

        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID &&

        rs_type_is_unresolved(e->type)) {

        e->type = ty;

        e->struct_id = sid;

    }

    if (e->kind == RS_EXPR_METHOD_CALL &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID &&
        rs_type_is_unresolved(e->type)) {
        /* Record the expected result type so generic resolution can
         * disambiguate same-name trait impls by return type
         * (e.g. MyTrait<usize> vs MyTrait<u8> get()). */
        e->type = ty;
        e->struct_id = sid;
    }


    if (e->kind == RS_EXPR_CALL && ty == RS_TY_TUPLE && sid >= 0 &&
        (size_t)sid < mod->tuple_count &&
        ((e->u.call.name_len == 7 && memcmp(e->u.call.name, "channel", 7) == 0) ||
         (e->u.call.name_len == 12 && memcmp(e->u.call.name, "sync_channel", 12) == 0)) &&
        mod->tuples[sid].count >= 1) {
        int st0id = mod->tuples[sid].struct_ids[0];
        if (mod->tuples[sid].types[0] == RS_TY_STRUCT && st0id >= 0 &&
            (size_t)st0id < mod->struct_count &&
            mod->structs[st0id].is_instance &&
            mod->structs[st0id].template_arg_count >= 1 &&
            e->explicit_type_count == 0) {
            e->explicit_types[0] = mod->structs[st0id].template_args[0];
            e->explicit_sids[0] = mod->structs[st0id].template_arg_sids[0];
            e->explicit_type_count = 1;
        }
        return;
    }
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
    if (e->kind == RS_EXPR_IF && e->u.if_expr.cond &&
        e->u.if_expr.cond->kind == RS_EXPR_BOOL &&
        e->u.if_expr.cond->u.bool_val && !e->u.if_expr.has_else) {
        contextualize_expr(mod, e->u.if_expr.then_blk.tail, ty, sid);
        return;
    }
    if (e->kind == RS_EXPR_VAR && ty == RS_TY_PTR && sid >= 0 &&
        (size_t)sid < mod->ptr_count && mod->ptrs[sid].is_fn) {
        e->type = ty;
        e->struct_id = sid;
        return;
    }
    if (e->kind == RS_EXPR_CALL && e->u.call.name &&
        e->u.call.name_len >= 12 &&
        memcmp(e->u.call.name, "_rs_closure_", 12) == 0 &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID) {
        for (size_t fi = 0; fi < mod->fn_count; fi++) {
            RsFn *cf = &mod->fns[fi];
            if (cf->name_len == e->u.call.name_len &&
                memcmp(cf->name, e->u.call.name, cf->name_len) == 0) {
                if (cf->inferred_ret && rs_type_is_unresolved(cf->ret_type)) {
                    cf->ret_type = ty;
                    cf->ret_struct_id = sid;
                    cf->inferred_ret = false;
                    cf->checked = false;
                }
                if (ty == RS_TY_PTR && sid >= 0 &&
                    (size_t)sid < mod->ptr_count && mod->ptrs[sid].is_fn) {
                    /* Closure passed where a fn pointer is expected:
                     * seed unresolved params from the signature
                     * (previously only the return was patched, so
                     * &String params stayed UNKNOWN and clone/len
                     * on them silently defaulted). */
                    const RsPtrDef *fpd9 = &mod->ptrs[sid];
                    size_t arity9 = cf->param_count >= cf->closure_cap_count
                        ? cf->param_count - cf->closure_cap_count : 0;
                    for (size_t pi9 = 0; pi9 < fpd9->fn_arg_count && pi9 < arity9; pi9++)
                        patch_closure_item_type(mod, cf, pi9,
                                                fpd9->fn_arg_types[pi9],
                                                fpd9->fn_arg_sids[pi9]);
                }
                break;
            }
        }
    }
    if (e->kind == RS_EXPR_ARRAY_LIT &&
        ((ty == RS_TY_ARRAY && !rs_type_is_unresolved(e->elem_type)) ||
         !(ty == RS_TY_ARRAY && sid < 0))) {
        /* Elements take the array's element type, not the array
         * type itself (previously [Box<dyn Fn>]-style annotations
         * never reached Box::new element calls). */
        RsTypeKind ety9 = ty;
        int esid9 = sid;
        if (ty == RS_TY_ARRAY && !rs_type_is_unresolved(e->elem_type)) {
            ety9 = e->elem_type;
            esid9 = e->elem_struct_id;
        }
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            contextualize_expr(mod, e->u.array_lit.elems.items[i], ety9, esid9);
        return;
    }
    if (e->kind == RS_EXPR_STRUCT_LIT && ty == RS_TY_STRUCT &&
        sid >= 0 && (size_t)sid < mod->struct_count) {
        int esid = e->u.struct_lit.struct_id;
        if (esid >= 0 && (size_t)esid < mod->struct_count) {
            const RsStructDef *esd = &mod->structs[esid];
            const RsStructDef *tsd = &mod->structs[sid];
            bool match = false;
            if (esid == sid) match = true;
            else if (tsd->is_instance && tsd->template_sid >= 0 &&
                     (size_t)tsd->template_sid < mod->struct_count &&
                     esid == tsd->template_sid) match = true;
            else if (!esd->is_instance && tsd->is_instance &&
                     tsd->template_sid >= 0 &&
                     (size_t)tsd->template_sid < mod->struct_count &&
                     esd->name_len == mod->structs[tsd->template_sid].name_len &&
                     memcmp(esd->name, mod->structs[tsd->template_sid].name,
                            esd->name_len) == 0) match = true;
            if (match) {
                e->u.struct_lit.struct_id = sid;
                e->u.struct_lit.name = tsd->name;
                e->u.struct_lit.name_len = tsd->name_len;
                e->type = RS_TY_STRUCT;
                e->struct_id = sid;
                return;
            }
        }
    }
    if (e->kind == RS_EXPR_PATH && !e->u.path.is_call &&
        (ty == RS_TY_STRUCT || ty == RS_TY_ENUM)) {
        const char *tpl_name = NULL;
        size_t tpl_len = 0;
        const char *concrete_name = NULL;
        size_t concrete_len = 0;
        if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
            const RsStructDef *tsd = &mod->structs[sid];
            concrete_name = tsd->name;
            concrete_len = tsd->name_len;
            tpl_name = tsd->name;
            tpl_len = tsd->name_len;
            if (tsd->is_instance && tsd->template_sid >= 0 &&
                (size_t)tsd->template_sid < mod->struct_count) {
                tpl_name = mod->structs[tsd->template_sid].name;
                tpl_len = mod->structs[tsd->template_sid].name_len;
            }
        } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
            const RsEnumDef *ted = &mod->enums[sid];
            concrete_name = ted->name;
            concrete_len = ted->name_len;
            tpl_name = ted->name;
            tpl_len = ted->name_len;
            if (ted->is_instance && ted->template_eid >= 0 &&
                (size_t)ted->template_eid < mod->enum_count) {
                tpl_name = mod->enums[ted->template_eid].name;
                tpl_len = mod->enums[ted->template_eid].name_len;
            }
        }
        if (tpl_name && ((e->u.path.type_len == tpl_len &&
                          memcmp(e->u.path.type_name, tpl_name, tpl_len) == 0) ||
                         (concrete_name && e->u.path.type_len == concrete_len &&
                          memcmp(e->u.path.type_name, concrete_name,
                                 concrete_len) == 0))) {
            e->u.path.type_name = concrete_name;
            e->u.path.type_len = concrete_len;
            e->type = ty;
            e->struct_id = sid;
            return;
        }
    }
    if (e->kind == RS_EXPR_PATH && e->u.path.is_call &&
        (ty == RS_TY_STRUCT || ty == RS_TY_ENUM)) {
        const char *tpl_name = NULL;
        size_t tpl_len = 0;
        const char *concrete_name = NULL;
        size_t concrete_len = 0;
        if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
            const RsStructDef *tsd = &mod->structs[sid];
            concrete_name = tsd->name;
            concrete_len = tsd->name_len;
            tpl_name = tsd->name;
            tpl_len = tsd->name_len;
            if (tsd->is_instance && tsd->template_sid >= 0 &&
                (size_t)tsd->template_sid < mod->struct_count) {
                tpl_name = mod->structs[tsd->template_sid].name;
                tpl_len = mod->structs[tsd->template_sid].name_len;
            }
        } else if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
            const RsEnumDef *ted = &mod->enums[sid];
            concrete_name = ted->name;
            concrete_len = ted->name_len;
            tpl_name = ted->name;
            tpl_len = ted->name_len;
            if (ted->is_instance && ted->template_eid >= 0 &&
                (size_t)ted->template_eid < mod->enum_count) {
                tpl_name = mod->enums[ted->template_eid].name;
                tpl_len = mod->enums[ted->template_eid].name_len;
            }
        }
        if (tpl_name &&
            ((e->u.path.type_len == tpl_len &&
              memcmp(e->u.path.type_name, tpl_name, tpl_len) == 0) ||
             (concrete_name && e->u.path.type_len == concrete_len &&
              memcmp(e->u.path.type_name, concrete_name, concrete_len) == 0))) {
            e->u.path.type_name = concrete_name;
            e->u.path.type_len = concrete_len;
            e->type = ty;
            e->struct_id = sid;
            return;
        }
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
    if (e->kind == RS_EXPR_BORROW && ty == RS_TY_PTR && sid >= 0 &&

        (size_t)sid < mod->ptr_count &&

        mod->ptrs[sid].elem_type == RS_TY_SLICE &&

        mod->ptrs[sid].elem_struct_id >= 0 &&

        (size_t)mod->ptrs[sid].elem_struct_id < mod->slice_count) {

        RsExpr *inner = e->u.borrow.expr;


        if (inner && (inner->kind == RS_EXPR_ARRAY_LIT ||

                      inner->kind == RS_EXPR_ARRAY_REPEAT)) {

            const RsSliceDef *sd = &mod->slices[mod->ptrs[sid].elem_struct_id];


            contextualize_expr(mod, inner, sd->elem_type,

                               sd->elem_struct_id);

        }

        return;

    }


    if (e->kind == RS_EXPR_BORROW && ty == RS_TY_SLICE &&
        sid >= 0 && (size_t)sid < mod->slice_count) {
        RsExpr *inner = e->u.borrow.expr;
        if (inner && (inner->kind == RS_EXPR_ARRAY_LIT ||
                      inner->kind == RS_EXPR_ARRAY_REPEAT)) {
            const RsSliceDef *sd = &mod->slices[sid];
            contextualize_expr(mod, inner, sd->elem_type,
                               sd->elem_struct_id);
        }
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
        e->u.method_call.receiver &&
        e->u.method_call.receiver->kind != RS_EXPR_IF &&
        e->u.method_call.receiver->kind != RS_EXPR_MATCH &&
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
        (ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0 &&
        ((ty == RS_TY_STRUCT && (size_t)sid < mod->struct_count) ||
         (ty == RS_TY_ENUM && (size_t)sid < mod->enum_count))) {
        e->type = ty;
        e->struct_id = sid;
        return;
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
    if (e->kind == RS_EXPR_CAST &&
        (e->u.cast.target == RS_TY_INFER ||
         rs_type_is_unresolved(e->u.cast.target)) &&
        !rs_type_is_unresolved(ty) && ty != RS_TY_VOID) {
        e->u.cast.target = ty;
        e->u.cast.target_struct_id = sid;
        e->type = ty;
        e->struct_id = sid;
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

typedef struct {
    RsModule *mod;
    RsTypeKind *targs;
    int *tsids;
    bool *assigned;
    bool seen[8];
    size_t nparams;
} StructLitInfer;

static bool type_mentions_param(const RsModule *mod, RsTypeKind ty, int sid,
                                RsTypeKind elem_ty, int elem_sid,
                                int depth) {
    if (depth > 12) return false;
    if (ty == RS_TY_INFER) return rs_type_param_sid_index(sid) >= 0;
    if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count)
        return type_mentions_param(mod, mod->ptrs[sid].elem_type,
                                   mod->ptrs[sid].elem_struct_id,
                                   RS_TY_INFER, -1, depth + 1);
    if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count)
        return type_mentions_param(mod, mod->slices[sid].elem_type,
                                   mod->slices[sid].elem_struct_id,
                                   RS_TY_INFER, -1, depth + 1);
    if (ty == RS_TY_ARRAY)
        return type_mentions_param(mod, elem_ty, elem_sid,
                                   RS_TY_INFER, -1, depth + 1);
    if (ty == RS_TY_TUPLE && sid >= 0 && (size_t)sid < mod->tuple_count) {
        const RsTupleDef *td = &mod->tuples[sid];
        for (size_t i = 0; i < td->count && i < RS_MAX_TUPLE; i++)
            if (type_mentions_param(mod, td->types[i], td->struct_ids[i],
                                    td->elem_types[i], td->elem_struct_ids[i],
                                    depth + 1))
                return true;
    }
    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        if (sd->is_instance)
            for (size_t i = 0; i < sd->template_arg_count && i < 8; i++)
                if (type_mentions_param(mod, sd->template_args[i],
                                        sd->template_arg_sids[i],
                                        RS_TY_INFER, -1, depth + 1))
                    return true;
    }
    if (ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        if (ed->is_instance)
            for (size_t i = 0; i < ed->template_arg_count && i < 8; i++)
                if (type_mentions_param(mod, ed->template_args[i],
                                        ed->template_arg_sids[i],
                                        RS_TY_INFER, -1, depth + 1))
                    return true;
    }
    return false;
}

static void struct_lit_unify(StructLitInfer *u,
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
        struct_lit_unify(u, dp->elem_type, dp->elem_struct_id,
                         dp->elem_type == RS_TY_ARRAY ? dp->arr_elem_type
                                                     : RS_TY_INFER,
                         dp->elem_type == RS_TY_ARRAY ? dp->arr_elem_sid : -1,
                         ap->elem_type, ap->elem_struct_id,
                         ap->elem_type == RS_TY_ARRAY ? ap->arr_elem_type
                                                     : RS_TY_INFER,
                         ap->elem_type == RS_TY_ARRAY ? ap->arr_elem_sid : -1,
                         depth + 1);
        return;
    }
    if (dty == RS_TY_PTR && dsid >= 0 &&
        (size_t)dsid < u->mod->ptr_count && aty != RS_TY_PTR) {
        const RsPtrDef *dp = &u->mod->ptrs[dsid];
        struct_lit_unify(u, dp->elem_type, dp->elem_struct_id,
                         RS_TY_INFER, -1, aty, asid, aelem, aelem_sid,
                         depth + 1);
        return;
    }
    if (dty == RS_TY_SLICE && aty == RS_TY_ARRAY &&
        dsid >= 0 && (size_t)dsid < u->mod->slice_count) {
        /* `&[T]` field initialized from `&[T; N]`: unify the slice element
         * with the array element. */
        const RsSliceDef *dsx = &u->mod->slices[dsid];
        struct_lit_unify(u, dsx->elem_type, dsx->elem_struct_id,
                         RS_TY_INFER, -1, aelem, aelem_sid, RS_TY_INFER, -1,
                         depth + 1);
        return;
    }
    if (dty == RS_TY_ARRAY && aty == RS_TY_SLICE &&
        asid >= 0 && (size_t)asid < u->mod->slice_count) {
        const RsSliceDef *asx = &u->mod->slices[asid];
        struct_lit_unify(u, delem, delem_sid, RS_TY_INFER, -1,
                         asx->elem_type, asx->elem_struct_id, RS_TY_INFER, -1,
                         depth + 1);
        return;
    }
    if (dty == RS_TY_SLICE && aty == RS_TY_SLICE &&
        dsid >= 0 && (size_t)dsid < u->mod->slice_count &&
        asid >= 0 && (size_t)asid < u->mod->slice_count) {
        const RsSliceDef *ds = &u->mod->slices[dsid];
        const RsSliceDef *as = &u->mod->slices[asid];
        struct_lit_unify(u, ds->elem_type, ds->elem_struct_id,
                         RS_TY_INFER, -1, as->elem_type, as->elem_struct_id,
                         RS_TY_INFER, -1, depth + 1);
        return;
    }
    if (dty == RS_TY_ARRAY && aty == RS_TY_ARRAY) {
        struct_lit_unify(u, delem, delem_sid, RS_TY_INFER, -1,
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
            struct_lit_unify(u, dt->types[i], dt->struct_ids[i],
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
                struct_lit_unify(u, dd->template_args[i],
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
                struct_lit_unify(u, dd->template_args[i],
                                 dd->template_arg_sids[i], RS_TY_INFER, -1,
                                 ad->template_args[i], ad->template_arg_sids[i],
                                 RS_TY_INFER, -1, depth + 1);
        }
        return;
    }
}

static void mark_addr_taken(RsCheckCtx *ctx, RsExpr *e) {
    if (!e || e->kind != RS_EXPR_VAR) return;
    if (e->binding >= ctx->sym_count) return;
    RsSym *sym = &ctx->syms[e->binding];
    if (sym->decl) {
        sym->decl->u.let_s.addr_taken = true;
    } else if (ctx->fn && e->binding < ctx->fn->param_count) {
        ((RsFn *)ctx->fn)->params[e->binding].addr_taken = true;
    }
}

static void check_expr(RsCheckCtx *ctx, RsExpr *e);
static void check_const_once(RsModule *mod, RsConstDef *cd);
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

static void check_fn_once(RsModule *mod, RsFn *fn);
static int intern_fn_ptr_type(RsModule *mod, const RsFn *fn) {

    /* A closure used as a value must be checked once so its inferred
     * return type is known before the fn-ptr type is interned. */
    if (rs_type_is_unresolved(fn->ret_type) && fn->inferred_ret &&
        !fn->checked)
        check_fn_once(mod, (RsFn *)fn);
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


static const RsFn *ensure_enum_variant_ctor_fn(RsModule *mod, int eid, int vid,
                                               RsSpan span) {
    if (eid < 0 || (size_t)eid >= mod->enum_count) return NULL;
    const RsEnumDef *ed = &mod->enums[eid];
    if (vid < 0 || (size_t)vid >= ed->variant_count) return NULL;
    const RsEnumVariant *ev = &ed->variants[vid];
    if (!ev->has_payload || ev->is_struct_variant) return NULL;
    RsTypeKind ptk = ev->payload_type;
    int ptsid = ev->payload_struct_id;
    if (rs_type_is_unresolved(ptk)) return NULL;
    char cname[96];
    int cn = snprintf(cname, sizeof(cname), "__cf_enumctor_%d_%d", eid, vid);
    if (cn <= 0 || (size_t)cn >= sizeof(cname)) return NULL;
    for (size_t i = 0; i < mod->fn_count; i++)
        if (mod->fns[i].name_len == (size_t)cn &&
            memcmp(mod->fns[i].name, cname, (size_t)cn) == 0)
            return &mod->fns[i];
    char *nm = (char *)rs_alloc(&mod->arena, (size_t)cn + 1);
    memcpy(nm, cname, (size_t)cn + 1);
    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    fn.name = nm;
    fn.name_len = (size_t)cn;
    fn.param_count = 1;
    fn.params = (RsParam *)rs_alloc(&mod->arena, sizeof(RsParam));
    fn.params[0] = (RsParam){
        .name = "__cf_arg", .name_len = 8,
        .type = ptk, .struct_id = ptsid,
        .elem_type = ev->payload_elem_type,
        .elem_struct_id = ev->payload_elem_struct_id,
        .array_len = ev->payload_array_len, .span = span
    };
    fn.ret_type = RS_TY_ENUM;
    fn.ret_struct_id = eid;
    fn.span = span;
    RsExpr *arg = rs_new_expr(&mod->arena, RS_EXPR_VAR, span);
    arg->u.var.name = "__cf_arg";
    arg->u.var.len = 8;
    arg->type = ptk;
    arg->struct_id = ptsid;
    arg->elem_type = ev->payload_elem_type;
    arg->elem_struct_id = ev->payload_elem_struct_id;
    arg->array_len = ev->payload_array_len;
    RsExpr *call = rs_new_expr(&mod->arena, RS_EXPR_PATH, span);
    call->type = RS_TY_ENUM;
    call->struct_id = eid;
    call->u.path.type_name = ed->name;
    call->u.path.type_len = ed->name_len;
    call->u.path.member = ev->name;
    call->u.path.member_len = ev->name_len;
    call->u.path.is_call = true;
    rs_expr_list_push(&mod->arena, &call->u.path.args, arg);
    fn.body.tail = call;
    if (mod->fn_count == mod->fn_cap) {
        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 16;
        mod->fns = realloc(mod->fns, ncap * sizeof(RsFn));
        mod->fn_cap = ncap;
    }
    mod->fns[mod->fn_count] = fn;
    return &mod->fns[mod->fn_count++];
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
        if (!rs_type_is_unresolved(ity) && ity != RS_TY_VOID &&
            e->u.borrow.expr &&
            (e->u.borrow.expr->kind == RS_EXPR_VAR ||
             e->u.borrow.expr->kind == RS_EXPR_PATH ||
             e->u.borrow.expr->kind == RS_EXPR_CALL ||
             e->u.borrow.expr->kind == RS_EXPR_STRUCT_LIT))
            contextualize_arg(ctx, e->u.borrow.expr, ity, isid);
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
            bool want_inst = sym_tpl_opt &&
                cs->struct_id >= 0 &&
                (size_t)cs->struct_id < ctx->mod->enum_count &&
                ty == RS_TY_ENUM && sid >= 0 &&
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

/* Base sym index of the match arm currently registering pattern
 * bindings, or (size_t)-1 outside arm pattern checking. Or-pattern
 * alternatives must register each binding name once per arm so
 * checker sym indices match lowering bind slots for whichever
 * alternative is taken at runtime. */
static size_t s_arm_sym_base = (size_t)-1;

static void push_pattern_binding(RsCheckCtx *ctx, const char *name, size_t len,
                                 bool is_mut, bool is_ref, RsTypeKind ty, int sid,
                                 RsSpan span) {
    if (s_arm_sym_base != (size_t)-1) {
        for (size_t si9 = s_arm_sym_base; si9 < ctx->sym_count; si9++)
            if (ctx->syms[si9].len == len &&
                memcmp(ctx->syms[si9].name, name, len) == 0)
                return;
    }
    if (is_ref) {
        int pid = rs_intern_ptr(ctx->mod, ty, sid, is_mut);
        push_sym_full(ctx, name, len, is_mut, RS_TY_PTR, pid, ty, sid, 0, span);
    } else {
        push_sym(ctx, name, len, is_mut, ty, sid, span);
    }
}

/* Bind a struct/variant field pattern, keeping the field's element type and
 * array length (a bare (type, sid) loses them). */
static void check_field_pattern(RsCheckCtx *ctx, const RsStructField *sf,
                                RsExpr *pv, bool bind_mut) {
    if (pv && pv->kind == RS_EXPR_VAR) {
        if (!(pv->u.var.len == 1 && pv->u.var.name[0] == '_')) {
            if (pv->binding_ref) {
                bool m2 = bind_mut || pv->binding_mut;
                int pid2 = rs_intern_ptr(ctx->mod, sf->type, sf->struct_id, m2);
                push_sym_full(ctx, pv->u.var.name, pv->u.var.len, m2,
                              RS_TY_PTR, pid2, sf->type, sf->struct_id,
                              sf->array_len, pv->span);
            } else
                push_sym_full(ctx, pv->u.var.name, pv->u.var.len,
                              bind_mut || pv->binding_mut, sf->type, sf->struct_id,
                              sf->elem_type, sf->elem_struct_id, sf->array_len,
                              pv->span);
        }
        if (ctx->sym_count > 0)
            ctx->syms[ctx->sym_count - 1].array_inner_len = sf->array_inner_len;
        return;
    }
    check_pattern_value_mut(ctx, sf->type, sf->struct_id, pv, bind_mut);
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
        int fid = find_pattern_field(ctx->mod, sid, pf->name, pf->name_len);
        if (fid < 0)
            cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                   "struct '%.*s' has no field '%.*s'",
                                   (int)psd->name_len, psd->name,
                                   (int)pf->name_len, pf->name);
        pf->index = (unsigned)fid;
        const RsStructField *sf = &psd->fields[fid];
        check_field_pattern(ctx, sf, pf->value, bind_mut);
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
        int cid = rs_find_const(ctx->mod, pat->u.var.name, pat->u.var.len);
        if (cid >= 0 && !find_sym(ctx, pat->u.var.name, pat->u.var.len)) {
            /* A name resolving to a const/static item is a constant
             * pattern, not a binding. */
            RsConstDef *cd = &ctx->mod->consts[cid];
            check_const_once(ctx->mod, cd);
            pat->constant = (unsigned)cid + 1;
            pat->type = cd->type;
            pat->struct_id = cd->struct_id;
            pat->elem_type = cd->elem_type;
            pat->elem_struct_id = cd->elem_struct_id;
            pat->array_len = cd->array_len;
            pat->array_inner_len = cd->array_inner_len;
            return;
        }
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
            ((pat->u.path.member_len == psd->name_len &&
              memcmp(pat->u.path.member, psd->name, psd->name_len) == 0) ||
             /* Turbofish patterns name the template (`Foo::<T>(..)`)
              * while the subject type is the mangled instance. */
             (psd->is_instance && psd->template_sid >= 0 &&
              (size_t)psd->template_sid < ctx->mod->struct_count &&
              pat->u.path.member_len ==
                  ctx->mod->structs[psd->template_sid].name_len &&
              memcmp(pat->u.path.member,
                     ctx->mod->structs[psd->template_sid].name,
                     pat->u.path.member_len) == 0));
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
                        if (el->binding_ref) {
                            bool m3 = bind_mut || el->binding_mut;
                            int pid3 = rs_intern_ptr(ctx->mod, sf->type,
                                                     sf->struct_id, m3);
                            push_sym_full(ctx, el->u.var.name, el->u.var.len, m3,
                                          RS_TY_PTR, pid3, sf->type, sf->struct_id,
                                          sf->array_len, el->span);
                        } else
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
        if (pat->u.path.is_struct_lit && ev->payload_type == RS_TY_TUPLE &&
            ev->payload_struct_id >= 0 &&
            (size_t)ev->payload_struct_id < ctx->mod->tuple_count) {
            const RsTupleDef *td2 = &ctx->mod->tuples[ev->payload_struct_id];
            for (size_t fi2 = 0; fi2 < pat->u.path.field_count; fi2++) {
                RsFieldInit *pf2 = &pat->u.path.fields[fi2];
                unsigned idx2 = 0;
                bool numeric2 = pf2->name_len > 0;
                for (size_t ni2 = 0; ni2 < pf2->name_len; ni2++) {
                    if (pf2->name[ni2] < '0' || pf2->name[ni2] > '9') numeric2 = false;
                    else idx2 = idx2 * 10 + (unsigned)(pf2->name[ni2] - '0');
                }
                if (!numeric2) idx2 = pf2->index;
                pf2->index = idx2;
                if (idx2 < td2->count)
                    check_pattern_value_mut(ctx, td2->types[idx2],
                                            td2->struct_ids[idx2],
                                            pf2->value, bind_mut);
            }
            return;
        }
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
                              const char *method_name, size_t expected_params,
                              RsTypeKind rhs_kind, int rhs_sid) {
    if (struct_id < 0 || (size_t)struct_id >= ctx->mod->struct_count) return NULL;
    const RsStructDef *sd = &ctx->mod->structs[struct_id];
    char mangled[160];
    int n = snprintf(mangled, sizeof(mangled), "%.*s__%s",
                     (int)sd->name_len, sd->name, method_name);
    if (n <= 0 || (size_t)n >= sizeof(mangled)) return NULL;
    const RsFn *first9 = NULL;
    const RsFn *num9 = NULL;
    size_t mlen9 = strlen(method_name);

    for (size_t i = 0; i < ctx->mod->fn_count; i++) {
        const RsFn *fn = &ctx->mod->fns[i];
        bool name_ok9 = false;

        if (fn->param_count != expected_params) continue;
        if (fn->name_len == (size_t)n &&
            memcmp(fn->name, mangled, (size_t)n) == 0) {
            name_ok9 = true;
        } else if (sd->name_len + 4 < fn->name_len &&
                   memcmp(fn->name, sd->name, sd->name_len) == 0 &&
                   memcmp(fn->name + sd->name_len, "__ov", 4) == 0) {
            size_t k9 = sd->name_len + 4;

            while (k9 < fn->name_len && fn->name[k9] >= '0' &&
                   fn->name[k9] <= '9')
                k9++;
            name_ok9 = k9 > sd->name_len + 4 &&
                       k9 + 2 + mlen9 == fn->name_len &&
                       fn->name[k9] == '_' && fn->name[k9 + 1] == '_' &&
                       memcmp(fn->name + k9 + 2, method_name, mlen9) == 0;
        }
        if (!name_ok9) continue;
        if (!first9) first9 = fn;
        if (!num9 && expected_params >= 2 &&
            fn->params[1].type >= RS_TY_BOOL &&
            fn->params[1].type <= RS_TY_F64 &&
            rhs_kind >= RS_TY_BOOL && rhs_kind <= RS_TY_F64)
            num9 = fn;
        if (expected_params < 2 ||
            (fn->params[1].type == rhs_kind &&
             fn->params[1].struct_id == rhs_sid))
            return fn;
    }
    return num9 ? num9 : first9;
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
    if (fn->param_count > 0 && fn->params[0].is_ref && a->kind != RS_EXPR_BORROW &&
        a->type != RS_TY_PTR) {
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
    {
        char sfx[192];
        rs_stable_type_suffix(mod, sfx, sizeof(sfx), ty, sid,
                              RS_TY_INFER, -1, 0, 0);
        on = snprintf(obuf, sizeof(obuf), "Option__%s", sfx);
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
    int opt_tpl = rs_find_enum(mod, "Option", 6);
    if (opt_tpl >= 0) {
        ed.is_instance = true;
        ed.template_eid = opt_tpl;
        ed.template_arg_count = 1;
        ed.template_args[0] = ty;
        ed.template_arg_sids[0] = sid;
    }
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
    if (arg != RS_TY_ARRAY && elem_ty == RS_TY_INFER && arr_len == 0) {
        int inst = rs_intern_generic_enum_n(mod, tpl_eid, &arg, &arg_sid, 1, span);
        if (inst >= 0) return inst;
    }
    char suffix[192];
    char sfx[192];
    rs_stable_type_suffix(mod, sfx, sizeof(sfx), arg, arg_sid,
                          elem_ty, elem_sid, arr_len, 0);
    int sn = snprintf(suffix, sizeof(suffix), "__%s", sfx);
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
    inst.derive_debug = tpl.derive_debug;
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

static int intern_generic_enum_variant_payload(RsModule *mod, int tpl_eid,
                                               const RsEnumVariant *ev,
                                               const RsExprList *args,
                                               RsSpan span) {
    if (tpl_eid < 0 || (size_t)tpl_eid >= mod->enum_count) return tpl_eid;
    const RsEnumDef *tpl = &mod->enums[tpl_eid];
    if (tpl->is_instance || tpl->type_param_count == 0 ||
        tpl->type_param_count > 8)
        return tpl_eid;
    if (!ev || !ev->payload_type_param || ev->payload_type_param_len == 0 ||
        !args || args->count == 0)
        return tpl_eid;
    RsTypeKind targs[8];
    int tsids[8];
    size_t tcargs[8] = {0};
    bool assigned = false;
    for (size_t k = 0; k < tpl->type_param_count; k++) {
        targs[k] = RS_TY_UNKNOWN;
        tsids[k] = -1;
        if (tpl->type_params[k].is_const) targs[k] = RS_TY_USIZE;
        if (!tpl->type_params[k].is_const &&
            tpl->type_params[k].len == ev->payload_type_param_len &&
            memcmp(tpl->type_params[k].name, ev->payload_type_param,
                   ev->payload_type_param_len) == 0) {
            const RsExpr *a0 = args->items[0];
            if (a0 && !rs_type_is_unresolved(a0->type) &&
                a0->type != RS_TY_VOID && a0->type != RS_TY_UNKNOWN) {
                targs[k] = a0->type;
                tsids[k] = a0->struct_id;
                assigned = true;
            }
        }
    }
    if (!assigned) return tpl_eid;
    int inst = rs_intern_generic_enum_n(mod, tpl_eid, targs, tsids,
                                        tpl->type_param_count, span);
    return inst >= 0 ? inst : tpl_eid;
}

static void infer_tpl_type_arg(RsModule *mod, RsTypeKind pt, int psid,
                               RsTypeKind pet, int pesid,
                               RsTypeKind at, int asid,
                               RsTypeKind aet, int aesid,
                               RsTypeKind *targs, int *tsids,
                               RsTypeKind *telems, int *telem_sids);

/* Multi-field tuple variants (E2(T, T)) carry a synthetic payload
 * struct, so payload_type_param is NULL and the helper above cannot
 * infer the enum's type arguments. Infer them from the per-field
 * types of the variant's fields instead (mirrors the struct-variant
 * inference in the PATH case). */
static int intern_generic_enum_multi_payload(RsModule *mod, int tpl_eid,
                                             const RsEnumVariant *ev,
                                             const RsExprList *args,
                                             RsSpan span) {
    if (tpl_eid < 0 || (size_t)tpl_eid >= mod->enum_count) return tpl_eid;
    const RsEnumDef *tpl = &mod->enums[tpl_eid];
    if (tpl->is_instance || tpl->type_param_count == 0 ||
        tpl->type_param_count > 8)
        return tpl_eid;
    if (!ev || ev->payload_type != RS_TY_STRUCT || !ev->fields ||
        ev->field_count == 0 || !args || args->count == 0)
        return tpl_eid;
    RsTypeKind targs[8];
    int tsids[8];
    RsTypeKind telems[8];
    int tesids[8];
    bool assigned[8] = {0};
    bool all_assigned = true;
    for (size_t k = 0; k < 8; k++) {
        targs[k] = RS_TY_INFER;
        tsids[k] = -1;
        telems[k] = RS_TY_INFER;
        tesids[k] = -1;
        if (k < tpl->type_param_count && tpl->type_params[k].is_const) {
            targs[k] = RS_TY_USIZE;
            assigned[k] = true;
        }
    }
    size_t nf = ev->field_count < args->count ? ev->field_count : args->count;
    for (size_t fi = 0; fi < nf; fi++) {
        const RsStructField *pf = &ev->fields[fi];
        const RsExpr *val = args->items[fi];
        if (!val) continue;
        if (pf->type_param) {
            for (size_t k = 0; k < tpl->type_param_count; k++) {
                if (!tpl->type_params[k].is_const &&
                    tpl->type_params[k].len == pf->type_param_len &&
                    memcmp(tpl->type_params[k].name, pf->type_param,
                           pf->type_param_len) == 0 &&
                    !assigned[k] &&
                    !rs_type_is_unresolved(val->type)) {
                    targs[k] = val->type;
                    tsids[k] = val->struct_id;
                    telems[k] = val->elem_type;
                    tesids[k] = val->elem_struct_id;
                    assigned[k] = true;
                }
            }
        }
        infer_tpl_type_arg(mod, pf->type, pf->struct_id,
                           pf->elem_type, pf->elem_struct_id,
                           val->type, val->struct_id, val->elem_type,
                           val->elem_struct_id, targs, tsids, telems,
                           tesids);
        for (size_t k = 0; k < tpl->type_param_count; k++)
            if (!tpl->type_params[k].is_const &&
                !rs_type_is_unresolved(targs[k]))
                assigned[k] = true;
    }
    for (size_t k = 0; k < tpl->type_param_count; k++)
        if (!tpl->type_params[k].is_const && !assigned[k])
            all_assigned = false;
    if (!all_assigned) return tpl_eid;
    int inst = rs_intern_generic_enum_n(mod, tpl_eid, targs, tsids,
                                        tpl->type_param_count, span);
    return inst >= 0 ? inst : tpl_eid;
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

int rs_intern_split_ws_iter(RsModule *mod) {
    for (size_t i = 0; i < mod->iter_count; i++) {
        RsIterDef *d = &mod->iters[i];
        if (d->kind == RS_ITER_SPLIT_WS) return d->struct_id;
    }
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_SPLIT_WS;
    def.item_type = RS_TY_SLICE;
    def.item_sid = rs_intern_slice(mod, RS_TY_U8, -1, false);
    def.option_enum = iter_option_enum(mod, RS_TY_SLICE, def.item_sid);
    return push_iter_type(mod, def);
}

int rs_intern_range_iter(RsModule *mod, RsTypeKind item_type, int item_sid) {
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_RANGE;
    def.item_type = item_type;
    def.item_sid = item_sid;
    def.option_enum = iter_option_enum(mod, item_type, item_sid);
    return push_iter_type(mod, def);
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
                             bool is_mut, bool items_are_refs) {
    RsTypeKind second_ty = elem_type;
    int second_sid = elem_sid;
    if (items_are_refs) {
        second_ty = RS_TY_PTR;
        second_sid = rs_intern_ptr(mod, elem_type, elem_sid, is_mut);
    }
    for (size_t i = 0; i < mod->iter_count; i++) {
        const RsIterDef *d = &mod->iters[i];
        if (d->kind == RS_ITER_ENUMERATE &&
            d->base_elem_type == elem_type && d->base_elem_sid == elem_sid &&
            d->base_mut == is_mut && d->item_sid >= 0 &&
            (size_t)d->item_sid < mod->tuple_count &&
            mod->tuples[d->item_sid].types[1] == second_ty)
            return d->struct_id;
    }
    RsTypeKind ttypes[2] = { RS_TY_USIZE, second_ty };
    int tsids[2] = { -1, second_sid };
    int tid = rs_intern_tuple(mod, ttypes, tsids, 2);
    RsIterDef def;
    memset(&def, 0, sizeof(def));
    def.kind = RS_ITER_ENUMERATE;
    def.base1 = -1;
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
static bool find_break_type_block(const RsBlock *blk, const char *label,
                                  size_t len, RsTypeKind *ty, int *sid);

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
        cf->checked = false;
    } else if (item_params >= 1) {
        cf->params[pstart].type = base->item_type;
        cf->params[pstart].struct_id = base->item_sid;
        cf->checked = false;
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
        /* Synthetic deref-pattern params (_rs_dp_*) receive
         * references: patch them to pointer-to-item. */
        if (cf->params[pstart].name_len >= 7 &&
            memcmp(cf->params[pstart].name, "_rs_dp_", 7) == 0) {
            cf->params[pstart].type = RS_TY_PTR;
            cf->params[pstart].struct_id =
                rs_intern_ptr(mod, item_ty, item_sid, false);
        } else {
        cf->params[pstart].type = item_ty;
        cf->params[pstart].struct_id = item_sid;
        }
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
    if (is_mut && (elem_ty == RS_TY_STRUCT || elem_ty == RS_TY_ENUM)) {
        def.item_type = RS_TY_PTR;
        def.item_sid = rs_intern_ptr(mod, elem_ty, elem_sid, true);
    }
    def.base_elem_type = elem_ty;
    def.base_elem_sid = elem_sid;
    def.base_mut = is_mut;
    def.option_enum = iter_option_enum(mod, def.item_type, def.item_sid);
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
    if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->slice_count) {
        const RsSliceDef *sl0 = &mod->slices[recv->struct_id];
        (void)rs_intern_slice_iter(mod, sl0->elem_type, sl0->elem_struct_id,
                                   sl0->is_mut);
    }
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
            RsTypeKind aty = arg->type;
            int asid = arg->struct_id;
            if (aty == RS_TY_PTR && asid >= 0 &&
                (size_t)asid < mod->ptr_count) {
                const RsPtrDef *apd = &mod->ptrs[asid];
                aty = apd->elem_type;
                asid = apd->elem_struct_id;
            }
            if (aty == RS_TY_SLICE && asid >= 0 &&
                (size_t)asid < mod->slice_count) {
                it2 = mod->slices[asid].elem_type;
                sid2 = mod->slices[asid].elem_struct_id;
            } else if (aty == RS_TY_STRUCT && asid >= 0 &&
                       iter_def_of(mod, asid) >= 0) {
                const RsIterDef *d2 = &mod->iters[iter_def_of(mod, asid)];
                it2 = d2->item_type;
                sid2 = d2->item_sid;
            } else if (aty == RS_TY_STRUCT && asid >= 0 &&
                       (size_t)asid < mod->struct_count &&
                       mod->structs[asid].template_arg_count >= 1 &&
                       (type_name_starts_with_ident(mod->structs[asid].name,
                                                    mod->structs[asid].name_len,
                                                    "Vec") ||
                        type_name_starts_with_ident(mod->structs[asid].name,
                                                    mod->structs[asid].name_len,
                                                    "VecDeque"))) {
                it2 = mod->structs[asid].template_args[0];
                sid2 = mod->structs[asid].template_arg_sids[0];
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
         (ml == 8 && memcmp(mn, "iter_mut", 8) == 0) ||
         (ml == 9 && memcmp(mn, "into_iter", 9) == 0))) {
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
    if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->struct_count &&
        type_name_starts_with_ident(mod->structs[recv->struct_id].name,
                                    mod->structs[recv->struct_id].name_len, "String") &&
        ac == 0 && ml == 5 && memcmp(mn, "bytes", 5) == 0) {
        /* String::bytes(): iterate the underlying [u8] slice. */
        e->type = RS_TY_SLICE;
        e->struct_id = rs_intern_slice(mod, RS_TY_U8, -1, false);
        e->elem_type = RS_TY_U8;
        e->elem_struct_id = -1;
        e->u.method_call.recv_struct_id = recv->struct_id;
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
        (void)rs_intern_slice_iter(mod, sl->elem_type, sl->elem_struct_id,
                                   sl->is_mut);
        e->type = RS_TY_STRUCT;
        {
            /* into_iter() items are owned values, not references, even
             * though the slice it produces may be marked mut. */
            bool enum_mut = sl->is_mut;
            bool enum_refs = sl->is_mut;
            if (recv->kind == RS_EXPR_METHOD_CALL) {
                const char *rn = recv->u.method_call.name;
                size_t rnl = recv->u.method_call.name_len;
                if (rnl == 9 && memcmp(rn, "into_iter", 9) == 0) {
                    enum_mut = false;
                    enum_refs = false;
                } else if (rnl == 4 && memcmp(rn, "iter", 4) == 0) {
                    enum_mut = false;
                    enum_refs = true;
                } else if (rnl == 8 && memcmp(rn, "iter_mut", 8) == 0) {
                    enum_mut = true;
                    enum_refs = true;
                }
            }
            e->struct_id = rs_intern_enumerate_iter(mod, sl->elem_type,
                                                    sl->elem_struct_id, enum_mut,
                                                    enum_refs);
        }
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
    if (rdef < 0 && recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
        (size_t)recv->struct_id < mod->slice_count) {
        const RsSliceDef *sl = &mod->slices[recv->struct_id];
        rdef = rs_intern_slice_iter(mod, sl->elem_type, sl->elem_struct_id,
                                    sl->is_mut);
        e->u.method_call.recv_struct_id = recv->struct_id;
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
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_ENUMERATE;
        def.base1 = rdef;
        def.item_type = RS_TY_TUPLE;
        def.item_sid = tid;
        def.option_enum = iter_option_enum(mod, RS_TY_TUPLE, tid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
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
        if (e->type == RS_TY_ENUM && e->struct_id >= 0 &&
            (size_t)e->struct_id < mod->enum_count) {
            /* collect() into Option<Vec<U>>/Result<Vec<U>,E>: the
             * contextualized enum type stays; element type is the
             * payload of the item's Option/Result. */
            const RsEnumDef *ced = &mod->enums[e->struct_id];
            int cvv = rs_find_enum_variant(ced, "Some", 4);
            if (cvv < 0) cvv = rs_find_enum_variant(ced, "Ok", 2);
            if (cvv >= 0 && ced->variants[cvv].has_payload &&
                ced->variants[cvv].payload_type == RS_TY_STRUCT) {
                RsTypeKind uty = rd->item_type;
                int usid = rd->item_sid;
                if (uty == RS_TY_ENUM && usid >= 0 &&
                    (size_t)usid < mod->enum_count) {
                    const RsEnumDef *ied = &mod->enums[usid];
                    int sv = rs_find_enum_variant(ied, "Some", 4);
                    if (sv < 0) sv = rs_find_enum_variant(ied, "Ok", 2);
                    if (sv >= 0 && ied->variants[sv].has_payload) {
                        uty = ied->variants[sv].payload_type;
                        usid = ied->variants[sv].payload_struct_id;
                    }
                }
                if (uty == RS_TY_DYN || rs_type_is_unresolved(uty)) {
                    /* Item type stayed sig-less DYN (bare Fn sugar in
                     * the map closure): take the element type from
                     * the expected Vec<U> payload and retarget the
                     * map closure return + iter def to Option<U>. */
                    int vpsid = ced->variants[cvv].payload_struct_id;
                    if (vpsid >= 0 && (size_t)vpsid < mod->struct_count &&
                        mod->structs[vpsid].template_arg_count >= 1) {
                        uty = mod->structs[vpsid].template_args[0];
                        usid = mod->structs[vpsid].template_arg_sids[0];
                        if (recv->struct_id >= 0 &&
                            (size_t)recv->struct_id < mod->struct_count &&
                            mod->structs[recv->struct_id].iter_def > 0) {
                            RsIterDef *mrdef = &mod->iters[mod->structs[recv->struct_id].iter_def - 1];
                            int oesid = find_or_intern_option_enum(mod, uty, usid);
                            mrdef->item_type = RS_TY_ENUM;
                            mrdef->item_sid = oesid;
                            mrdef->option_enum = iter_option_enum(mod, RS_TY_ENUM, oesid);
                            if (mrdef->fn_idx >= 0 &&
                                (size_t)mrdef->fn_idx < mod->fn_count) {
                                mod->fns[mrdef->fn_idx].ret_type = RS_TY_ENUM;
                                mod->fns[mrdef->fn_idx].ret_struct_id = oesid;
                                mod->fns[mrdef->fn_idx].checked = false;
                            }
                            rd = mrdef;
                        }
                    }
                }
                e->elem_type = uty;
                e->elem_struct_id = usid;
                e->u.method_call.recv_struct_id = recv->struct_id;
                return true;
            }
        }
        if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
            (size_t)e->struct_id < mod->struct_count) {
            const RsStructDef *csd = &mod->structs[e->struct_id];
            if (csd->is_instance || csd->template_arg_count >= 1 ||
                type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec")) {
                if ((rd->item_type == RS_TY_DYN || rs_type_is_unresolved(rd->item_type)) &&
                    csd->template_arg_count >= 1 &&
                    !rs_type_is_unresolved(csd->template_args[0])) {
                    /* Sig-less DYN item (bare Fn sugar closure):
                     * retarget map closure return + iter def to the
                     * expected Vec element type. */
                    RsTypeKind ety9 = csd->template_args[0];
                    int esid9 = csd->template_arg_sids[0];
                    if (recv->struct_id >= 0 &&
                        (size_t)recv->struct_id < mod->struct_count &&
                        mod->structs[recv->struct_id].iter_def > 0) {
                        RsIterDef *mrdef = &mod->iters[mod->structs[recv->struct_id].iter_def - 1];
                        mrdef->item_type = ety9;
                        mrdef->item_sid = esid9;
                        mrdef->option_enum = iter_option_enum(mod, ety9, esid9);
                        if (mrdef->fn_idx >= 0 &&
                            (size_t)mrdef->fn_idx < mod->fn_count) {
                            mod->fns[mrdef->fn_idx].ret_type = ety9;
                            mod->fns[mrdef->fn_idx].ret_struct_id = esid9;
                            mod->fns[mrdef->fn_idx].checked = false;
                        }
                        rd = mrdef;
                    }
                }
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
    if (ac == 0 && ml == 5 && memcmp(mn, "count", 5) == 0) {
        e->type = RS_TY_USIZE;
        e->struct_id = -1;
        return true;
    }
    if (ac == 0 && ml == 7 && memcmp(mn, "flatten", 7) == 0) {
        RsTypeKind oty = rd->item_type;
        int osid = rd->item_sid;
        if (oty == RS_TY_ENUM && osid >= 0 &&
            (size_t)osid < mod->enum_count) {
            const RsEnumDef *ied = &mod->enums[osid];
            int sv = rs_find_enum_variant(ied, "Some", 4);
            if (sv < 0) sv = rs_find_enum_variant(ied, "Ok", 2);
            if (sv >= 0 && ied->variants[sv].has_payload) {
                oty = ied->variants[sv].payload_type;
                osid = ied->variants[sv].payload_struct_id;
            }
        } else if (oty == RS_TY_SLICE && osid >= 0 &&
                   (size_t)osid < mod->slice_count) {
            oty = mod->slices[osid].elem_type;
            osid = mod->slices[osid].elem_struct_id;
        } else if (oty == RS_TY_ARRAY) {
            /* array item metadata lives on the iterator item; leave as-is */
        }
        RsIterDef def;
        memset(&def, 0, sizeof(def));
        def.kind = RS_ITER_FLATTEN;
        def.base1 = rdef;
        def.item_type = oty;
        def.item_sid = osid;
        def.option_enum = iter_option_enum(mod, oty, osid);
        e->type = RS_TY_STRUCT;
        e->struct_id = push_iter_type(mod, def);
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 0 && ((ml == 3 && memcmp(mn, "sum", 3) == 0) ||
                    (ml == 7 && memcmp(mn, "product", 7) == 0))) {
        RsTypeKind ty = rd->item_type;
        int sid = rd->item_sid;
        if (e->explicit_type_count > 0) {
            ty = e->explicit_types[0];
            sid = e->explicit_sids[0];
        }
        e->type = ty;
        e->struct_id = sid;
        e->u.method_call.recv_struct_id = recv->struct_id;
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
    if (ac == 1 && ml == 8 && memcmp(mn, "for_each", 8) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (cf) {
            int cfidx = (int)(cf - mod->fns);
            RsIterDef base = mod->iters[rdef];
            iter_patch_closure(mod, &mod->fns[cfidx], &base, false,
                               RS_TY_INFER, -1);
            check_fn_once(mod, &mod->fns[cfidx]);
        }
        e->type = RS_TY_VOID;
        e->struct_id = -1;
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 2 && ml == 4 && memcmp(mn, "fold", 4) == 0) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[1]);
        RsTypeKind ity = e->u.method_call.args.items[0]->type;
        int isid = e->u.method_call.args.items[0]->struct_id;
        if (!cf) return false;
        int cfidx = (int)(cf - mod->fns);
        size_t call_arity = cf->param_count >= cf->closure_cap_count
                                ? cf->param_count - cf->closure_cap_count : 0;
        size_t item_pstart = 1;
        if (ity == RS_TY_TUPLE && isid >= 0 &&
            (size_t)isid < mod->tuple_count) {
            const RsTupleDef *td = &mod->tuples[isid];
            if (td->count > 0 && td->count < call_arity) {
                for (size_t ti = 0; ti < td->count && ti < call_arity; ti++) {
                    cf->params[ti].type = td->types[ti];
                    cf->params[ti].struct_id = td->struct_ids[ti];
                }
                item_pstart = td->count;
            } else if (call_arity >= 1) {
                cf->params[0].type = ity;
                cf->params[0].struct_id = isid;
            }
        } else if (call_arity >= 1) {
            cf->params[0].type = ity;
            cf->params[0].struct_id = isid;
        }
        if (call_arity > item_pstart)
            patch_closure_item_type(mod, &mod->fns[cfidx], item_pstart,
                                    rd->item_type, rd->item_sid);
        mod->fns[cfidx].checked = false;
        check_fn_once(mod, &mod->fns[cfidx]);
        cf = &mod->fns[cfidx];
        if (!rs_type_is_unresolved(cf->ret_type)) {
            e->type = cf->ret_type;
            e->struct_id = cf->ret_struct_id;
        } else {
            e->type = ity;
            e->struct_id = isid;
        }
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
    if (ac == 1 && ((ml == 3 && memcmp(mn, "any", 3) == 0) ||
                    (ml == 3 && memcmp(mn, "all", 3) == 0))) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (cf) {
            int cfidx = (int)(cf - mod->fns);
            RsIterDef base = mod->iters[rdef];
            iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
            check_fn_once(mod, &mod->fns[cfidx]);
        }
        e->type = RS_TY_BOOL;
        e->struct_id = -1;
        e->u.method_call.recv_struct_id = recv->struct_id;
        return true;
    }
    if (ac == 1 && ((ml == 8 && memcmp(mn, "position", 8) == 0) ||
                    (ml == 9 && memcmp(mn, "rposition", 9) == 0))) {
        const RsFn *cf = iter_closure(mod, e->u.method_call.args.items[0]);
        if (cf) {
            int cfidx = (int)(cf - mod->fns);
            RsIterDef base = mod->iters[rdef];
            iter_patch_closure(mod, &mod->fns[cfidx], &base, false, RS_TY_INFER, -1);
            check_fn_once(mod, &mod->fns[cfidx]);
        }
        e->type = RS_TY_ENUM;
        e->struct_id = iter_option_enum(mod, RS_TY_USIZE, -1);
        e->u.method_call.recv_struct_id = recv->struct_id;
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
        const RsSym *sym = find_sym(ctx, cp->name, cp->name_len);
        if (sym && cp->is_ref) {
            /* By-reference captures need stable storage at the definition
             * site, so the lowering spill does not re-initialize the cell
             * at every call inside a loop. */
            RsSym *msym = (RsSym *)sym;
            if (msym->decl) {
                msym->decl->u.let_s.addr_taken = true;
            } else if (ctx->fn &&
                       (size_t)(msym - ctx->syms) < ctx->fn->param_count) {
                ((RsFn *)ctx->fn)->params[msym - ctx->syms].addr_taken = true;
            }
        }
        if (sym && !rs_type_is_unresolved(sym->type) &&
            (rs_type_is_unresolved(cp->type) || cp->type != sym->type ||
             cp->struct_id != sym->struct_id)) {
            cp->type = sym->type;
            cp->struct_id = sym->struct_id;
            cp->elem_type = sym->elem_type;
            cp->elem_struct_id = sym->elem_struct_id;
            cp->array_len = sym->array_len;
            mcf->checked = false;
        }
    }
}

/* By-reference captures of a directly-called closure need stable storage
 * at the definition site (see patch_closure_captures_from_ctx). */
static void mark_closure_capture_addrs(RsCheckCtx *ctx, const RsFn *fn) {
    if (!fn || fn->name_len < 12 || memcmp(fn->name, "_rs_closure_", 12) != 0)
        return;
    if (fn->closure_cap_count == 0) return;
    size_t arity = fn->param_count >= fn->closure_cap_count
                       ? fn->param_count - fn->closure_cap_count
                       : 0;
    for (size_t i = arity; i < fn->param_count; i++) {
        const RsParam *cp = &fn->params[i];
        if (!cp->is_ref) continue;
        const RsSym *sym = find_sym(ctx, cp->name, cp->name_len);
        if (!sym) continue;
        RsSym *msym = (RsSym *)sym;
        if (msym->decl) {
            msym->decl->u.let_s.addr_taken = true;
        } else if (ctx->fn &&
                   (size_t)(msym - ctx->syms) < ctx->fn->param_count) {
            ((RsFn *)ctx->fn)->params[msym - ctx->syms].addr_taken = true;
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
    } else if (rt == RS_TY_VOID) {
        /* Unit receiver: impls live in the tuple-template machinery
         * (zero target args), instantiated under a synthetic name. */
        tn = rs_tuple_impl_inst_name(ctx->mod, RS_TY_VOID, -1, &tl);
        if (!tn) return NULL;
    } else if (rt >= RS_TY_BOOL && rt <= RS_TY_F64) {
        tn = rs_type_name(rt);
        tl = strlen(tn);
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
    const RsFn *rf = find_fn(ctx->mod, mangled, ctl + 2 + ml);
    if (!rf) rf = find_fn_incl_generic(ctx->mod, mangled, ctl + 2 + ml);
    if (!rf) {
        size_t al = 0;
        const char *alias = rs_int_alias_name(tn, ctl, &al);
        if (alias) {
            if (al + 2 + ml < sizeof(mangled)) {
                memcpy(mangled, alias, al);
                mangled[al] = '_';
                mangled[al + 1] = '_';
                memcpy(mangled + al + 2, mname, ml);
                rf = find_fn(ctx->mod, mangled, al + 2 + ml);
                if (!rf) rf = find_fn_incl_generic(ctx->mod, mangled, al + 2 + ml);
            }
        }
    }
    return rf;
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

static bool overload_type_matches(const RsModule *mod, RsTypeKind pt, int psid,
                                  RsTypeKind at, int asid, int depth) {
    if (depth > 3) return true;
    if (rs_type_is_unresolved(pt) || rs_type_is_unresolved(at)) return true;
    if (pt == RS_TY_INFER || at == RS_TY_INFER ||
        pt == RS_TY_UNKNOWN || at == RS_TY_UNKNOWN)
        return true;
    if (pt == RS_TY_PTR && psid >= 0 && (size_t)psid < mod->ptr_count) {
        const RsPtrDef *pd = &mod->ptrs[psid];
        if (at == RS_TY_PTR && asid >= 0 && (size_t)asid < mod->ptr_count) {
            const RsPtrDef *ad = &mod->ptrs[asid];
            return overload_type_matches(mod, pd->elem_type, pd->elem_struct_id,
                                         ad->elem_type, ad->elem_struct_id,
                                         depth + 1);
        }
        return overload_type_matches(mod, pd->elem_type, pd->elem_struct_id,
                                     at, asid, depth + 1);
    }
    if (at == RS_TY_PTR && asid >= 0 && (size_t)asid < mod->ptr_count) {
        const RsPtrDef *ad = &mod->ptrs[asid];
        return overload_type_matches(mod, pt, psid, ad->elem_type,
                                     ad->elem_struct_id, depth + 1);
    }
    if (pt != at) return false;
    if (pt == RS_TY_STRUCT || pt == RS_TY_ENUM || pt == RS_TY_PTR ||
        pt == RS_TY_SLICE || pt == RS_TY_TUPLE) {
        if (psid < 0 || asid < 0) return true;
        return psid == asid;
    }
    return true;
}

static const RsFn *find_overloaded_method(const RsModule *mod,
                                          const char *tname, size_t tlen,
                                          const char *mname, size_t mlen,
                                          const RsExpr *recv,
                                          const RsExprList *args) {
    if (!tname || !mname || !recv) return NULL;
    const RsFn *best = NULL;
    int best_score = -1;
    for (size_t fi = 0; fi < mod->fn_count; fi++) {
        const RsFn *cf = &mod->fns[fi];
        if (cf->type_param_count > 0) continue;
        if (cf->name_len <= tlen + 4 + 2 + mlen) continue;
        if (memcmp(cf->name, tname, tlen) != 0) continue;
        if (cf->name[tlen] != '_' || cf->name[tlen + 1] != '_' ||
            cf->name[tlen + 2] != 'o' || cf->name[tlen + 3] != 'v')
            continue;
        size_t pos = tlen + 4;
        if (pos >= cf->name_len || cf->name[pos] < '0' || cf->name[pos] > '9')
            continue;
        while (pos < cf->name_len && cf->name[pos] >= '0' && cf->name[pos] <= '9')
            pos++;
        if (pos + 2 + mlen != cf->name_len) continue;
        if (cf->name[pos] != '_' || cf->name[pos + 1] != '_') continue;
        if (memcmp(cf->name + pos + 2, mname, mlen) != 0) continue;
        if (cf->param_count != (args ? args->count : 0) + 1) continue;
        if (cf->param_count > 0) {
            const RsParam *p0 = &cf->params[0];
            if (!overload_type_matches(mod, p0->type, p0->struct_id,
                                       recv->type, recv->struct_id, 0))
                continue;
        }
        bool ok = true;
        for (size_t ai = 0; args && ai < args->count; ai++) {
            const RsExpr *arg = args->items[ai];
            if (!arg || ai + 1 >= cf->param_count) continue;
            const RsParam *pm = &cf->params[ai + 1];
            if (!overload_type_matches(mod, pm->type, pm->struct_id,
                                       arg->type, arg->struct_id, 0)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        if (!best) best = cf;
    }
    return best;
}

/* Does `type_name` implement `trait` (directly, through a blanket impl
 * whose bound holds, or as a primitive builtin)? Used for generic
 * blanket-impl method dispatch. */
static bool type_has_trait_for_dispatch(const RsModule *mod,
                                        const char *trait, size_t trait_len,
                                        const char *type_name, size_t type_len,
                                        int depth) {
    if (depth > 4 || !trait || !type_name) return false;
    for (size_t ti = 0; ti < mod->trait_impl_count; ti++) {
        const RsTraitImpl *impl = &mod->trait_impls[ti];
        if (impl->is_template) continue;
        if (impl->trait_len == trait_len &&
            memcmp(impl->trait_name, trait, trait_len) == 0 &&
            impl->type_len == type_len &&
            memcmp(impl->type_name, type_name, type_len) == 0)
            return true;
    }
    for (size_t bi = 0; bi < mod->blanket_impl_count; bi++) {
        const struct RsBlanketImplRec *b = &mod->blanket_impls[bi];
        if (b->trait_len != trait_len ||
            memcmp(b->trait_name, trait, trait_len) != 0)
            continue;
        const char *bn = b->bound_name;
        size_t bl = b->bound_len;
        if ((bl == 4 && memcmp(bn, "Send", 4) == 0) ||
            (bl == 4 && memcmp(bn, "Sync", 4) == 0) ||
            (bl == 5 && memcmp(bn, "Sized", 5) == 0) ||
            (bl == 5 && memcmp(bn, "Unpin", 5) == 0))
            return true;
        if (type_has_trait_for_dispatch(mod, bn, bl, type_name, type_len,
                                        depth + 1))
            return true;
    }
    /* Derived Debug impls are flags on the type definition, not
     * trait_impl records. */
    if (trait_len == 5 && memcmp(trait, "Debug", 5) == 0) {
        int sid = rs_find_struct(mod, type_name, type_len);
        if (sid >= 0 && mod->structs[sid].derive_debug) return true;
        int eid = rs_find_enum(mod, type_name, type_len);
        if (eid >= 0 && mod->enums[eid].derive_debug) return true;
    }
    if (rs_parse_type_name(type_name, type_len) != RS_TY_INFER) {
        static const char *const prim_traits[] = {
            "Copy", "Clone", "PartialEq", "Eq", "PartialOrd", "Ord",
            "Hash", "Debug", "Display", "Default", "Send", "Sync",
            "Unpin", "Sized"
        };
        for (size_t pi = 0; pi < sizeof(prim_traits) / sizeof(prim_traits[0]); pi++)
            if (strlen(prim_traits[pi]) == trait_len &&
                memcmp(prim_traits[pi], trait, trait_len) == 0)
                return true;
    }
    return false;
}

/* Find a method supplied by a generic (blanket) trait impl, e.g.
 * `impl<T: Get> Grab for T { fn grab }` called on a concrete `S`.
 * The impl body is stored under the type-parameter name (`T__grab`);
 * specialize_shared_fn later binds the receiver type. */
/* Does a fn-ptr (closure) receiver satisfy `trait`? Fn-family traits

 * hold by signature; blanket impls recurse through their bound. */

static bool fn_ptr_satisfies_trait(const RsModule *mod, const char *trait,

                                   size_t trait_len, int depth) {

    if (depth > 4 || !trait) return false;

    if ((trait_len == 2 && memcmp(trait, "Fn", 2) == 0) ||

        (trait_len == 5 && memcmp(trait, "FnMut", 5) == 0) ||

        (trait_len == 6 && memcmp(trait, "FnOnce", 6) == 0))

        return true;

    for (size_t bi = 0; bi < mod->blanket_impl_count; bi++) {

        const struct RsBlanketImplRec *b = &mod->blanket_impls[bi];

        if (b->trait_len == trait_len &&

            memcmp(b->trait_name, trait, trait_len) == 0 &&

            fn_ptr_satisfies_trait(mod, b->bound_name, b->bound_len,

                                   depth + 1))

            return true;

    }

    return false;

}


static const RsFn *find_generic_impl_method(const RsModule *mod,
                                            const char *tname, size_t tlen,
                                            const char *mname, size_t mlen,
                                            const RsExprList *args,
                                            bool fn_ptr_recv) {
    if (!tname || !mname) return NULL;
    for (size_t fi = 0; fi < mod->fn_count; fi++) {
        const RsFn *cf = &mod->fns[fi];
        if (!cf->generic_impl_body) continue;
        if (cf->param_count != (args ? args->count : 0) + 1) continue;
        if (cf->name_len <= mlen + 2) continue;
        size_t plen = cf->name_len - mlen - 2;
        if (memcmp(cf->name + plen, "__", 2) != 0) continue;
        if (memcmp(cf->name + plen + 2, mname, mlen) != 0) continue;
        bool prefix_is_param = false;
        for (size_t k = 0; k < cf->type_param_count; k++)
            if (!cf->type_params[k].is_const &&
                cf->type_params[k].len == plen &&
                memcmp(cf->type_params[k].name, cf->name, plen) == 0)
                prefix_is_param = true;
        if (!prefix_is_param) continue;
        for (size_t ti = 0; ti < mod->trait_count; ti++) {
            const RsTraitDef *td = &mod->traits[ti];
            if (!find_trait_method(mod, (int)ti, mname, mlen)) continue;
            if (type_has_trait_for_dispatch(mod, td->name, td->name_len,
                                                        tname, tlen, 0) ||
                            (fn_ptr_recv &&
                             fn_ptr_satisfies_trait(mod, td->name, td->name_len,
                                                      0)))
                return cf;
        }
    }
    return NULL;
}

static int fn_name_token_score(const char *ctxn, size_t ctl,
                               const char *cand, size_t cl) {
    if (!ctxn || !cand) return 0;
    int score = 0;
    size_t i = 0;
    while (i < ctl) {
        size_t e = i;
        while (e + 1 < ctl && !(ctxn[e] == '_' && ctxn[e + 1] == '_')) e++;
        size_t slen = e - i;
        if (slen >= 4 && slen <= cl && memmem(cand, cl, ctxn + i, slen))
            score += (int)slen;
        if (e + 1 >= ctl) break;
        i = e + 2;
    }
    return score;
}

static void reserve_fn_slots(RsModule *mod, size_t extra) {
    if (mod->fn_count + extra <= mod->fn_cap) return;
    size_t ncap = mod->fn_count + extra + 1024;
    mod->fns = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));
    mod->fn_cap = ncap;
}

/* Deep unresolved check (placeholder template arguments included),
 * mirroring mono_type_has_unresolved in mono.c. */
static bool check_type_has_unresolved(const RsModule *mod, RsTypeKind ty,
                                      int sid, int depth) {
    if (depth > 8) return false;
    if (rs_type_is_unresolved(ty)) return true;
    if (ty == RS_TY_STRUCT && sid >= 0 &&
        (size_t)sid < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[sid];
        if (sd->is_instance)
            for (size_t k = 0; k < sd->template_arg_count && k < 8; k++)
                if (check_type_has_unresolved(mod, sd->template_args[k],
                                              sd->template_arg_sids[k],
                                              depth + 1))
                    return true;
    }
    if (ty == RS_TY_ENUM && sid >= 0 &&
        (size_t)sid < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[sid];
        if (ed->is_instance)
            for (size_t k = 0; k < ed->template_arg_count && k < 8; k++)
                if (check_type_has_unresolved(mod, ed->template_args[k],
                                              ed->template_arg_sids[k],
                                              depth + 1))
                    return true;
    }
    if (ty == RS_TY_PTR && sid >= 0 &&
        (size_t)sid < mod->ptr_count)
        return check_type_has_unresolved(
            mod, mod->ptrs[sid].elem_type, mod->ptrs[sid].elem_struct_id,
            depth + 1);
    if (ty == RS_TY_SLICE && sid >= 0 &&
        (size_t)sid < mod->slice_count)
        return check_type_has_unresolved(
            mod, mod->slices[sid].elem_type, mod->slices[sid].elem_struct_id,
            depth + 1);
    return false;
}

static const RsFn *specialize_shared_fn(RsCheckCtx *ctx, const RsFn *fn,
                                         const RsExpr *recv,
                                         const RsExprList *args,
                                         const RsExpr *call_e) {
    if (!fn || (!fn->generic_impl_body && fn->type_param_count == 0) || fn->param_count > 16) return fn;
    RsParam tmp[16];
    int recv_tp_idx9 = fn->param_count > 0
        ? rs_type_param_sid_index(fn->params[0].struct_id) : -1;
    for (size_t i = 0; i < fn->param_count; i++) tmp[i] = fn->params[i];
    if (recv && fn->param_count > 0 &&
        rs_type_is_unresolved(tmp[0].type) &&
        !rs_type_is_unresolved(recv->type) && recv->type != RS_TY_VOID) {
        tmp[0].type = recv->type;
        tmp[0].struct_id = recv->struct_id;
        tmp[0].elem_type = recv->elem_type;
        tmp[0].elem_struct_id = recv->elem_struct_id;
        tmp[0].array_len = recv->array_len;
    }
    for (size_t ai = 0; args && ai < args->count; ai++) {
        size_t pi = ai + (recv ? 1 : 0);
        if (pi >= fn->param_count) break;
        const RsExpr *arg = args->items[ai];
        if (!arg || rs_type_is_unresolved(tmp[pi].type) == 0) continue;
        if (rs_type_is_unresolved(arg->type) || arg->type == RS_TY_VOID)
            continue;
        tmp[pi].type = arg->type;
        if (tmp[pi].is_ref && arg->type == RS_TY_PTR) { tmp[pi].is_ref = false; tmp[pi].addr_taken = false; }
        tmp[pi].struct_id = arg->struct_id;
        tmp[pi].elem_type = arg->elem_type;
        tmp[pi].elem_struct_id = arg->elem_struct_id;
        tmp[pi].array_len = arg->array_len;
    }
    char nb[768];
    int nn = snprintf(nb, sizeof(nb), "%.*s__gi",
                      (int)(fn->name_len < 300 ? fn->name_len : 300), fn->name);
    if (nn <= 0) return fn;
    for (size_t i = 0; i < fn->param_count; i++) {
        if ((size_t)nn >= sizeof(nb) - 64) break;
        nn += snprintf(nb + nn, sizeof(nb) - (size_t)nn, "_%d_%d_%zu",
                       (int)tmp[i].type, tmp[i].struct_id, tmp[i].array_len);
    }
    if ((size_t)nn >= sizeof(nb)) return fn;
    const RsFn *existing = find_fn(ctx->mod, nb, (size_t)nn);
    if (existing) return existing;
    RsFn cf = *fn;
    char *nm = (char *)rs_alloc(&ctx->mod->arena, (size_t)nn + 1);
    memcpy(nm, nb, (size_t)nn + 1);
    cf.name = nm;
    cf.name_len = (size_t)nn;
    if (ctx->fn && ctx->fn->module_id >= 0)
        cf.module_id = ctx->fn->module_id;
    cf.checked = false;
    cf.generic_impl_body = false;
    cf.type_param_count = 0;
    cf.mono_instantiated = true;
    cf.emitted_generic_copy = true;
    cf.export_symbol = false;
    cf.is_public = false;
    cf.params = (RsParam *)rs_alloc(&ctx->mod->arena,
                                    fn->param_count * sizeof(RsParam));
    memcpy(cf.params, tmp, fn->param_count * sizeof(RsParam));
    /* Substitute the concrete receiver/argument types into the return
     * and parameter types, resolving associated-type placeholders
     * (`<T as Get>::Value` with T := receiver type). */
    if (fn->type_param_count > 0 && fn->type_param_count <= 8) {
        RsTypeKind tpt[8];
        int tpsid[8];
        for (size_t k = 0; k < 8; k++) {
            tpt[k] = RS_TY_INFER;
            tpsid[k] = -1;
        }
        for (size_t i = 0; i < fn->param_count && i < 16; i++) {
            if (!tmp[i].type_param) continue;
            for (size_t k = 0; k < fn->type_param_count; k++) {
                if (fn->type_params[k].is_const) continue;
                if (fn->type_params[k].len == tmp[i].type_param_len &&
                    memcmp(fn->type_params[k].name, tmp[i].type_param,
                           tmp[i].type_param_len) == 0 &&
                    rs_type_is_unresolved(tpt[k])) {
                    tpt[k] = tmp[i].type;
                    tpsid[k] = tmp[i].struct_id;
                }
            }
        }
        if (recv_tp_idx9 >= 0 && (size_t)recv_tp_idx9 < fn->type_param_count &&
            rs_type_is_unresolved(tpt[recv_tp_idx9])) {
            /* Self params often carry no type_param name (parsed from
             * the impl prefix); bind the impl tp from the receiver
             * type recorded in the original param's tp sid. */
            tpt[recv_tp_idx9] = tmp[0].type;
            tpsid[recv_tp_idx9] = tmp[0].struct_id;
        }
                /* Bind any remaining type params from the expected return
         * type (e.g. `map<U>` called where Vec<String> is expected:
         * U occurs only in the return type and the closure bound,
         * so neither params nor receiver can bind it). */
        /* Expected type: the call expr's contextualized type, or
         * the enclosing fn's return for a tail call whose expr type
         * was already substituted with placeholders by mono. */
        RsTypeKind exp_ty9 = call_e ? call_e->type : RS_TY_INFER;
        int exp_sid9 = call_e ? call_e->struct_id : -1;
        RsTypeKind exp_ety9 = call_e ? call_e->elem_type : RS_TY_INFER;
        int exp_esid9 = call_e ? call_e->elem_struct_id : -1;
        if (call_e && ctx->fn && ctx->fn->body.tail == call_e &&
            (rs_type_is_unresolved(exp_ty9) ||
             check_type_has_unresolved(ctx->mod, exp_ty9, exp_sid9, 0)) &&
            !rs_type_is_unresolved(ctx->fn->ret_type) &&
            !check_type_has_unresolved(ctx->mod, ctx->fn->ret_type,
                                       ctx->fn->ret_struct_id, 0)) {
            exp_ty9 = ctx->fn->ret_type;
            exp_sid9 = ctx->fn->ret_struct_id;
        }
        if (call_e && !rs_type_is_unresolved(exp_ty9) &&
            exp_ty9 != RS_TY_VOID &&
            !check_type_has_unresolved(ctx->mod, exp_ty9, exp_sid9, 0)) {
            RsTypeKind tpt_save[8];
            int tpsid_save[8];
            RsTypeKind telems9[8];
            int telemsids9[8];
            for (size_t k = 0; k < 8; k++) {
                tpt_save[k] = tpt[k];
                tpsid_save[k] = tpsid[k];
                telems9[k] = RS_TY_INFER;
                telemsids9[k] = -1;
            }
            infer_tpl_type_arg(ctx->mod, fn->ret_type, fn->ret_struct_id,
                               RS_TY_INFER, -1, exp_ty9,
                               exp_sid9, exp_ety9,
                               exp_esid9, tpt, tpsid,
                               telems9, telemsids9);
            for (size_t k = 0; k < fn->type_param_count; k++) {
                if (!rs_type_is_unresolved(tpt_save[k])) {
                    tpt[k] = tpt_save[k];
                    tpsid[k] = tpsid_save[k];
                }
            }
        }
        if (fn->type_param_count > 0)
            rs_solve_bound_params(ctx->mod, fn->type_params,
                                  fn->type_param_count, tpt, tpsid);
rs_subst_generic_type(ctx->mod, &cf.ret_type, &cf.ret_struct_id,
                              NULL, NULL, NULL, tpt, tpsid,
                              fn->type_param_count, fn->span);
        for (size_t i = 0; i < fn->param_count; i++)
            rs_subst_generic_type(ctx->mod, &cf.params[i].type,
                                  &cf.params[i].struct_id,
                                  &cf.params[i].elem_type,
                                  &cf.params[i].elem_struct_id,
                                  &cf.params[i].array_len, tpt, tpsid,
                                  fn->type_param_count, fn->span);
    }
    cf.body = (RsBlock){0};
    rs_clone_block(&ctx->mod->arena, &fn->body, &cf.body);
    reserve_fn_slots(ctx->mod, 1);
    int idx = (int)ctx->mod->fn_count++;
    ctx->mod->fns[idx] = cf;
    return &ctx->mod->fns[idx];
}

/* Infer generic template arguments by matching a template parameter type
 * against a concrete argument type (direct parameter references, generic
 * struct/enum instance arguments, and pointer/slice elements). */
static void infer_tpl_type_arg(RsModule *mod, RsTypeKind pt, int psid,
                               RsTypeKind pet, int pesid,
                               RsTypeKind at, int asid,
                               RsTypeKind aet, int aesid,
                               RsTypeKind *targs, int *tsids,
                               RsTypeKind *telems, int *telem_sids) {
    int idx = rs_type_param_sid_index(psid);
    if (idx >= 0 && (size_t)idx < 8) {
        if (!rs_type_is_unresolved(at) && at != RS_TY_UNKNOWN) {
            targs[idx] = at;
            tsids[idx] = asid;
            telems[idx] = aet;
            telem_sids[idx] = aesid;
        }
        return;
    }
    int eidx = rs_type_param_sid_index(pesid);
    if (eidx >= 0 && (size_t)eidx < 8 && !rs_type_is_unresolved(aet)) {
        targs[eidx] = aet;
        tsids[eidx] = aesid;
    }
    if (pt == RS_TY_STRUCT && at == RS_TY_STRUCT && psid >= 0 && asid >= 0 &&
        (size_t)psid < mod->struct_count && (size_t)asid < mod->struct_count) {
        const RsStructDef *pd = &mod->structs[psid];
        const RsStructDef *ad = &mod->structs[asid];
        if (pd->is_instance && ad->is_instance &&
            pd->template_sid == ad->template_sid) {
            size_t n = pd->template_arg_count < ad->template_arg_count
                           ? pd->template_arg_count : ad->template_arg_count;
            for (size_t k = 0; k < n && k < 8; k++)
                infer_tpl_type_arg(mod, pd->template_args[k],
                                   pd->template_arg_sids[k],
                                   pd->template_arg_elem_types[k],
                                   pd->template_arg_elem_sids[k],
                                   ad->template_args[k], ad->template_arg_sids[k],
                                   ad->template_arg_elem_types[k],
                                   ad->template_arg_elem_sids[k],
                                   targs, tsids, telems, telem_sids);
        }
        return;
    }
    if (pt == RS_TY_ENUM && at == RS_TY_ENUM && psid >= 0 && asid >= 0 &&
        (size_t)psid < mod->enum_count && (size_t)asid < mod->enum_count) {
        const RsEnumDef *pd = &mod->enums[psid];
        const RsEnumDef *ad = &mod->enums[asid];
        if (pd->is_instance && ad->is_instance &&
            pd->template_eid == ad->template_eid) {
            size_t n = pd->template_arg_count < ad->template_arg_count
                           ? pd->template_arg_count : ad->template_arg_count;
            for (size_t k = 0; k < n && k < 8; k++)
                infer_tpl_type_arg(mod, pd->template_args[k],
                                   pd->template_arg_sids[k],
                                   RS_TY_INFER, -1,
                                   ad->template_args[k], ad->template_arg_sids[k],
                                   RS_TY_INFER, -1,
                                   targs, tsids, telems, telem_sids);
        }
        return;
    }
    if ((pt == RS_TY_PTR || pt == RS_TY_SLICE) && pt == at && psid >= 0 &&
        asid >= 0) {
        if (pt == RS_TY_PTR && (size_t)psid < mod->ptr_count &&
            (size_t)asid < mod->ptr_count) {
            const RsPtrDef *ppd = &mod->ptrs[psid];
            const RsPtrDef *apd = &mod->ptrs[asid];
            infer_tpl_type_arg(mod, ppd->elem_type, ppd->elem_struct_id,
                               RS_TY_INFER, -1, apd->elem_type,
                               apd->elem_struct_id, RS_TY_INFER, -1, targs,
                               tsids, telems, telem_sids);
        } else if (pt == RS_TY_SLICE && (size_t)psid < mod->slice_count &&
                   (size_t)asid < mod->slice_count) {
            const RsSliceDef *psl = &mod->slices[psid];
            const RsSliceDef *asl = &mod->slices[asid];
            infer_tpl_type_arg(mod, psl->elem_type, psl->elem_struct_id,
                               RS_TY_INFER, -1, asl->elem_type,
                               asl->elem_struct_id, RS_TY_INFER, -1, targs,
                               tsids, telems, telem_sids);
        }
    }
}

static void refine_callee_params_from_args(RsModule *mod, const RsFn *fn,
                                            const RsExprList *args) {
    if (!fn || !args) return;
    RsFn *mfn = (RsFn *)fn;
    bool changed = false;
    for (size_t i = 0; i < args->count && i < fn->param_count; i++) {
        RsParam *pm = &mfn->params[i];
        /* An opaque fn-pointer parameter refined by a reference to a closure
         * with a known signature: adopt that signature for this callee
         * instantiation so calls through the reference are typed. */
        if (pm->type == RS_TY_PTR && pm->struct_id >= 0 &&
            (size_t)pm->struct_id < mod->ptr_count &&
            mod->ptrs[pm->struct_id].is_fn &&
            rs_type_is_unresolved(mod->ptrs[pm->struct_id].fn_ret_type)) {
            const RsExpr *arg = args->items[i];
            if (arg && arg->kind == RS_EXPR_BORROW &&
                arg->type == RS_TY_PTR && arg->struct_id >= 0 &&
                (size_t)arg->struct_id < mod->ptr_count &&
                mod->ptrs[arg->struct_id].elem_struct_id >= 0) {
                int pe = mod->ptrs[arg->struct_id].elem_struct_id;
                if ((size_t)pe < mod->ptr_count && mod->ptrs[pe].is_fn &&
                    !rs_type_is_unresolved(mod->ptrs[pe].fn_ret_type)) {
                    pm->struct_id = pe;
                    changed = true;
                    continue;
                }
            }
        }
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
        changed = true;
    }
    if (changed) mfn->checked = false;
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
        e->type = RS_TY_SLICE;
        e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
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
                RsConstDef *cd = &ctx->mod->consts[cid];
                check_const_once(ctx->mod, cd);
                e->constant = cid + 1;
                e->type = cd->type;
                e->struct_id = cd->struct_id;
                e->elem_type = cd->elem_type;
                e->elem_struct_id = cd->elem_struct_id;
                e->array_len = cd->array_len;
                e->array_inner_len = cd->array_inner_len;
                break;
            }
            if ((e->u.var.len == 24 &&
                 memcmp(e->u.var.name, "__cf_generic_trait_const", 24) == 0) ||
                (e->u.var.len > 26 &&
                 memcmp(e->u.var.name, "__cf_generic_trait_const__", 26) == 0)) {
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
                /* Generic fn item with a known expected fn-pointer type:
                 * instantiate the template at those argument types. */
                {
                    int tpl_idx = -1;
                    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                        const RsFn *cand = &ctx->mod->fns[fi];
                        if (cand->type_param_count == 0) continue;
                        if (cand->name_len == e->u.var.len &&
                            memcmp(cand->name, e->u.var.name, e->u.var.len) == 0) {
                            tpl_idx = (int)fi;
                            break;
                        }
                    }
                    if (tpl_idx >= 0 && e->type == RS_TY_PTR &&
                        e->struct_id >= 0 &&
                        (size_t)e->struct_id < ctx->mod->ptr_count &&
                        ctx->mod->ptrs[e->struct_id].is_fn) {
                        const RsFn *tpl = &ctx->mod->fns[tpl_idx];
                        const RsPtrDef *pd = &ctx->mod->ptrs[e->struct_id];
                        RsTypeKind tpt[8];
                        int tpsid[8];
                        RsTypeKind tpnet[8];
                        int tpnesid[8];
                        size_t tpnal[8];
                        for (size_t ti = 0; ti < 8; ti++) {
                            tpt[ti] = RS_TY_INFER;
                            tpsid[ti] = -1;
                            tpnet[ti] = RS_TY_INFER;
                            tpnesid[ti] = -1;
                            tpnal[ti] = 0;
                        }
                        for (size_t pj = 0; pj < tpl->param_count && pj < 8; pj++) {
                            int pidx = rs_type_param_sid_index(tpl->params[pj].struct_id);
                            if (pidx < 0 && tpl->params[pj].type_param) {
                                for (size_t ti2 = 0; ti2 < tpl->type_param_count; ti2++)
                                    if (!tpl->type_params[ti2].is_const &&
                                        tpl->type_params[ti2].len == tpl->params[pj].type_param_len &&
                                        memcmp(tpl->type_params[ti2].name, tpl->params[pj].type_param, tpl->params[pj].type_param_len) == 0)
                                        pidx = (int)ti2;
                            }
                            if (pidx >= 0 && (size_t)pidx < tpl->type_param_count &&
                                pj < pd->fn_arg_count) {
                                tpt[pidx] = pd->fn_arg_types[pj];
                                tpsid[pidx] = pd->fn_arg_sids[pj];
                            }
                        }
                        {
                            int ridx = rs_type_param_sid_index(tpl->ret_struct_id);
                            if (ridx < 0 && tpl->ret_type_param) {
                                for (size_t ti2 = 0; ti2 < tpl->type_param_count; ti2++)
                                    if (!tpl->type_params[ti2].is_const &&
                                        tpl->type_params[ti2].len == tpl->ret_type_param_len &&
                                        memcmp(tpl->type_params[ti2].name, tpl->ret_type_param, tpl->ret_type_param_len) == 0)
                                        ridx = (int)ti2;
                            }
                            if (ridx >= 0 && (size_t)ridx < tpl->type_param_count &&
                                rs_type_is_unresolved(tpl->ret_type))
                                tpt[ridx] = pd->fn_ret_type;
                        }
                        bool all_ok = true;
                        for (size_t ti = 0; ti < tpl->type_param_count; ti++)
                            if (!tpl->type_params[ti].is_const &&
                                rs_type_is_unresolved(tpt[ti]))
                                all_ok = false;
                        if (all_ok) {
                            size_t mlen = 0;
                            const char *mname = rs_mono_instantiate_fn(
                                ctx->mod, tpl->module_id, tpl_idx, tpt, tpsid,
                                tpnet, tpnesid, tpnal, &mlen);
                            const RsFn *nfn = mname ? find_fn(ctx->mod, mname, mlen) : NULL;
                            if (nfn) {
                                e->u.var.name = mname;
                                e->u.var.len = mlen;
                                e->type = RS_TY_PTR;
                                e->struct_id = intern_fn_ptr_type(ctx->mod, nfn);
                                break;
                            }
                        }
                    }
                    if (tpl_idx >= 0) {
                        /* Generic fn item used as a plain value (`let f1 = f;`):
                         * keep the template name; the call site instantiates
                         * it from the argument types. */
                        e->type = RS_TY_PTR;
                        e->struct_id = -1;
                        break;
                    }
                }
            }
            if (e->type == RS_TY_PTR && e->struct_id >= 0 &&
                (size_t)e->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[e->struct_id].is_fn) {
                /* Enum variant used as a function value (`let f = Some;`
                 * with a known expected fn-pointer type): synthesize a
                 * constructor function for the instantiated variant. */
                const RsPtrDef *fpd = &ctx->mod->ptrs[e->struct_id];
                int ret_eid = fpd->fn_ret_type == RS_TY_ENUM ? fpd->fn_ret_sid : -1;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *ed = &ctx->mod->enums[ei];
                    int vid = rs_find_enum_variant(ed, e->u.var.name, e->u.var.len);
                    if (vid < 0) continue;
                    const RsEnumVariant *ev = &ed->variants[vid];
                    if (!ev->has_payload || ev->is_struct_variant) continue;
                    int use_eid = ret_eid;
                    if (use_eid < 0) {
                        if (ed->type_param_count == 1 && fpd->fn_arg_count >= 1)
                            use_eid = rs_intern_generic_enum1(
                                ctx->mod, (int)ei, fpd->fn_arg_types[0],
                                fpd->fn_arg_sids[0], e->span);
                        else
                            continue;
                    }
                    const RsFn *cfn = ensure_enum_variant_ctor_fn(
                        ctx->mod, use_eid,
                        rs_find_enum_variant(&ctx->mod->enums[use_eid],
                                             ev->name, ev->name_len),
                        e->span);
                    if (cfn) {
                        e->u.var.name = cfn->name;
                        e->u.var.len = cfn->name_len;
                        e->type = RS_TY_PTR;
                        e->struct_id = intern_fn_ptr_type(ctx->mod, cfn);
                        break;
                    }
                }
                if (e->u.var.len >= 14 &&
                    memcmp(e->u.var.name, "__cf_enumctor_", 14) == 0)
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
            if (e->u.var.len > 5 &&
                memcmp(e->u.var.name, "_rs_m", 5) == 0) {
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                e->type = RS_TY_PTR;
                e->struct_id = -1;
                break;
            }
            int found_eid = -1, found_vid = -1;
            if (e->type == RS_TY_ENUM && e->struct_id >= 0 &&
                (size_t)e->struct_id < ctx->mod->enum_count) {
                int vid = rs_find_enum_variant(&ctx->mod->enums[e->struct_id],
                                               e->u.var.name, e->u.var.len);
                if (vid >= 0) {
                    found_eid = e->struct_id;
                    found_vid = vid;
                }
            }
            if (found_eid < 0 &&
                ((e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0) ||
                 (e->u.var.len == 4 && memcmp(e->u.var.name, "Some", 4) == 0))) {
                int oeid = -1;
                if (e->type == RS_TY_ENUM && e->struct_id >= 0 &&
                    (size_t)e->struct_id < ctx->mod->enum_count) {
                    const RsEnumDef *ced = &ctx->mod->enums[e->struct_id];
                    if (ced->name_len >= 6 && memcmp(ced->name, "Option", 6) == 0 &&
                        (ced->name_len == 6 || ced->name[6] == '_') &&
                        rs_find_enum_variant(ced, e->u.var.name,
                                             e->u.var.len) >= 0)
                        oeid = e->struct_id;
                }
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
                int reid = -1;
                if (e->type == RS_TY_ENUM && e->struct_id >= 0 &&
                    (size_t)e->struct_id < ctx->mod->enum_count &&
                    type_name_starts_with_ident(ctx->mod->enums[e->struct_id].name,
                                                ctx->mod->enums[e->struct_id].name_len,
                                                "Result"))
                    reid = e->struct_id;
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
                bool glob = imp->alias_len == 1 && imp->alias[0] == '*';
                if (ctx->fn && imp->module != ctx->fn->module_id) continue;
                if (!glob && (imp->alias_len != e->u.var.len ||
                              memcmp(imp->alias, e->u.var.name, e->u.var.len) != 0))
                    continue;
                const char *vname = glob ? e->u.var.name : imp->variant;
                size_t vlen = glob ? e->u.var.len : imp->variant_len;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *ed = &ctx->mod->enums[ei];
                    bool hint_ok = ed->name_len >= imp->enum_hint_len &&
                        memcmp(ed->name + ed->name_len - imp->enum_hint_len,
                               imp->enum_hint, imp->enum_hint_len) == 0;
                    if (!hint_ok) continue;
                    int vid = rs_find_enum_variant(ed, vname, vlen);
                    if (vid >= 0) {
                        found_eid = (int)ei;
                        found_vid = vid;
                        break;
                    }
                }
                if (found_eid >= 0) break;
            }
            bool prelude_variant_name =
                (e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0) ||
                (e->u.var.len == 4 && memcmp(e->u.var.name, "Some", 4) == 0) ||
                (e->u.var.len == 2 && memcmp(e->u.var.name, "Ok", 2) == 0) ||
                (e->u.var.len == 3 && memcmp(e->u.var.name, "Err", 3) == 0);
            if (found_eid < 0 && !prelude_variant_name) {
                char modpfx[32];
                int modpfx_len = -1;
                if (ctx->fn && ctx->fn->module_id >= 0)
                    modpfx_len = snprintf(modpfx, sizeof(modpfx), "_rs_m%d__",
                                          ctx->fn->module_id);
                int same_eid = -1, same_vid = -1;
                int other_eid = -1, other_vid = -1;
                int other_matches = 0;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *cand = &ctx->mod->enums[ei];
                    int vid = rs_find_enum_variant(cand, e->u.var.name,
                                                   e->u.var.len);
                    if (vid < 0) continue;
                    bool cand_same_mod = modpfx_len > 0 &&
                        cand->name_len >= (size_t)modpfx_len &&
                        memcmp(cand->name, modpfx, (size_t)modpfx_len) == 0;
                    if (cand_same_mod) {
                        same_eid = (int)ei;
                        same_vid = vid;
                    } else {
                        other_matches++;
                        if (other_eid < 0) {
                            other_eid = (int)ei;
                            other_vid = vid;
                        }
                    }
                }
                if (same_eid >= 0) {
                    found_eid = same_eid;
                    found_vid = same_vid;
                } else if (other_matches == 1) {
                    found_eid = other_eid;
                    found_vid = other_vid;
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
            if (((e->u.var.len == 4 && memcmp(e->u.var.name, "None", 4) == 0) ||
                 (e->u.var.len == 4 && memcmp(e->u.var.name, "Some", 4) == 0) ||
                 (e->u.var.len == 2 && memcmp(e->u.var.name, "Ok", 2) == 0) ||
                 (e->u.var.len == 3 && memcmp(e->u.var.name, "Err", 3) == 0))) {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                e->binding = -1;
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
            {
                /* Unit-struct values used bare (`PhantomData::<T>`):
                 * the parser mangles them to the instance name. */
                int vsid2 = rs_find_struct(ctx->mod, e->u.var.name, e->u.var.len);
                if (vsid2 >= 0 &&
                    ctx->mod->structs[vsid2].field_count == 0) {
                    RsSpan sp2 = e->span;
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_STRUCT;
                    e->struct_id = vsid2;
                    e->span = sp2;
                    break;
                }
            }
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "undefined variable '%.*s'",
                                   (int)e->u.var.len, e->u.var.name);
            if (!s) break;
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
            e->u.unary.operand->kind == RS_EXPR_VAR &&
            e->u.unary.operand->binding < ctx->sym_count &&
            ctx->syms[e->u.unary.operand->binding].is_ref &&
            ctx->syms[e->u.unary.operand->binding].type != RS_TY_PTR) {
            const RsExpr *op = e->u.unary.operand;
            e->type = op->type;
            e->struct_id = op->struct_id;
            e->elem_type = op->elem_type;
            e->elem_struct_id = op->elem_struct_id;
            e->array_len = op->array_len;
        } else if (e->u.unary.op == RS_UN_DEREF &&
            e->u.unary.operand->type == RS_TY_PTR &&
            e->u.unary.operand->struct_id >= 0 &&
            (size_t)e->u.unary.operand->struct_id < ctx->mod->ptr_count) {
            const RsPtrDef *pd = &ctx->mod->ptrs[e->u.unary.operand->struct_id];
            e->type = pd->elem_type;
            e->struct_id = pd->elem_struct_id;
            /* Field-carried pointer types (&'a T fields) record the
             * concrete element on the operand expr while the ptr def
             * keeps the placeholder: prefer the operand's elem. */
            if (rs_type_is_unresolved(e->type) &&
                !rs_type_is_unresolved(e->u.unary.operand->elem_type)) {
                e->type = e->u.unary.operand->elem_type;
                e->struct_id = e->u.unary.operand->elem_struct_id;
            }
            e->elem_type = e->u.unary.operand->elem_type;
            e->elem_struct_id = e->u.unary.operand->elem_struct_id;
            e->array_len = e->u.unary.operand->array_len;
            e->array_inner_len = e->u.unary.operand->array_inner_len;
        } else if (e->u.unary.op == RS_UN_DEREF &&
                   e->u.unary.operand->type == RS_TY_STRUCT &&
                   e->u.unary.operand->struct_id >= 0 &&
                   (size_t)e->u.unary.operand->struct_id < ctx->mod->struct_count &&
                   (type_name_starts_with_ident(
                        ctx->mod->structs[e->u.unary.operand->struct_id].name,
                        ctx->mod->structs[e->u.unary.operand->struct_id].name_len,
                        "Mutex") ||
                    type_name_starts_with_ident(
                        ctx->mod->structs[e->u.unary.operand->struct_id].name,
                        ctx->mod->structs[e->u.unary.operand->struct_id].name_len,
                        "RwLock") ||
                    type_name_starts_with_ident(
                        ctx->mod->structs[e->u.unary.operand->struct_id].name,
                        ctx->mod->structs[e->u.unary.operand->struct_id].name_len,
                        "RefCell") ||
                    type_name_starts_with_ident(
                        ctx->mod->structs[e->u.unary.operand->struct_id].name,
                        ctx->mod->structs[e->u.unary.operand->struct_id].name_len,
                        "Cell")) &&
                   ctx->mod->structs[e->u.unary.operand->struct_id].template_arg_count >= 1) {
            const RsStructDef *msd =
                &ctx->mod->structs[e->u.unary.operand->struct_id];
            e->type = msd->template_args[0];
            e->struct_id = msd->template_arg_sids[0];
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
                    e->u.unary.op == RS_UN_DEREF ||
                    e->u.unary.op == RS_UN_NOT)) {
            const char *m = (e->u.unary.op == RS_UN_NEG) ? "neg" :
                            (e->u.unary.op == RS_UN_DEREF) ? "deref" : "not";
            const RsFn *fn = NULL;
            if (e->u.unary.op == RS_UN_DEREF &&
                check_expr_is_mut_place(ctx, e->u.unary.operand))
                fn = find_op_fn(ctx, e->u.unary.operand->struct_id,
                                "deref_mut", 1, RS_TY_UNKNOWN, -1);
            if (!fn)
                fn = find_op_fn(ctx, e->u.unary.operand->struct_id, m, 1, RS_TY_UNKNOWN, -1);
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
    case RS_EXPR_BINARY: {
        RsExpr *bl = e->u.binary.lhs, *br = e->u.binary.rhs;
        /* Method-call operand vs a plain variable: check the
         * variable first and contextualize the call with its type
         * so same-name trait impls can be picked by return type
         * (MyTrait<usize> vs MyTrait<u8> get()). */
        bool pre_checked9 = false;
        if (bl->kind == RS_EXPR_METHOD_CALL &&
            rs_type_is_unresolved(bl->type) && br->kind == RS_EXPR_VAR) {
            check_expr(ctx, br);
            if (!rs_type_is_unresolved(br->type) && br->type != RS_TY_VOID)
                contextualize_expr(ctx->mod, bl, br->type, br->struct_id);
            check_expr(ctx, bl);
            pre_checked9 = true;
        } else if (br->kind == RS_EXPR_METHOD_CALL &&
                   rs_type_is_unresolved(br->type) && bl->kind == RS_EXPR_VAR) {
            check_expr(ctx, bl);
            if (!rs_type_is_unresolved(bl->type) && bl->type != RS_TY_VOID)
                contextualize_expr(ctx->mod, br, bl->type, br->struct_id);
            check_expr(ctx, br);
            pre_checked9 = true;
        }
        bool bl_lit = bl->kind == RS_EXPR_INT || bl->kind == RS_EXPR_FLOAT;
        bool br_lit = br->kind == RS_EXPR_INT || br->kind == RS_EXPR_FLOAT;
        /* Check the non-literal side first so a bare literal picks up its
         * type instead of defaulting before the context is known. */
        if (pre_checked9) {
            /* operands already checked above */
        } else         if (bl_lit && !br_lit) {
            check_expr(ctx, br);
            if (!rs_type_is_unresolved(br->type) && br->type != RS_TY_VOID)
                contextualize_expr(ctx->mod, bl, br->type, br->struct_id);
            check_expr(ctx, bl);
        } else if (br_lit && !bl_lit) {
            check_expr(ctx, bl);
            if (!rs_type_is_unresolved(bl->type) && bl->type != RS_TY_VOID)
                contextualize_expr(ctx->mod, br, bl->type, bl->struct_id);
            check_expr(ctx, br);
        } else {
            check_expr(ctx, bl);
            check_expr(ctx, br);
        }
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
            case RS_BIN_BITAND: m = "bitand"; break;
            case RS_BIN_BITOR: m = "bitor"; break;
            case RS_BIN_BITXOR: m = "bitxor"; break;
            default: break;
            }
            if (m) {
                const RsFn *fn = find_op_fn(ctx, e->u.binary.lhs->struct_id, m, 2,
                                                e->u.binary.rhs->type,
                                                e->u.binary.rhs->struct_id);
                if (desugar_op_call(ctx, e, fn, e->u.binary.lhs, e->u.binary.rhs))
                    break;
            }
        }
        if (e->u.binary.lhs->type >= RS_TY_BOOL &&
            e->u.binary.lhs->type <= RS_TY_F64 &&
            !(e->u.binary.rhs->type >= RS_TY_BOOL &&
              e->u.binary.rhs->type <= RS_TY_F64)) {
            /* Mixed primitive/non-primitive operands can come from a
             * user trait impl for the primitive type (e.g. `impl Mul<Foo>
             * for f64`); desugar when such a method exists. */
            const char *m = NULL;
            switch (e->u.binary.op) {
            case RS_BIN_ADD: m = "add"; break;
            case RS_BIN_SUB: m = "sub"; break;
            case RS_BIN_MUL: m = "mul"; break;
            case RS_BIN_DIV: m = "div"; break;
            case RS_BIN_MOD: m = "rem"; break;
            case RS_BIN_BITAND: m = "bitand"; break;
            case RS_BIN_BITOR: m = "bitor"; break;
            case RS_BIN_BITXOR: m = "bitxor"; break;
            default: break;
            }
            if (m) {
                const char *ptn = rs_type_name(e->u.binary.lhs->type);
                char mangled[160];
                int n = snprintf(mangled, sizeof(mangled), "%s__%s", ptn, m);
                const RsFn *fn = NULL;
                if (n > 0 && (size_t)n < sizeof(mangled))
                    fn = find_fn(ctx->mod, mangled, (size_t)n);
                if (fn && fn->param_count == 2 &&
                    desugar_op_call(ctx, e, fn, e->u.binary.lhs, e->u.binary.rhs))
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
    }
    case RS_EXPR_CAST:
        if (!rs_type_is_unresolved(e->u.cast.target) &&

            e->u.cast.target != RS_TY_VOID)

            contextualize_expr(ctx->mod, e->u.cast.expr,

                               e->u.cast.target, e->u.cast.target_struct_id);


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
        {
            RsTypeKind tgt = e->u.cast.target;
            int tsid = e->u.cast.target_struct_id;
            if (tgt == RS_TY_PTR && tsid >= 0 &&
                (size_t)tsid < ctx->mod->ptr_count &&
                rs_type_is_unresolved(ctx->mod->ptrs[tsid].elem_type)) {
                const RsExpr *src = e->u.cast.expr;
                RsTypeKind sty = src->type;
                int ssid = src->struct_id;
                if (sty == RS_TY_PTR && ssid >= 0 &&
                    (size_t)ssid < ctx->mod->ptr_count &&
                    !rs_type_is_unresolved(ctx->mod->ptrs[ssid].elem_type)) {
                    tsid = rs_intern_ptr(ctx->mod,
                                         ctx->mod->ptrs[ssid].elem_type,
                                         ctx->mod->ptrs[ssid].elem_struct_id,
                                         ctx->mod->ptrs[tsid].is_mut);
                } else if (sty == RS_TY_SLICE && ssid >= 0 &&
                           (size_t)ssid < ctx->mod->slice_count) {
                    const RsSliceDef *sl = &ctx->mod->slices[ssid];
                    tsid = rs_intern_ptr(ctx->mod, sl->elem_type,
                                         sl->elem_struct_id,
                                         ctx->mod->ptrs[tsid].is_mut);
                } else if (!rs_type_is_unresolved(sty) && sty != RS_TY_VOID) {
                    tsid = rs_intern_ptr(ctx->mod, sty, ssid,
                                         ctx->mod->ptrs[tsid].is_mut);
                }
            }
            e->type = tgt;
            e->struct_id = tsid;
            e->u.cast.target_struct_id = tsid;
        }
        break;
    case RS_EXPR_SIZEOF:
    case RS_EXPR_ALIGNOF:
    case RS_EXPR_OFFSETOF:
        e->type = RS_TY_USIZE;
        break;
    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL:
        check_expr(ctx, e->u.sizeof_val.expr);
        e->type = RS_TY_USIZE;
        break;
    case RS_EXPR_DEFAULT:
        break;
    case RS_EXPR_RANGE: {
        if (e->u.range_expr.lo) check_expr(ctx, e->u.range_expr.lo);
        if (e->u.range_expr.hi) check_expr(ctx, e->u.range_expr.hi);
        if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
            (size_t)e->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[e->struct_id].iter_def > 0) {
            break;
        }
        RsTypeKind it = RS_TY_I64;
        if (e->u.range_expr.hi &&
            e->u.range_expr.hi->type != RS_TY_INFER)
            it = e->u.range_expr.hi->type;
        else if (e->u.range_expr.lo &&
                 e->u.range_expr.lo->type != RS_TY_INFER)
            it = e->u.range_expr.lo->type;
        e->type = RS_TY_STRUCT;
        e->struct_id = rs_intern_range_iter(ctx->mod, it,
            (e->u.range_expr.hi && e->u.range_expr.hi->struct_id >= 0
                 ? e->u.range_expr.hi->struct_id
                 : (e->u.range_expr.lo ? e->u.range_expr.lo->struct_id : -1)));
        break;
    }
    case RS_EXPR_CALL: {

        if (!e->u.call.callee_expr && check_simd_intrinsic(ctx, e)) break;
        if (!e->u.call.callee_expr && e->explicit_type_count > 0 &&
            ((e->u.call.name_len >= 7 &&
              memcmp(e->u.call.name + e->u.call.name_len - 7, "channel", 7) == 0) ||
             (e->u.call.name_len >= 12 &&
              memcmp(e->u.call.name + e->u.call.name_len - 12, "sync_channel", 12) == 0))) {
            /* Turbofish channel::<T>(): the generic prelude template
             * has no usable body; model it like plain channel(). */
            for (size_t ai9 = 0; ai9 < e->u.call.args.count; ai9++)
                check_expr(ctx, e->u.call.args.items[ai9]);
            RsTypeKind et9 = e->explicit_types[0];
            int esid9 = e->explicit_sids[0];
            if (rs_type_is_unresolved(et9)) { et9 = RS_TY_I64; esid9 = -1; }
            int ssid9 = rs_find_struct(ctx->mod, "Sender", 6);
            int rsid9 = rs_find_struct(ctx->mod, "Receiver", 8);
            if (ssid9 < 0 || rsid9 < 0) {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            int sdone9 = rs_instantiate_generic_struct(ctx->mod, ssid9, et9, esid9, e->span);
            int rdone9 = rs_instantiate_generic_struct(ctx->mod, rsid9, et9, esid9, e->span);
            RsTypeKind tt9[2] = { RS_TY_STRUCT, RS_TY_STRUCT };
            int ts9[2] = { sdone9, rdone9 };
            e->type = RS_TY_TUPLE;
            e->struct_id = rs_intern_tuple(ctx->mod, tt9, ts9, 2);
            e->callee = NULL;
            break;
        }
        if (!e->u.call.callee_expr && e->u.call.name_len == 28 &&
            memcmp(e->u.call.name, "__cf_str_from_utf8_unchecked", 28) == 0 &&
            e->u.call.args.count == 1) {
            check_expr(ctx, e->u.call.args.items[0]);
            e->type = RS_TY_SLICE;
            e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
            e->elem_type = RS_TY_U8;
            e->elem_struct_id = -1;
            break;
        }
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
            if (ce->kind == RS_EXPR_PATH && ce->u.path.member_len == 4 &&
                memcmp(ce->u.path.member, "exit", 4) == 0 &&
                ce->u.path.type_name && ce->u.path.type_len >= 7 &&
                memmem(ce->u.path.type_name, ce->u.path.type_len, "process", 7)) {
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            RsTypeKind prior_ty9 = e->type;
            int prior_sid9 = e->struct_id;
            e->type = ce->type;
            e->struct_id = ce->struct_id;
            if (ce->type == RS_TY_DYN && ce->struct_id >= 0 &&
                (size_t)ce->struct_id < ctx->mod->dyn_count &&

                (ctx->mod->dyns[ce->struct_id].is_fn ||
                 (!rs_type_is_unresolved(
                     ctx->mod->dyns[ce->struct_id].fn_ret_type) &&
                  ctx->mod->dyns[ce->struct_id].fn_ret_type != RS_TY_VOID))) {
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
            else if (ce->type == RS_TY_DYN &&
                     !rs_type_is_unresolved(prior_ty9) &&
                     prior_ty9 != RS_TY_VOID) {
                /* Sig-less dyn Fn (bare Box<Fn()>): keep the
                 * contextualized return type from the assignment. */
                e->type = prior_ty9;
                e->struct_id = prior_sid9;
            }
            if (e->type == RS_TY_STRUCT && ce->struct_id >= 0 &&
                (size_t)ce->struct_id < ctx->mod->struct_count) {
                const RsStructDef *csd = &ctx->mod->structs[ce->struct_id];
                if (csd->field_count == 1 &&
                    csd->fields[0].type == RS_TY_DYN &&
                    csd->fields[0].struct_id >= 0 &&
                    (size_t)csd->fields[0].struct_id < ctx->mod->dyn_count &&
                    ctx->mod->dyns[csd->fields[0].struct_id].is_fn) {
                    const RsDynDef *dd =
                        &ctx->mod->dyns[csd->fields[0].struct_id];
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
            }
            if (e->type == RS_TY_PTR && ce->struct_id >= 0 &&
                (size_t)ce->struct_id < ctx->mod->ptr_count) {
                /* A callable may be reached through one or more references
                 * (`f: &mut F`); follow the pointer chain to its fn signature. */
                int psid = ce->struct_id;
                for (int depth = 0; depth < 4; depth++) {
                    const RsPtrDef *pd = &ctx->mod->ptrs[psid];
                    if (pd->is_fn) break;
                    if (pd->elem_type != RS_TY_PTR || pd->elem_struct_id < 0 ||
                        (size_t)pd->elem_struct_id >= ctx->mod->ptr_count)
                        break;
                    psid = pd->elem_struct_id;
                }
                if (ctx->mod->ptrs[psid].is_fn) {
                    const RsPtrDef *fpd = &ctx->mod->ptrs[psid];
                    /* A local bound to a closure literal: patch the
                     * closure's unknown params from the arguments, check
                     * it once to infer the return, and call it directly. */
                    if (ce->kind == RS_EXPR_VAR) {
                        const RsSym *csym = find_sym(ctx, ce->u.var.name, ce->u.var.len);
                        const RsExpr *cinit = (csym && csym->decl &&
                                               csym->decl->kind == RS_STMT_LET)
                                                  ? csym->decl->u.let_s.init : NULL;
                        while (cinit && cinit->kind == RS_EXPR_IF &&
                               cinit->u.if_expr.cond &&
                               cinit->u.if_expr.cond->kind == RS_EXPR_BOOL &&
                               cinit->u.if_expr.cond->u.bool_val &&
                               !cinit->u.if_expr.has_else)
                            cinit = cinit->u.if_expr.then_blk.tail;
                        if (cinit && cinit->kind == RS_EXPR_VAR &&
                            cinit->u.var.len >= 12 &&
                            memcmp(cinit->u.var.name, "_rs_closure_", 12) == 0) {
                            RsFn *cfn = (RsFn *)find_fn(ctx->mod, cinit->u.var.name,
                                                        cinit->u.var.len);
                            if (cfn && cfn->closure_cap_count == 0 &&
                                cfn->param_count == e->u.call.args.count) {
                                for (size_t ai = 0; ai < e->u.call.args.count; ai++) {
                                    RsExpr *arg = e->u.call.args.items[ai];
                                    if (rs_type_is_unresolved(cfn->params[ai].type) &&
                                        !rs_type_is_unresolved(arg->type)) {
                                        cfn->params[ai].type = arg->type;
                                        cfn->params[ai].struct_id = arg->struct_id;
                                        cfn->params[ai].elem_type = arg->elem_type;
                                        cfn->params[ai].elem_struct_id = arg->elem_struct_id;
                                        cfn->params[ai].array_len = arg->array_len;
                                        cfn->checked = false;
                                    }
                                }
                                if (!cfn->checked)
                                    check_fn_once(ctx->mod, cfn);
                                e->callee = cfn;
                                e->type = cfn->ret_type;
                                e->struct_id = cfn->ret_struct_id;
                                break;
                            }
                        }
                    }
                    for (size_t ai = 0; ai < e->u.call.args.count &&
                                       ai < fpd->fn_arg_count; ai++) {
                        contextualize_arg(ctx, e->u.call.args.items[ai],
                                          fpd->fn_arg_types[ai],
                                          fpd->fn_arg_sids[ai]);
                    }
                    e->type = fpd->fn_ret_type;
                    e->struct_id = fpd->fn_ret_sid;
                    /* Transmuted fn pointer whose signature ret differs from
                     * the callee's actual ret: a payload-free enum callee
                     * returns a variant index on the wire, so type the call
                     * as the enum and let boundary conversion translate the
                     * index to the discriminant. */
                    {

                        const RsExpr *ce2 = ce;

                        while (ce2 && ce2->kind == RS_EXPR_CAST) ce2 = ce2->u.cast.expr;

                        const RsFn *cfn2 = NULL;

                        if (ce2 && ce2->kind == RS_EXPR_VAR)

                            cfn2 = find_fn_incl_generic(ctx->mod, ce2->u.var.name,

                                                         ce2->u.var.len);

                        if (cfn2 && cfn2->ret_type == RS_TY_ENUM &&

                            fpd->fn_ret_type >= RS_TY_I8 && fpd->fn_ret_type <= RS_TY_USIZE &&

                            cfn2->ret_struct_id >= 0 &&

                            (size_t)cfn2->ret_struct_id < ctx->mod->enum_count &&

                            !ctx->mod->enums[cfn2->ret_struct_id].has_any_payload) {

                            e->type = cfn2->ret_type;

                            e->struct_id = cfn2->ret_struct_id;

                            e->callee = cfn2;

                        }

                    }
                } else {
                    e->type = RS_TY_INFER;
                }
            }
            break;
        }
        const RsFn *fn = find_fn(ctx->mod, e->u.call.name, e->u.call.name_len);
        if (!fn && e->explicit_type_count > 0)
            fn = find_fn_incl_generic(ctx->mod, e->u.call.name,
                                      e->u.call.name_len);
        if (!fn && ctx->fn && ctx->fn->name_len >= 12 &&
            memcmp(ctx->fn->name, "_rs_closure_", 12) == 0) {
            /* Inside a template closure, generic calls are resolved
             * on the monomorphized copies (mono rewrites the callee
             * name there); defer instead of erroring. */
            const RsFn *gfn = find_fn_incl_generic(ctx->mod, e->u.call.name,
                                                   e->u.call.name_len);
            if (gfn && gfn->type_param_count > 0) {
                for (size_t ai = 0; ai < e->u.call.args.count; ai++)
                    check_expr(ctx, e->u.call.args.items[ai]);
                e->type = RS_TY_INFER;
                e->struct_id = -1;
                break;
            }
        }
        bool builtin_drop_call =
            (e->u.call.name_len == 4 && memcmp(e->u.call.name, "drop", 4) == 0) ||
            (e->u.call.name_len == 13 &&
             memcmp(e->u.call.name, "drop_in_place", 13) == 0);
        if (!fn && !builtin_drop_call && e->u.call.name_len > 0 &&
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
        if (!fn && !builtin_drop_call && e->u.call.name_len > 0 &&
            !find_sym(ctx, e->u.call.name, e->u.call.name_len)) {
            /* Fn brought in by a local import (use foo::*; or
             * use foo::Bar;): the defining module differs from the
             * caller's, so match the mangled suffix only among fns in
             * the imported module(s) recorded at parse time. */
            int imp_mods[16];
            size_t n_imp_mods = 0;
            for (size_t li = 0; li < ctx->mod->local_import_count; li++) {
                const RsLocalImport *imp = &ctx->mod->local_imports[li];
                if (ctx->fn && imp->module != ctx->fn->module_id) continue;
                {
                    int cur9 = ctx->fn ? ctx->fn->import_scope : 0;
                    bool vis9 = false;
                    for (int d9 = 0; d9 < 256; d9++) {
                        if (imp->scope == cur9) { vis9 = true; break; }
                        int par9 = rs_import_scope_parent_of(cur9);
                        if (par9 < 0 || par9 == cur9) break;
                        cur9 = par9;
                    }
                    if (!vis9) continue;
                }
                bool glob9 = imp->alias_len == 1 && imp->alias[0] == '*';
                bool alias9 = imp->alias_len == e->u.call.name_len &&
                              memcmp(imp->alias, e->u.call.name,
                                     e->u.call.name_len) == 0;
                if ((!glob9 && !alias9) || imp->target_module < 0) continue;
                bool dup9 = false;
                for (size_t mi = 0; mi < n_imp_mods; mi++)
                    if (imp_mods[mi] == imp->target_module) dup9 = true;
                if (!dup9 && n_imp_mods < 16)
                    imp_mods[n_imp_mods++] = imp->target_module;
            }
            if (n_imp_mods > 0) {
                const RsFn *match = NULL;
                size_t nmatch = 0;
                for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                    const RsFn *cf = &ctx->mod->fns[fi];
                    bool in_imp = false;
                    for (size_t mi = 0; mi < n_imp_mods; mi++)
                        if (cf->module_id == imp_mods[mi]) in_imp = true;
                    if (!in_imp) continue;
                    if (cf->name_len <= e->u.call.name_len + 2) continue;
                    if (cf->name[cf->name_len - e->u.call.name_len - 2] != '_' ||
                        cf->name[cf->name_len - e->u.call.name_len - 1] != '_')
                        continue;
                    if (memcmp(cf->name + cf->name_len - e->u.call.name_len,
                               e->u.call.name, e->u.call.name_len) != 0)
                        continue;
                    match = cf;
                    nmatch++;
                }
                if (nmatch == 1) {
                    fn = match;
                    RS_SHIM(RS_SHIM_CHECK_LOCAL_CALLABLE, e->span);
                }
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
            /* Late specialization: the instance was created before the
             * argument types were known. If checking them now determines
             * template arguments that were unresolved, instantiate a
             * dedicated copy and redirect this call. */
            if (fn->template_fidx >= 0 && fn->template_arg_count > 0) {
                const RsFn *tpl = &ctx->mod->fns[fn->template_fidx];
                RsTypeKind nargs[8], netys[8];
                int nsids[8], nesids[8];
                size_t nalens[8];
                memcpy(nargs, fn->template_args, sizeof(nargs));
                memcpy(nsids, fn->template_arg_sids, sizeof(nsids));
                memcpy(netys, fn->template_arg_elem_types, sizeof(netys));
                memcpy(nesids, fn->template_arg_elem_sids, sizeof(nesids));
                memcpy(nalens, fn->template_arg_array_lens, sizeof(nalens));
                bool improved = false;
                RsTypeKind prev_args[8], prev_etys[8];
                int prev_sids[8], prev_esids[8];
                size_t prev_alens[8];
                for (size_t k = 0; k < 8; k++) {
                    prev_args[k] = nargs[k];
                    prev_sids[k] = nsids[k];
                    prev_etys[k] = netys[k];
                    prev_esids[k] = nesids[k];
                    prev_alens[k] = nalens[k];
                }
                for (size_t i = 0;
                     i < e->u.call.args.count && i < tpl->param_count; i++) {
                    const RsExpr *arg = e->u.call.args.items[i];
                    if (!arg) continue;
                    /* Params that merely mention a type parameter
                     * (Vec<T>, &[T], Option<T>, ...) still determine it
                     * from the checked argument type. */
                    infer_tpl_type_arg(ctx->mod, tpl->params[i].type,
                                       tpl->params[i].struct_id,
                                       tpl->params[i].elem_type,
                                       tpl->params[i].elem_struct_id,
                                       arg->type, arg->struct_id,
                                       arg->elem_type, arg->elem_struct_id,
                                       nargs, nsids, netys, nesids);
                    if (!tpl->params[i].type_param) continue;
                    for (size_t k = 0;
                         k < fn->template_arg_count && k < 8; k++) {
                        if (tpl->type_params[k].is_const) continue;
                        if (tpl->type_params[k].len !=
                                tpl->params[i].type_param_len ||
                            memcmp(tpl->type_params[k].name,
                                   tpl->params[i].type_param,
                                   tpl->params[i].type_param_len) != 0)
                            continue;
                        bool placeholder = rs_type_is_unresolved(nargs[k]) ||
                            ((nargs[k] == RS_TY_PTR || nargs[k] == RS_TY_SLICE ||
                              nargs[k] == RS_TY_STRUCT || nargs[k] == RS_TY_ENUM ||
                              nargs[k] == RS_TY_TUPLE || nargs[k] == RS_TY_DYN) &&
                             nsids[k] < 0);
                        if (placeholder) {
                            RsTypeKind aty = arg->type;
                            int asid = arg->struct_id;
                            RsTypeKind aety = arg->elem_type;
                            int aesid = arg->elem_struct_id;
                            size_t alen = arg->array_len;
                            if (tpl->params[i].is_ref && aty == RS_TY_PTR &&
                                asid >= 0 &&
                                (size_t)asid < ctx->mod->ptr_count) {
                                const RsPtrDef *apd = &ctx->mod->ptrs[asid];
                                aty = apd->elem_type;
                                asid = apd->elem_struct_id;
                            }
                            if (!rs_type_is_unresolved(aty) &&
                                aty != RS_TY_UNKNOWN) {
                                nargs[k] = aty;
                                nsids[k] = asid;
                                netys[k] = aety;
                                nesids[k] = aesid;
                                nalens[k] = alen;
                                improved = true;
                            }
                        }
                        break;
                    }
                }
                /* Never overwrite template arguments the mono copy already
                 * resolved concretely (e.g. closure types carrying capture
                 * forwarding): only placeholders may be refined. */
                for (size_t k = 0; k < fn->template_arg_count && k < 8; k++) {
                    bool was_placeholder0 =
                        rs_type_is_unresolved(prev_args[k]) ||
                        ((prev_args[k] == RS_TY_PTR || prev_args[k] == RS_TY_SLICE ||
                          prev_args[k] == RS_TY_STRUCT || prev_args[k] == RS_TY_ENUM ||
                          prev_args[k] == RS_TY_TUPLE || prev_args[k] == RS_TY_DYN) &&
                         prev_sids[k] < 0);
                    if (!was_placeholder0) {
                        nargs[k] = prev_args[k];
                        nsids[k] = prev_sids[k];
                        netys[k] = prev_etys[k];
                        nesids[k] = prev_esids[k];
                        nalens[k] = prev_alens[k];
                    }
                }
                if (!improved) {
                    for (size_t k = 0; k < fn->template_arg_count && k < 8; k++) {
                        bool was_placeholder =
                            rs_type_is_unresolved(prev_args[k]) ||
                            ((prev_args[k] == RS_TY_PTR || prev_args[k] == RS_TY_SLICE ||
                              prev_args[k] == RS_TY_STRUCT || prev_args[k] == RS_TY_ENUM ||
                              prev_args[k] == RS_TY_TUPLE || prev_args[k] == RS_TY_DYN) &&
                             prev_sids[k] < 0);
                        bool now_placeholder =
                            rs_type_is_unresolved(nargs[k]) ||
                            ((nargs[k] == RS_TY_PTR || nargs[k] == RS_TY_SLICE ||
                              nargs[k] == RS_TY_STRUCT || nargs[k] == RS_TY_ENUM ||
                              nargs[k] == RS_TY_TUPLE || nargs[k] == RS_TY_DYN) &&
                             nsids[k] < 0);
                        if (was_placeholder && !now_placeholder)
                            improved = true;
                    }
                }
                if (improved && fn->param_count > tpl->param_count) {
                    /* Inline mono copies carry appended capture
                     * parameters that a fresh instantiation would lose;
                     * refine those in place. Standard copies are shared
                     * across call sites, so they take the fresh-copy
                     * path below. */
                    rs_refine_fn_copy(ctx->mod, (RsFn *)fn, nargs, nsids,
                                      netys, nesids, nalens,
                                      fn->template_arg_count);
                    check_fn_once(ctx->mod, (RsFn *)fn);
                } else if (improved) {
                    int tpl_idx = fn->template_fidx;
                    int owner = fn->module_id;
                    size_t mlen = 0;
                    const char *mname = rs_mono_instantiate_fn(
                        ctx->mod, owner, tpl_idx, nargs, nsids, netys,
                        nesids, nalens, &mlen);
                    if (mname) {
                        const RsFn *nfn = find_fn(ctx->mod, mname, mlen);
                        if (nfn) {
                            e->callee = nfn;
                            e->u.call.name = mname;
                            e->u.call.name_len = mlen;
                            fn = nfn;
                            if (!nfn->checked)
                                check_fn_once(ctx->mod, (RsFn *)nfn);
                        }
                    }
                }
            }
            bool want_inst7 = fn->type_param_count > 0 && fn->template_fidx < 0 &&

                !fn->generic_impl_body &&

                (e->explicit_type_count > 0 ||

                 (fn->ret_type == RS_TY_INFER &&

                  rs_type_param_sid_index(fn->ret_struct_id) >= 0 &&

                  !rs_type_is_unresolved(e->type)));


            /* Mono copy whose return type stayed a template sentinel

             * (bound only by the expected result type): instantiate

             * the template with that binding. */

            if (!want_inst7 && fn->mono_instantiated && fn->template_fidx >= 0 &&

                rs_type_is_unresolved(fn->ret_type) &&

                !rs_type_is_unresolved(e->type) &&
                (rs_type_is_unresolved(fn->ret_type) ||
                 check_type_has_unresolved(ctx->mod, fn->ret_type,
                                           fn->ret_struct_id, 0)))

                want_inst7 = true;


            if (want_inst7) {
                /* Direct call to a generic template (e.g. turbofish assoc
                 * fn `MyBar::gm::<f64>()` resolved by name at parse time):
                 * instantiate it with the explicit arguments. */
                RsTypeKind gt7[8];
                int gs7[8];
                RsTypeKind ge7[8];
                int ges7[8];
                size_t ga7[8];
                for (size_t ti7 = 0; ti7 < 8; ti7++) {
                    /* Seed from the mono copy's concrete template
                     * arguments so re-instantiation keeps them; only
                     * the placeholder slot(s) get rebound below. */
                    bool seeded7 = fn->mono_instantiated &&
                        ti7 < fn->template_arg_count &&
                        !check_type_has_unresolved(
                            ctx->mod, fn->template_args[ti7],
                            fn->template_arg_sids[ti7], 0);
                    gt7[ti7] = ti7 < e->explicit_type_count
                                   ? e->explicit_types[ti7]
                                   : seeded7 ? fn->template_args[ti7]
                                             : RS_TY_INFER;
                    gs7[ti7] = ti7 < e->explicit_type_count
                                   ? e->explicit_sids[ti7]
                                   : seeded7 ? fn->template_arg_sids[ti7]
                                             : -1;
                    ge7[ti7] = seeded7 ? fn->template_arg_elem_types[ti7]
                                       : RS_TY_INFER;
                    ges7[ti7] = seeded7 ? fn->template_arg_elem_sids[ti7]
                                        : -1;
                    ga7[ti7] = ti7 < fn->template_arg_count && seeded7
                                   ? fn->template_arg_array_lens[ti7]
                                   : 0;
                }
                if (e->explicit_type_count == 0) {

                    int rpi7 = -1;


                    if (fn->mono_instantiated && fn->template_fidx >= 0) {

                        for (size_t k7 = 0; k7 < fn->template_arg_count && k7 < 8; k7++) {

                            if (check_type_has_unresolved(
                                    ctx->mod, fn->template_args[k7],
                                    fn->template_arg_sids[k7], 0)) {
                                rpi7 = (int)k7;
                                break;
                            }

                        }

                    } else if (fn->ret_type == RS_TY_INFER) {

                        rpi7 = rs_type_param_sid_index(fn->ret_struct_id);

                    }

                    if (rpi7 >= 0 && rpi7 < 8) {
                        /* Bind the placeholder from the expected
                         * result type by matching the declared
                         * return shape (Vec<U> vs Vec<String>), not
                         * by taking the whole expected type. The
                         * enclosing fn's return is the expected type
                         * for a tail call whose own expr type was
                         * already substituted with the placeholder. */
                        RsTypeKind exp_ty7 = e->type;
                        int exp_sid7 = e->struct_id;
                        RsTypeKind exp_ety7 = e->elem_type;
                        int exp_esid7 = e->elem_struct_id;
                        if ((rs_type_is_unresolved(exp_ty7) ||
                             check_type_has_unresolved(ctx->mod, exp_ty7,
                                                       exp_sid7, 0)) &&
                            ctx->fn && ctx->fn->body.tail == e &&
                            !check_type_has_unresolved(ctx->mod,
                                                       ctx->fn->ret_type,
                                                       ctx->fn->ret_struct_id, 0)) {
                            exp_ty7 = ctx->fn->ret_type;
                            exp_sid7 = ctx->fn->ret_struct_id;
                        }
                        if (!rs_type_is_unresolved(exp_ty7) &&
                            !check_type_has_unresolved(ctx->mod, exp_ty7,
                                                       exp_sid7, 0)) {
                            RsTypeKind gt_save7[8];
                            int gs_save7[8];
                            RsTypeKind ge_save7[8];
                            int ges_save7[8];
                            for (size_t k7 = 0; k7 < 8; k7++) {
                                gt_save7[k7] = gt7[k7];
                                gs_save7[k7] = gs7[k7];
                                ge_save7[k7] = ge7[k7];
                                ges_save7[k7] = ges7[k7];
                            }
                            infer_tpl_type_arg(
                                ctx->mod, fn->ret_type, fn->ret_struct_id,
                                RS_TY_INFER, -1, exp_ty7, exp_sid7, exp_ety7,
                                exp_esid7, gt7, gs7, ge7, ges7);
                            for (size_t k7 = 0; k7 < 8; k7++) {
                                if (!rs_type_is_unresolved(gt_save7[k7]) &&
                                    !check_type_has_unresolved(
                                        ctx->mod, gt_save7[k7], gs_save7[k7], 0)) {
                                    gt7[k7] = gt_save7[k7];
                                    gs7[k7] = gs_save7[k7];
                                    ge7[k7] = ge_save7[k7];
                                    ges7[k7] = ges_save7[k7];
                                }
                            }
                            /* Bare type-param return: the whole
                             * expected type is the argument. */
                            if (rs_type_is_unresolved(gt7[rpi7])) {
                                gt7[rpi7] = exp_ty7;
                                gs7[rpi7] = exp_sid7;
                                ge7[rpi7] = exp_ety7;
                                ges7[rpi7] = exp_esid7;
                            }
                        }

                    }

                }


                int tpl_idx7 = fn->template_fidx >= 0 ? fn->template_fidx
                               : (int)(fn - ctx->mod->fns);
                int owner7 = fn->module_id;
                size_t mlen7 = 0;
                const char *mname7 = rs_mono_instantiate_fn(
                    ctx->mod, owner7, tpl_idx7, gt7, gs7, ge7, ges7, ga7, &mlen7);
                const RsFn *nfn7 = mname7 ? find_fn(ctx->mod, mname7, mlen7) : NULL;
                if (nfn7) {
                    e->callee = nfn7;
                    e->u.call.name = mname7;
                    e->u.call.name_len = mlen7;
                    fn = nfn7;
                    if (!nfn7->checked)
                        check_fn_once(ctx->mod, (RsFn *)nfn7);
                }
            }
            if (fn->generic_impl_body)
                fn = specialize_shared_fn(ctx, fn, NULL, &e->u.call.args, e);
            else
                refine_callee_params_from_args(ctx->mod, fn, &e->u.call.args);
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
            mark_closure_capture_addrs(ctx, fn);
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
            {
                /* Local bound to a closure literal: patch the closure's
                 * unknown params from these arguments and infer its body. */
                const RsExpr *cinit = (sym->decl &&
                                       sym->decl->kind == RS_STMT_LET)
                                          ? sym->decl->u.let_s.init : NULL;
                while (cinit && cinit->kind == RS_EXPR_IF &&
                       cinit->u.if_expr.cond &&
                       cinit->u.if_expr.cond->kind == RS_EXPR_BOOL &&
                       cinit->u.if_expr.cond->u.bool_val &&
                       !cinit->u.if_expr.has_else)
                    cinit = cinit->u.if_expr.then_blk.tail;
                if (cinit && cinit->kind == RS_EXPR_VAR &&
                    cinit->u.var.len >= 12 &&
                    memcmp(cinit->u.var.name, "_rs_closure_", 12) == 0) {
                    RsFn *cfn = (RsFn *)find_fn(ctx->mod, cinit->u.var.name,
                                                cinit->u.var.len);
                    if (cfn && cfn->closure_cap_count == 0 &&
                        cfn->param_count == e->u.call.args.count) {
                        for (size_t ai = 0; ai < e->u.call.args.count; ai++) {
                            RsExpr *arg = e->u.call.args.items[ai];
                            if (rs_type_is_unresolved(cfn->params[ai].type) &&
                                !rs_type_is_unresolved(arg->type)) {
                                cfn->params[ai].type = arg->type;
                                cfn->params[ai].struct_id = arg->struct_id;
                                cfn->params[ai].elem_type = arg->elem_type;
                                cfn->params[ai].elem_struct_id = arg->elem_struct_id;
                                cfn->params[ai].array_len = arg->array_len;
                                cfn->checked = false;
                            }
                        }
                        if (!cfn->checked)
                            check_fn_once(ctx->mod, cfn);
                        e->callee = cfn;
                        e->type = cfn->ret_type;
                        e->struct_id = cfn->ret_struct_id;
                    }
                }
            }
            /* Local bound to a transmute of a fn item whose actual
             * return is a payload-free enum: type the call as the
             * enum so boundary conversion yields the discriminant. */
            {

                const RsExpr *cinit8 = (sym->decl &&

                                            sym->decl->kind == RS_STMT_LET)

                                           ? sym->decl->u.let_s.init : NULL;

                while (cinit8 && cinit8->kind == RS_EXPR_CAST)

                    cinit8 = cinit8->u.cast.expr;

                if (cinit8 && cinit8->kind == RS_EXPR_VAR && !e->callee &&

                    sym->type == RS_TY_PTR && sym->struct_id >= 0 &&

                    (size_t)sym->struct_id < ctx->mod->ptr_count &&

                    ctx->mod->ptrs[sym->struct_id].is_fn) {

                    const RsPtrDef *fpd8 = &ctx->mod->ptrs[sym->struct_id];

                    const RsFn *cfn8 = find_fn_incl_generic(ctx->mod,

                                                          cinit8->u.var.name,

                                                          cinit8->u.var.len);

                    if (cfn8 && cfn8->ret_type == RS_TY_ENUM &&

                        fpd8->fn_ret_type >= RS_TY_I8 &&

                        fpd8->fn_ret_type <= RS_TY_USIZE &&

                        cfn8->ret_struct_id >= 0 &&

                        (size_t)cfn8->ret_struct_id < ctx->mod->enum_count &&

                        !ctx->mod->enums[cfn8->ret_struct_id].has_any_payload) {

                        e->type = cfn8->ret_type;

                        e->struct_id = cfn8->ret_struct_id;

                        e->callee = cfn8;

                    }

                }

            }

            {
                /* Local bound to a generic fn template (`let f1 = f;`):
                 * infer template arguments from the call arguments,
                 * instantiate, and redirect the callee. */
                const RsExpr *cinit9 =
                    (sym->decl && sym->decl->kind == RS_STMT_LET)
                        ? sym->decl->u.let_s.init
                        : NULL;
                if (sym->type == RS_TY_PTR && sym->struct_id < 0 && cinit9 &&
                    cinit9->kind == RS_EXPR_VAR && !e->callee) {
                    int tpl_idx9 = -1;
                    for (size_t fi9 = 0; fi9 < ctx->mod->fn_count; fi9++) {
                        const RsFn *cand9 = &ctx->mod->fns[fi9];
                        if (cand9->type_param_count == 0) continue;
                        if (cand9->name_len == cinit9->u.var.len &&
                            memcmp(cand9->name, cinit9->u.var.name,
                                   cinit9->u.var.len) == 0) {
                            tpl_idx9 = (int)fi9;
                            break;
                        }
                    }
                    if (tpl_idx9 >= 0) {
                        const RsFn *tpl9 = &ctx->mod->fns[tpl_idx9];
                        RsTypeKind ta9[8];
                        int ts9[8];
                        RsTypeKind te9[8];
                        int tes9[8];
                        size_t tal9[8] = {0};
                        for (size_t ti9 = 0; ti9 < 8; ti9++) {
                            ta9[ti9] = RS_TY_INFER;
                            ts9[ti9] = -1;
                            te9[ti9] = RS_TY_INFER;
                            tes9[ti9] = -1;
                        }
                        for (size_t ai9 = 0;
                             ai9 < e->u.call.args.count &&
                             ai9 < tpl9->param_count;
                             ai9++) {
                            const RsParam *pm9 = &tpl9->params[ai9];
                            const RsExpr *arg9 = e->u.call.args.items[ai9];
                            if (!arg9) continue;
                            if (pm9->type_param) {
                                for (size_t k9 = 0; k9 < tpl9->type_param_count;
                                     k9++) {
                                    if (tpl9->type_params[k9].is_const) continue;
                                    if (tpl9->type_params[k9].len !=
                                                pm9->type_param_len ||
                                        memcmp(tpl9->type_params[k9].name,
                                               pm9->type_param,
                                               pm9->type_param_len) != 0)
                                        continue;
                                    RsTypeKind aty9 = arg9->type;
                                    int asid9 = arg9->struct_id;
                                    if (pm9->is_ref && aty9 == RS_TY_PTR &&
                                        asid9 >= 0 &&
                                        (size_t)asid9 < ctx->mod->ptr_count) {
                                        const RsPtrDef *apd9 =
                                            &ctx->mod->ptrs[asid9];
                                        aty9 = apd9->elem_type;
                                        asid9 = apd9->elem_struct_id;
                                    }
                                    if (!rs_type_is_unresolved(aty9)) {
                                        ta9[k9] = aty9;
                                        ts9[k9] = asid9;
                                        te9[k9] = arg9->elem_type;
                                        tes9[k9] = arg9->elem_struct_id;
                                        tal9[k9] = arg9->array_len;
                                    }
                                    break;
                                }
                            } else {
                                infer_tpl_type_arg(
                                    ctx->mod, pm9->type, pm9->struct_id,
                                    pm9->elem_type, pm9->elem_struct_id,
                                    arg9->type, arg9->struct_id,
                                    arg9->elem_type, arg9->elem_struct_id, ta9,
                                    ts9, te9, tes9);
                            }
                        }
                        bool all9 = true;
                        for (size_t ti9 = 0; ti9 < tpl9->type_param_count; ti9++)
                            if (!tpl9->type_params[ti9].is_const &&
                                rs_type_is_unresolved(ta9[ti9]))
                                all9 = false;
                        if (all9) {
                            size_t mlen9 = 0;
                            const char *mname9 = rs_mono_instantiate_fn(
                                ctx->mod, tpl9->module_id, tpl_idx9, ta9, ts9,
                                te9, tes9, tal9, &mlen9);
                            const RsFn *nfn9 =
                                mname9 ? find_fn(ctx->mod, mname9, mlen9) : NULL;
                            if (nfn9) {
                                if (e->u.call.callee_expr) {
                                    e->u.call.callee_expr->u.var.name = mname9;
                                    e->u.call.callee_expr->u.var.len = mlen9;
                                    e->u.call.callee_expr->type = RS_TY_PTR;
                                    e->u.call.callee_expr->struct_id =
                                        intern_fn_ptr_type(ctx->mod, nfn9);
                                }
                                e->callee = nfn9;
                                for (size_t ai9 = 0;
                                     ai9 < e->u.call.args.count &&
                                     ai9 < nfn9->param_count;
                                     ai9++)
                                    contextualize_arg(
                                        ctx, e->u.call.args.items[ai9],
                                        nfn9->params[ai9].type,
                                        nfn9->params[ai9].struct_id);
                                if (!nfn9->checked)
                                    check_fn_once(ctx->mod, (RsFn *)nfn9);
                                e->type = nfn9->ret_type;
                                e->struct_id = nfn9->ret_struct_id;
                            }
                        }
                    }
                }
            }
            if (sym->type == RS_TY_PTR && sym->struct_id >= 0 &&
                (size_t)sym->struct_id < ctx->mod->ptr_count) {
                int psid = sym->struct_id;
                for (int depth = 0; depth < 4; depth++) {
                    const RsPtrDef *pd = &ctx->mod->ptrs[psid];
                    if (pd->is_fn) break;
                    if (pd->elem_type != RS_TY_PTR || pd->elem_struct_id < 0 ||
                        (size_t)pd->elem_struct_id >= ctx->mod->ptr_count)
                        break;
                    psid = pd->elem_struct_id;
                }
                if (ctx->mod->ptrs[psid].is_fn) {
                    const RsPtrDef *fpd = &ctx->mod->ptrs[psid];
                    for (size_t ai = 0; ai < e->u.call.args.count &&
                                       ai < fpd->fn_arg_count; ai++) {
                        contextualize_arg(ctx, e->u.call.args.items[ai],
                                          fpd->fn_arg_types[ai],
                                          fpd->fn_arg_sids[ai]);
                    }
                    if (!e->callee) e->type = fpd->fn_ret_type;
                    if (!e->callee) e->struct_id = fpd->fn_ret_sid;
                }
            }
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
                if (!e->callee) e->type = fpd->fn_ret_type;
                if (!e->callee) e->struct_id = fpd->fn_ret_sid;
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
                   ((e->u.call.name_len == 11 &&
                     memcmp(e->u.call.name, "__cf_repeat", 11) == 0) ||
                    (e->u.call.name_len == 6 &&
                     memcmp(e->u.call.name, "repeat", 6) == 0))) {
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
        } else if (e->u.call.name_len == 14 &&
                   memcmp(e->u.call.name, "__cf_write_fmt", 14) == 0 &&
                   e->u.call.args.count >= 2) {
            /* write!(w, "fmt", args...) -> Result<(), fmt::Error> */
            int err_pid = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
            int rid = find_or_intern_result_enum(ctx->mod, RS_TY_VOID, -1,
                                                 RS_TY_PTR, err_pid);
            e->type = RS_TY_ENUM;
            e->struct_id = rid;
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
                   } else if (e->u.call.name_len == 13 &&

                              memcmp(e->u.call.name, "__cf_io_stdout", 13) == 0) {

                       int osid9 = rs_find_struct(ctx->mod, "Stdout", 6);

                       e->type = osid9 >= 0 ? RS_TY_STRUCT : RS_TY_UNKNOWN;

                       e->struct_id = osid9;

                   } else if (e->u.call.name_len == 13 &&

                              memcmp(e->u.call.name, "__cf_io_stderr", 13) == 0) {

                       int osid9 = rs_find_struct(ctx->mod, "Stderr", 6);

                       e->type = osid9 >= 0 ? RS_TY_STRUCT : RS_TY_UNKNOWN;

                       e->struct_id = osid9;
                   } else if (e->u.call.name_len == 13 &&

                              memcmp(e->u.call.name, "__cf_env_args", 13) == 0) {

                       int asid = rs_find_struct(ctx->mod, "Args", 4);

                       if (asid >= 0) {

                           e->type = RS_TY_STRUCT;

                           e->struct_id = asid;

                       } else {

                           e->type = RS_TY_UNKNOWN;

                           e->struct_id = -1;

                       }
        } else if (e->u.call.name_len == 13 &&
                   memcmp(e->u.call.name, "__cf_env_vars", 13) == 0) {
            /* std::env::vars()/vars_os() -> Vec<(String, String)> */
            int str_sid = rs_find_struct(ctx->mod, "String", 6);
            int vec_sid = rs_find_struct(ctx->mod, "Vec", 3);
            RsTypeKind tt2[2] = { RS_TY_STRUCT, RS_TY_STRUCT };
            int ts2[2] = { str_sid, str_sid };
            int tup_sid = rs_intern_tuple(ctx->mod, tt2, ts2, 2);
            if (vec_sid >= 0 && tup_sid >= 0) {
                int inst = rs_intern_generic_struct1(ctx->mod, vec_sid,
                                                     RS_TY_TUPLE, tup_sid,
                                                     e->span);
                if (inst >= 0) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = inst;
                } else {
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                }
            } else {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
            }
        } else if (e->u.call.name_len == 15 &&
                   memcmp(e->u.call.name, "__cf_env_var_os", 15) == 0 &&
                   e->u.call.args.count == 1) {
            /* std::env::var_os(k) -> Option<String> (OsString modelled
             * as String in this frontend). */
            check_expr(ctx, e->u.call.args.items[0]);
            int str_sid = rs_find_struct(ctx->mod, "String", 6);
            e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_STRUCT,
                                                      str_sid);
            e->type = RS_TY_ENUM;
        } else if (e->u.call.name_len == 21 &&
                   memcmp(e->u.call.name, "__cf_generic_trait_fn", 21) == 0) {
            e->type = RS_TY_INFER;
            e->struct_id = -1;
        } else if (e->u.call.name_len == 17 &&
                   memcmp(e->u.call.name, "__cf_thread_spawn", 17) == 0) {
            const RsFn *cf9 = e->u.call.args.count >= 1
                                  ? iter_closure(ctx->mod, e->u.call.args.items[0])
                                  : NULL;
            if (cf9 && cf9->inferred_ret && !cf9->checked) {
                int cfidx9 = (int)(cf9 - ctx->mod->fns);
                check_fn_once(ctx->mod, (RsFn *)cf9);
                cf9 = &ctx->mod->fns[cfidx9];
            }
            RsTypeKind rty9 = cf9 ? cf9->ret_type : RS_TY_INFER;
            int rsid9 = cf9 ? cf9->ret_struct_id : -1;
            int jtpl9 = rs_find_struct(ctx->mod, "JoinHandle", 10);
            if (jtpl9 >= 0) {
                int jinst9 = rs_intern_generic_struct1(ctx->mod, jtpl9, rty9,
                                                       rsid9, e->span);
                if (jinst9 >= 0) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = jinst9;
                } else {
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                }
            } else {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
            }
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
                    int ctx_sid = rs_find_struct(ctx->mod, "Context", 7);
                    if (ctx_sid < 0)
                        ctx_sid = rs_intern_opaque_builtin_struct(ctx->mod,
                                                                  "Context", 7, 0);
                    mcf->params[0].type = RS_TY_PTR;
                    mcf->params[0].struct_id =
                        rs_intern_ptr(ctx->mod, RS_TY_STRUCT, ctx_sid, true);
                    mcf->params[0].elem_type = RS_TY_STRUCT;
                    mcf->params[0].elem_struct_id = ctx_sid;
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

                   ((e->u.call.name_len >= 6 &&

                     memcmp(e->u.call.name + e->u.call.name_len - 6, "stdout", 6) == 0 &&

                     (e->u.call.name_len == 6 ||

                      e->u.call.name[e->u.call.name_len - 7] == '_')) ||

                    (e->u.call.name_len >= 6 &&

                     memcmp(e->u.call.name + e->u.call.name_len - 6, "stderr", 6) == 0 &&

                     (e->u.call.name_len == 6 ||

                      e->u.call.name[e->u.call.name_len - 7] == '_')) ||

                    (e->u.call.name_len >= 5 &&

                     memcmp(e->u.call.name + e->u.call.name_len - 5, "stdin", 5) == 0 &&

                     (e->u.call.name_len == 5 ||

                      e->u.call.name[e->u.call.name_len - 6] == '_')))) {

            RS_SHIM(RS_SHIM_CHECK_STD_IO_STREAM, e->span);

            bool is_stderr9 = e->u.call.name_len >= 6 &&

                memcmp(e->u.call.name + e->u.call.name_len - 6, "stderr", 6) == 0;

            bool is_stdin9 = e->u.call.name_len >= 5 &&

                memcmp(e->u.call.name + e->u.call.name_len - 5, "stdin", 5) == 0;

            int io_sid = rs_find_struct(ctx->mod, is_stderr9 ? "Stderr" : "Stdout", 6);

            if (io_sid >= 0 && !is_stdin9) {

                e->type = RS_TY_STRUCT;

                e->struct_id = io_sid;

            } else {

                e->type = RS_TY_PTR;

                e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);

            }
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
            if (cl >= 4 && memcmp(cn + cl - 4, "exit", 4) == 0 &&
                e->u.call.args.count == 1) {
                /* std::process::exit(code) reached the unresolved-call
                 * fallback (mangled _rs_m...__exit name). */
                for (size_t ai9 = 0; ai9 < e->u.call.args.count; ai9++)
                    check_expr(ctx, e->u.call.args.items[ai9]);
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            if (cl > 5 && memcmp(cn, "_rs_m", 5) == 0) {
                RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            if ((cl == 7 && memcmp(cn, "channel", 7) == 0) ||
                (cl == 12 && memcmp(cn, "sync_channel", 12) == 0)) {
                /* std::sync::mpsc::channel: modelled over a shared queue
                 * cell; see the lowering in lower_expr.inc. */
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                for (size_t ai = 0; ai < e->u.call.args.count; ai++)
                    check_expr(ctx, e->u.call.args.items[ai]);
                RsTypeKind et = RS_TY_I64;
                int esid = -1;
                if (e->explicit_type_count > 0) {
                    et = e->explicit_types[0];
                    esid = e->explicit_sids[0];
                    if (rs_type_is_unresolved(et)) et = RS_TY_I64;
                }
                int ssid = rs_find_struct(ctx->mod, "Sender", 6);
                int rsid2 = rs_find_struct(ctx->mod, "Receiver", 8);
                if (ssid < 0 || rsid2 < 0) {
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                    break;
                }
                int sdone = rs_instantiate_generic_struct(ctx->mod, ssid, et, esid, e->span);
                int done2 = rs_instantiate_generic_struct(ctx->mod, rsid2, et, esid, e->span);
                RsTypeKind tt[2] = { RS_TY_STRUCT, RS_TY_STRUCT };
                int ts[2] = { sdone, done2 };
                e->type = RS_TY_TUPLE;
                e->struct_id = rs_intern_tuple(ctx->mod, tt, ts, 2);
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
        if (e->u.println.is_format) {
            int ssid = rs_find_struct(ctx->mod, "String", 6);
            if (ssid >= 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = ssid;
            } else {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
            }
        } else {
            e->type = RS_TY_VOID;
        }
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
        const RsExpr *et = e->u.if_expr.has_else ? e->u.if_expr.else_blk.tail : NULL;
        if (et && (!tail || rs_type_is_unresolved(tail->type) ||
                   tail->type == RS_TY_VOID) &&
            !rs_type_is_unresolved(et->type) && et->type != RS_TY_VOID) {
            if (tail) {
                contextualize_expr(ctx->mod, (RsExpr *)tail, et->type,
                                   et->struct_id);
                check_expr(ctx, (RsExpr *)tail);
            }
            tail = et;
        }
        if (!tail) tail = et;
        e->type = tail ? tail->type : RS_TY_VOID;
        if (tail) {
            e->struct_id = tail->struct_id;
            e->elem_type = tail->elem_type;
            e->elem_struct_id = tail->elem_struct_id;
            e->array_len = tail->array_len;
        }
        if (e->label && e->label_len &&
            (e->type == RS_TY_VOID || rs_type_is_unresolved(e->type))) {
            RsTypeKind bty = RS_TY_INFER;
            int bsid = -1;
            if (find_break_type_block(&e->u.if_expr.then_blk, e->label,
                                      e->label_len, &bty, &bsid)) {
                e->type = bty;
                e->struct_id = bsid;
            }
        }
        break;
    }
    case RS_EXPR_STRUCT_LIT: {
        int sid = e->u.struct_lit.struct_id;
        if (sid >= 0 && (size_t)sid < ctx->mod->struct_count) {
            const RsStructDef *tpl = &ctx->mod->structs[sid];
            int tpl_sid = sid;
            /* Mono may have pre-created an instance with unresolved
             * template arguments; re-infer from the template then. */
            if (tpl->is_instance && tpl->template_sid >= 0 &&
                (size_t)tpl->template_sid < ctx->mod->struct_count) {
                const RsStructDef *tsd = &ctx->mod->structs[tpl->template_sid];
                bool all_unresolved = tsd->type_param_count > 0;
                for (size_t k = 0; all_unresolved && k < tpl->template_arg_count; k++)
                    if (!tpl->type_params[k].is_const &&
                        !rs_type_is_unresolved(tpl->template_args[k]))
                        all_unresolved = false;
                if (all_unresolved && tpl->template_arg_count == tsd->type_param_count) {
                    tpl_sid = tpl->template_sid;
                    tpl = tsd;
                }
            }
            if (tpl->type_param_count > 0 && !tpl->is_instance &&
                tpl->type_param_count <= 8) {
                RsTypeKind targs[8];
                int tsids[8];
                bool assigned[8] = {0};
                size_t tcargs[8] = {0};
                bool inferred = true;
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    targs[k] = RS_TY_UNKNOWN;
                    tsids[k] = -1;
                    if (tpl->type_params[k].is_const) {
                        targs[k] = RS_TY_USIZE;
                        assigned[k] = true;
                    }
                }
                StructLitInfer u = {ctx->mod, targs, tsids, assigned,
                                    {0}, tpl->type_param_count};
                for (size_t fi = 0; fi < e->u.struct_lit.field_count; fi++) {
                    RsFieldInit *initf = &e->u.struct_lit.fields[fi];
                    for (size_t tf = 0; tf < tpl->field_count; tf++) {
                        const RsStructField *sf = &tpl->fields[tf];
                        if (sf->name_len != initf->name_len ||
                            memcmp(sf->name, initf->name, sf->name_len) != 0)
                            continue;
                        bool direct_tp = false;
                        if (sf->type_param)
                            for (size_t k = 0; k < tpl->type_param_count; k++)
                                if (!tpl->type_params[k].is_const &&
                                    sf->type_param_len ==
                                        tpl->type_params[k].len &&
                                    memcmp(sf->type_param,
                                           tpl->type_params[k].name,
                                           sf->type_param_len) == 0)
                                    direct_tp = true;
                        /* Element type parameter (`&'a mut [T]` fields carry
                         * it as elem_type_param, not in the slice def). */
                        int elem_tp = -1;
                        if (sf->elem_type_param)
                            for (size_t k = 0; k < tpl->type_param_count; k++)
                                if (!tpl->type_params[k].is_const &&
                                    sf->elem_type_param_len ==
                                        tpl->type_params[k].len &&
                                    memcmp(sf->elem_type_param,
                                           tpl->type_params[k].name,
                                           sf->elem_type_param_len) == 0)
                                    elem_tp = (int)k;
                        if (direct_tp || elem_tp >= 0 ||
                            type_mentions_param(ctx->mod, sf->type,
                                                sf->struct_id, sf->elem_type,
                                                sf->elem_struct_id, 0)) {
                            check_expr(ctx, initf->value);
                            if (direct_tp && sf->type_param) {
                                for (size_t k = 0; k < tpl->type_param_count; k++) {
                                    if (!tpl->type_params[k].is_const &&
                                        tpl->type_params[k].len == sf->type_param_len &&
                                        memcmp(tpl->type_params[k].name,
                                               sf->type_param,
                                               sf->type_param_len) == 0 &&
                                        !assigned[k] &&
                                        !rs_type_is_unresolved(initf->value->type)) {
                                        targs[k] = initf->value->type;
                                        tsids[k] = initf->value->struct_id;
                                        assigned[k] = true;
                                    }
                                    if (!tpl->type_params[k].is_const &&
                                        tpl->type_params[k].len == sf->type_param_len &&
                                        memcmp(tpl->type_params[k].name,
                                               sf->type_param,
                                               sf->type_param_len) == 0)
                                        u.seen[k] = true;
                                }
                            }
                            if (elem_tp >= 0 && !assigned[elem_tp]) {
                                RsTypeKind ety2 = initf->value->elem_type;
                                int esid2 = initf->value->elem_struct_id;
                                if (!rs_type_is_unresolved(ety2)) {
                                    targs[elem_tp] = ety2;
                                    tsids[elem_tp] = esid2;
                                    assigned[elem_tp] = true;
                                }
                                u.seen[elem_tp] = true;
                            }
                            struct_lit_unify(&u, sf->type, sf->struct_id,
                                             sf->elem_type,
                                             sf->elem_struct_id,
                                             initf->value->type,
                                             initf->value->struct_id,
                                             initf->value->elem_type,
                                             initf->value->elem_struct_id, 0);
                        }
                        break;
                    }
                }
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (!assigned[k] && u.seen[k]) {
                        targs[k] = RS_TY_UNKNOWN;
                        tsids[k] = -1;
                        assigned[k] = true;
                    }
                    if (!assigned[k]) inferred = false;
                }
                if (inferred) {
                    int inst = rs_intern_generic_struct_n(ctx->mod, tpl_sid, targs,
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
                if (fi->value && fi->value->kind == RS_EXPR_ARRAY_LIT &&
                    sf->type == RS_TY_ARRAY &&
                    !rs_type_is_unresolved(sf->elem_type)) {
                    /* Array fields carry their element type in
                     * elem_type/elem_struct_id, which the generic
                     * (ARRAY, struct_id=-1) contextualize cannot
                     * propagate to the elements. */
                    for (size_t ai9 = 0;
                         ai9 < fi->value->u.array_lit.elems.count; ai9++)
                        contextualize_expr(ctx->mod,
                                           fi->value->u.array_lit.elems.items[ai9],
                                           sf->elem_type, sf->elem_struct_id);
                }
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
        RsTypeKind base_kind = e->u.field.base->type;
        for (int depth = 0; depth < 8 && base_kind == RS_TY_PTR &&
                            sid >= 0 && (size_t)sid < ctx->mod->ptr_count; depth++) {
            const RsPtrDef *pd = &ctx->mod->ptrs[sid];
            if (pd->elem_type == RS_TY_STRUCT && pd->elem_struct_id >= 0) {
                base_kind = RS_TY_STRUCT;
                sid = pd->elem_struct_id;
                break;
            }
            if (pd->elem_type == RS_TY_PTR) {
                base_kind = RS_TY_PTR;
                sid = pd->elem_struct_id;
                continue;
            }
            break;
        }
        if (base_kind != RS_TY_STRUCT) {
            RS_SHIM(RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, e->span);
            e->type = RS_TY_UNKNOWN;
            e->struct_id = -1;
            e->elem_type = RS_TY_UNKNOWN;
            e->elem_struct_id = -1;
            break;
        }
        int fid = -1;
        for (int _fdepth = 0; _fdepth < 8; _fdepth++) {
            int _sid_before = sid;
            fid = find_field(ctx->mod, sid, e->u.field.name, e->u.field.name_len);
            if (fid >= 0) break;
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
            const RsStructDef *gsd = &ctx->mod->structs[sid];
            bool guard_wrapper =
                type_name_starts_with_ident(gsd->name, gsd->name_len, "RwLockReadGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "RwLockWriteGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "MutexGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedRwLockReadGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedRwLockWriteGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedMutexGuard") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "Ref") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "RefMut") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "GenerationalRef") ||
                type_name_starts_with_ident(gsd->name, gsd->name_len, "GenerationalRefMut");
            if (guard_wrapper && gsd->template_arg_count >= 1) {
                size_t gta = gsd->template_arg_count - 1;
                RsTypeKind dt = gsd->template_args[gta];
                int dsid = gsd->template_arg_sids[gta];
                if (dt == RS_TY_STRUCT && dsid >= 0 &&
                    (size_t)dsid < ctx->mod->struct_count) {
                    RsExpr *dcall = rs_new_expr(&ctx->mod->arena,
                                                RS_EXPR_METHOD_CALL, e->span);
                    dcall->u.method_call.receiver = e->u.field.base;
                    dcall->u.method_call.name = "__cf_deref";
                    dcall->u.method_call.name_len = 10;
                    dcall->u.method_call.recv_struct_id = sid;
                    dcall->u.method_call.recv_is_ref = true;
                    dcall->type = RS_TY_STRUCT;
                    dcall->struct_id = dsid;
                    RS_SHIM(RS_SHIM_CHECK_FIELD_ACCESS_FALLBACK, e->span);
                    e->u.field.base = dcall;
                    sid = dsid;
                    fid = -1;
                }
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
            if (fid >= 0) break;
            if (sid == _sid_before) break;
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
            ety = RS_TY_UNKNOWN;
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
        RsTypeKind bty = e->u.index.base->type;
        int bsid = e->u.index.base->struct_id;
        for (int depth = 0; depth < 8 && bty == RS_TY_PTR && bsid >= 0 &&
                            (size_t)bsid < ctx->mod->ptr_count; depth++) {
            const RsPtrDef *bpd = &ctx->mod->ptrs[bsid];
            if (bpd->elem_type == RS_TY_STRUCT) {
                bty = RS_TY_STRUCT;
                bsid = bpd->elem_struct_id;
                break;
            }
            if (bpd->elem_type != RS_TY_PTR) break;
            bsid = bpd->elem_struct_id;
        }
        if (bty == RS_TY_STRUCT && bsid >= 0 &&
            (size_t)bsid < ctx->mod->struct_count) {
            const RsStructDef *bcsd = &ctx->mod->structs[bsid];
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
        int op_sid = -1;
        if (e->u.index.base->type == RS_TY_STRUCT) {
            op_sid = e->u.index.base->struct_id;
        } else if (e->u.index.base->type == RS_TY_PTR &&
                   e->u.index.base->struct_id >= 0 &&
                   (size_t)e->u.index.base->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[e->u.index.base->struct_id].elem_type == RS_TY_STRUCT) {
            op_sid = ctx->mod->ptrs[e->u.index.base->struct_id].elem_struct_id;
        }
        if (op_sid >= 0 && !e->u.index.is_range && !base_builtin_container) {
            const RsFn *fn = find_op_fn(ctx, op_sid, "index", 2, RS_TY_UNKNOWN, -1);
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
        bool index_base_was_ptr = base_ty == RS_TY_PTR;
        bool index_base_ptr_mut = index_base_was_ptr && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->ptr_count &&
            ctx->mod->ptrs[base_sid].is_mut;
        if (base_ty == RS_TY_PTR && base_sid >= 0 &&
            (size_t)base_sid < ctx->mod->ptr_count &&
            ctx->mod->ptrs[base_sid].elem_type == RS_TY_SLICE) {
            int sid = ctx->mod->ptrs[base_sid].elem_struct_id;
            base_ty = RS_TY_SLICE;
            base_sid = sid;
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
        {
            bool index_unresolved = false;
            RsTypeKind unresolved_ty = RS_TY_INFER;
            for (int pd2 = 0; pd2 < 8 && base_ty == RS_TY_PTR &&
                 base_sid >= 0 &&
                 (size_t)base_sid < ctx->mod->ptr_count; pd2++) {
                const RsPtrDef *ipd = &ctx->mod->ptrs[base_sid];
                RsTypeKind pety = ipd->elem_type;
                if (rs_type_is_unresolved(pety)) {
                    index_unresolved = true;
                    unresolved_ty = pety;
                    break;
                }
                if (pety == RS_TY_PTR) {
                    /* Multi-level autoderef: &&[T; N], &&&str, ... */
                    base_sid = ipd->elem_struct_id;
                    continue;
                }
                if (pety == RS_TY_STRUCT) {
                    /* Auto-deref through &mut Vec<T>/&Vec<T> style places. */
                    base_ty = RS_TY_STRUCT;
                    base_sid = ipd->elem_struct_id;
                } else if (pety == RS_TY_ARRAY) {
                    RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                    base_ty = RS_TY_ARRAY;
                    base_sid = -1;
                    base_ety = ipd->arr_elem_type != RS_TY_INFER &&
                                       ipd->arr_elem_type != RS_TY_VOID
                                   ? ipd->arr_elem_type
                                   : RS_TY_UNKNOWN;
                    base_esid = ipd->arr_elem_sid;
                } else if (pety == RS_TY_SLICE) {
                    base_ty = RS_TY_SLICE;
                    base_sid = ipd->elem_struct_id;
                    if (base_sid >= 0 &&
                        (size_t)base_sid < ctx->mod->slice_count) {
                        base_ety = ctx->mod->slices[base_sid].elem_type;
                        base_esid = ctx->mod->slices[base_sid].elem_struct_id;
                    }
                } else {
                    /* Scalar pointee: index through the pointer
                     * (raw pointers and &str/&[u8] fat pointers whose
                     * checker type is PTR(U8)). */
                    base_ty = RS_TY_SLICE;
                    base_ety = pety;
                    base_esid = ipd->elem_struct_id;
                }
                break;
            }
            if (index_unresolved) {
                RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                e->type = unresolved_ty;
                e->struct_id = -1;
                break;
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
                } else if (e->u.index.implicit_for &&
                           !e->u.index.implicit_copied &&
                           index_base_was_ptr) {
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, ity, isid,
                                                 index_base_ptr_mut);
                    e->elem_type = ity;
                    e->elem_struct_id = isid;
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
            if (index_trait && base_sid >= 0 &&
                (size_t)base_sid < ctx->mod->struct_count) {
                const RsStructDef *isd = &ctx->mod->structs[base_sid];
                RsTypeKind oty = RS_TY_INFER;
                int osid = -1;
                if (rs_lookup_impl_assoc_type(isd->name, isd->name_len,
                                              "Output", 6, &oty, &osid)) {
                    RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                    e->type = oty;
                    e->struct_id = osid;
                    e->elem_type = oty;
                    e->elem_struct_id = osid;
                    break;
                }
            }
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
        if (!e->u.index.is_range &&
            (base_ty == RS_TY_SLICE || base_ty == RS_TY_ARRAY) &&
            e->u.index.index &&
            e->u.index.index->type == RS_TY_STRUCT &&
            e->u.index.index->struct_id >= 0 &&
            (size_t)e->u.index.index->struct_id < ctx->mod->struct_count) {
            const RsStructDef *ixsd =
                &ctx->mod->structs[e->u.index.index->struct_id];
            bool has_start = false, has_end = false;
            for (size_t fi = 0; fi < ixsd->field_count; fi++) {
                if (ixsd->fields[fi].name_len == 5 &&
                    memcmp(ixsd->fields[fi].name, "start", 5) == 0)
                    has_start = true;
                if (ixsd->fields[fi].name_len == 3 &&
                    memcmp(ixsd->fields[fi].name, "end", 3) == 0)
                    has_end = true;
            }
            if (has_start && has_end) {
                bool range_mut = false;
                if (base_ty == RS_TY_SLICE && base_sid >= 0 &&
                    (size_t)base_sid < ctx->mod->slice_count)
                    range_mut = ctx->mod->slices[base_sid].is_mut;
                RS_SHIM(RS_SHIM_CHECK_INDEX_PLACEHOLDER, e->span);
                e->type = RS_TY_SLICE;
                e->elem_type = base_ety;
                e->elem_struct_id = base_esid;
                e->struct_id = rs_intern_slice(ctx->mod, base_ety,
                                               base_esid, range_mut);
                break;
            }
        }
        bool row_of_2d = base_ty == RS_TY_ARRAY &&
                         e->u.index.base->array_inner_len > 0;
        bool implicit_ref = false;
        bool implicit_mut = false;
        if (e->u.index.implicit_for) {
            const RsExpr *ib = e->u.index.base;
            if (ib->kind == RS_EXPR_METHOD_CALL) {
                const char *mn = ib->u.method_call.name;
                size_t ml = ib->u.method_call.name_len;
                bool copies = (ml == 6 && (memcmp(mn, "copied", 6) == 0 ||
                                           memcmp(mn, "cloned", 6) == 0));
                implicit_ref = !copies;
                implicit_mut = !copies && ml >= 4 &&
                               memcmp(mn + ml - 4, "_mut", 4) == 0;
            } else if (base_ty == RS_TY_PTR || ib->type == RS_TY_PTR) {
                int pid = (base_ty == RS_TY_PTR) ? base_sid : ib->struct_id;
                implicit_ref = true;
                if (pid >= 0 && (size_t)pid < ctx->mod->ptr_count)
                    implicit_mut = ctx->mod->ptrs[pid].is_mut;
            } else if (base_ty == RS_TY_SLICE) {
                bool slice_mut = base_sid >= 0 &&
                    (size_t)base_sid < ctx->mod->slice_count &&
                    ctx->mod->slices[base_sid].is_mut;
                /* Iterating a reference slice (`&[T]` parameter or binding)
                 * yields references, as does mutable slice iteration;
                 * immutable value iteration keeps the value approximation. */
                bool base_ref = false;
                if (ib->kind == RS_EXPR_VAR) {
                    const RsSym *bsym = find_sym(ctx, ib->u.var.name,
                                                 ib->u.var.len);
                    base_ref = bsym && bsym->is_ref;
                }
                implicit_ref = !e->u.index.implicit_copied &&
                               (slice_mut || base_ref);
                implicit_mut = implicit_ref && slice_mut;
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

        if (e->u.path.is_call && e->u.path.member_len == 4 &&
            memcmp(e->u.path.member, "exit", 4) == 0 &&
            e->u.path.type_name && e->u.path.type_len >= 7 &&
            memmem(e->u.path.type_name, e->u.path.type_len, "process", 7)) {
            for (size_t ai9 = 0; ai9 < e->u.path.args.count; ai9++)
                check_expr(ctx, e->u.path.args.items[ai9]);
            e->type = RS_TY_VOID;
            e->struct_id = -1;
            break;
        }

        if (e->u.path.is_call &&
            ((e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0) ||
             (e->u.path.member_len == 4 && memcmp(e->u.path.member, "from", 4) == 0))) {
            static const struct { const char *name; RsTypeKind type; } atmap[] = {
                { "AtomicBool", RS_TY_BOOL }, { "AtomicUsize", RS_TY_USIZE },
                { "AtomicIsize", RS_TY_ISIZE }, { "AtomicU8", RS_TY_U8 },
                { "AtomicU16", RS_TY_U16 }, { "AtomicU32", RS_TY_U32 },
                { "AtomicU64", RS_TY_U64 }, { "AtomicI8", RS_TY_I8 },
                { "AtomicI16", RS_TY_I16 }, { "AtomicI32", RS_TY_I32 },
                { "AtomicI64", RS_TY_I64 },
            };
            const char *tn = e->u.path.type_name;
            size_t tl = e->u.path.type_len;
            /* The path may be mangled; compare the final segment. */
            for (size_t si = 0; si + 1 < tl; si++)
                if (tn[si] == '_' && tn[si + 1] == '_') { tn += si + 2; tl -= si + 2; si = 0; }
            RsTypeKind aty = RS_TY_INFER;
            for (size_t ai = 0; ai < sizeof(atmap) / sizeof(atmap[0]); ai++)
                if (strlen(atmap[ai].name) == tl && memcmp(tn, atmap[ai].name, tl) == 0)
                    aty = atmap[ai].type;
            bool is_atomic_ptr = tl == 9 && memcmp(tn, "AtomicPtr", 9) == 0;
            if (aty != RS_TY_INFER || is_atomic_ptr) {
                for (size_t ai = 0; ai < e->u.path.args.count; ai++) {
                    if (ai == 0 && aty != RS_TY_INFER)
                        contextualize_expr(ctx->mod, e->u.path.args.items[ai], aty, -1);
                    check_expr(ctx, e->u.path.args.items[ai]);
                }
                if (is_atomic_ptr) {
                    RsTypeKind et = e->explicit_type_count > 0 ? e->explicit_types[0] : RS_TY_U8;
                    int esid = e->explicit_type_count > 0 ? e->explicit_sids[0] : -1;
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr_ex(ctx->mod, et, esid, true, true, true);
                } else {
                    e->type = aty;
                    e->struct_id = -1;
                }
                break;
            }
        }
        if (((e->u.path.member_len == 4 && memcmp(e->u.path.member, "null", 4) == 0) ||
             (e->u.path.member_len == 8 && memcmp(e->u.path.member, "null_mut", 8) == 0) ||
             (e->u.path.member_len == 8 && memcmp(e->u.path.member, "dangling", 8) == 0)) &&
            e->u.path.args.count == 0) {
            RS_SHIM(RS_SHIM_CHECK_STD_PTR_NULL, e->span);
            for (size_t ai = 0; ai < e->u.path.args.count; ai++)
                check_expr(ctx, e->u.path.args.items[ai]);
            bool mut_ptr = e->u.path.member_len == 8;
            if (e->explicit_type_count > 0) {
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, e->explicit_types[0],
                                             e->explicit_sids[0], mut_ptr);
            } else if (e->type == RS_TY_PTR && e->struct_id >= 0 &&
                       (size_t)e->struct_id < ctx->mod->ptr_count) {
                /* Keep the contextual pointer type. */
            } else {
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, mut_ptr);
            }
            break;
        }
        /* io::stdout() / io::stderr() -> Stdout/Stderr handle structs. */
        if (e->u.path.member_len == 6 &&

            (memcmp(e->u.path.member, "stdout", 6) == 0 ||

             memcmp(e->u.path.member, "stderr", 6) == 0)) {

            bool is_err9 = memcmp(e->u.path.member, "stderr", 6) == 0;

            for (size_t ai9 = 0; ai9 < e->u.path.args.count; ai9++)

                check_expr(ctx, e->u.path.args.items[ai9]);

            int osid9 = rs_find_struct(ctx->mod, is_err9 ? "Stderr" : "Stdout", 6);

            if (osid9 >= 0) {

                e->type = RS_TY_STRUCT;

                e->struct_id = osid9;

            } else {

                e->type = RS_TY_PTR;

                e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);

            }

            break;

        }

        if (type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                               "Duration")) {
            bool dur_member =
                (e->u.path.member_len == 3 &&
                 memcmp(e->u.path.member, "new", 3) == 0) ||
                (e->u.path.member_len == 9 &&
                 memcmp(e->u.path.member, "from_secs", 9) == 0) ||
                (e->u.path.member_len == 11 &&
                 memcmp(e->u.path.member, "from_millis", 11) == 0) ||
                (e->u.path.member_len == 11 &&
                 memcmp(e->u.path.member, "from_micros", 11) == 0) ||
                (e->u.path.member_len == 10 &&
                 memcmp(e->u.path.member, "from_nanos", 10) == 0) ||
                (!e->u.path.is_call &&
                 ((e->u.path.member_len == 4 &&
                   memcmp(e->u.path.member, "ZERO", 4) == 0) ||
                  (e->u.path.member_len == 3 &&
                   memcmp(e->u.path.member, "MAX", 3) == 0)));
            if (dur_member) {
                int dsid = rs_find_struct(ctx->mod, "Duration", 8);
                if (dsid < 0)
                    dsid = rs_intern_opaque_builtin_struct(ctx->mod,
                                                           "Duration", 8, 0);
                if (e->u.path.is_call) {
                    for (size_t ai = 0; ai < e->u.path.args.count; ai++)
                        check_expr(ctx, e->u.path.args.items[ai]);
                }
                RS_SHIM(RS_SHIM_CHECK_STD_DURATION, e->span);
                e->type = RS_TY_STRUCT;
                e->struct_id = dsid;
                break;
            }
        }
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
                const RsStructField *pf = &psd->fields[fid];
                contextualize_expr(ctx->mod, fi->value, pf->type, pf->struct_id);
                check_expr(ctx, fi->value);
            }
            /* Generic enum template: infer type arguments from the field
             * values so the payload struct is the concrete instance. */
            if (ctx->mod->enums[eid].type_param_count > 0 &&
                !ctx->mod->enums[eid].is_instance &&
                ctx->mod->enums[eid].type_param_count <= 8) {
                const RsEnumDef *etpl = &ctx->mod->enums[eid];
                RsTypeKind targs[8];
                int tsids[8];
                RsTypeKind telems[8];
                int tesids[8];
                bool assigned[8] = {0};
                bool all_assigned = true;
                for (size_t k = 0; k < 8; k++) {
                    targs[k] = RS_TY_INFER;
                    tsids[k] = -1;
                    telems[k] = RS_TY_INFER;
                    tesids[k] = -1;
                    if (k < etpl->type_param_count && etpl->type_params[k].is_const) {
                        targs[k] = RS_TY_USIZE;
                        assigned[k] = true;
                    }
                }
                for (size_t i = 0; i < e->u.path.field_count; i++) {
                    RsFieldInit *fi = &e->u.path.fields[i];
                    const RsStructField *pf = &psd->fields[fi->index];
                    const RsExpr *val = fi->value;
                    if (!val) continue;
                    if (pf->type_param) {
                        for (size_t k = 0; k < etpl->type_param_count; k++) {
                            if (!etpl->type_params[k].is_const &&
                                etpl->type_params[k].len == pf->type_param_len &&
                                memcmp(etpl->type_params[k].name, pf->type_param,
                                       pf->type_param_len) == 0 &&
                                !assigned[k] &&
                                !rs_type_is_unresolved(val->type)) {
                                targs[k] = val->type;
                                tsids[k] = val->struct_id;
                                telems[k] = val->elem_type;
                                tesids[k] = val->elem_struct_id;
                                assigned[k] = true;
                            }
                        }
                    }
                    infer_tpl_type_arg(ctx->mod, pf->type, pf->struct_id,
                                       pf->elem_type, pf->elem_struct_id,
                                       val->type, val->struct_id, val->elem_type,
                                       val->elem_struct_id, targs, tsids, telems,
                                       tesids);
                    if (pf->struct_id <= -2000000 && val &&
                        !rs_type_is_unresolved(val->type) &&
                        val->type != RS_TY_VOID) {
                        int pi9 = -1;
                        RsTypeKind cty9;
                        int csid9;
                        if (rs_assoc_placeholder_reverse(ctx->mod, eid,
                                                         pf->struct_id,
                                                         val->type, val->struct_id,
                                                         &pi9, &cty9, &csid9) &&
                            pi9 >= 0 && pi9 < 8 && !assigned[pi9]) {
                            targs[pi9] = cty9;
                            tsids[pi9] = csid9;
                            assigned[pi9] = true;
                        }
                    }
                    for (size_t k = 0; k < etpl->type_param_count; k++)
                        if (!etpl->type_params[k].is_const &&
                            !rs_type_is_unresolved(targs[k]))
                            assigned[k] = true;
                }
                for (size_t k = 0; k < etpl->type_param_count; k++)
                    if (!etpl->type_params[k].is_const && !assigned[k])
                        all_assigned = false;
                if (all_assigned) {
                    int inst = rs_intern_generic_enum_n(
                        ctx->mod, eid, targs, tsids, etpl->type_param_count,
                        e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->enum_count &&
                        ctx->mod->enums[inst].is_instance) {
                        eid = inst;
                        e->u.path.type_name = ctx->mod->enums[inst].name;
                        e->u.path.type_len = ctx->mod->enums[inst].name_len;
                    }
                }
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
            if (!sig && e->u.path.is_call) {
                /* Inherent impl on the trait type itself
                 * (`impl Trait { fn baz }` called as `<Trait>::baz(..)`). */
                char iname[1024];
                size_t inl = e->u.path.type_len + 2 + e->u.path.member_len;
                if (inl < sizeof(iname)) {
                    memcpy(iname, e->u.path.type_name, e->u.path.type_len);
                    iname[e->u.path.type_len] = '_';
                    iname[e->u.path.type_len + 1] = '_';
                    memcpy(iname + e->u.path.type_len + 2, e->u.path.member,
                           e->u.path.member_len);
                    const RsFn *ifn = find_fn(ctx->mod, iname, inl);
                    if (!ifn) {
                        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                            const RsFn *cf2 = &ctx->mod->fns[fi];
                            if (cf2->name_len > inl &&
                                cf2->name[cf2->name_len - inl - 1] == '_' &&
                                memcmp(cf2->name + cf2->name_len - inl,
                                       iname, inl) == 0 &&
                                cf2->param_count == e->u.path.args.count) {
                                ifn = cf2;
                                break;
                            }
                        }
                    }
                    if (ifn && ifn->param_count == e->u.path.args.count) {
                        for (size_t i = 0; i < e->u.path.args.count; i++)
                            check_expr(ctx, e->u.path.args.items[i]);
                        e->callee = ifn;
                        e->type = ifn->ret_type;
                        e->struct_id = ifn->ret_struct_id;
                        break;
                    }
                }
            }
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
                /* `Trait::method(receiver, ...)` dispatches to the impl for
                 * the receiver's type. When the method only has a trait
                 * default body, bind the callee to that instantiated body so
                 * `Self`/associated types are already concrete. */
                if (e->u.path.args.count >= 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    RsTypeKind st = a0->type;
                    int ssid = a0->struct_id;
                    int guard = 0;
                    while (st == RS_TY_PTR && ssid >= 0 &&
                           (size_t)ssid < ctx->mod->ptr_count && guard++ < 8) {
                        st = ctx->mod->ptrs[ssid].elem_type;
                        ssid = ctx->mod->ptrs[ssid].elem_struct_id;
                    }
                    const char *snm = NULL;
                    size_t snl = 0;
                    if (st == RS_TY_STRUCT && ssid >= 0 &&
                        (size_t)ssid < ctx->mod->struct_count) {
                        snm = ctx->mod->structs[ssid].name;
                        snl = ctx->mod->structs[ssid].name_len;
                    } else if (st == RS_TY_ENUM && ssid >= 0 &&
                               (size_t)ssid < ctx->mod->enum_count) {
                        snm = ctx->mod->enums[ssid].name;
                        snl = ctx->mod->enums[ssid].name_len;
                    } else if (st >= RS_TY_BOOL && st <= RS_TY_F64) {
                        snm = rs_type_name(st);
                        snl = strlen(snm);
                    }
                    if (snm) {
                        size_t dfl = 0;
                        const char *dfn = rs_find_trait_default_fn(
                            snm, snl, td->name, td->name_len,
                            e->u.path.member, e->u.path.member_len, &dfl);
                        const RsFn *dfunc =
                            dfn ? find_fn(ctx->mod, dfn, dfl) : NULL;
                        if (dfunc) {
                            refine_callee_params_from_args(ctx->mod, dfunc,
                                                           &e->u.path.args);
                            e->callee = dfunc;
                            e->type = dfunc->ret_type;
                            e->struct_id = dfunc->ret_struct_id;
                        } else if (snl + 2 + e->u.path.member_len < 512) {
                            char im[512];
                            memcpy(im, snm, snl);
                            im[snl] = '_';
                            im[snl + 1] = '_';
                            memcpy(im + snl + 2, e->u.path.member,
                                   e->u.path.member_len);
                            size_t iml = snl + 2 + e->u.path.member_len;
                            const RsFn *ifn = find_fn(ctx->mod, im, iml);
                            if (ifn && ifn->param_count == e->u.path.args.count) {
                                refine_callee_params_from_args(ctx->mod, ifn,
                                                               &e->u.path.args);
                                e->callee = ifn;
                                e->type = ifn->ret_type;
                                e->struct_id = ifn->ret_struct_id;
                            }
                        }
                    }
                }
            }
            /* Assoc fn without a receiver (`NumCast::from(1)`): dispatch

             * by expected return type, else the sole impl candidate. */

            if (!e->callee && !sig->has_default_body) {

                /* Expected Self type from the enclosing instantiation:

                 * the copy's return slot bound to a concrete type. */

                RsTypeKind expks9[12];

                int expss9[12];

                size_t nexp9 = 0;


                if (ctx->fn && ctx->fn->param_count > 0 && nexp9 < 12) {

                    expks9[nexp9] = ctx->fn->params[0].type;

                    expss9[nexp9++] = ctx->fn->params[0].struct_id;

                }


                expks9[nexp9] = e->type;

                expss9[nexp9++] = e->struct_id;

                if (ctx->fn && ctx->fn->template_fidx >= 0) {

                    if (rs_type_is_unresolved(ctx->fn->ret_type)) {

                        int slot9 = rs_type_param_sid_index(ctx->fn->ret_struct_id);


                        if (slot9 >= 0 && slot9 < (int)ctx->fn->template_arg_count &&

                            nexp9 < 12) {

                            expks9[nexp9] = ctx->fn->template_args[slot9];

                            expss9[nexp9++] = ctx->fn->template_arg_sids[slot9];

                        }

                    } else if (nexp9 < 12) {

                        expks9[nexp9] = ctx->fn->ret_type;

                        expss9[nexp9++] = ctx->fn->ret_struct_id;

                    }

                    for (size_t ai9 = 0; ai9 < ctx->fn->template_arg_count && nexp9 < 12; ai9++) {

                        expks9[nexp9] = ctx->fn->template_args[ai9];

                        expss9[nexp9++] = ctx->fn->template_arg_sids[ai9];

                    }

                }


                const RsFn *cand9 = NULL;

                int ncand9 = 0;

                for (size_t ti9 = 0; ti9 < ctx->mod->trait_impl_count; ti9++) {

                    const RsTraitImpl *impl9 = &ctx->mod->trait_impls[ti9];


                    /* Ref-target synthetic impls are dispatched by the

                     * ref-target resolution above, not here. */

                    if (impl9->type_len > 8 && !memcmp(impl9->type_name, "__cf_ref", 8)) continue;


                    if (impl9->is_template ||

                        impl9->trait_len != td->name_len ||

                        memcmp(impl9->trait_name, td->name, td->name_len) != 0)

                        continue;

                    {

                        char im9[512];

                        size_t tl9 = impl9->type_len < 400 ? impl9->type_len : 400;

                        size_t ml9 = e->u.path.member_len < 100 ? e->u.path.member_len : 100;


                        memcpy(im9, impl9->type_name, tl9);

                        im9[tl9] = '_';

                        im9[tl9 + 1] = '_';

                        memcpy(im9 + tl9 + 2, e->u.path.member, ml9);

                        const RsFn *cf9 = find_fn_incl_generic(ctx->mod, im9,

                                                              tl9 + 2 + ml9);


                        if (!cf9 || cf9->param_count != e->u.path.args.count) continue;

                        for (size_t ei9 = 0; ei9 < nexp9; ei9++) {

                            RsTypeKind expk9 = expks9[ei9];

                            int exps9 = expss9[ei9];

                            const char *en9 = NULL;

                            size_t enl9 = 0;


                            if (rs_type_is_unresolved(expk9)) continue;

                            if (expk9 == RS_TY_STRUCT && exps9 >= 0 &&

                                (size_t)exps9 < ctx->mod->struct_count) {

                                en9 = ctx->mod->structs[exps9].name;

                                enl9 = ctx->mod->structs[exps9].name_len;

                            } else if (expk9 >= RS_TY_BOOL && expk9 <= RS_TY_F64) {

                                en9 = rs_type_name(expk9);

                                enl9 = strlen(en9);

                            }

                            if (en9 && impl9->type_len == enl9 &&

                                !memcmp(impl9->type_name, en9, enl9)) {

                                cand9 = cf9;

                                ncand9 = 1;

                                break;

                            }

                        }

                        if (ncand9 == 1) break;




                        ncand9++;

                        if (!cand9) cand9 = cf9;

                        if (e->type == cf9->ret_type &&

                            e->struct_id == cf9->ret_struct_id) {

                            cand9 = cf9;

                            ncand9 = 1;

                            break;

                        }

                    }

                }

                if (cand9 && ncand9 == 1) {

                    refine_callee_params_from_args(ctx->mod, cand9,

                                                   &e->u.path.args);

                    e->callee = cand9;

                    e->type = cand9->ret_type;

                    e->struct_id = cand9->ret_struct_id;

                }

            }


            if (!e->callee && e->qual_trait_name &&
                !rs_type_is_unresolved(e->qual_self_type)) {
                /* `<Self as Trait>::method()` with no receiver argument:
                 * dispatch to the impl for the qualified self type. */
                const char *snm2 = NULL;
                size_t snl2 = 0;
                if (e->qual_self_type == RS_TY_STRUCT && e->qual_self_sid >= 0 &&
                    (size_t)e->qual_self_sid < ctx->mod->struct_count) {
                    snm2 = ctx->mod->structs[e->qual_self_sid].name;
                    snl2 = ctx->mod->structs[e->qual_self_sid].name_len;
                } else if (e->qual_self_type == RS_TY_ENUM &&
                           e->qual_self_sid >= 0 &&
                           (size_t)e->qual_self_sid < ctx->mod->enum_count) {
                    snm2 = ctx->mod->enums[e->qual_self_sid].name;
                    snl2 = ctx->mod->enums[e->qual_self_sid].name_len;
                } else if (e->qual_self_type >= RS_TY_BOOL &&
                           e->qual_self_type <= RS_TY_F64) {
                    snm2 = rs_type_name(e->qual_self_type);
                    snl2 = strlen(snm2);
                }
                if (snm2) {
                    const char *tn4 = snm2;
                    size_t tnl4 = snl2;
                    if (e->qual_assoc_name &&
                        !(e->qual_assoc_len == e->u.path.member_len &&
                          memcmp(e->qual_assoc_name, e->u.path.member,
                                 e->qual_assoc_len) == 0)) {
                        RsTypeKind aty4;
                        int asid4;
                        if (rs_lookup_impl_assoc_type_trait(
                                snm2, snl2, e->qual_trait_name, e->qual_trait_len,
                                e->qual_assoc_name, e->qual_assoc_len,
                                &aty4, &asid4)) {
                            if (aty4 == RS_TY_STRUCT && asid4 >= 0 &&
                                (size_t)asid4 < ctx->mod->struct_count) {
                                tn4 = ctx->mod->structs[asid4].name;
                                tnl4 = ctx->mod->structs[asid4].name_len;
                            } else if (aty4 == RS_TY_ENUM && asid4 >= 0 &&
                                       (size_t)asid4 < ctx->mod->enum_count) {
                                tn4 = ctx->mod->enums[asid4].name;
                                tnl4 = ctx->mod->enums[asid4].name_len;
                            } else if (aty4 >= RS_TY_BOOL && aty4 <= RS_TY_F64) {
                                tn4 = rs_type_name(aty4);
                                tnl4 = strlen(tn4);
                            }
                        }
                    }
                    if (tnl4 + 2 + e->u.path.member_len < 512) {
                        char im4[512];
                        memcpy(im4, tn4, tnl4);
                        im4[tnl4] = '_';
                        im4[tnl4 + 1] = '_';
                        memcpy(im4 + tnl4 + 2, e->u.path.member,
                               e->u.path.member_len);
                        const RsFn *ifn4 = find_fn_incl_generic(
                            ctx->mod, im4, tnl4 + 2 + e->u.path.member_len);
                        if (ifn4 && ifn4->type_param_count > 0 &&
                            e->explicit_type_count > 0) {
                            RsTypeKind gt6[8];
                            int gs6[8];
                            RsTypeKind ge6[8];
                            int ges6[8];
                            size_t ga6[8];
                            for (size_t ti6 = 0; ti6 < 8; ti6++) {
                                gt6[ti6] = ti6 < e->explicit_type_count
                                               ? e->explicit_types[ti6] : RS_TY_INFER;
                                gs6[ti6] = ti6 < e->explicit_type_count
                                               ? e->explicit_sids[ti6] : -1;
                                ge6[ti6] = RS_TY_INFER;
                                ges6[ti6] = -1;
                                ga6[ti6] = 0;
                            }
                            size_t mlen6 = 0;
                            const char *mname6 = rs_mono_instantiate_fn(
                                ctx->mod, ifn4->module_id,
                                (int)(ifn4 - ctx->mod->fns),
                                gt6, gs6, ge6, ges6, ga6, &mlen6);
                            const RsFn *ifn6 = mname6 ? find_fn(ctx->mod, mname6, mlen6) : NULL;
                            if (ifn6) ifn4 = ifn6;
                        }
                        if (ifn4 && ifn4->param_count == e->u.path.args.count) {
                            e->callee = ifn4;
                            e->type = ifn4->ret_type;
                            e->struct_id = ifn4->ret_struct_id;
                        }
                    }
                }
            }
            if (!e->callee) {
                e->type = sig->ret_type;
                e->struct_id = sig->ret_struct_id;
            }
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
                int ph_sid9 = ev->payload_struct_id <= -2000000
                                  ? ev->payload_struct_id : -1;
                size_t ph_arg9 = 0;
                if (ph_sid9 < 0 && ev->fields) {
                    for (size_t fi9 = 0; fi9 < ev->field_count; fi9++) {
                        if (ev->fields[fi9].struct_id <= -2000000) {
                            ph_sid9 = ev->fields[fi9].struct_id;
                            ph_arg9 = fi9;
                            break;
                        }
                    }
                }
                if (templ && ph_sid9 != -1 &&
                    e->u.path.args.count > ph_arg9) {
                    const RsExpr *a0 = e->u.path.args.items[ph_arg9];
                    int pi9 = -1;
                    RsTypeKind cty9;
                    int csid9;
                    if (rs_assoc_placeholder_reverse(ctx->mod, eid,
                                                     ph_sid9,
                                                     a0->type, a0->struct_id,
                                                     &pi9, &cty9, &csid9)) {
                        RsTypeKind ga9[8];
                        int gs9[8];
                        size_t gn9 = ctx->mod->enums[eid].type_param_count;
                        if (gn9 > 8) gn9 = 8;
                        for (size_t k9 = 0; k9 < gn9; k9++) {
                            ga9[k9] = RS_TY_INFER;
                            gs9[k9] = -1;
                        }
                        ga9[pi9] = cty9;
                        gs9[pi9] = csid9;
                        int inst9 = rs_intern_generic_enum_n(ctx->mod, eid, ga9, gs9, gn9, e->span);
                        if (inst9 >= 0 && (size_t)inst9 < ctx->mod->enum_count &&
                            ctx->mod->enums[inst9].is_instance) {
                            e->u.path.type_name = ctx->mod->enums[inst9].name;
                            e->u.path.type_len = ctx->mod->enums[inst9].name_len;
                            eid = inst9;
                        }
                    }
                } else if (templ && ev_uses_param && e->u.path.args.count >= 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    int inst = intern_generic_enum1(ctx->mod, eid, a0->type,
                                                    a0->struct_id, a0->elem_type,
                                                    a0->elem_struct_id, a0->array_len,
                                                    e->span);
                    if (inst < 0 || (size_t)inst >= ctx->mod->enum_count ||
                        !ctx->mod->enums[inst].is_instance)
                        inst = intern_generic_enum_variant_payload(
                            ctx->mod, eid, ev, &e->u.path.args, e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->enum_count) {
                        e->u.path.type_name = ctx->mod->enums[inst].name;
                        e->u.path.type_len = ctx->mod->enums[inst].name_len;
                        eid = inst;
                    }
                } else if (templ && e->u.path.args.count >= 1) {
                    int inst = intern_generic_enum_multi_payload(
                        ctx->mod, eid, ev, &e->u.path.args, e->span);
                    if (inst == eid)
                        inst = intern_generic_enum_variant_payload(
                            ctx->mod, eid, ev, &e->u.path.args, e->span);
                    if (inst >= 0 && (size_t)inst < ctx->mod->enum_count &&
                        ctx->mod->enums[inst].is_instance) {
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
            bool box_special_call = false;
            {
                const char *btn = e->u.path.type_name;
                size_t btl = e->u.path.type_len;
                const char *bmn = e->u.path.member;
                size_t bml = e->u.path.member_len;
                bool box_type = (btl == 3 && memcmp(btn, "Box", 3) == 0) ||
                                (btl > 5 && memcmp(btn, "Box__", 5) == 0);
                bool box_member =
                    (bml == 3 && memcmp(bmn, "new", 3) == 0) ||
                    (bml == 3 && memcmp(bmn, "pin", 3) == 0) ||
                    (bml == 4 && memcmp(bmn, "from", 4) == 0) ||
                    (bml == 8 && memcmp(bmn, "into_raw", 8) == 0) ||
                    (bml == 8 && memcmp(bmn, "from_raw", 8) == 0);
                box_special_call = (box_type && box_member) ||
                    rs_parse_type_name(btn, btl) != RS_TY_INFER;
            }
            if (!box_special_call) {
                size_t ptl = e->u.path.type_len < 400 ? e->u.path.type_len : 400;
                size_t pml = e->u.path.member_len < 80 ? e->u.path.member_len : 80;
                if (ptl + 2 + pml < sizeof(char) * 512) {
                    char pm[512];
                    memcpy(pm, e->u.path.type_name, ptl);
                    pm[ptl] = '_'; pm[ptl + 1] = '_';
                    memcpy(pm + ptl + 2, e->u.path.member, pml);
                    const RsFn *pf = find_fn(ctx->mod, pm, ptl + 2 + pml);
                    if (!pf) {
                        size_t matches = 0;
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
                            matches++;
                            pf = cf;
                            if (matches > 1) break;
                        }
                        if (matches > 1) pf = NULL;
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
            if (e->u.path.args.count == 2 &&
                ((e->u.path.member_len == 3 &&
                  memcmp(e->u.path.member, "map", 3) == 0) ||
                 (e->u.path.member_len == 7 &&
                  memcmp(e->u.path.member, "try_map", 7) == 0) ||
                 (e->u.path.member_len == 10 &&
                  memcmp(e->u.path.member, "filter_map", 10) == 0)) &&
                (type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "RwLockReadGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "RwLockWriteGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "MutexGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "MappedRwLockReadGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "MappedRwLockWriteGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "MappedMutexGuard") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "Ref") ||
                 type_path_is_ident(e->u.path.type_name, e->u.path.type_len,
                                    "RefMut"))) {
                const RsExpr *ga = e->u.path.args.items[0];
                RsTypeKind gty = ga ? ga->type : RS_TY_INFER;
                int gsid = ga ? ga->struct_id : -1;
                if (gty == RS_TY_PTR && gsid >= 0 &&
                    (size_t)gsid < ctx->mod->ptr_count) {
                    gty = ctx->mod->ptrs[gsid].elem_type;
                    gsid = ctx->mod->ptrs[gsid].elem_struct_id;
                }
                RsTypeKind ity = RS_TY_INFER;
                int isid = -1;
                if (gty == RS_TY_STRUCT && gsid >= 0 &&
                    (size_t)gsid < ctx->mod->struct_count) {
                    const RsStructDef *gsd = &ctx->mod->structs[gsid];
                    if (gsd->template_arg_count >= 1) {
                        size_t ta = gsd->template_arg_count - 1;
                        ity = gsd->template_args[ta];
                        isid = gsd->template_arg_sids[ta];
                    }
                }
                if (!rs_type_is_unresolved(ity)) {
                    const RsFn *cf = iter_closure(ctx->mod,
                                                  e->u.path.args.items[1]);
                    if (cf && cf->param_count > cf->closure_cap_count) {
                        RsFn *mcf = (RsFn *)cf;
                        mcf->params[0].type = ity;
                        mcf->params[0].struct_id = isid;
                        bool write_guard =
                            type_path_is_ident(e->u.path.type_name,
                                               e->u.path.type_len,
                                               "RwLockWriteGuard") ||
                            type_path_is_ident(e->u.path.type_name,
                                               e->u.path.type_len,
                                               "MappedRwLockWriteGuard") ||
                            type_path_is_ident(e->u.path.type_name,
                                               e->u.path.type_len,
                                               "MutexGuard") ||
                            type_path_is_ident(e->u.path.type_name,
                                               e->u.path.type_len,
                                               "MappedMutexGuard") ||
                            type_path_is_ident(e->u.path.type_name,
                                               e->u.path.type_len,
                                               "RefMut");
                        if (write_guard) mcf->params[0].is_mut = true;
                        mcf->checked = false;
                        if (mcf->inferred_ret && !mcf->checked)
                            check_fn_once(ctx->mod, mcf);
                        if (e->u.path.member_len == 10) {
                            const char *mtname = NULL;
                            if (type_path_is_ident(e->u.path.type_name,
                                                   e->u.path.type_len,
                                                   "Ref")) {
                                mtname = "Ref";
                            } else if (type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "RefMut")) {
                                mtname = "RefMut";
                            }
                            RsTypeKind uty = ity;
                            int usid = isid;
                            if (mcf->ret_type == RS_TY_ENUM &&
                                mcf->ret_struct_id >= 0 &&
                                (size_t)mcf->ret_struct_id < ctx->mod->enum_count) {
                                const RsEnumDef *oed =
                                    &ctx->mod->enums[mcf->ret_struct_id];
                                int sv = rs_find_enum_variant(oed, "Some", 4);
                                if (sv >= 0 && oed->variants[sv].has_payload) {
                                    RsTypeKind pty = oed->variants[sv].payload_type;
                                    int psid = oed->variants[sv].payload_struct_id;
                                    if (pty == RS_TY_PTR && psid >= 0 &&
                                        (size_t)psid < ctx->mod->ptr_count) {
                                        pty = ctx->mod->ptrs[psid].elem_type;
                                        psid = ctx->mod->ptrs[psid].elem_struct_id;
                                    }
                                    if (!rs_type_is_unresolved(pty)) {
                                        uty = pty;
                                        usid = psid;
                                    }
                                }
                            }
                            if (mtname) {
                                int mtpl = rs_find_struct(ctx->mod, mtname,
                                                          strlen(mtname));
                                if (mtpl >= 0 &&
                                    ctx->mod->structs[mtpl].type_param_count == 1) {
                                    int oksid = rs_instantiate_generic_struct(
                                        ctx->mod, mtpl, uty, usid, e->span);
                                    int errsid = rs_instantiate_generic_struct(
                                        ctx->mod, mtpl, ity, isid, e->span);
                                    if (oksid >= 0 && errsid >= 0) {
                                        int rid = find_or_intern_result_enum(
                                            ctx->mod, RS_TY_STRUCT, oksid,
                                            RS_TY_STRUCT, errsid);
                                        if (rid >= 0) {
                                            e->type = RS_TY_ENUM;
                                            e->struct_id = rid;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (e->u.path.member_len == 3 ||
                            e->u.path.member_len == 7) {
                            bool is_try_map = e->u.path.member_len == 7;
                            const char *mtname = NULL;
                            if (type_path_is_ident(e->u.path.type_name,
                                                   e->u.path.type_len,
                                                   "RwLockReadGuard") ||
                                type_path_is_ident(e->u.path.type_name,
                                                   e->u.path.type_len,
                                                   "MappedRwLockReadGuard")) {
                                mtname = "MappedRwLockReadGuard";
                            } else if (type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "RwLockWriteGuard") ||
                                       type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "MappedRwLockWriteGuard")) {
                                mtname = "MappedRwLockWriteGuard";
                            } else if (type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "MutexGuard") ||
                                       type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "MappedMutexGuard")) {
                                mtname = "MappedMutexGuard";
                            } else if (type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "Ref")) {
                                mtname = "Ref";
                            } else if (type_path_is_ident(e->u.path.type_name,
                                                          e->u.path.type_len,
                                                          "RefMut")) {
                                mtname = "RefMut";
                            }
                            RsTypeKind uty = mcf->ret_type;
                            int usid = mcf->ret_struct_id;
                            if (is_try_map && uty == RS_TY_ENUM && usid >= 0 &&
                                (size_t)usid < ctx->mod->enum_count) {
                                const RsEnumDef *oed = &ctx->mod->enums[usid];
                                int sv = rs_find_enum_variant(oed, "Some", 4);
                                if (sv >= 0 && oed->variants[sv].has_payload) {
                                    uty = oed->variants[sv].payload_type;
                                    usid = oed->variants[sv].payload_struct_id;
                                }
                            }
                            if (uty == RS_TY_PTR && usid >= 0 &&
                                (size_t)usid < ctx->mod->ptr_count) {
                                uty = ctx->mod->ptrs[usid].elem_type;
                                usid = ctx->mod->ptrs[usid].elem_struct_id;
                            }
                            if (mtname && !rs_type_is_unresolved(uty) &&
                                gty == RS_TY_STRUCT && gsid >= 0 &&
                                (size_t)gsid < ctx->mod->struct_count) {
                                const RsStructDef *gsd = &ctx->mod->structs[gsid];
                                bool one_param_ref =
                                    (mtname[0] == 'R' && mtname[1] == 'e' &&
                                     mtname[2] == 'f' &&
                                     (mtname[3] == '\0' || mtname[3] == 'M'));
                                int mtpl = -1;
                                for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                                    const RsStructDef *sd = &ctx->mod->structs[si];
                                    size_t want_tp = one_param_ref ? 1 : 2;
                                    if (!sd->is_instance && sd->type_param_count == want_tp &&
                                        type_name_starts_with_ident(sd->name,
                                                                    sd->name_len,
                                                                    mtname)) {
                                        mtpl = (int)si;
                                        break;
                                    }
                                }
                                if (one_param_ref && mtpl >= 0) {
                                    int msid = rs_instantiate_generic_struct(
                                        ctx->mod, mtpl, uty, usid, e->span);
                                    if (msid >= 0) {
                                        e->type = RS_TY_STRUCT;
                                        e->struct_id = msid;
                                        break;
                                    }
                                }
                                if (!one_param_ref && mtpl >= 0 && gsd->template_arg_count >= 2) {
                                    RsTypeKind targs[2] = {
                                        gsd->template_args[0], uty
                                    };
                                    int tsids[2] = {
                                        gsd->template_arg_sids[0], usid
                                    };
                                    size_t tcargs[2] = {0, 0};
                                    int msid = rs_intern_generic_struct_n(
                                        ctx->mod, mtpl, targs, tsids, tcargs, 2,
                                        e->span);
                                    if (msid >= 0) {
                                        if (is_try_map) {
                                            int rid = find_or_intern_result_enum(
                                                ctx->mod, RS_TY_STRUCT, msid,
                                                ity, isid);
                                            if (rid >= 0) {
                                                e->type = RS_TY_ENUM;
                                                e->struct_id = rid;
                                                break;
                                            }
                                        } else {
                                            e->type = RS_TY_STRUCT;
                                            e->struct_id = msid;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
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
                bool struct_arg = false;
                if (e->u.path.args.count == 1 &&
                    e->u.path.args.items[0]->kind == RS_EXPR_VAR) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    const RsSym *as = find_sym(ctx, a0->u.var.name,
                                               a0->u.var.len);
                    if (as && (as->type == RS_TY_STRUCT ||
                               as->type == RS_TY_ENUM))
                        struct_arg = true;
                }
                if (prim != RS_TY_INFER && !struct_arg &&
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
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Arc") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Weak") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Rc") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Mutex") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "RefCell") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Cell") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "UnsafeCell") ||
                type_name_starts_with_ident(e->u.path.type_name,
                                            e->u.path.type_len, "Shared");
            if (shared_path) {
                size_t tnl = e->u.path.type_len;
                size_t ml = e->u.path.member_len;
                if (tnl + 2 + ml < 1000) {
                    char sm[1024];
                    memcpy(sm, e->u.path.type_name, tnl);
                    sm[tnl] = '_'; sm[tnl + 1] = '_';
                    memcpy(sm + tnl + 2, e->u.path.member, ml);
                    const RsFn *sf = find_fn(ctx->mod, sm, tnl + 2 + ml);
                    if (sf && sf->param_count == e->u.path.args.count)
                        shared_path = false;
                }
            }
            if (shared_path)
                RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
            bool cell_path_seg = false;
            bool cell_path_unsafe = false;
            {
                size_t seg = 0;
                for (size_t si2 = 0; si2 <= e->u.path.type_len; si2++) {
                    if (si2 == e->u.path.type_len ||
                        (si2 + 1 < e->u.path.type_len &&
                         e->u.path.type_name[si2] == '_' &&
                         e->u.path.type_name[si2 + 1] == '_')) {
                        size_t sl2 = si2 - seg;
                        if (sl2 == 4 && memcmp(e->u.path.type_name + seg, "Cell", 4) == 0)
                            cell_path_seg = true;
                        if (sl2 == 10 && memcmp(e->u.path.type_name + seg, "UnsafeCell", 10) == 0) {
                            cell_path_seg = true;
                            cell_path_unsafe = true;
                        }
                        seg = si2 + 2;
                        si2 = seg - 1;
                    }
                }
            }
            if (shared_path && cell_path_seg &&
                e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0 &&
                e->u.path.args.count == 1) {
                /* Cell::new(v) is a real Cell<T> cell, not a transparent
                 * wrapper: keep the path expr typed as the Cell instance. */
                RsExpr *arg = e->u.path.args.items[0];
                RsTypeKind aty = RS_TY_INFER;
                int asid = -1;
                if (e->explicit_type_count == 0 && e->type == RS_TY_STRUCT &&
                    e->struct_id >= 0 &&
                    (size_t)e->struct_id <
                        ctx->mod->struct_count) {
                    /* Expected type already contextualized onto this
                     * call (let annotation / push element type):
                     * harvest T=Option<i32> etc. from the Cell<T>
                     * instance instead of inferring an unresolved
                     * payload from a None argument. */
                    const RsStructDef *esd9 = &ctx->mod->structs[e->struct_id];
                    bool cell9 = cell_path_unsafe
                        ? (esd9->name_len >= 10 &&
                           memcmp(esd9->name, "UnsafeCell", 10) == 0)
                        : (esd9->name_len >= 4 &&
                           memcmp(esd9->name, "Cell", 4) == 0);
                    if (cell9 && esd9->template_arg_count >= 1 &&
                        !rs_type_is_unresolved(esd9->template_args[0])) {
                        aty = esd9->template_args[0];
                        asid = esd9->template_arg_sids[0];
                        contextualize_expr(ctx->mod, arg, aty, asid);
                    }
                }
                if (e->explicit_type_count > 0) {
                    aty = e->explicit_types[0];
                    asid = e->explicit_sids[0];
                    contextualize_expr(ctx->mod, arg, aty, asid);
                }
                check_expr(ctx, arg);
                if (aty == RS_TY_INFER) { aty = arg->type; asid = arg->struct_id; }
                int ctpl = rs_find_struct(ctx->mod,
                    cell_path_unsafe ? "UnsafeCell" : "Cell",
                    cell_path_unsafe ? 10 : 4);
                if (ctpl < 0)
                    ctpl = rs_find_struct(ctx->mod, e->u.path.type_name, e->u.path.type_len);
                int csid = ctpl >= 0 ? rs_intern_generic_struct1(ctx->mod, ctpl, aty, asid, e->span) : -1;
                if (csid < 0)
                    cf_micro_diag_error_at(e->span.line, e->span.col, "Cell prelude type is unavailable");
                e->type = RS_TY_STRUCT;
                e->struct_id = csid;
                break;
            }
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
                /* Keep the turbofish type: `zeroed::<S>()` is an S, not an
                 * inference placeholder. */
                RsTypeKind dty = RS_TY_INFER;
                int dsid = -1;
                if (e->explicit_type_count > 0) {
                    dty = e->explicit_types[0];
                    dsid = e->explicit_sids[0];
                }
                e->type = dty;
                e->struct_id = dsid;
                e->kind = RS_EXPR_DEFAULT;
                memset(&e->u, 0, sizeof(e->u));
                break;
            }
            if (shared_path &&
                e->u.path.member_len == 9 &&
                memcmp(e->u.path.member, "downgrade", 9) == 0) {
                if (e->u.path.args.count == 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    RsTypeKind aty = a0 ? a0->type : RS_TY_INFER;
                    int asid = a0 ? a0->struct_id : -1;
                    if (aty == RS_TY_PTR && asid >= 0 &&
                        (size_t)asid < ctx->mod->ptr_count) {
                        aty = ctx->mod->ptrs[asid].elem_type;
                        asid = ctx->mod->ptrs[asid].elem_struct_id;
                    }
                    int wtpl = rs_find_struct(ctx->mod, "Weak", 4);
                    if (wtpl < 0 || ctx->mod->structs[wtpl].type_param_count != 1) {
                        wtpl = -1;
                        for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                            const RsStructDef *ws = &ctx->mod->structs[si];
                            if (ws->type_param_count != 1) continue;
                            const char *base = ws->name;
                            size_t bl = ws->name_len;
                            if (bl > 5 && memcmp(base, "_rs_m", 5) == 0) {
                                for (size_t zi = 5; zi + 1 < bl; zi++)
                                    if (base[zi] == '_' && base[zi + 1] == '_') {
                                        base = base + zi + 2;
                                        bl = bl - zi - 2;
                                        break;
                                    }
                            }
                            size_t e2 = bl;
                            for (size_t zi = 0; zi + 1 < bl; zi++)
                                if (base[zi] == '_' && base[zi + 1] == '_') {
                                    e2 = zi; break;
                                }
                            if (e2 == 4 && memcmp(base, "Weak", 4) == 0) {
                                wtpl = (int)si;
                                break;
                            }
                        }
                    }
                    if (wtpl >= 0 && aty == RS_TY_STRUCT && asid >= 0 &&
                        (size_t)asid < ctx->mod->struct_count) {
                        int wsid = rs_instantiate_generic_struct(
                            ctx->mod, wtpl, aty, asid, e->span);
                        if (wsid >= 0) {
                            e->type = RS_TY_STRUCT;
                            e->struct_id = wsid;
                            break;
                        }
                    }
                }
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
                  memcmp(e->u.path.member, "as_mut_ptr", 10) == 0))) {
                RsTypeKind ity = RS_TY_U8;
                int isid = -1;
                if (e->u.path.args.count >= 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    if (a0 && a0->type == RS_TY_PTR && a0->struct_id >= 0 &&
                        (size_t)a0->struct_id < ctx->mod->ptr_count) {
                        ity = ctx->mod->ptrs[a0->struct_id].elem_type;
                        isid = ctx->mod->ptrs[a0->struct_id].elem_struct_id;
                    } else if (a0 && !rs_type_is_unresolved(a0->type)) {
                        ity = a0->type;
                        isid = a0->struct_id;
                    }
                }
                bool is_mut = e->u.path.member_len == 10;
                int pid = rs_intern_ptr(ctx->mod, ity, isid, is_mut);
                e->type = RS_TY_PTR;
                e->struct_id = pid;
                e->elem_type = ity;
                e->elem_struct_id = isid;
                break;
            }
            if (shared_path && e->u.path.member_len == 8 &&
                memcmp(e->u.path.member, "from_raw", 8) == 0) {
                RsTypeKind ity = RS_TY_U8;
                int isid = -1;
                if (e->u.path.args.count >= 1) {
                    const RsExpr *a0 = e->u.path.args.items[0];
                    if (a0 && a0->type == RS_TY_PTR && a0->struct_id >= 0 &&
                        (size_t)a0->struct_id < ctx->mod->ptr_count) {
                        ity = ctx->mod->ptrs[a0->struct_id].elem_type;
                        isid = ctx->mod->ptrs[a0->struct_id].elem_struct_id;
                    }
                }
                if (!rs_type_is_unresolved(ity)) {
                    e->type = ity;
                    e->struct_id = isid;
                } else {
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, false);
                }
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
                check_expr(ctx, arg);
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
                check_expr(ctx, arg);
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
                        bool vec_ctor =
                            (ctl == 3 && memcmp(ctn, "Vec", 3) == 0) ||
                            (ctl == 8 && memcmp(ctn, "VecDeque", 8) == 0);
                        if (vec_ctor &&
                            ((pcml == 3 && memcmp(pcm, "new", 3) == 0) ||
                             (pcml == 13 && memcmp(pcm, "with_capacity", 13) == 0) ||
                             (pcml == 4 && memcmp(pcm, "from", 4) == 0) ||
                             (pcml == 9 && memcmp(pcm, "from_iter", 9) == 0) ||
                             (pcml == 9 && memcmp(pcm, "from_elem", 9) == 0))) {
                            for (size_t ai = 0; ai < e->u.path.args.count; ai++)
                                check_expr(ctx, e->u.path.args.items[ai]);
                            e->type = RS_TY_STRUCT;
                            e->struct_id = csid;
                            break;
                        }
                        RsSpan sp = e->span;
                        RsExpr *from_arg9 = (ctl == 6 && memcmp(ctn, "String", 6) == 0 &&
                                             pcml == 4 && e->u.path.args.count == 1)
                            ? e->u.path.args.items[0] : NULL;
                        const char *nm = ctx->mod->structs[csid].name;
                        size_t nml = ctx->mod->structs[csid].name_len;
                        e->kind = RS_EXPR_STRUCT_LIT;
                        memset(&e->u.struct_lit, 0, sizeof(e->u.struct_lit));
                        e->u.struct_lit.name = nm;
                        e->u.struct_lit.name_len = nml;
                        e->u.struct_lit.struct_id = csid;
                        e->u.struct_lit.field_count = 0;
                        if (from_arg9) {
                            /* String::from(arg): keep the argument as
                             * the handle field instead of discarding
                             * it into an empty String. */
                            RsExpr *arg9 = from_arg9;
                            RsFieldInit *fi9 = (RsFieldInit *)rs_alloc(
                                &ctx->mod->arena, sizeof(RsFieldInit));
                            memset(fi9, 0, sizeof(*fi9));
                            fi9->name = "handle";
                            fi9->name_len = 6;
                            fi9->value = arg9;
                            fi9->span = sp;
                            fi9->index = 0;
                            e->u.struct_lit.fields = fi9;
                            e->u.struct_lit.field_count = 1;
                        }
                        e->type = RS_TY_STRUCT;
                        e->struct_id = csid;
                        e->span = sp;
                        break;
                    }
                }
            }
            if (e->u.path.is_call && e->u.path.args.count >= 1) {
                static const char *const containers[] = {
                    "Vec", "VecDeque", "String", "HashMap", "BTreeMap"
                };
                bool container_call = false;
                for (size_t ci = 0;
                     ci < sizeof(containers) / sizeof(containers[0]); ci++) {
                    size_t cl = strlen(containers[ci]);
                    if ((e->u.path.type_len == cl &&
                         memcmp(e->u.path.type_name, containers[ci], cl) == 0) ||
                        (e->u.path.type_len > cl + 2 &&
                         memcmp(e->u.path.type_name, containers[ci], cl) == 0 &&
                         e->u.path.type_name[cl] == '_' &&
                         e->u.path.type_name[cl + 1] == '_')) {
                        container_call = true;
                        break;
                    }
                }
                if (container_call) {
                    const char *pm = e->u.path.member;
                    size_t pml = e->u.path.member_len;
                    static const char *const cmethods[] = {
                        "extend_from_slice", "extend", "append", "push",
                        "push_back", "push_front", "push_str", "clear",
                        "truncate", "resize", "insert", "remove",
                        "swap_remove", "reverse", "retain", "retain_mut",
                        "reserve", "as_slice", "as_mut_slice", "as_bytes",
                        "as_str", "to_vec", "clone", "iter", "iter_mut",
                        "into_iter", "pop", "pop_back", "pop_front", "first",
                        "last", "get", "get_mut", "contains", "join",
                        "capacity", "is_empty", "len", "drain", "split_off",
                        "starts_with", "ends_with", "sort", "sort_unstable"
                    };
                    bool known_method = false;
                    for (size_t mi = 0;
                         mi < sizeof(cmethods) / sizeof(cmethods[0]); mi++) {
                        size_t ml = strlen(cmethods[mi]);
                        if (ml == pml && memcmp(pm, cmethods[mi], ml) == 0) {
                            known_method = true;
                            break;
                        }
                    }
                    if (!known_method) container_call = false;
                }
                if (container_call) {
                    const char *pm = e->u.path.member;
                    size_t pml = e->u.path.member_len;
                    RsExpr *precv = e->u.path.args.items[0];
                    RsExprList pargs = {0};
                    for (size_t ai = 1; ai < e->u.path.args.count; ai++)
                        rs_expr_list_push(&ctx->mod->arena, &pargs,
                                          e->u.path.args.items[ai]);
                    e->kind = RS_EXPR_METHOD_CALL;
                    memset(&e->u.method_call, 0, sizeof(e->u.method_call));
                    e->u.method_call.receiver = precv;
                    e->u.method_call.name = pm;
                    e->u.method_call.name_len = pml;
                    e->u.method_call.args = pargs;
                    e->u.method_call.recv_struct_id = -1;
                    e->callee = NULL;
                    check_expr(ctx, e);
                    break;
                }
            }
            if (box_path &&
                e->u.path.member_len == 8 && memcmp(e->u.path.member, "from_raw", 8) == 0 &&
                e->u.path.args.count == 1) {
                RsExpr *arg = e->u.path.args.items[0];
                check_expr(ctx, arg);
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
            if (e->u.path.is_call && e->u.path.args.count == 1 &&
                rs_parse_type_name(e->u.path.type_name, e->u.path.type_len) != RS_TY_INFER) {
                RsTypeKind pty0 = rs_parse_type_name(e->u.path.type_name,
                                                     e->u.path.type_len);
                const char *pm0 = e->u.path.member;
                size_t pml0 = e->u.path.member_len;
                bool from_bytes0 = pml0 >= 11 && memcmp(pm0, "from_", 5) == 0 &&
                    memcmp(pm0 + pml0 - 6, "_bytes", 6) == 0;
                if (pty0 >= RS_TY_BOOL && pty0 <= RS_TY_F64 && from_bytes0) {
                    check_expr(ctx, e->u.path.args.items[0]);
                    e->type = pty0;
                    e->struct_id = -1;
                    e->callee = NULL;
                    break;
                }
            }
            if (e->u.path.is_call && e->u.path.args.count >= 1 &&
                rs_parse_type_name(e->u.path.type_name, e->u.path.type_len) != RS_TY_INFER &&
                !(e->u.path.member_len == 4 &&
                  memcmp(e->u.path.member, "from", 4) == 0) &&
                !(e->u.path.member_len == 8 &&
                  memcmp(e->u.path.member, "try_from", 8) == 0)) {
                const char *pm = e->u.path.member;
                size_t pml = e->u.path.member_len;
                RsExpr *precv = e->u.path.args.items[0];
                RsExprList pargs = {0};
                for (size_t ai = 1; ai < e->u.path.args.count; ai++)
                    rs_expr_list_push(&ctx->mod->arena, &pargs,
                                      e->u.path.args.items[ai]);
                e->kind = RS_EXPR_METHOD_CALL;
                memset(&e->u.method_call, 0, sizeof(e->u.method_call));
                e->u.method_call.receiver = precv;
                e->u.method_call.name = pm;
                e->u.method_call.name_len = pml;
                e->u.method_call.args = pargs;
                e->u.method_call.recv_struct_id = -1;
                e->callee = NULL;
                check_expr(ctx, e);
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
            const RsFn *fn = NULL;
            if (e->qual_trait_name &&
                !rs_type_is_unresolved(e->qual_self_type)) {
                const char *sn2 = NULL;
                size_t snl2 = 0;
                if (e->qual_self_type == RS_TY_STRUCT && e->qual_self_sid >= 0 &&
                    (size_t)e->qual_self_sid < ctx->mod->struct_count) {
                    sn2 = ctx->mod->structs[e->qual_self_sid].name;
                    snl2 = ctx->mod->structs[e->qual_self_sid].name_len;
                } else if (e->qual_self_type == RS_TY_ENUM &&
                           e->qual_self_sid >= 0 &&
                           (size_t)e->qual_self_sid < ctx->mod->enum_count) {
                    sn2 = ctx->mod->enums[e->qual_self_sid].name;
                    snl2 = ctx->mod->enums[e->qual_self_sid].name_len;
                } else if (e->qual_self_type >= RS_TY_BOOL &&
                           e->qual_self_type <= RS_TY_F64) {
                    sn2 = rs_type_name(e->qual_self_type);
                    snl2 = strlen(sn2);
                }
                if (sn2) {
                    const char *tn3 = sn2;
                    size_t tnl3 = snl2;
                    char abuf[256];
                    if (e->qual_assoc_name &&
                        !(e->qual_assoc_len == e->u.path.member_len &&
                          memcmp(e->qual_assoc_name, e->u.path.member,
                                 e->qual_assoc_len) == 0)) {
                        RsTypeKind aty2;
                        int asid2;
                        if (rs_lookup_impl_assoc_type_trait(
                                sn2, snl2, e->qual_trait_name, e->qual_trait_len,
                                e->qual_assoc_name, e->qual_assoc_len,
                                &aty2, &asid2)) {
                            if (aty2 == RS_TY_STRUCT && asid2 >= 0 &&
                                (size_t)asid2 < ctx->mod->struct_count) {
                                tn3 = ctx->mod->structs[asid2].name;
                                tnl3 = ctx->mod->structs[asid2].name_len;
                            } else if (aty2 == RS_TY_ENUM && asid2 >= 0 &&
                                       (size_t)asid2 < ctx->mod->enum_count) {
                                tn3 = ctx->mod->enums[asid2].name;
                                tnl3 = ctx->mod->enums[asid2].name_len;
                            } else if (aty2 >= RS_TY_BOOL && aty2 <= RS_TY_F64) {
                                tn3 = rs_type_name(aty2);
                                tnl3 = strlen(tn3);
                            }
                        }
                    }
                    if (tn3 == sn2 || tn3) {
                        size_t ql3 = tnl3;
                        if (ql3 + 2 + mlen < sizeof(abuf)) {
                            memcpy(abuf, tn3, ql3);
                            abuf[ql3] = '_';
                            abuf[ql3 + 1] = '_';
                            memcpy(abuf + ql3 + 2, e->u.path.member, mlen);
                            fn = find_fn_incl_generic(ctx->mod, abuf,
                                                       ql3 + 2 + mlen);
                        }
                    }
                }
            }
            if (!fn)
                fn = e->explicit_type_count > 0
                         ? find_fn_incl_generic(ctx->mod, mangled, flen)
                         : find_fn(ctx->mod, mangled, flen);
            if (fn && fn->type_param_count > 0 && e->explicit_type_count > 0) {
                RsTypeKind gt5[8];
                int gs5[8];
                RsTypeKind ge5[8];
                int ges5[8];
                size_t ga5[8];
                for (size_t ti5 = 0; ti5 < 8; ti5++) {
                    gt5[ti5] = ti5 < e->explicit_type_count
                                   ? e->explicit_types[ti5] : RS_TY_INFER;
                    gs5[ti5] = ti5 < e->explicit_type_count
                                   ? e->explicit_sids[ti5] : -1;
                    ge5[ti5] = RS_TY_INFER;
                    ges5[ti5] = -1;
                    ga5[ti5] = 0;
                }
                size_t mlen5 = 0;
                const char *mname5 = rs_mono_instantiate_fn(
                    ctx->mod, fn->module_id, (int)(fn - ctx->mod->fns),
                    gt5, gs5, ge5, ges5, ga5, &mlen5);
                const RsFn *ifn5 = mname5 ? find_fn(ctx->mod, mname5, mlen5) : NULL;
                if (ifn5) fn = ifn5;
            }
            if (!fn) {
                RsTypeKind aat[8];
                int aas[8];
                size_t aac = e->u.path.args.count < 8
                                 ? e->u.path.args.count : 8;
                for (size_t ai = 0; ai < aac; ai++) {
                    aat[ai] = e->u.path.args.items[ai]->type;
                    aas[ai] = e->u.path.args.items[ai]->struct_id;
                }
                int prepared_fn = -1;
                size_t pfn_before = ctx->mod->fn_count;
                if (rs_prepare_assoc_generic_call(
                        ctx->mod, e->u.path.type_name, e->u.path.type_len,
                        e->u.path.member, e->u.path.member_len,
                        aat, aas, aac, &prepared_fn)) {
                    if (ctx->mod->fn_count > pfn_before)
                        rs_mono_functions_from(ctx->mod, pfn_before);
                    fn = find_fn(ctx->mod, mangled, flen);
                    if (!fn && prepared_fn >= 0 &&
                        (size_t)prepared_fn < ctx->mod->fn_count)
                        fn = &ctx->mod->fns[prepared_fn];
                }
            }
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
                const RsFn *best = NULL;
                int best_score = -1;
                for (int pass = 0; pass < 2 && !fn; pass++) {
                    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                        const RsFn *cf = &ctx->mod->fns[fi];
                        if (cf->type_param_count > 0) continue;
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
                        int score = fn_name_token_score(
                            ctx->fn ? ctx->fn->name : NULL,
                            ctx->fn ? ctx->fn->name_len : 0,
                            cf->name, cf->name_len);
                        if (score > best_score) {
                            best_score = score;
                            best = cf;
                        }
                        if (e->u.path.args.count == 0 ||
                            assoc_candidate_arg0_matches(ctx->mod, cf,
                                                         e->u.path.args.items[0])) {
                            fn = cf;
                            break;
                        }
                    }
                }
                if (!fn) fn = best ? best : fallback;
            }
            if (fn) {
                for (size_t i = 0; i < e->u.path.args.count &&
                                   i < fn->param_count; i++) {
                    RsExpr *arg = e->u.path.args.items[i];
                    const RsParam *pm = &fn->params[i];
                    if (arg && arg->kind == RS_EXPR_PATH &&
                        !arg->u.path.is_call && arg->u.path.member_len == 4 &&
                        memcmp(arg->u.path.member, "None", 4) == 0 &&
                        pm->type == RS_TY_ENUM && pm->struct_id >= 0 &&
                        (size_t)pm->struct_id < ctx->mod->enum_count) {
                        const RsEnumDef *ped = &ctx->mod->enums[pm->struct_id];
                        if (rs_find_enum_variant(ped, "None", 4) >= 0) {
                            arg->u.path.type_name = ped->name;
                            arg->u.path.type_len = ped->name_len;
                            arg->type = RS_TY_ENUM;
                            arg->struct_id = pm->struct_id;
                        }
                    }
                }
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
                RsTypeKind pty = rs_parse_type_name(e->u.path.type_name,
                                                    e->u.path.type_len);
                if (pty != RS_TY_INFER) {
                    const char *pmn = e->u.path.member;
                    size_t pml = e->u.path.member_len;
                    RsTypeKind rty = pty;
                    int rsid = -1;
                    if ((pml >= 3 && memcmp(pmn, "is_", 3) == 0) ||
                        (pml >= 4 && memcmp(pmn, "has_", 4) == 0)) {
                        rty = RS_TY_BOOL;
                    } else if (pml == 7 && memcmp(pmn, "to_bits", 7) == 0) {
                        rty = pty == RS_TY_F64 ? RS_TY_U64 : RS_TY_U32;
                    } else if (pml == 8 && memcmp(pmn, "classify", 8) == 0) {
                        int feid = rs_find_enum(ctx->mod, "FpCategory", 10);
                        if (feid < 0) {
                            for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                                const RsEnumDef *fed = &ctx->mod->enums[ei];
                                if (fed->name_len >= 10 &&
                                    memcmp(fed->name + fed->name_len - 10,
                                           "FpCategory", 10) == 0) {
                                    feid = (int)ei;
                                    break;
                                }
                            }
                        }
                        if (feid >= 0) {
                            rty = RS_TY_ENUM;
                            rsid = feid;
                        }
                    } else if (pml >= 5 && memcmp(pmn, "from_", 5) == 0 &&
                               pty >= RS_TY_I8 && pty <= RS_TY_F64) {
                        rty = RS_TY_ENUM;
                        rsid = find_or_intern_option_enum(ctx->mod, pty, -1);
                    }
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    e->type = rty;
                    e->struct_id = rsid;
                    e->callee = NULL;
                    break;
                }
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
                    /* Command::new is intercepted in lowering (process spawn). */
                    if (e->u.path.type_len >= 7 &&

                        memcmp(e->u.path.type_name + e->u.path.type_len - 7,
                               "Command", 7) == 0 &&
                        (e->u.path.type_len == 7 ||
                         e->u.path.type_name[e->u.path.type_len - 8] == ':') &&

                        e->u.path.member_len == 3 &&

                        memcmp(e->u.path.member, "new", 3) == 0) {

                        int csid9 = rs_find_struct(ctx->mod, "Command", 7);

                        for (size_t ai9 = 0; ai9 < e->u.path.args.count; ai9++)

                            check_expr(ctx, e->u.path.args.items[ai9]);

                        if (csid9 >= 0) {

                            e->type = RS_TY_STRUCT;

                            e->struct_id = csid9;

                        }

                        break;

                    }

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
                if (e->u.path.type_len == 19 &&
                    memcmp(e->u.path.type_name, "__cf_qualified_type", 19) == 0) {
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    RsExprList qargs = e->u.path.args;
                    RsSpan sp = e->span;
                    for (size_t qi = 0; qi < qargs.count; qi++)
                        check_expr(ctx, qargs.items[qi]);
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                    e->span = sp;
                    break;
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
            if (e->u.path.args.count == fn->param_count &&
                e->u.path.args.count > 0) {
                RsTypeKind cats[8];
                int csids[8];
                size_t cac = e->u.path.args.count < 8
                                 ? e->u.path.args.count : 8;
                bool compatible = true;
                for (size_t ai = 0; ai < cac; ai++) {
                    cats[ai] = e->u.path.args.items[ai]->type;
                    csids[ai] = e->u.path.args.items[ai]->struct_id;
                    if (!call_param_matches(&fn->params[ai], cats[ai], csids[ai])) {
                        compatible = false;
                        break;
                    }
                }
                if (!compatible) {
                    const RsFn *alt = find_overloaded_assoc_fn(
                        ctx->mod, e->u.path.type_name, e->u.path.type_len,
                        e->u.path.member, e->u.path.member_len,
                        cats, csids, cac, fn);
                    if (alt) fn = alt;
                }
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
            if (fn->generic_impl_body)
                fn = specialize_shared_fn(ctx, fn, NULL, &e->u.path.args, e);
            else
                refine_callee_params_from_args(ctx->mod, fn, &e->u.path.args);
            e->callee = fn;
            mark_closure_capture_addrs(ctx, fn);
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
                RsConstDef *cd = &ctx->mod->consts[cid];
                check_const_once(ctx->mod, cd);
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
                    e->u.float_lit.val = rs_float_const_value(mn, ml, pty);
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
                else if (tl == 4 && !memcmp(tn, "u128", 4)) { pty = RS_TY_U128; val = is_max ? -1 : 0; }
                else if (tl == 4 && !memcmp(tn, "i128", 4)) { pty = RS_TY_I128; val = is_max ? INT64_MAX : INT64_MIN; }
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
                if (e->u.path.type_len == 19 &&
                    memcmp(e->u.path.type_name, "__cf_qualified_type", 19) == 0) {
                    RS_SHIM(RS_SHIM_CHECK_ASSOCIATED_FN_FALLBACK, e->span);
                    RsSpan sp = e->span;
                    e->kind = RS_EXPR_DEFAULT;
                    memset(&e->u, 0, sizeof(e->u));
                    e->type = RS_TY_UNKNOWN;
                    e->struct_id = -1;
                    e->span = sp;
                    break;
                }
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
            if (e->explicit_type_count > 0 &&
                ctx->mod->enums[eid].type_param_count > 0 &&
                !ctx->mod->enums[eid].is_instance) {
                RsTypeKind ga9[8];
                int gs9[8];
                size_t gn9 = ctx->mod->enums[eid].type_param_count;
                if (gn9 > 8) gn9 = 8;
                for (size_t k9 = 0; k9 < gn9; k9++) {
                    ga9[k9] = k9 < e->explicit_type_count
                                  ? e->explicit_types[k9] : RS_TY_INFER;
                    gs9[k9] = k9 < e->explicit_type_count
                                  ? e->explicit_sids[k9] : -1;
                }
                int inst9 = rs_intern_generic_enum_n(ctx->mod, eid, ga9, gs9, gn9, e->span);
                if (inst9 >= 0 && (size_t)inst9 < ctx->mod->enum_count &&
                    ctx->mod->enums[inst9].is_instance) {
                    e->u.path.type_name = ctx->mod->enums[inst9].name;
                    e->u.path.type_len = ctx->mod->enums[inst9].name_len;
                    eid = inst9;
                }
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
            s_arm_sym_base = saved;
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
                                        int fid = find_pattern_field(
                                            ctx->mod, ev->payload_struct_id,
                                            pf->name, pf->name_len);
                                        if (fid < 0)
                                            cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                                                   "variant '%.*s' has no field '%.*s'",
                                                                   (int)pat->lo->u.path.member_len,
                                                                   pat->lo->u.path.member,
                                                                   (int)pf->name_len, pf->name);
                                        pf->index = (unsigned)fid;
                                        const RsStructField *sf = &psd->fields[fid];
                                        check_field_pattern(ctx, sf, pf->value, subject_mut);
                                    }
                                } else if (pat->lo->u.path.is_call) {
                                    for (size_t ai = 0; ai < pat->lo->u.path.args.count &&
                                                         ai < psd->field_count; ai++) {
                                        RsExpr *el = pat->lo->u.path.args.items[ai];
                                        const RsStructField *sf = &psd->fields[ai];
                                        check_field_pattern(ctx, sf, el, subject_mut);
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
                            int fid = find_pattern_field(ctx->mod, psid, pf->name, pf->name_len);
                            if (fid < 0)
                                cf_micro_diag_error_at(pf->span.line, pf->span.col,
                                                       "struct '%.*s' has no field '%.*s'",
                                                       (int)psd->name_len, psd->name,
                                                       (int)pf->name_len, pf->name);
                            pf->index = (unsigned)fid;
                            const RsStructField *sf = &psd->fields[fid];
                            check_field_pattern(ctx, sf, pf->value, subject_mut);
                        }
                    } else if (pat->lo && pat->lo->kind == RS_EXPR_VAR) {
                        int ccid = rs_find_const(ctx->mod, pat->lo->u.var.name,
                                                 pat->lo->u.var.len);
                        if (ccid >= 0 && !find_sym(ctx, pat->lo->u.var.name,
                                                   pat->lo->u.var.len)) {
                            RsConstDef *cd = &ctx->mod->consts[ccid];
                            check_const_once(ctx->mod, cd);
                            pat->lo->constant = (unsigned)ccid + 1;
                            pat->lo->type = cd->type;
                            pat->lo->struct_id = cd->struct_id;
                            pat->lo->elem_type = cd->elem_type;
                            pat->lo->elem_struct_id = cd->elem_struct_id;
                            pat->lo->array_len = cd->array_len;
                            pat->lo->array_inner_len = cd->array_inner_len;
                        } else if (!(pat->lo->u.var.len == 1 &&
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
            s_arm_sym_base = (size_t)-1;
            if (arm->guard) check_expr(ctx, arm->guard);
            check_expr(ctx, arm->body);
            ctx->sym_count = saved;
            if ((res_ty == RS_TY_INFER && arm->body->type != RS_TY_VOID) ||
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
                    const RsExpr *plo = pat->lo;
                    while (plo && (plo->kind == RS_EXPR_BORROW ||
                                   plo->kind == RS_EXPR_AT_PATTERN))
                        plo = plo->kind == RS_EXPR_BORROW
                                  ? plo->u.borrow.expr
                                  : plo->u.at_pattern.subpat;
                    if (plo && plo->kind == RS_EXPR_VAR &&
                        rs_find_enum_variant(ed, plo->u.var.name, plo->u.var.len) >= 0)
                        covered[rs_find_enum_variant(ed, plo->u.var.name, plo->u.var.len)] = true;
                    else if (plo && plo->kind == RS_EXPR_PATH) {
                        int vid = rs_find_enum_variant(ed, plo->u.path.member,
                                                       plo->u.path.member_len);
                        if (vid >= 0 && vid < 64) covered[vid] = true;
                        else if (plo->u.path.type_len > 0 &&
                                 !(plo->u.path.type_len == ed->name_len &&
                                   memcmp(plo->u.path.type_name, ed->name,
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
        e->type = res_ty == RS_TY_INFER ? RS_TY_UNKNOWN : res_ty;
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
        if (mrecv && !e->callee && mrecv->kind == RS_EXPR_VAR &&
            mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            (!ctx->mod->structs[mrecv->struct_id].is_instance &&
             ctx->mod->structs[mrecv->struct_id].type_param_count > 0) &&
            ctx->deferred_count < 32) {
            bool seen9 = false;
            for (unsigned di9 = 0; di9 < ctx->deferred_count; di9++)
                if (ctx->deferred[di9].e == e) seen9 = true;
            if (!seen9) {
                ctx->deferred[ctx->deferred_count].e = e;
                ctx->deferred[ctx->deferred_count].sid = mrecv->struct_id;
                ctx->deferred_count++;
            }
        }
        /* Exact-receiver trait impls on reference targets
         * (`impl Trait for &Foo`): registered under a synthetic
         * __cf_ref<depth>_<base> name; they win over autoderef
         * inherent methods on the pointee. */
        if (mrecv && !e->callee &&
            (mrecv->type == RS_TY_PTR || mrecv->type == RS_TY_SLICE ||
             e->u.method_call.receiver->type == RS_TY_PTR ||
             (mrecv->kind == RS_EXPR_VAR &&
              mrecv->binding < ctx->sym_count &&
              ctx->syms[mrecv->binding].is_ref))) {

            /* In mono copies the receiver may already be autoderefed
             * to the pointee value (ref params); walk from the
             * original receiver expr in that case. */
            const RsExpr *base9 = mrecv;
            if (mrecv->type != RS_TY_PTR && mrecv->type != RS_TY_SLICE)
                base9 = e->u.method_call.receiver;

            RsTypeKind bk = base9->type;

            int bsid = base9->struct_id;

            unsigned rdepth = 0;

            if (base9 == e->u.method_call.receiver &&
                base9->type != RS_TY_PTR && base9->type != RS_TY_SLICE)
                rdepth = 1;

            while (bk == RS_TY_PTR && bsid >= 0 &&

                   (size_t)bsid < ctx->mod->ptr_count && rdepth < 16) {

                const RsPtrDef *pd9 = &ctx->mod->ptrs[bsid];

                if (pd9->is_fn) break;

                rdepth++;

                bk = pd9->elem_type;

                bsid = pd9->elem_struct_id;

            }

            const char *bn9 = NULL;

            size_t bnl9 = 0;

            if (rdepth > 0 && bk == RS_TY_STRUCT && bsid >= 0 &&

                (size_t)bsid < ctx->mod->struct_count) {

                bn9 = ctx->mod->structs[bsid].name;

                bnl9 = ctx->mod->structs[bsid].name_len;

            } else if (rdepth > 0 && bk == RS_TY_ENUM && bsid >= 0 &&

                       (size_t)bsid < ctx->mod->enum_count) {

                bn9 = ctx->mod->enums[bsid].name;

                bnl9 = ctx->mod->enums[bsid].name_len;

            } else if (bk == RS_TY_SLICE && bsid >= 0 &&
                       (size_t)bsid < ctx->mod->slice_count) {
                /* Bare &[T] receiver: depth-1 ref target. */
                const RsSliceDef *sld9 = &ctx->mod->slices[bsid];
                const char *en9 = rs_type_name(sld9->elem_type);
                char *bn9buf = (char *)rs_alloc(&ctx->mod->arena, strlen(en9) + 3);

                bn9buf[0] = '[';
                memcpy(bn9buf + 1, en9, strlen(en9));
                bn9buf[strlen(en9) + 1] = ']';
                bn9buf[strlen(en9) + 2] = '\0';
                bn9 = bn9buf;
                bnl9 = strlen(bn9buf);
                rdepth = 1;
            } else if (rdepth > 0 && bk >= RS_TY_BOOL && bk <= RS_TY_F64) {

                bn9 = rs_type_name(bk);

                bnl9 = strlen(bn9);

            }

            if (bn9 && bnl9 + 24 + e->u.method_call.name_len < 1000) {

                char sm9[1024];

                int sn9 = snprintf(sm9, sizeof(sm9), "__cf_ref%u_%.*s__%.*s",

                                 rdepth, (int)bnl9, bn9,

                                 (int)e->u.method_call.name_len,

                                 e->u.method_call.name);

                const RsFn *sfn = sn9 > 0 ? find_fn(ctx->mod, sm9, (size_t)sn9) : NULL;

                if (sfn && sfn->param_count == e->u.method_call.args.count + 1) {

                    e->callee = sfn;

                    e->u.method_call.recv_is_ref = sfn->params[0].is_ref;

                    e->u.method_call.recv_struct_id = -1;

                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++) {

                        const RsParam *pp = &sfn->params[ai + 1];

                        contextualize_expr(ctx->mod, e->u.method_call.args.items[ai],

                                           pp->type, pp->struct_id);

                        check_expr(ctx, e->u.method_call.args.items[ai]);

                    }

                    e->type = sfn->ret_type;

                    e->struct_id = sfn->ret_struct_id;

                    break;

                }

            }

        }

        /* std::env::Args / process::Command / ExitStatus / io::Stdout
         * method typing (lowering intercepts these by receiver type). */
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&

            (size_t)mrecv->struct_id < ctx->mod->struct_count && !e->callee) {

            const RsStructDef *rsd9 = &ctx->mod->structs[mrecv->struct_id];

            bool is_args9 = rsd9->name_len == 4 && memcmp(rsd9->name, "Args", 4) == 0;

            bool is_cmd9 = rsd9->name_len == 7 && memcmp(rsd9->name, "Command", 7) == 0;

            bool is_exit9 = rsd9->name_len == 10 && memcmp(rsd9->name, "ExitStatus", 10) == 0;

            bool is_out9 = (rsd9->name_len == 6 && memcmp(rsd9->name, "Stdout", 6) == 0) ||

                         (rsd9->name_len == 6 && memcmp(rsd9->name, "Stderr", 6) == 0);

            if (is_args9 || is_cmd9 || is_exit9 || is_out9) {

                const char *mn9 = e->u.method_call.name;

                size_t ml9 = e->u.method_call.name_len;

                int err_pid9 = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);

                if (is_args9 && ml9 == 4 && memcmp(mn9, "next", 4) == 0) {
                    e->u.method_call.recv_is_ref = true;


                    int str_sid9 = rs_find_struct(ctx->mod, "String", 6);

                    e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_STRUCT,

                                                             str_sid9);

                    e->type = RS_TY_ENUM;

                } else if (is_args9 && ml9 == 7 && memcmp(mn9, "collect", 7) == 0) {

                    int str_sid9 = rs_find_struct(ctx->mod, "String", 6);

                    int vec_sid9 = rs_find_struct(ctx->mod, "Vec", 3);

                    int inst9 = (vec_sid9 >= 0)

                        ? rs_intern_generic_struct1(ctx->mod, vec_sid9, RS_TY_STRUCT,

                                                  str_sid9, e->span)

                        : -1;

                    if (inst9 >= 0) {

                        e->type = RS_TY_STRUCT;

                        e->struct_id = inst9;

                    }
                } else if (is_args9 && (ml9 == 3 && memcmp(mn9, "len", 3) == 0 ||

                                          ml9 == 5 && memcmp(mn9, "count", 5) == 0)) {

                    e->u.method_call.recv_is_ref = true;

                    e->type = RS_TY_USIZE;

                    e->struct_id = -1;

                } else if (is_cmd9 && ml9 == 3 && memcmp(mn9, "arg", 3) == 0) {

                    e->type = RS_TY_STRUCT;

                    e->struct_id = mrecv->struct_id;

                } else if (is_cmd9 && ml9 == 6 && memcmp(mn9, "output", 6) == 0) {

                    int out_sid9 = rs_find_struct(ctx->mod, "Output", 6);

                    e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_STRUCT,

                                                                 out_sid9, RS_TY_PTR,

                                                                 err_pid9);

                    e->type = RS_TY_ENUM;

                } else if (is_cmd9 && ml9 == 6 && memcmp(mn9, "status", 6) == 0) {

                    int ex_sid9 = rs_find_struct(ctx->mod, "ExitStatus", 10);

                    e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_STRUCT,

                                                             ex_sid9, RS_TY_PTR,

                                                                 err_pid9);

                    e->type = RS_TY_ENUM;

                } else if (is_exit9 && ml9 == 7 && memcmp(mn9, "success", 7) == 0) {

                    e->type = RS_TY_BOOL;

                    e->struct_id = -1;

                } else if (is_exit9 && ml9 == 4 && memcmp(mn9, "code", 4) == 0) {

                    e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_I32, -1);

                    e->type = RS_TY_ENUM;


                } else if (is_out9 && (ml9 == 5 && memcmp(mn9, "write", 5) == 0 ||

                                        ml9 == 9 && memcmp(mn9, "write_all", 9) == 0)) {

                    e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_USIZE,

                                                                 -1, RS_TY_PTR,

                                                                 err_pid9);

                    e->type = RS_TY_ENUM;

                }

                if (e->type != RS_TY_INFER && e->type != RS_TY_UNKNOWN) break;

            }

        }

        if (!e->callee && mrecv && mrecv->type == RS_TY_STRUCT &&
            mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[mrecv->struct_id].is_instance &&
            ctx->mod->structs[mrecv->struct_id].template_arg_count >= 1 &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "into", 4) == 0 &&
            e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
            (size_t)e->struct_id < ctx->mod->struct_count) {
            const RsStructDef *tsd = &ctx->mod->structs[e->struct_id];
            if (tsd->name_len >= 10 &&
                memmem(tsd->name, tsd->name_len, "AnyElement", 10)) {
                const RsStructDef *ssd = &ctx->mod->structs[mrecv->struct_id];
                rs_instantiate_generic_impls_arg(ctx->mod, e->struct_id,
                                                 ssd->template_args[0],
                                                 ssd->template_arg_sids[0]);
                size_t tnl = tsd->name_len;
                for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                    const RsFn *ffn = &ctx->mod->fns[fi];
                    if (ffn->param_count != 1 || ffn->name_len != tnl + 6)
                        continue;
                    if (memcmp(ffn->name, tsd->name, tnl) != 0 ||
                        memcmp(ffn->name + tnl, "__from", 6) != 0)
                        continue;
                    if (ffn->params[0].type == mrecv->type &&
                        ffn->params[0].struct_id == mrecv->struct_id) {
                        e->callee = ffn;
                        break;
                    }
                }
            }
        }
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[mrecv->struct_id].is_instance &&
            ctx->fn && ctx->fn->module_id >= 0 &&
            rs_module_crate_active(ctx->fn->module_id))
            {
                size_t mfn_before = ctx->mod->fn_count;
                rs_activate_struct_instance_force(ctx->mod, mrecv->struct_id);
                if (ctx->mod->fn_count > mfn_before)
                    rs_mono_functions_from(ctx->mod, mfn_before);
            }
        if (mrecv && !e->callee && mrecv->type >= RS_TY_BOOL &&
            mrecv->type <= RS_TY_F64) {
            /* Primitive receivers resolve trait methods (including
             * blanket-impl defaults) by primitive type name. */
            const char *ptn = rs_type_name(mrecv->type);
            size_t ptl = strlen(ptn);
            size_t mnl = e->u.method_call.name_len;
            if (ptl + 2 + mnl < 1000) {
                char pm[1024];
                memcpy(pm, ptn, ptl);
                pm[ptl] = '_'; pm[ptl + 1] = '_';
                memcpy(pm + ptl + 2, e->u.method_call.name, mnl);
                const RsFn *pfn = find_fn(ctx->mod, pm, ptl + 2 + mnl);
                if (!pfn || pfn->param_count !=
                                 e->u.method_call.args.count + 1) {
                    /* No concrete copy yet: try trait-default blanket
                     * instantiation, then a blanket impl template
                     * (`impl<T> Trait<T> for T` style) specialized
                     * for this receiver. A pre-existing concrete fn
                     * is used as-is (the old else-branch nulled it). */
                    if (rs_instantiate_blanket_trait_default(
                            ctx->mod, ptn, ptl, e->u.method_call.name, mnl))
                        pfn = find_fn(ctx->mod, pm, ptl + 2 + mnl);
                    if (!pfn || pfn->param_count !=
                                    e->u.method_call.args.count + 1) {
                        const RsFn *tpl9 = find_generic_impl_method(
                            ctx->mod, ptn, ptl, e->u.method_call.name, mnl,
                            &e->u.method_call.args, false);
                        if (tpl9)
                            pfn = specialize_shared_fn(
                                ctx, tpl9, mrecv, &e->u.method_call.args, e);
                    }
                }
                if (pfn && (pfn->generic_impl_body ||
                            pfn->type_param_count > 0))
                    pfn = specialize_shared_fn(ctx, pfn, mrecv,
                                               &e->u.method_call.args, e);
                if (pfn && pfn->param_count == e->u.method_call.args.count + 1) {
                    e->callee = pfn;
                    e->u.method_call.recv_is_ref = pfn->params[0].is_ref;
                    e->u.method_call.recv_struct_id = -1;
                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++) {
                        const RsParam *pp = &pfn->params[ai + 1];
                        contextualize_expr(ctx->mod, e->u.method_call.args.items[ai],
                                           pp->type, pp->struct_id);
                        check_expr(ctx, e->u.method_call.args.items[ai]);
                    }
                    e->type = pfn->ret_type;
                    e->struct_id = pfn->ret_struct_id;
                    break;
                }
            }
        }
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 5 &&
              memcmp(e->u.method_call.name, "start", 5) == 0) ||
             (e->u.method_call.name_len == 3 &&
              memcmp(e->u.method_call.name, "end", 3) == 0))) {
            const RsStructDef *rsd = &ctx->mod->structs[mrecv->struct_id];
            if ((type_name_starts_with_ident(rsd->name, rsd->name_len, "Range") ||
                 type_name_starts_with_ident(rsd->name, rsd->name_len, "RangeInclusive")) &&
                rsd->template_arg_count >= 1) {
                RsTypeKind ety = rsd->template_args[0];
                int esid = rsd->template_arg_sids[0];
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, ety, esid, false);
                e->elem_type = ety;
                e->elem_struct_id = esid;
                e->u.method_call.recv_is_ref = true;
                break;
            }
        }
        if (mrecv && mrecv->type == RS_TY_ENUM && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->enum_count &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 9 &&
            memcmp(e->u.method_call.name, "transpose", 9) == 0) {
            const RsEnumDef *ted = &ctx->mod->enums[mrecv->struct_id];
            if (type_name_starts_with_ident(ted->name, ted->name_len, "Result") &&
                ted->template_arg_count >= 2) {
                RsTypeKind opt_t = ted->template_args[0];
                int opt_sid = ted->template_arg_sids[0];
                RsTypeKind err_t = ted->template_args[1];
                int err_sid = ted->template_arg_sids[1];
                if (opt_t == RS_TY_ENUM && opt_sid >= 0 &&
                    (size_t)opt_sid < ctx->mod->enum_count &&
                    type_name_starts_with_ident(ctx->mod->enums[opt_sid].name,
                                                ctx->mod->enums[opt_sid].name_len,
                                                "Option") &&
                    ctx->mod->enums[opt_sid].template_arg_count >= 1) {
                    RsTypeKind inner_t = ctx->mod->enums[opt_sid].template_args[0];
                    int inner_sid = ctx->mod->enums[opt_sid].template_arg_sids[0];
                    int res_sid = find_or_intern_result_enum(ctx->mod, inner_t,
                                                             inner_sid,
                                                             err_t, err_sid);
                    int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_ENUM,
                                                          res_sid);
                    if (oeid >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        break;
                    }
                }
            } else if (type_name_starts_with_ident(ted->name, ted->name_len, "Option") &&
                       ted->template_arg_count >= 1) {
                RsTypeKind res_t = ted->template_args[0];
                int res_sid = ted->template_arg_sids[0];
                if (res_t == RS_TY_ENUM && res_sid >= 0 &&
                    (size_t)res_sid < ctx->mod->enum_count &&
                    type_name_starts_with_ident(ctx->mod->enums[res_sid].name,
                                                ctx->mod->enums[res_sid].name_len,
                                                "Result") &&
                    ctx->mod->enums[res_sid].template_arg_count >= 2) {
                    RsTypeKind inner_t = ctx->mod->enums[res_sid].template_args[0];
                    int inner_sid = ctx->mod->enums[res_sid].template_arg_sids[0];
                    RsTypeKind err_t = ctx->mod->enums[res_sid].template_args[1];
                    int err_sid = ctx->mod->enums[res_sid].template_arg_sids[1];
                    int opt_sid = find_or_intern_option_enum(ctx->mod, inner_t,
                                                             inner_sid);
                    int oeid = find_or_intern_result_enum(ctx->mod, RS_TY_ENUM,
                                                          opt_sid, err_t, err_sid);
                    if (oeid >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        break;
                    }
                }
            }
        }
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 6 &&
              memcmp(e->u.method_call.name, "to_vec", 6) == 0) ||
             (e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "to_owned", 8) == 0))) {
            const RsStructDef *csd = &ctx->mod->structs[mrecv->struct_id];
            if (type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "SmallVec")) {
                e->type = mrecv->type;
                e->struct_id = mrecv->struct_id;
                e->elem_type = mrecv->elem_type;
                e->elem_struct_id = mrecv->elem_struct_id;
                break;
            }
        }
        if (e->u.method_call.name_len == 12 &&
            memcmp(e->u.method_call.name, "layout_style", 12) == 0 &&
            e->u.method_call.args.count == 0) {
            int lsid = -1;
            for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                const RsStructDef *sd = &ctx->mod->structs[si];
                if (type_name_starts_with_ident(sd->name, sd->name_len,
                                                "LayoutStyle")) {
                    lsid = (int)si;
                    break;
                }
            }
            if (lsid >= 0) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_STRUCT;
                e->struct_id = lsid;
                e->u.method_call.recv_struct_id = mrecv->struct_id;
                break;
            }
        }
        if ((mrecv && (e->u.method_call.name_len == 9 &&
                       (memcmp(e->u.method_call.name, "write_all", 9) == 0 ||
                        memcmp(e->u.method_call.name, "write_fmt", 9) == 0))) ||
            (mrecv && e->u.method_call.name_len == 5 &&
             memcmp(e->u.method_call.name, "flush", 5) == 0) ||
            (mrecv && e->u.method_call.name_len == 5 &&
             memcmp(e->u.method_call.name, "write", 5) == 0 &&
             (mrecv->type == RS_TY_PTR || rs_type_is_unresolved(mrecv->type) ||
              mrecv->type == RS_TY_INFER))) {
            for (size_t ai = 0; ai < e->u.method_call.args.count; ai++)
                check_expr(ctx, e->u.method_call.args.items[ai]);
            RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
            int ep = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
            e->type = RS_TY_ENUM;
            e->struct_id = find_or_intern_result_enum(ctx->mod, RS_TY_VOID, -1,
                                                      RS_TY_PTR, ep);
            break;
        }
        if (e->u.method_call.name_len == 15 &&
            memcmp(e->u.method_call.name, "__cf_lock_value", 15) == 0) {
            e->type = mrecv->type;
            e->struct_id = mrecv->struct_id;
            e->elem_type = mrecv->elem_type;
            e->elem_struct_id = mrecv->elem_struct_id;
            e->array_len = mrecv->array_len;
            e->u.method_call.recv_is_ref = false;
            break;
        }
        if (mrecv && mrecv->kind == RS_EXPR_METHOD_CALL &&
            mrecv->u.method_call.name_len == 15 &&
            memcmp(mrecv->u.method_call.name, "__cf_lock_value", 15) == 0) {
            const char *lmn = e->u.method_call.name;
            size_t lml = e->u.method_call.name_len;
            if ((lml == 6 && memcmp(lmn, "unwrap", 6) == 0) ||
                (lml == 6 && memcmp(lmn, "expect", 6) == 0) ||
                (lml == 9 && memcmp(lmn, "unwrap_or", 9) == 0) ||
                (lml == 14 && memcmp(lmn, "unwrap_or_else", 14) == 0) ||
                (lml == 17 && memcmp(lmn, "unwrap_or_default", 17) == 0)) {
                for (size_t ai = 0; ai < e->u.method_call.args.count; ai++)
                    check_expr(ctx, e->u.method_call.args.items[ai]);
                e->type = mrecv->type;
                e->struct_id = mrecv->struct_id;
                e->elem_type = mrecv->elem_type;
                e->elem_struct_id = mrecv->elem_struct_id;
                e->array_len = mrecv->array_len;
                e->u.method_call.recv_is_ref = false;
                break;
            }
        }
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *csd = &ctx->mod->structs[mrecv->struct_id];
            bool builtin_cursor =
                csd->is_instance && csd->template_sid >= 0 &&
                (size_t)csd->template_sid < ctx->mod->struct_count &&
                ctx->mod->structs[csd->template_sid].name_len == 6 &&
                memcmp(ctx->mod->structs[csd->template_sid].name, "Cursor", 6) == 0 &&
                csd->template_arg_count >= 1;
            if (builtin_cursor) {
                const char *cmn = e->u.method_call.name;
                size_t cml = e->u.method_call.name_len;
                RsTypeKind cty = csd->template_args[0];
                int csid = csd->template_arg_sids[0];
                if (cml == 7 && memcmp(cmn, "get_ref", 7) == 0 &&
                    e->u.method_call.args.count == 0) {
                    int pid = rs_intern_ptr(ctx->mod, cty, csid, false);
                    e->type = RS_TY_PTR;
                    e->struct_id = pid;
                    e->elem_type = cty;
                    e->elem_struct_id = csid;
                    break;
                }
                if (cml == 7 && memcmp(cmn, "get_mut", 7) == 0 &&
                    e->u.method_call.args.count == 0) {
                    int pid = rs_intern_ptr(ctx->mod, cty, csid, true);
                    e->type = RS_TY_PTR;
                    e->struct_id = pid;
                    e->elem_type = cty;
                    e->elem_struct_id = csid;
                    break;
                }
                if (cml == 10 && memcmp(cmn, "into_inner", 10) == 0 &&
                    e->u.method_call.args.count == 0) {
                    e->type = cty;
                    e->struct_id = csid;
                    break;
                }
                if (cml == 8 && memcmp(cmn, "position", 8) == 0 &&
                    e->u.method_call.args.count == 0) {
                    e->type = RS_TY_U64;
                    e->struct_id = -1;
                    break;
                }
                if (cml == 12 && memcmp(cmn, "set_position", 12) == 0 &&
                    e->u.method_call.args.count == 1) {
                    e->type = RS_TY_VOID;
                    e->struct_id = -1;
                    break;
                }
            }
        }
        if (e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "waker", 5) == 0 &&
            mrecv && ((mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
                       (size_t)mrecv->struct_id < ctx->mod->struct_count &&
                       type_name_starts_with_ident(
                           ctx->mod->structs[mrecv->struct_id].name,
                           ctx->mod->structs[mrecv->struct_id].name_len,
                           "Context")) ||
                      (mrecv->type == RS_TY_PTR && mrecv->struct_id >= 0 &&
                       (size_t)mrecv->struct_id < ctx->mod->ptr_count &&
                       ctx->mod->ptrs[mrecv->struct_id].elem_type == RS_TY_STRUCT &&
                       ctx->mod->ptrs[mrecv->struct_id].elem_struct_id >= 0 &&
                       (size_t)ctx->mod->ptrs[mrecv->struct_id].elem_struct_id <
                           ctx->mod->struct_count &&
                       type_name_starts_with_ident(
                           ctx->mod->structs[ctx->mod->ptrs[mrecv->struct_id].elem_struct_id].name,
                           ctx->mod->structs[ctx->mod->ptrs[mrecv->struct_id].elem_struct_id].name_len,
                           "Context")))) {
            int wsid = rs_find_struct(ctx->mod, "Waker", 5);
            if (wsid < 0)
                wsid = rs_intern_opaque_builtin_struct(ctx->mod, "Waker", 5, 0);
            e->u.method_call.recv_is_ref = true;
            e->type = RS_TY_STRUCT;
            e->struct_id = wsid;
            break;
        }
        if (e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 11 &&
              memcmp(e->u.method_call.name, "start_bound", 11) == 0) ||
             (e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "end_bound", 9) == 0))) {
            e->u.method_call.recv_is_ref = true;
            RsTypeKind bty = mrecv ? mrecv->type : RS_TY_INFER;
            int bsid = mrecv ? mrecv->struct_id : -1;
            if (bty == RS_TY_PTR && bsid >= 0 &&
                (size_t)bsid < ctx->mod->ptr_count) {
                bty = ctx->mod->ptrs[bsid].elem_type;
                bsid = ctx->mod->ptrs[bsid].elem_struct_id;
            }
            bool range_recv = rs_type_is_unresolved(bty) ||
                              bty == RS_TY_SLICE || bty == RS_TY_ARRAY;
            if (bty == RS_TY_STRUCT && bsid >= 0 &&
                (size_t)bsid < ctx->mod->struct_count) {
                const RsStructDef *rsd = &ctx->mod->structs[bsid];
                if (rsd->name_len >= 5 && memcmp(rsd->name, "Range", 5) == 0)
                    range_recv = true;
                if (rsd->iter_def > 0 &&
                    (size_t)(rsd->iter_def - 1) < ctx->mod->iter_count &&
                    ctx->mod->iters[rsd->iter_def - 1].kind == RS_ITER_RANGE)
                    range_recv = true;
            }
            if (range_recv) {
                int beid = rs_find_enum(ctx->mod, "Bound", 5);
                if (beid >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = beid;
                    break;
                }
            }
        }
        if (e->u.method_call.args.count <= 1 &&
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
            const char *dn = "DebugStruct";
            size_t dl = 11;
            if (e->u.method_call.name_len == 9 &&
                memcmp(e->u.method_call.name, "debug_map", 9) == 0) {
                dn = "DebugMap"; dl = 8;
            } else if (e->u.method_call.name_len == 10 &&
                       memcmp(e->u.method_call.name, "debug_list", 10) == 0) {
                dn = "DebugList"; dl = 9;
            } else if (e->u.method_call.name_len == 11 &&
                       memcmp(e->u.method_call.name, "debug_tuple", 11) == 0) {
                dn = "DebugTuple"; dl = 10;
            } else if (e->u.method_call.name_len == 9 &&
                       memcmp(e->u.method_call.name, "debug_set", 9) == 0) {
                dn = "DebugSet"; dl = 8;
            }
            int dsid = rs_find_struct(ctx->mod, dn, dl);
            if (dsid < 0)
                dsid = rs_intern_opaque_builtin_struct(ctx->mod, dn, dl, 0);
            for (size_t ai = 0; ai < e->u.method_call.args.count; ai++)
                check_expr(ctx, e->u.method_call.args.items[ai]);
            e->type = RS_TY_STRUCT;
            e->struct_id = dsid;
            break;
        }
        if (mrecv && mrecv->type == RS_TY_STRUCT && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *dsd = &ctx->mod->structs[mrecv->struct_id];
            bool is_debug_builder =
                type_name_starts_with_ident(dsd->name, dsd->name_len, "DebugStruct") ||
                type_name_starts_with_ident(dsd->name, dsd->name_len, "DebugMap") ||
                type_name_starts_with_ident(dsd->name, dsd->name_len, "DebugList") ||
                type_name_starts_with_ident(dsd->name, dsd->name_len, "DebugTuple") ||
                type_name_starts_with_ident(dsd->name, dsd->name_len, "DebugSet");
            if (is_debug_builder) {
                const char *bm = e->u.method_call.name;
                size_t bl = e->u.method_call.name_len;
                if ((bl == 5 && memcmp(bm, "field", 5) == 0) ||
                    (bl == 5 && memcmp(bm, "entry", 5) == 0) ||
                    (bl == 7 && memcmp(bm, "entries", 7) == 0)) {
                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++)
                        check_expr(ctx, e->u.method_call.args.items[ai]);
                    e->u.method_call.recv_is_ref = true;
                    e->type = mrecv->type;
                    e->struct_id = mrecv->struct_id;
                    e->elem_type = mrecv->elem_type;
                    e->elem_struct_id = mrecv->elem_struct_id;
                    break;
                }
                if (bl == 6 && memcmp(bm, "finish", 6) == 0) {
                    e->u.method_call.recv_is_ref = true;
                    if (ctx->fn && !rs_type_is_unresolved(ctx->fn->ret_type)) {
                        e->type = ctx->fn->ret_type;
                        e->struct_id = ctx->fn->ret_struct_id;
                    } else {
                        int ep = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
                        e->type = RS_TY_ENUM;
                        e->struct_id = find_or_intern_result_enum(
                            ctx->mod, RS_TY_VOID, -1, RS_TY_PTR, ep);
                    }
                    break;
                }
            }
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
                    int cand = -1, cand_n = 0, cand_score = -1;
                    RsTypeKind src_t = mrecv ? mrecv->type : RS_TY_INFER;
                    int src_sid = mrecv ? mrecv->struct_id : -1;
                    bool src_range_iter = false;
                    if (mrecv && src_t == RS_TY_STRUCT && src_sid >= 0 &&
                        (size_t)src_sid < ctx->mod->struct_count) {
                        const RsStructDef *ssd = &ctx->mod->structs[src_sid];
                        if (ssd->name_len >= 10 &&
                            memcmp(ssd->name, "__cf_iter_", 10) == 0 &&
                            ssd->iter_def > 0 &&
                            (size_t)(ssd->iter_def - 1) < ctx->mod->iter_count &&
                            ctx->mod->iters[ssd->iter_def - 1].kind ==
                                RS_ITER_RANGE) {
                            src_range_iter = true;
                            for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                                const RsStructDef *rsd = &ctx->mod->structs[si];
                                if (rsd->name_len >= 7 &&
                                    memcmp(rsd->name, "Range__", 7) == 0 &&
                                    rsd->template_arg_count >= 1 &&
                                    rsd->template_args[0] == RS_TY_USIZE &&
                                    rsd->field_count >= 2) {
                                    src_t = RS_TY_STRUCT;
                                    src_sid = (int)si;
                                    break;
                                }
                            }
                        }
                    }
                    bool identity_only = !src_range_iter &&
                        (src_t == RS_TY_STRUCT || src_t == RS_TY_ENUM);
                    if (mrecv && !rs_type_is_unresolved(src_t) && !identity_only) {
                        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                            const RsFn *ffn = &ctx->mod->fns[fi];
                            if (ffn->param_count != 1 || ffn->name_len < 6 ||
                                memcmp(ffn->name + ffn->name_len - 6,
                                       "__from", 6) != 0)
                                continue;
                            RsTypeKind pt = ffn->params[0].type;
                            if (pt != src_t) continue;
                            if ((pt == RS_TY_STRUCT || pt == RS_TY_ENUM ||
                                 pt == RS_TY_PTR || pt == RS_TY_SLICE ||
                                 pt == RS_TY_ARRAY || pt == RS_TY_TUPLE) &&
                                ffn->params[0].struct_id != src_sid)
                                continue;
                            if (rs_type_is_unresolved(ffn->ret_type) ||
                                ffn->ret_type == RS_TY_VOID)
                                continue;
                            int score = 0;
                            if (ctx->fn && ctx->fn->module_id >= 0 &&
                                (ffn->ret_type == RS_TY_STRUCT ||
                                 ffn->ret_type == RS_TY_ENUM)) {
                                char mpfx[32];
                                int ml = snprintf(mpfx, sizeof(mpfx), "_rs_m%d__",
                                                  ctx->fn->module_id);
                                const char *rn = NULL;
                                size_t rnl = 0;
                                if (ffn->ret_type == RS_TY_STRUCT &&
                                    ffn->ret_struct_id >= 0 &&
                                    (size_t)ffn->ret_struct_id <
                                        ctx->mod->struct_count) {
                                    rn = ctx->mod->structs[ffn->ret_struct_id].name;
                                    rnl = ctx->mod->structs[ffn->ret_struct_id].name_len;
                                } else if (ffn->ret_type == RS_TY_ENUM &&
                                           ffn->ret_struct_id >= 0 &&
                                           (size_t)ffn->ret_struct_id <
                                               ctx->mod->enum_count) {
                                    rn = ctx->mod->enums[ffn->ret_struct_id].name;
                                    rnl = ctx->mod->enums[ffn->ret_struct_id].name_len;
                                }
                                if (rn && ml > 0 && rnl >= (size_t)ml &&
                                    memcmp(rn, mpfx, (size_t)ml) == 0)
                                    score = 1;
                            }
                            if (cand < 0 || score > cand_score) {
                                cand = (int)fi;
                                cand_score = score;
                                cand_n = 0;
                            } else if (score == cand_score &&
                                       (ctx->mod->fns[cand].ret_type != ffn->ret_type ||
                                        ctx->mod->fns[cand].ret_struct_id !=
                                            ffn->ret_struct_id)) {
                                cand_n++;
                            }
                        }
                    }
                    if (cand >= 0 && cand_n == 0) {
                        const RsFn *ffn = &ctx->mod->fns[cand];
                        e->type = ffn->ret_type;
                        e->struct_id = ffn->ret_struct_id;
                        e->elem_type = ffn->params[0].elem_type;
                        e->elem_struct_id = ffn->params[0].elem_struct_id;
                    } else if (mrecv && !rs_type_is_unresolved(src_t) &&
                        src_t != RS_TY_VOID &&
                        src_t != RS_TY_UNKNOWN &&
                        src_t != RS_TY_INFER) {
                        e->type = src_t;
                        e->struct_id = src_sid;
                        e->elem_type = mrecv->elem_type;
                        e->elem_struct_id = mrecv->elem_struct_id;
                        e->array_len = mrecv->array_len;
                    } else {
                        RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
                        e->type = rs_type_unknown(ctx->mod, e->span,
                                                  RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS,
                                                  "conversion result type unknown");
                        e->struct_id = -1;
                    }
                } else if (mrecv && mrecv->kind == RS_EXPR_VAR &&
                           mrecv->type == RS_TY_STRUCT &&
                           mrecv->struct_id >= 0 &&
                           (size_t)mrecv->struct_id < ctx->mod->struct_count) {
                    const RsStructDef *rsd =
                        &ctx->mod->structs[mrecv->struct_id];
                    if (!rsd->is_instance && rsd->type_param_count > 0 &&
                        e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
                        (size_t)e->struct_id < ctx->mod->struct_count) {
                        const char *tname = ctx->mod->structs[e->struct_id].name;
                        size_t tlen = ctx->mod->structs[e->struct_id].name_len;
                        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                            const RsFn *ffn = &ctx->mod->fns[fi];
                            if (ffn->param_count != 1 ||
                                ffn->name_len != tlen + 6 ||
                                memcmp(ffn->name, tname, tlen) != 0 ||
                                memcmp(ffn->name + tlen, "__from", 6) != 0)
                                continue;
                            if (ffn->params[0].type != RS_TY_STRUCT ||
                                ffn->params[0].struct_id < 0 ||
                                (size_t)ffn->params[0].struct_id >=
                                    ctx->mod->struct_count)
                                continue;
                            const RsStructDef *psd =
                                &ctx->mod->structs[ffn->params[0].struct_id];
                            if (!psd->is_instance ||
                                psd->template_sid != mrecv->struct_id)
                                continue;
                            refine_local_by_name(ctx, mrecv->u.var.name,
                                                 mrecv->u.var.len,
                                                 RS_TY_STRUCT,
                                                 ffn->params[0].struct_id);
                            mrecv->type = RS_TY_STRUCT;
                            mrecv->struct_id = ffn->params[0].struct_id;
                            break;
                        }
                    }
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
                if ((pml == 6 && (memcmp(pmn, "as_mut", 6) == 0 ||
                                  memcmp(pmn, "as_ref", 6) == 0))) {
                    bool is_mut = memcmp(pmn, "as_mut", 6) == 0;
                    bool raw_ptr_recv =
                        mrecv->kind == RS_EXPR_METHOD_CALL &&
                        ((mrecv->u.method_call.name_len == 3 &&
                          memcmp(mrecv->u.method_call.name, "get", 3) == 0) ||
                         (mrecv->u.method_call.name_len == 7 &&
                          memcmp(mrecv->u.method_call.name, "get_mut", 7) == 0));
                    if (raw_ptr_recv && mrecv->type == RS_TY_PTR &&
                        mrecv->struct_id >= 0 &&
                        (size_t)mrecv->struct_id < ctx->mod->ptr_count) {
                        int oeid = find_or_intern_option_ptr_enum(
                            ctx->mod, mrecv->struct_id, is_mut);
                        RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                        e->u.method_call.recv_is_ref = true;
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        break;
                    }
                    RsTypeKind evt = mrecv->type;
                    int evsid = mrecv->struct_id;
                    if (evt == RS_TY_PTR && evsid >= 0 &&
                        (size_t)evsid < ctx->mod->ptr_count) {
                        evt = ctx->mod->ptrs[evsid].elem_type;
                        evsid = ctx->mod->ptrs[evsid].elem_struct_id;
                    }
                    if (evt == RS_TY_ENUM && evsid >= 0 &&
                        (size_t)evsid < ctx->mod->enum_count) {
                        const RsEnumDef *oed = &ctx->mod->enums[evsid];
                        int sv = rs_find_enum_variant(oed, "Some", 4);
                        int ov = rs_find_enum_variant(oed, "Ok", 2);
                        if (sv >= 0 && ov < 0) {
                            int pid = rs_intern_ptr(ctx->mod,
                                                    oed->variants[sv].payload_type,
                                                    oed->variants[sv].payload_struct_id,
                                                    is_mut);
                            int oeid = find_or_intern_option_ptr_enum(ctx->mod, pid,
                                                                      is_mut);
                            RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                            e->u.method_call.recv_is_ref = true;
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                            break;
                        }
                    }
                }
                if (pml == 7 && memcmp(pmn, "get_mut", 7) == 0 &&
                    mrecv->type == RS_TY_PTR && mrecv->struct_id >= 0 &&
                    (size_t)mrecv->struct_id < ctx->mod->ptr_count) {
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                    const RsPtrDef *mpd = &ctx->mod->ptrs[mrecv->struct_id];
                    if (mpd->is_atomic) {
                        e->type = RS_TY_PTR;
                        e->struct_id = rs_intern_ptr(ctx->mod, RS_TY_PTR,
                                                     mrecv->struct_id, true);
                        e->elem_type = RS_TY_PTR;
                        e->elem_struct_id = mrecv->struct_id;
                        break;
                    }
                    e->type = RS_TY_PTR;
                    e->struct_id = mrecv->struct_id;
                    e->elem_type = mpd->elem_type;
                    e->elem_struct_id = mpd->elem_struct_id;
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
                if ((pml == 6 && (memcmp(pmn, "as_ref", 6) == 0 ||
                                  memcmp(pmn, "as_mut", 6) == 0)) &&
                    mrecv->type == RS_TY_PTR && mrecv->struct_id >= 0 &&
                    (size_t)mrecv->struct_id < ctx->mod->ptr_count) {
                    const RsPtrDef *mpd = &ctx->mod->ptrs[mrecv->struct_id];
                    bool is_mut = memcmp(pmn, "as_mut", 6) == 0;
                    RsTypeKind pe = mpd->elem_type;
                    int peid = mpd->elem_struct_id;
                    if (pe == RS_TY_STRUCT && peid >= 0 &&
                        (size_t)peid < ctx->mod->struct_count) {
                        const RsStructDef *psd = &ctx->mod->structs[peid];
                        bool pwr =
                            type_name_starts_with_ident(psd->name, psd->name_len, "Arc") ||
                            type_name_starts_with_ident(psd->name, psd->name_len, "Box") ||
                            type_name_starts_with_ident(psd->name, psd->name_len, "Rc") ||
                            type_name_starts_with_ident(psd->name, psd->name_len, "RefCell") ||
                            type_name_starts_with_ident(psd->name, psd->name_len, "Mutex");
                        if (pwr && psd->template_arg_count >= 1) {
                            RsTypeKind ity = psd->template_args[0];
                            int isid = psd->template_arg_sids[0];
                            if (ity == RS_TY_DYN) {
                                RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                                e->u.method_call.recv_is_ref = true;
                                e->type = RS_TY_DYN;
                                e->struct_id = isid;
                                break;
                            }
                        }
                    }
                    if (mpd->is_atomic) {
                        int pid = rs_intern_ptr(ctx->mod, mpd->elem_type,
                                                mpd->elem_struct_id, is_mut);
                        int oeid = find_or_intern_option_ptr_enum(ctx->mod, pid,
                                                                  is_mut);
                        RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                        e->u.method_call.recv_is_ref = true;
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        e->elem_type = mpd->elem_type;
                        e->elem_struct_id = mpd->elem_struct_id;
                        break;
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
                if (!cfn)
                    cfn = find_fn_incl_generic(ctx->mod, cm, ctl + 2 + ml);
                if (cfn && e->u.method_call.args.count + 1 <= cfn->param_count) {
                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++) {
                        const RsParam *p = &cfn->params[ai + 1];
                        contextualize_arg(ctx, e->u.method_call.args.items[ai],
                                          p->type, p->struct_id);
                        /* Closure arguments to generic Fn-trait
                         * parameters: seed params from the bound
                         * signature (the fn-ptr type synthesized from
                         * it can carry UNKNOWN arg types, which left
                         * params to be poisoned by body inference). */
                        const RsFn *cl9 = iter_closure(
                            ctx->mod, e->u.method_call.args.items[ai]);
                        if (cl9 && p->type_param) {
                            for (size_t tpi9 = 0;
                                 tpi9 < cfn->type_param_count; tpi9++) {
                                const RsTypeParam *tp9 =
                                    &cfn->type_params[tpi9];
                                if (!tp9->has_fn_sig ||
                                    tp9->len != p->type_param_len ||
                                    memcmp(tp9->name, p->type_param,
                                           p->type_param_len) != 0)
                                    continue;
                                for (size_t pi9 = 0;
                                     pi9 < tp9->fn_arg_count; pi9++)
                                    patch_closure_item_type(
                                        ctx->mod, (RsFn *)cl9, pi9,
                                        tp9->fn_arg_types[pi9],
                                        tp9->fn_arg_sids[pi9]);
                                break;
                            }
                        }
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
                    bool mut_slice = mrecv->type == RS_TY_SLICE &&
                        mrecv->struct_id >= 0 &&
                        (size_t)mrecv->struct_id < ctx->mod->slice_count &&
                        ctx->mod->slices[mrecv->struct_id].is_mut;
                    if (mut_slice) {
                        size_t ca = cf->param_count - cf->closure_cap_count;
                        if (ca > 0)
                            ((RsFn *)cf)->params[0].is_mut = true;
                    }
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
        {
            const char *tmn = e->u.method_call.name;
            size_t tml = e->u.method_call.name_len;
            if (mrecv && check_expr_is_thread_local(ctx, mrecv) &&
                e->u.method_call.args.count == 1 &&
                ((tml == 8 && memcmp(tmn, "try_with", 8) == 0) ||
                 (tml == 4 && memcmp(tmn, "with", 4) == 0))) {
                const RsExpr *arg = e->u.method_call.args.items[0];
                const RsFn *cf = iter_closure(ctx->mod, arg);
                RsTypeKind rty = RS_TY_UNKNOWN;
                int rsid = -1;
                if (cf) {
                    if (cf->param_count > cf->closure_cap_count) {
                        RsFn *mcf = (RsFn *)cf;
                        RsTypeKind rt0 = mrecv->type;
                        int rsid0 = mrecv->struct_id;
                        if (rt0 == RS_TY_PTR && rsid0 >= 0 &&
                            (size_t)rsid0 < ctx->mod->ptr_count) {
                            rt0 = ctx->mod->ptrs[rsid0].elem_type;
                            rsid0 = ctx->mod->ptrs[rsid0].elem_struct_id;
                        }
                        mcf->params[0].type = rt0;
                        mcf->params[0].struct_id = rsid0;
                        mcf->checked = false;
                    }
                    if (cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, (RsFn *)cf);
                    const RsFn *cf2 = iter_closure(ctx->mod, arg);
                    if (cf2) {
                        rty = cf2->ret_type;
                        rsid = cf2->ret_struct_id;
                    }
                }
                if (rs_type_is_unresolved(rty) || rty == RS_TY_VOID) {
                    rty = RS_TY_UNKNOWN;
                    rsid = -1;
                }
                if (tml == 8) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_result_enum(
                        ctx->mod, rty, rsid, RS_TY_U8, -1);
                    e->u.method_call.name = "__cf_thread_local_try_with";
                    e->u.method_call.name_len =
                        strlen("__cf_thread_local_try_with");
                } else {
                    e->type = rty;
                    e->struct_id = rsid;
                    e->u.method_call.name = "__cf_thread_local_with";
                    e->u.method_call.name_len =
                        strlen("__cf_thread_local_with");
                }
                RS_SHIM(RS_SHIM_CHECK_THREAD_LOCAL_METHODS, e->span);
                e->u.method_call.recv_struct_id = mrecv->struct_id;
                break;
            }
        }
        if (mrecv->type == RS_TY_SLICE && mrecv->struct_id >= 0 &&
            (size_t)mrecv->struct_id < ctx->mod->slice_count &&
            ctx->mod->slices[mrecv->struct_id].elem_type == RS_TY_U8 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "parse", 5) == 0 &&
            e->u.method_call.args.count == 0) {
            RsTypeKind tty = RS_TY_I64;
            int tsid = -1;
            if (e->explicit_type_count > 0) {
                tty = e->explicit_types[0];
                tsid = e->explicit_sids[0];
            }
            int ep = rs_intern_ptr(ctx->mod, RS_TY_U8, -1, true);
            RS_SHIM(RS_SHIM_CHECK_PRIMITIVE_CONVERSIONS, e->span);
            e->type = RS_TY_ENUM;
            e->struct_id = find_or_intern_result_enum(ctx->mod, tty, tsid,
                                                      RS_TY_PTR, ep);
            e->u.method_call.recv_is_ref = true;
            break;
        }
        {
            const char *omn = e->u.method_call.name;
            size_t oml = e->u.method_call.name_len;
            bool opt_recv = false;
            RsTypeKind oty = mrecv->type;
            int osid = mrecv->struct_id;
            if (oty == RS_TY_PTR && osid >= 0 &&
                (size_t)osid < ctx->mod->ptr_count) {
                oty = ctx->mod->ptrs[osid].elem_type;
                osid = ctx->mod->ptrs[osid].elem_struct_id;
            }
            if (oty == RS_TY_ENUM && osid >= 0 &&
                (size_t)osid < ctx->mod->enum_count &&
                type_name_starts_with_ident(ctx->mod->enums[osid].name,
                                            ctx->mod->enums[osid].name_len,
                                            "Option"))
                opt_recv = true;
            if (opt_recv && oml == 18 &&
                memcmp(omn, "get_or_insert_with", 18) == 0 &&
                e->u.method_call.args.count == 1) {
                const RsExpr *arg = e->u.method_call.args.items[0];
                if (arg && !rs_type_is_unresolved(arg->type)) {
                    int oeid = find_or_intern_option_enum(ctx->mod, arg->type,
                                                          arg->struct_id);
                    if (mrecv->kind == RS_EXPR_VAR && oeid >= 0) {
                        refine_local_binding_type(ctx, mrecv, RS_TY_ENUM, oeid);
                        e->u.method_call.receiver->type = RS_TY_ENUM;
                        e->u.method_call.receiver->struct_id = oeid;
                    }
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, arg->type,
                                                 arg->struct_id, true);
                    e->elem_type = arg->type;
                    e->elem_struct_id = arg->struct_id;
                    e->u.method_call.recv_struct_id = oeid >= 0 ? oeid : osid;
                    e->u.method_call.recv_is_ref = false;
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                    break;
                }
            }
        }
        {
            int dur_sid = -1;
            if (check_duration_receiver(ctx->mod, mrecv->type,
                                        mrecv->struct_id, &dur_sid)) {
                const char *dmn = e->u.method_call.name;
                size_t dml = e->u.method_call.name_len;
                size_t dac = e->u.method_call.args.count;
                bool handled = true;
                if (dac == 0 && dml == 7 &&
                    memcmp(dmn, "as_secs", 7) == 0) {
                    e->type = RS_TY_U64;
                    e->struct_id = -1;
                } else if (dac == 0 && dml == 12 &&
                           memcmp(dmn, "subsec_nanos", 12) == 0) {
                    e->type = RS_TY_U32;
                    e->struct_id = -1;
                } else if (dac == 0 &&
                           ((dml == 8 && memcmp(dmn, "as_nanos", 8) == 0) ||
                            (dml == 9 && memcmp(dmn, "as_millis", 9) == 0) ||
                            (dml == 10 && memcmp(dmn, "as_micros", 10) == 0))) {
                    e->type = RS_TY_U128;
                    e->struct_id = -1;
                } else if (dac == 0 && dml == 7 &&
                           memcmp(dmn, "is_zero", 7) == 0) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                } else if (dac == 1 &&
                           ((dml == 11 &&
                             memcmp(dmn, "checked_add", 11) == 0) ||
                            (dml == 11 &&
                             memcmp(dmn, "checked_sub", 11) == 0))) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_option_enum(
                        ctx->mod, RS_TY_STRUCT, dur_sid);
                } else if (dac == 1 &&
                           ((dml == 13 &&
                             memcmp(dmn, "saturating_add", 13) == 0) ||
                            (dml == 13 &&
                             memcmp(dmn, "saturating_sub", 13) == 0))) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = dur_sid;
                } else {
                    handled = false;
                }
                if (handled) {
                    RS_SHIM(RS_SHIM_CHECK_STD_DURATION, e->span);
                    e->u.method_call.recv_struct_id = dur_sid;
                    e->u.method_call.recv_is_ref = true;
                    break;
                }
            }
        }
        const char *tname = NULL;
        size_t tlen = 0;
        RsExpr *recv = e->u.method_call.receiver;
        {
            const char *bmn = e->u.method_call.name;
            size_t bml = e->u.method_call.name_len;
            if (bml == 13 && memcmp(bmn, "maybe_resolve", 13) == 0 &&
                e->u.method_call.args.count == 1 &&
                recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->enum_count &&
                (type_name_starts_with_ident(
                     ctx->mod->enums[recv->struct_id].name,
                     ctx->mod->enums[recv->struct_id].name_len, "LengthPercentage") ||
                 type_name_starts_with_ident(
                     ctx->mod->enums[recv->struct_id].name,
                     ctx->mod->enums[recv->struct_id].name_len, "LengthPercentageAuto") ||
                 type_name_starts_with_ident(
                     ctx->mod->enums[recv->struct_id].name,
                     ctx->mod->enums[recv->struct_id].name_len, "Dimension"))) {
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_enum(ctx->mod, RS_TY_F32, -1);
                e->callee = NULL;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            bool maybe_math =
                (bml == 9 && memcmp(bmn, "maybe_min", 9) == 0) ||
                (bml == 9 && memcmp(bmn, "maybe_max", 9) == 0) ||
                (bml == 11 && memcmp(bmn, "maybe_clamp", 11) == 0) ||
                (bml == 9 && memcmp(bmn, "maybe_add", 9) == 0) ||
                (bml == 9 && memcmp(bmn, "maybe_sub", 9) == 0);
            if (maybe_math &&
                (e->u.method_call.args.count == 1 ||
                 e->u.method_call.args.count == 2)) {
                bool known = false;
                if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->struct_count &&
                    type_name_starts_with_ident(
                        ctx->mod->structs[recv->struct_id].name,
                        ctx->mod->structs[recv->struct_id].name_len, "Size"))
                    known = true;
                else if (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                         (size_t)recv->struct_id < ctx->mod->enum_count &&
                         (type_name_starts_with_ident(
                              ctx->mod->enums[recv->struct_id].name,
                              ctx->mod->enums[recv->struct_id].name_len, "Option") ||
                          type_name_starts_with_ident(
                              ctx->mod->enums[recv->struct_id].name,
                              ctx->mod->enums[recv->struct_id].name_len, "AvailableSpace")))
                    known = true;
                else if (recv->type == RS_TY_F32 || recv->type == RS_TY_F64)
                    known = true;
                if (known) {
                    e->type = recv->type;
                    e->struct_id = recv->struct_id;
                    e->elem_type = recv->elem_type;
                    e->elem_struct_id = recv->elem_struct_id;
                    e->array_len = recv->array_len;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
        }
        bool recv_unresolved_ptr = recv->type == RS_TY_PTR &&
            recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            rs_type_is_unresolved(ctx->mod->ptrs[recv->struct_id].elem_type);
        if (check_iter_method(ctx, e, recv)) {
            break;
        }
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
            if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count &&
                ((aml == 4 && memcmp(amn, "send", 4) == 0) ||
                 (aml == 4 && memcmp(amn, "recv", 4) == 0))) {
                const RsStructDef *rsd2 = &ctx->mod->structs[recv->struct_id];
                bool is_sender = rsd2->name_len >= 6 &&
                    memcmp(rsd2->name, "Sender", 6) == 0 &&
                    (rsd2->name_len == 6 || rsd2->name[6] == '_');
                bool is_receiver = rsd2->name_len >= 8 &&
                    memcmp(rsd2->name, "Receiver", 8) == 0 &&
                    (rsd2->name_len == 8 || rsd2->name[8] == '_');
                if (is_sender || is_receiver) {
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                    RsTypeKind et = RS_TY_INFER;
                    int esid = -1;
                    if (rsd2->is_instance && rsd2->template_arg_count >= 1) {
                        et = rsd2->template_args[0];
                        esid = rsd2->template_arg_sids[0];
                    }
                    bool et_placeholder9 = rs_type_is_unresolved(et) ||
                        (et == RS_TY_I64 && esid < 0);
                    for (size_t ai = 0; ai < aac; ai++) {
                        if (ai == 0 && is_sender && et != RS_TY_INFER && !et_placeholder9)
                            contextualize_expr(ctx->mod, e->u.method_call.args.items[ai], et, esid);
                        check_expr(ctx, e->u.method_call.args.items[ai]);
                    }
                    if (is_sender && aac >= 1 && et_placeholder9) {
                        const RsExpr *sarg9 = e->u.method_call.args.items[0];
                        if (sarg9 && !rs_type_is_unresolved(sarg9->type) &&
                            sarg9->type != RS_TY_VOID && sarg9->type != RS_TY_UNKNOWN &&
                            !(sarg9->type == et && sarg9->struct_id == esid)) {
                            /* Unify the channel element type from the sent
                             * value: re-intern Sender/Receiver instances
                             * and retarget the matching bindings. */
                            int tmpl9 = rsd2->is_instance ? rsd2->template_sid
                                                         : recv->struct_id;
                            int ns9 = rs_instantiate_generic_struct(
                                ctx->mod, tmpl9, sarg9->type, sarg9->struct_id, e->span);
                            recv->struct_id = ns9;
                            e->u.method_call.recv_struct_id = ns9;
                            int rtmpl9 = rs_find_struct(ctx->mod, "Receiver", 8);
                            int nr9 = rtmpl9 >= 0 ? rs_instantiate_generic_struct(
                                ctx->mod, rtmpl9, sarg9->type, sarg9->struct_id, e->span) : -1;
                            int txidx9 = -1;
                            if (recv->kind == RS_EXPR_VAR)
                                for (size_t si9 = ctx->sym_count; si9 > 0; si9--) {
                                    RsSym *sy9 = &ctx->syms[si9 - 1];
                                    if (sy9->len == recv->u.var.len &&
                                        memcmp(sy9->name, recv->u.var.name, sy9->len) == 0) {
                                        sy9->struct_id = ns9; txidx9 = (int)si9 - 1; break;
                                    }
                                }
                            if (nr9 >= 0) {
                                /* Pair with the nearest still-placeholder
                                 * Receiver declared after this sender
                                 * (channel() binds tx then rx adjacently);
                                 * scanning newest-first would retarget an
                                 * unrelated later channel's receiver. */
                                size_t begin9 = txidx9 >= 0
                                    ? (size_t)txidx9 + 1 : 0;
                                for (size_t si9 = begin9; si9 < ctx->sym_count; si9++) {
                                    RsSym *sy9 = &ctx->syms[si9];
                                    if (sy9->type != RS_TY_STRUCT || sy9->struct_id < 0 ||
                                        (size_t)sy9->struct_id >= ctx->mod->struct_count) continue;
                                    const RsStructDef *sd9 = &ctx->mod->structs[sy9->struct_id];
                                    if (sd9->name_len >= 8 && memcmp(sd9->name, "Receiver", 8) == 0 &&
                                        sd9->is_instance && sd9->template_arg_count >= 1 &&
                                        (rs_type_is_unresolved(sd9->template_args[0]) ||
                                         (sd9->template_args[0] == RS_TY_I64 &&
                                          sd9->template_arg_sids[0] < 0))) {
                                        sy9->struct_id = nr9; break;
                                    }
                                }
                            }
                            et = sarg9->type; esid = sarg9->struct_id;
                        }
                    }
                    if (aml == 4 && memcmp(amn, "send", 4) == 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = find_or_intern_result_enum(
                            ctx->mod, RS_TY_VOID, -1, RS_TY_INFER, -1);
                    } else {
                        e->type = RS_TY_ENUM;
                        e->struct_id = find_or_intern_result_enum(
                            ctx->mod, et, esid, RS_TY_INFER, -1);
                    }
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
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
                /* Cell::get/UnsafeCell::get return T, not the Cell. */
                bool cell_get = false;
                if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->ptr_count) {
                    const RsPtrDef *cpd = &ctx->mod->ptrs[recv->struct_id];
                    if (cpd->elem_type == RS_TY_STRUCT && cpd->elem_struct_id >= 0 &&
                        (size_t)cpd->elem_struct_id < ctx->mod->struct_count) {
                        const RsStructDef *csd3 = &ctx->mod->structs[cpd->elem_struct_id];
                        bool is_cell3 =
                            (csd3->name_len >= 4 && memcmp(csd3->name, "Cell", 4) == 0 &&
                             (csd3->name_len == 4 || csd3->name[4] == '_')) ||
                            (csd3->name_len >= 10 && memcmp(csd3->name, "UnsafeCell", 10) == 0 &&
                             (csd3->name_len == 10 || csd3->name[10] == '_'));
                        if (is_cell3 && csd3->is_instance &&
                            csd3->template_arg_count >= 1 &&
                            !rs_type_is_unresolved(csd3->template_args[0])) {
                            e->type = csd3->template_args[0];
                            e->struct_id = csd3->template_arg_sids[0];
                            e->elem_type = csd3->template_arg_elem_types[0];
                            e->elem_struct_id = csd3->template_arg_elem_sids[0];
                            cell_get = true;
                        }
                    }
                }
                if (cell_get) break;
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
            if (atomic_recv && aac == 0 &&
                aml == 3 && memcmp(amn, "get", 3) == 0) {
                e->type = atomic_t;
                e->struct_id = atomic_sid;
                break;
            }
            if (atomic_recv && aac == 0 &&
                aml == 7 && memcmp(amn, "get_mut", 7) == 0) {
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, atomic_t, atomic_sid, true);
                e->elem_type = atomic_t;
                e->elem_struct_id = atomic_sid;
                break;
            }
            if (atomic_recv && aml == 4 && memcmp(amn, "load", 4) == 0 &&
                aac <= 1) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                if (ptr_recv) {
                    e->type = RS_TY_PTR;
                    e->struct_id = recv->struct_id;
                    e->elem_type = atomic_t;
                    e->elem_struct_id = atomic_sid;
                } else {
                    e->type = atomic_t;
                    e->struct_id = atomic_sid;
                }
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
                if (ptr_recv) {
                    e->type = RS_TY_PTR;
                    e->struct_id = recv->struct_id;
                    e->elem_type = atomic_t;
                    e->elem_struct_id = atomic_sid;
                } else {
                    e->type = atomic_t;
                    e->struct_id = atomic_sid;
                }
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
                if (ptr_recv)
                    e->struct_id = find_or_intern_result_enum(
                        ctx->mod, RS_TY_PTR, recv->struct_id,
                        RS_TY_PTR, recv->struct_id);
                else
                    e->struct_id = find_or_intern_result_enum(
                        ctx->mod, atomic_t, atomic_sid, atomic_t, atomic_sid);
                break;
            }
        }
        bool dyn_has_write9 = false;
        if ((recv->type == RS_TY_DYN && recv->struct_id >= 0 &&
             (size_t)recv->struct_id < ctx->mod->dyn_count) ||
            (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
             (size_t)recv->struct_id < ctx->mod->ptr_count &&
             ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_DYN &&
             ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
             (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id <
                 ctx->mod->dyn_count)) {
            const RsDynDef *dd9 =
                &ctx->mod->dyns[recv->type == RS_TY_DYN
                                    ? recv->struct_id
                                    : ctx->mod->ptrs[recv->struct_id]
                                          .elem_struct_id];
            int tid9 = rs_find_trait(ctx->mod, dd9->trait_name, dd9->trait_len);
            if (tid9 >= 0 &&
                find_trait_method(ctx->mod, tid9, "write", 5))
                dyn_has_write9 = true;
        }
        if (e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "write", 5) == 0 &&
            !dyn_has_write9 &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
            RsExpr *arg = e->u.method_call.args.items[0];
            contextualize_arg(ctx, arg, recv->type, recv->struct_id);
            check_expr(ctx, arg);
            e->type = RS_TY_PTR;
            e->struct_id = rs_intern_ptr(ctx->mod, recv->type, recv->struct_id,
                                         true);
            e->u.method_call.recv_struct_id = recv->struct_id;
            break;
        }
        if (e->u.method_call.args.count == 0 &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len) &&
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
                       ctx->mod->dyn_count &&
                   !((e->u.method_call.name_len == 4 &&
                      (memcmp(e->u.method_call.name, "cast", 4) == 0 ||
                       memcmp(e->u.method_call.name, "addr", 4) == 0)) ||
                     (e->u.method_call.name_len == 7 &&
                      memcmp(e->u.method_call.name, "is_null", 7) == 0) ||
                     (e->u.method_call.name_len == 8 &&
                      memcmp(e->u.method_call.name, "cast_mut", 8) == 0) ||
                     (e->u.method_call.name_len == 6 &&
                      memcmp(e->u.method_call.name, "offset", 6) == 0) ||
                     (e->u.method_call.name_len == 10 &&
                      memcmp(e->u.method_call.name, "cast_const", 10) == 0) ||
                     (e->u.method_call.name_len == 17 &&
                      memcmp(e->u.method_call.name, "expose_provenance", 17) == 0) ||
                     (e->u.method_call.name_len == 3 &&
                      (memcmp(e->u.method_call.name, "add", 3) == 0 ||
                       memcmp(e->u.method_call.name, "sub", 3) == 0)) ||
                     (e->u.method_call.name_len == 12 &&
                      (memcmp(e->u.method_call.name, "wrapping_add", 12) == 0 ||
                       memcmp(e->u.method_call.name, "wrapping_sub", 12) == 0)) ||
                     (e->u.method_call.name_len == 15 &&
                      memcmp(e->u.method_call.name, "wrapping_offset", 15) == 0))) {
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
            if (tid < 0 && is_builtin_trait_name_mangled(dd->trait_name, dd->trait_len)) {
                const char *mn = e->u.method_call.name;
                size_t ml = e->u.method_call.name_len;
                if (is_builtin_any_trait_name(dd->trait_name, dd->trait_len)) {
                    if (ml == 7 && memcmp(mn, "type_id", 7) == 0 &&
                        e->u.method_call.args.count == 0) {
                        RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                        e->type = RS_TY_U64;
                        e->struct_id = -1;
                        break;
                    }
                    if ((ml == 12 && (memcmp(mn, "downcast_ref", 12) == 0 ||
                                      memcmp(mn, "downcast_mut", 12) == 0)) &&
                        e->u.method_call.args.count == 0) {
                        RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                        bool is_mut = memcmp(mn, "downcast_mut", 12) == 0;
                        RsTypeKind pty = RS_TY_U8;
                        int psid = -1;
                        if (e->explicit_type_count > 0) {
                            pty = e->explicit_types[0];
                            psid = e->explicit_sids[0];
                        }
                        int pid = rs_intern_ptr(ctx->mod, pty, psid, is_mut);
                        e->type = RS_TY_ENUM;
                        e->struct_id = find_or_intern_option_ptr_enum(ctx->mod,
                                                                      pid, is_mut);
                        break;
                    }
                    if (ml == 2 && memcmp(mn, "is", 2) == 0 &&
                        e->u.method_call.args.count == 0) {
                        RS_SHIM(RS_SHIM_CHECK_ANY_METHODS, e->span);
                        e->type = RS_TY_BOOL;
                        e->struct_id = -1;
                        break;
                    }
                }
                bool future_trait =
                    dd->trait_len >= 6 &&
                    ((dd->trait_len == 6 &&
                      memcmp(dd->trait_name, "Future", 6) == 0) ||
                     (dd->trait_len > 8 &&
                      memcmp(dd->trait_name + dd->trait_len - 8, "__Future", 8) == 0));
                if (future_trait && ml == 4 && memcmp(mn, "poll", 4) == 0) {
                    RsTypeKind oty = RS_TY_VOID;
                    int osid = -1;
                    for (size_t ai = 0; ai < dd->assoc_count; ai++) {
                        if (dd->assoc_lens[ai] == 6 &&
                            memcmp(dd->assoc_names[ai], "Output", 6) == 0) {
                            oty = dd->assoc_types[ai];
                            osid = dd->assoc_sids[ai];
                            break;
                        }
                    }
                    int peid = rs_find_enum(ctx->mod, "Poll", 4);
                    if (peid >= 0) {
                        int inst = rs_intern_generic_enum1(ctx->mod, peid,
                                                           oty, osid, e->span);
                        if (inst >= 0) {
                            e->type = RS_TY_ENUM;
                            e->struct_id = inst;
                            e->u.method_call.recv_is_ref = true;
                            break;
                        }
                    }
                }
                break;
            }
            if (tid < 0) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "unknown trait '%.*s' in dyn Trait",
                                       (int)dd->trait_len, dd->trait_name);
            }
            const RsTraitDef *td = &ctx->mod->traits[tid];
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            const RsTraitMethodSig *sig = find_trait_method(ctx->mod, tid, mn, ml);
            if (!sig) {
                /* Methods supplied by a blanket extension trait (for example
                 * LayoutPartialTreeExt for T: LayoutPartialTree) are available
                 * on the trait object even though they are not declared on the
                 * primary trait itself. */
                for (size_t ti2 = 0; ti2 < ctx->mod->trait_count; ti2++) {
                    sig = find_trait_method(ctx->mod, (int)ti2, mn, ml);
                    if (sig) break;
                }
            }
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
                e->type = rs_type_unknown(ctx->mod, e->span,
                                          RS_SHIM_CHECK_METHOD_FALLBACK,
                                          "missing trait method fallback");
                e->struct_id = -1;
                e->callee = NULL;
                break;
            }
            if (e->u.method_call.args.count + 1 != sig->param_count) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "method '%.*s' expects %zu argument(s), got %zu",
                                       (int)ml, mn,
                                       sig->param_count > 0 ? sig->param_count - 1 : 0,
                                       e->u.method_call.args.count);
            }
            if (ml == 9 && memcmp(mn, "child_ids", 9) == 0) {
                int nsid = -1;
                for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                    const RsStructDef *sd = &ctx->mod->structs[si];
                    if (type_name_starts_with_ident(sd->name, sd->name_len,
                                                    "NodeId") ||
                        type_name_starts_with_ident(sd->name, sd->name_len,
                                                    "DefaultKey")) {
                        nsid = (int)si;
                        break;
                    }
                }
                int abs = rs_intern_abstract_iter(ctx->mod,
                                                  nsid >= 0 ? RS_TY_STRUCT
                                                            : RS_TY_USIZE,
                                                  nsid);
                e->type = RS_TY_STRUCT;
                e->struct_id = abs;
                break;
            }
            /* Pre-instantiate generic impl method copies for dyn

             * dispatch (dyn_method resolves <Type>__<method> at

             * lowering time; generic templates have no lowered core). */

            for (size_t ti9 = 0; ti9 < ctx->mod->trait_impl_count; ti9++) {

                const RsTraitImpl *ti9p = &ctx->mod->trait_impls[ti9];


                if (ti9p->is_template ||

                    !(ti9p->trait_len == td->name_len &&

                      !memcmp(ti9p->trait_name, td->name, td->name_len)))

                    continue;

                {

                    char mb9[1024];

                    size_t tl9 = ti9p->type_len < 800 ? ti9p->type_len : 800;

                    size_t ml9 = ml < 160 ? ml : 160;


                    memcpy(mb9, ti9p->type_name, tl9);

                    mb9[tl9] = '_';;

                    mb9[tl9 + 1] = '_';;

                    memcpy(mb9 + tl9 + 2, mn, ml9);

                    const RsFn *tpl9 = find_fn_incl_generic(ctx->mod, mb9, tl9 + 2 + ml9);


                    if (tpl9 && tpl9->generic_impl_body) {

                        int isid9 = rs_find_struct(ctx->mod, ti9p->type_name, ti9p->type_len);


                        if (isid9 >= 0) {

                            RsExpr fake9;


                            memset(&fake9, 0, sizeof(fake9));

                            fake9.type = RS_TY_STRUCT;

                            fake9.struct_id = isid9;

                            const RsFn *cp9 = specialize_shared_fn(ctx, tpl9, &fake9,
                                                     &e->u.method_call.args, NULL);
                                                     /* Not a generic copy for reachability purposes: dyn
                                                      * dispatch cannot reach it through callee links. */
                                                     if (cp9) ((RsFn *)cp9)->emitted_generic_copy = false;

                        }

                    }

                }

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
    retry_slice_method:
        if (recv->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 1 &&
            recv->struct_id >= 0 && (size_t)recv->struct_id < ctx->mod->slice_count &&
            ((e->u.method_call.name_len == 3 &&
              memcmp(e->u.method_call.name, "get", 3) == 0) ||
             (e->u.method_call.name_len == 7 &&
              memcmp(e->u.method_call.name, "get_mut", 7) == 0) ||
             (e->u.method_call.name_len == 13 &&
              memcmp(e->u.method_call.name, "get_unchecked", 13) == 0) ||
             (e->u.method_call.name_len == 17 &&
              memcmp(e->u.method_call.name, "get_unchecked_mut", 17) == 0))) {
            const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
            bool is_mut = (e->u.method_call.name_len == 7 ||
                           e->u.method_call.name_len == 17);
            const RsExpr *garg = e->u.method_call.args.items[0];
            bool range_arg = garg && garg->kind == RS_EXPR_RANGE;
            if (!range_arg && garg && garg->type == RS_TY_STRUCT &&
                garg->struct_id >= 0 &&
                (size_t)garg->struct_id < ctx->mod->struct_count) {
                const RsStructDef *gsd = &ctx->mod->structs[garg->struct_id];
                if (type_name_starts_with_ident(gsd->name, gsd->name_len, "Range"))
                    range_arg = true;
            }
            int pid = rs_intern_ptr(ctx->mod, sl->elem_type,
                                    sl->elem_struct_id, is_mut);
            if ((e->u.method_call.name_len == 3 ||
                 e->u.method_call.name_len == 7) && range_arg) {
                int slid = rs_intern_slice(ctx->mod, sl->elem_type,
                                           sl->elem_struct_id, is_mut);
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_enum(ctx->mod,
                                                          RS_TY_SLICE, slid);
                e->elem_type = sl->elem_type;
                e->elem_struct_id = sl->elem_struct_id;
            } else if (e->u.method_call.name_len == 3 ||
                       e->u.method_call.name_len == 7) {
                e->type = RS_TY_ENUM;
                e->struct_id = find_or_intern_option_ptr_enum(ctx->mod, pid,
                                                              is_mut);
            } else {
                e->type = RS_TY_PTR;
                e->struct_id = pid;
                e->elem_type = sl->elem_type;
                e->elem_struct_id = sl->elem_struct_id;
            }
            break;
        }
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
            if (ml == 9 && memcmp(mn, "size_hint", 9) == 0) {
                int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_USIZE, -1);
                RsTypeKind tt[2] = { RS_TY_USIZE, RS_TY_ENUM };
                int ts[2] = { -1, oeid };
                e->type = RS_TY_TUPLE;
                e->struct_id = rs_intern_tuple(ctx->mod, tt, ts, 2);
                break;
            }
            if (ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (ml == 7 && memcmp(mn, "collect", 7) == 0) {
                const RsSliceDef *sl = &ctx->mod->slices[recv->struct_id];
                if (e->type == RS_TY_STRUCT && e->struct_id >= 0 &&
                    (size_t)e->struct_id < ctx->mod->struct_count) {
                    e->elem_type = sl->elem_type;
                    e->elem_struct_id = sl->elem_struct_id;
                    break;
                }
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
            if (((ml == 9 && memcmp(mn, "to_string", 9) == 0) ||
                 (ml == 10 && memcmp(mn, "into_owned", 10) == 0)) &&
                e->u.method_call.args.count == 0) {
                int ssid = rs_find_struct(ctx->mod, "String", 6);
                if (ssid >= 0) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = ssid;
                    break;
                }
            }
            if (ml == 16 && memcmp(mn, "split_whitespace", 16) == 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = rs_intern_split_ws_iter(ctx->mod);
                e->elem_type = RS_TY_SLICE;
                e->elem_struct_id = -1;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            if ((ml == 8 && memcmp(mn, "as_bytes", 8) == 0) ||
                (ml == 12 && memcmp(mn, "as_bytes_mut", 12) == 0) ||
                (ml == 6 && memcmp(mn, "as_str", 6) == 0)) {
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
                e->struct_id = (ml == 8)
                    ? rs_intern_slice(ctx->mod, sl->elem_type,
                                      sl->elem_struct_id, true)
                    : rs_intern_slice(ctx->mod, sl->elem_type,
                                      sl->elem_struct_id, false);
                break;
            }
            if ((ml == 4 && memcmp(mn, "next", 4) == 0) ||
                (ml == 4 && memcmp(mn, "peek", 4) == 0) ||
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
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 14 &&
            memcmp(e->u.method_call.name, "partition_point", 14) == 0) {
            e->type = RS_TY_USIZE;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_SLICE && e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 6 &&
            memcmp(e->u.method_call.name, "concat", 6) == 0) {
            e->type = RS_TY_SLICE;
            e->elem_type = RS_TY_U8;
            e->elem_struct_id = -1;
            e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
            break;
        }
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 1 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "join", 4) == 0) {
            int ssid = rs_find_struct(ctx->mod, "String", 6);
            if (ssid >= 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = ssid;
                break;
            }
        }
        if ((recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY) &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "contains", 8) == 0) ||
             (e->u.method_call.name_len == 11 &&
              (memcmp(e->u.method_call.name, "starts_with", 11) == 0 ||
               memcmp(e->u.method_call.name, "ends_with", 9) == 0)) ||
             (e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "ends_with", 9) == 0))) {
            e->type = RS_TY_BOOL;
            e->struct_id = -1;
            break;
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
            if (e->u.method_call.name_len == 3) {
                const RsFn *cf = iter_closure(ctx->mod,
                                              e->u.method_call.args.items[0]);
                if (cf) {
                    int cfidx = (int)(cf - ctx->mod->fns);
                    if (cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, &ctx->mod->fns[cfidx]);
                    cf = &ctx->mod->fns[cfidx];
                    if (!rs_type_is_unresolved(cf->ret_type)) {
                        int nsid = rs_intern_slice(ctx->mod, cf->ret_type,
                                                   cf->ret_struct_id, false);
                        e->type = RS_TY_SLICE;
                        e->elem_type = cf->ret_type;
                        e->elem_struct_id = cf->ret_struct_id;
                        e->struct_id = nsid;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
            }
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
            char obuf[256];
            char sfx[192];
            rs_stable_type_suffix(ctx->mod, sfx, sizeof(sfx), RS_TY_PTR, pid,
                                  RS_TY_INFER, -1, 0, 0);
            int on = snprintf(obuf, sizeof(obuf), "Option__%s", sfx);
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
        if (recv->type == RS_TY_ARRAY &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 6 &&
              memcmp(e->u.method_call.name, "as_ptr", 6) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "as_mut_ptr", 10) == 0))) {
            bool is_mut = (e->u.method_call.name_len == 10);
            e->type = RS_TY_PTR;
            e->elem_type = recv->elem_type;
            e->elem_struct_id = recv->elem_struct_id;
            e->struct_id = rs_intern_ptr(ctx->mod, recv->elem_type,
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
                    bool guard_wrapper =
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RwLockReadGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RwLockWriteGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MutexGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedRwLockReadGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedRwLockWriteGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedMutexGuard") ||
                        is_synthetic_ref_guard(wsd->name, wsd->name_len);
                    bool wrapper =
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Arc") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Rc") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Box") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RefCell") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Lazy") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "OnceLock") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Mutex");
                    if (guard_wrapper) {
                        size_t ta = wsd->template_arg_count - 1;
                        dt = wsd->template_args[ta];
                        dsid = wsd->template_arg_sids[ta];
                        changed = true;
                    } else if (wrapper) {
                        size_t ta = 0;
                        if (type_name_starts_with_ident(wsd->name, wsd->name_len, "Mutex") &&
                            wsd->template_arg_count >= 2)
                            ta = wsd->template_arg_count - 1;
                        dt = wsd->template_args[ta];
                        dsid = wsd->template_arg_sids[ta];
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
        RsExpr container_view;
        RsExpr wrap_view;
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
                (aml == 6 && memcmp(amn, "to_vec", 6) == 0) ||
                (aml == 8 && memcmp(amn, "to_owned", 8) == 0) ||
                (aml == 5 && memcmp(amn, "drain", 5) == 0) ||
                (aml == 3 && memcmp(amn, "get", 3) == 0) ||
                (aml == 7 && memcmp(amn, "get_mut", 7) == 0) ||
                (aml == 3 && memcmp(amn, "pop", 3) == 0) ||
                (aml == 5 && memcmp(amn, "first", 5) == 0) ||
                (aml == 4 && memcmp(amn, "last", 4) == 0) ||
                (aml == 5 && memcmp(amn, "clear", 5) == 0) ||
                (aml == 7 && memcmp(amn, "replace", 7) == 0) ||
                (aml == 4 && memcmp(amn, "read", 4) == 0) ||
                (aml == 5 && memcmp(amn, "write", 5) == 0) ||
                (aml == 8 && memcmp(amn, "try_read", 8) == 0) ||
                (aml == 9 && memcmp(amn, "try_write", 9) == 0) ||
                (aml == 4 && memcmp(amn, "lock", 4) == 0) ||
                (aml == 8 && memcmp(amn, "try_lock", 8) == 0) ||
                (aml == 6 && memcmp(amn, "borrow", 6) == 0) ||
                (aml == 10 && memcmp(amn, "borrow_mut", 10) == 0);
            if (containerish) {
                container_view = *recv;
                container_view.type = RS_TY_STRUCT;
                container_view.struct_id = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
                recv = &container_view;
                e->u.method_call.recv_is_ref = true;
            }
        }
        {
            RsTypeKind wt = recv->type;
            int wsid = recv->struct_id;
            bool unwrapped = false;
            const char *wmn = e->u.method_call.name;
            size_t wml = e->u.method_call.name_len;
            bool wrapper_containerish =
                (wml == 3 && memcmp(wmn, "len", 3) == 0) ||
                (wml == 8 && memcmp(wmn, "is_empty", 8) == 0) ||
                (wml == 4 && memcmp(wmn, "iter", 4) == 0) ||
                (wml == 8 && memcmp(wmn, "iter_mut", 8) == 0) ||
                (wml == 9 && memcmp(wmn, "into_iter", 9) == 0) ||
                (wml == 8 && memcmp(wmn, "as_slice", 8) == 0) ||
                (wml == 12 && (memcmp(wmn, "as_slice_mut", 12) == 0 ||
                               memcmp(wmn, "as_mut_slice", 12) == 0)) ||
                (wml == 5 && memcmp(wmn, "drain", 5) == 0) ||
                (wml == 7 && (memcmp(wmn, "windows", 7) == 0 ||
                              memcmp(wmn, "rchunks", 7) == 0)) ||
                (wml == 6 && memcmp(wmn, "chunks", 6) == 0) ||
                (wml == 12 && memcmp(wmn, "chunks_exact", 12) == 0) ||
                (wml == 6 && memcmp(wmn, "to_vec", 6) == 0) ||
                (wml == 8 && memcmp(wmn, "to_owned", 8) == 0) ||
                (wml == 3 && memcmp(wmn, "get", 3) == 0) ||
                (wml == 7 && memcmp(wmn, "get_mut", 7) == 0) ||
                (wml == 3 && memcmp(wmn, "pop", 3) == 0) ||
                (wml == 5 && memcmp(wmn, "first", 5) == 0) ||
                (wml == 4 && memcmp(wmn, "last", 4) == 0) ||
                (wml == 5 && memcmp(wmn, "clear", 5) == 0) ||
                (wml == 7 && memcmp(wmn, "replace", 7) == 0) ||
                (wml == 4 && memcmp(wmn, "read", 4) == 0) ||
                (wml == 5 && memcmp(wmn, "write", 5) == 0) ||
                (wml == 8 && memcmp(wmn, "try_read", 8) == 0) ||
                (wml == 9 && memcmp(wmn, "try_write", 9) == 0) ||
                (wml == 4 && memcmp(wmn, "lock", 4) == 0) ||
                (wml == 8 && memcmp(wmn, "try_lock", 8) == 0) ||
                (wml == 6 && memcmp(wmn, "borrow", 6) == 0) ||
                (wml == 10 && memcmp(wmn, "borrow_mut", 10) == 0);
            bool lock_like =
                (wml == 4 && (memcmp(wmn, "read", 4) == 0 ||
                              memcmp(wmn, "lock", 4) == 0)) ||
                (wml == 5 && memcmp(wmn, "write", 5) == 0) ||
                (wml == 8 && (memcmp(wmn, "try_read", 8) == 0 ||
                              memcmp(wmn, "try_lock", 8) == 0)) ||
                (wml == 9 && memcmp(wmn, "try_write", 9) == 0) ||
                (wml == 6 && memcmp(wmn, "borrow", 6) == 0) ||
                (wml == 10 && memcmp(wmn, "borrow_mut", 10) == 0);
            bool refcell_method =
                (wml == 7 && memcmp(wmn, "replace", 7) == 0) ||
                (wml == 4 && memcmp(wmn, "swap", 4) == 0) ||
                (wml == 4 && memcmp(wmn, "take", 4) == 0) ||
                (wml == 3 && memcmp(wmn, "get", 3) == 0) ||
                (wml == 3 && memcmp(wmn, "set", 3) == 0);
            if (wrapper_containerish) {
                for (int wi = 0; wi < 4; wi++) {
                    if (wt != RS_TY_STRUCT || wsid < 0 ||
                        (size_t)wsid >= ctx->mod->struct_count)
                        break;
                    const RsStructDef *wsd = &ctx->mod->structs[wsid];
                    bool is_lazy = type_name_starts_with_ident(wsd->name, wsd->name_len, "Lazy");
                    bool is_mutex = type_name_starts_with_ident(wsd->name, wsd->name_len, "Mutex");
                    bool is_refcell = type_name_starts_with_ident(wsd->name, wsd->name_len, "RefCell");
                    bool is_guard =
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RwLockReadGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "RwLockWriteGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MutexGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedRwLockReadGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedRwLockWriteGuard") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "MappedMutexGuard") ||
                        is_synthetic_ref_guard(wsd->name, wsd->name_len);
                    bool wr = is_lazy || is_mutex || is_refcell || is_guard ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Box") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Arc") ||
                        type_name_starts_with_ident(wsd->name, wsd->name_len, "Rc");
                    if (!wr || wsd->template_arg_count < 1) break;
                    if ((lock_like || refcell_method) &&
                        (is_mutex || is_refcell)) break;
                    size_t wta = (is_guard || (is_mutex && wsd->template_arg_count >= 2))
                                     ? wsd->template_arg_count - 1 : 0;
                    wt = wsd->template_args[wta];
                    wsid = wsd->template_arg_sids[wta];
                    unwrapped = true;
                }
                if (unwrapped) {
                    wrap_view = *recv;
                    wrap_view.type = wt;
                    wrap_view.struct_id = wsid;
                    recv = &wrap_view;
                    e->u.method_call.recv_is_ref = true;
                    if (recv->type == RS_TY_SLICE)
                        goto retry_slice_method;
                }
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 6 &&
              memcmp(e->u.method_call.name, "to_vec", 6) == 0) ||
             (e->u.method_call.name_len == 8 &&
              memcmp(e->u.method_call.name, "to_owned", 8) == 0))) {
            const RsStructDef *csd = &ctx->mod->structs[recv->struct_id];
            if (type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "SmallVec")) {
                e->type = recv->type;
                e->struct_id = recv->struct_id;
                e->elem_type = recv->elem_type;
                e->elem_struct_id = recv->elem_struct_id;
                break;
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *lsd = &ctx->mod->structs[recv->struct_id];
            bool is_once = type_name_starts_with_ident(lsd->name, lsd->name_len,
                                                       "OnceLock") ||
                           type_name_starts_with_ident(lsd->name, lsd->name_len,
                                                       "LazyLock");
            if (is_once && lsd->template_arg_count >= 1) {
                RsTypeKind inner_t = lsd->template_args[lsd->template_arg_count - 1];
                int inner_sid = lsd->template_arg_sids[lsd->template_arg_count - 1];
                const char *on = e->u.method_call.name;
                size_t onl = e->u.method_call.name_len;
                size_t oac = e->u.method_call.args.count;
                if ((onl == 11 && memcmp(on, "get_or_init", 11) == 0 && oac == 1) ||
                    ((onl == 5 && memcmp(on, "force", 5) == 0) && oac == 0)) {
                    RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, inner_t, inner_sid, false);
                    e->elem_type = inner_t;
                    e->elem_struct_id = inner_sid;
                    e->u.method_call.recv_is_ref = true;
                    break;
                }
                if ((onl == 3 && memcmp(on, "get", 3) == 0 && oac == 0) ||
                    (onl == 7 && memcmp(on, "get_mut", 7) == 0 && oac == 0)) {
                    bool is_mut = onl == 7;
                    RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                    int pid = rs_intern_ptr(ctx->mod, inner_t, inner_sid, is_mut);
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_option_ptr_enum(ctx->mod, pid, is_mut);
                    e->u.method_call.recv_is_ref = true;
                    break;
                }
                if (onl == 14 && memcmp(on, "is_initialized", 14) == 0 && oac == 0) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    break;
                }
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "try_borrow", 10) == 0) ||
             (e->u.method_call.name_len == 14 &&
              memcmp(e->u.method_call.name, "try_borrow_mut", 14) == 0))) {
            bool tb_mut = e->u.method_call.name_len == 14;
            int gtpl = rs_find_struct(ctx->mod,
                                      tb_mut ? "RefMut" : "Ref",
                                      tb_mut ? 6 : 3);
            if (gtpl >= 0 && ctx->mod->structs[gtpl].type_param_count == 1) {
                int gsid = rs_instantiate_generic_struct(
                    ctx->mod, gtpl, recv->type, recv->struct_id, e->span);
                if (gsid >= 0) {
                    RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_result_enum(
                        ctx->mod, RS_TY_STRUCT, gsid, RS_TY_U8, -1);
                    e->u.method_call.recv_is_ref = true;
                    break;
                }
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            const RsStructDef *rsd = &ctx->mod->structs[recv->struct_id];
            const char *rmn = e->u.method_call.name;
            size_t rml = e->u.method_call.name_len;
            if (type_name_starts_with_ident(rsd->name, rsd->name_len, "RefCell") &&
                rsd->template_arg_count >= 1 &&
                e->u.method_call.args.count == 0 &&
                ((rml == 10 && memcmp(rmn, "try_borrow", 10) == 0) ||
                 (rml == 14 && memcmp(rmn, "try_borrow_mut", 14) == 0) ||
                 (rml == 6 && memcmp(rmn, "borrow", 6) == 0) ||
                 (rml == 10 && memcmp(rmn, "borrow_mut", 10) == 0))) {
                bool is_mut = (rml == 14 || rml == 10) &&
                              (memcmp(rmn, "try_borrow_mut", 14) == 0 ||
                               memcmp(rmn, "borrow_mut", 10) == 0);
                bool is_try = rml == 10 ? memcmp(rmn, "try_borrow", 10) == 0
                                        : rml == 14;
                int gtpl = rs_find_struct(ctx->mod,
                                          is_mut ? "RefMut" : "Ref",
                                          is_mut ? 6 : 3);
                if (gtpl >= 0 && ctx->mod->structs[gtpl].type_param_count == 1) {
                    int gsid = rs_instantiate_generic_struct(
                        ctx->mod, gtpl, rsd->template_args[0],
                        rsd->template_arg_sids[0], e->span);
                    if (gsid >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                        e->u.method_call.recv_is_ref = true;
                        if (is_try) {
                            e->type = RS_TY_ENUM;
                            e->struct_id = find_or_intern_result_enum(
                                ctx->mod, RS_TY_STRUCT, gsid, RS_TY_U8, -1);
                        } else {
                            e->type = RS_TY_STRUCT;
                            e->struct_id = gsid;
                        }
                        break;
                    }
                }
            }
            if (type_name_starts_with_ident(rsd->name, rsd->name_len, "RefCell") &&
                rsd->template_arg_count >= 1 &&
                ((rml == 7 && memcmp(rmn, "replace", 7) == 0) ||
                 (rml == 4 && memcmp(rmn, "swap", 4) == 0) ||
                 (rml == 4 && memcmp(rmn, "take", 4) == 0)) &&
                e->u.method_call.args.count == 1) {
                RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                e->u.method_call.recv_is_ref = true;
                e->type = rsd->template_args[0];
                e->struct_id = rsd->template_arg_sids[0];
                break;
            }
            if (type_name_starts_with_ident(rsd->name, rsd->name_len, "RwLock") &&
                rsd->template_arg_count >= 1 && e->u.method_call.args.count == 0 &&
                ((rml == 4 && memcmp(rmn, "read", 4) == 0) ||
                 (rml == 5 && memcmp(rmn, "write", 5) == 0) ||
                 (rml == 8 && memcmp(rmn, "try_read", 8) == 0) ||
                 (rml == 9 && memcmp(rmn, "try_write", 9) == 0))) {
                bool is_write = (rml == 5 && memcmp(rmn, "write", 5) == 0) ||
                                (rml == 9 && memcmp(rmn, "try_write", 9) == 0);
                bool is_try = (rml == 8 && memcmp(rmn, "try_read", 8) == 0) ||
                              (rml == 9 && memcmp(rmn, "try_write", 9) == 0);
                const char *gtn = is_write ? "RwLockWriteGuard" : "RwLockReadGuard";
                size_t gtnl = is_write ? 16 : 15;
                int gtpl = -1;
                if (rsd->template_arg_count >= 2) {
                    for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                        const RsStructDef *gsd = &ctx->mod->structs[si];
                        if (!gsd->is_instance && gsd->type_param_count == 2 &&
                            type_name_starts_with_ident(gsd->name, gsd->name_len, gtn)) {
                            gtpl = (int)si;
                            break;
                        }
                    }
                }
                if (gtpl >= 0 && rsd->template_arg_count >= 2) {
                    RsTypeKind targs[2] = { rsd->template_args[0], rsd->template_args[1] };
                    int tsids[2] = { rsd->template_arg_sids[0], rsd->template_arg_sids[1] };
                    size_t tcargs[2] = {0, 0};
                    int gsid = rs_intern_generic_struct_n(ctx->mod, gtpl, targs,
                                                          tsids, tcargs, 2, e->span);
                    if (gsid >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                        if (is_try) {
                            int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_STRUCT, gsid);
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                        } else {
                            e->type = RS_TY_STRUCT;
                            e->struct_id = gsid;
                        }
                        e->u.method_call.recv_is_ref = true;
                        break;
                    }
                }
                if (gtpl < 0)
                    gtpl = rs_find_struct(ctx->mod, gtn, gtnl);
                if (gtpl >= 0 && ctx->mod->structs[gtpl].type_param_count == 1) {
                    size_t ta = rsd->template_arg_count - 1;
                    int gsid = rs_instantiate_generic_struct(
                        ctx->mod, gtpl, rsd->template_args[ta],
                        rsd->template_arg_sids[ta], e->span);
                    if (gsid >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_SHARED_POINTER, e->span);
                        if (is_try) {
                            int oeid = find_or_intern_option_enum(ctx->mod, RS_TY_STRUCT, gsid);
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                        } else {
                            e->type = RS_TY_STRUCT;
                            e->struct_id = gsid;
                        }
                        e->u.method_call.recv_is_ref = true;
                        break;
                    }
                }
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
            bool is_smallvec = type_name_starts_with_ident(csd->name, csd->name_len, "SmallVec");
            size_t elem_arg = is_map_container ? 1 : 0;
            if (csd->template_arg_count > elem_arg) {
                cety = csd->template_args[elem_arg];
                cesid = csd->template_arg_sids[elem_arg];
                if (is_smallvec && cety == RS_TY_ARRAY) {
                    cety = csd->template_arg_elem_types[elem_arg];
                    cesid = csd->template_arg_elem_sids[elem_arg];
                }
                has_elem = !rs_type_is_unresolved(cety);
            }
            const char *cmn = e->u.method_call.name;
            size_t cml = e->u.method_call.name_len;
            bool is_container =
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "SmallVec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Slab") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "HashMap") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "BTreeMap") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "String") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Box") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Arc") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "Rc");
            if (type_name_starts_with_ident(csd->name, csd->name_len, "String") &&
                e->u.method_call.args.count == 1 &&
                ((cml == 8 && memcmp(cmn, "contains", 8) == 0) ||
                 (cml == 11 && memcmp(cmn, "starts_with", 11) == 0) ||
                 (cml == 9 && memcmp(cmn, "ends_with", 9) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (type_name_starts_with_ident(csd->name, csd->name_len, "String") &&
                e->u.method_call.args.count == 0 &&
                cml == 16 && memcmp(cmn, "split_whitespace", 16) == 0) {
                e->type = RS_TY_STRUCT;
                e->struct_id = rs_intern_split_ws_iter(ctx->mod);
                e->elem_type = RS_TY_SLICE;
                e->elem_struct_id = -1;
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (type_name_starts_with_ident(csd->name, csd->name_len, "String") &&
                e->u.method_call.args.count == 0 &&
                ((cml == 6 && memcmp(cmn, "as_str", 6) == 0) ||
                 (cml == 8 && memcmp(cmn, "as_bytes", 8) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->type = RS_TY_SLICE;
                e->elem_type = RS_TY_U8;
                e->elem_struct_id = -1;
                e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = true;
                break;
            }
            if (is_container && e->u.method_call.args.count == 1 &&
                e->u.method_call.name_len == 4 &&
                memcmp(e->u.method_call.name, "join", 4) == 0) {
                int ssid = rs_find_struct(ctx->mod, "String", 6);
                if (ssid >= 0) {
                    e->type = RS_TY_STRUCT;
                    e->struct_id = ssid;
                    break;
                }
            }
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
            if (is_map_container &&
                type_name_starts_with_ident(csd->name, csd->name_len,
                                            "HashMap") &&
                e->u.method_call.args.count == 0 &&
                ((cml == 3 && memcmp(cmn, "len", 3) == 0) ||
                 (cml == 8 && memcmp(cmn, "is_empty", 8) == 0) ||
                 (cml == 5 && memcmp(cmn, "clear", 5) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->u.method_call.recv_struct_id = recv->struct_id;
                e->u.method_call.recv_is_ref = true;
                if (cml == 5) {
                    e->type = RS_TY_VOID;
                    e->struct_id = -1;
                } else if (cml == 8) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                } else {
                    e->type = RS_TY_USIZE;
                    e->struct_id = -1;
                }
                break;
            }
            if (is_map_container &&
                type_name_starts_with_ident(csd->name, csd->name_len,
                                            "HashMap") &&
                ((cml == 6 && memcmp(cmn, "insert", 6) == 0 &&
                  e->u.method_call.args.count == 2) ||
                 (cml == 12 && memcmp(cmn, "contains_key", 12) == 0 &&
                  e->u.method_call.args.count == 1) ||
                 (cml == 6 && memcmp(cmn, "remove", 6) == 0 &&
                  e->u.method_call.args.count == 1) ||
                 (cml == 3 && memcmp(cmn, "get", 3) == 0 &&
                  e->u.method_call.args.count == 1) ||
                 (cml == 7 && memcmp(cmn, "get_mut", 7) == 0 &&
                  e->u.method_call.args.count == 1))) {
                /* HashMap<K, V> method typing: derive K/V from the
                 * instance when known, else from the arguments, and
                 * refine the receiver to the concrete instance. */
                RsTypeKind kt9 = RS_TY_INFER;
                int ksid9 = -1;
                RsTypeKind vt9 = cety;
                int vsid9 = cesid;
                bool have_kv9 = csd->template_arg_count >= 2;
                if (have_kv9) {
                    kt9 = csd->template_args[0];
                    ksid9 = csd->template_arg_sids[0];
                }
                if (!rs_type_is_unresolved(kt9))
                    contextualize_arg(ctx, e->u.method_call.args.items[0],
                                      kt9, ksid9);
                check_expr(ctx, e->u.method_call.args.items[0]);
                if (!have_kv9) {
                    kt9 = e->u.method_call.args.items[0]->type;
                    ksid9 = e->u.method_call.args.items[0]->struct_id;
                    if (cml == 6 && memcmp(cmn, "insert", 6) == 0 &&
                        e->u.method_call.args.count == 2) {
                        check_expr(ctx, e->u.method_call.args.items[1]);
                        vt9 = e->u.method_call.args.items[1]->type;
                        vsid9 = e->u.method_call.args.items[1]->struct_id;
                    }
                    if (!rs_type_is_unresolved(kt9) && kt9 != RS_TY_VOID) {
                        RsTypeKind targs9[2] = { kt9, vt9 };
                        int sids9[2] = { ksid9, vsid9 };
                        size_t carr9[2] = {0, 0};
                        int tpl_sid9 = csd->is_instance ? csd->template_sid
                                                       : recv->struct_id;
                        int inst9 = rs_intern_generic_struct_n(
                            ctx->mod, tpl_sid9, targs9, sids9, carr9, 2,
                            e->span);
                        if (inst9 >= 0) {
                            refine_local_binding_type(
                                ctx, e->u.method_call.receiver,
                                RS_TY_STRUCT, inst9);
                            e->u.method_call.recv_struct_id = inst9;
                        } else {
                            e->u.method_call.recv_struct_id =
                                recv->struct_id;
                        }
                    } else {
                        e->u.method_call.recv_struct_id = recv->struct_id;
                    }
                } else {
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    if (cml == 6 && memcmp(cmn, "insert", 6) == 0)
                        contextualize_arg(ctx, e->u.method_call.args.items[1],
                                          vt9, vsid9), check_expr(ctx, e->u.method_call.args.items[1]);
                }
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                e->u.method_call.recv_is_ref = true;
                if (cml == 12) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                } else if (cml == 3 || cml == 7) {
                    bool is_mut9 = cml == 7;
                    if (!is_mut9 &&
                        (vt9 == RS_TY_SLICE || vt9 == RS_TY_ARRAY)) {
                        /* &slice/&array payloads fetch as fat pairs in
                         * this IR; a by-value Option<V> payload loads
                         * the pair from the bucket correctly. */
                        e->type = RS_TY_ENUM;
                        e->struct_id =
                            find_or_intern_option_enum(ctx->mod, vt9, vsid9);
                    } else {
                        int pid9 = rs_intern_ptr(ctx->mod, vt9, vsid9, is_mut9);
                        e->type = RS_TY_ENUM;
                        e->struct_id =
                            find_or_intern_option_ptr_enum(ctx->mod, pid9, is_mut9);
                    }
                } else {
                    e->type = RS_TY_ENUM;
                    e->struct_id =
                        find_or_intern_option_enum(ctx->mod, vt9, vsid9);
                }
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
                ((cml == 6 && memcmp(cmn, "remove", 6) == 0) ||
                 (cml == 11 && memcmp(cmn, "swap_remove", 11) == 0))) {
                RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                if (is_map_container) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = find_or_intern_option_enum(ctx->mod, cety, cesid);
                } else {
                    e->type = cety;
                    e->struct_id = cesid;
                }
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
            if (is_smallvec && e->u.method_call.args.count >= 1 &&
                ((cml == 4 && memcmp(cmn, "push", 4) == 0) ||
                 (cml == 9 && memcmp(cmn, "push_back", 9) == 0) ||
                 (cml == 10 && memcmp(cmn, "push_front", 10) == 0)) &&
                e->u.method_call.receiver &&
                e->u.method_call.receiver->kind == RS_EXPR_VAR &&
                csd->template_arg_count >= 1 &&
                csd->template_args[0] == RS_TY_ARRAY) {
                const RsExpr *arg = e->u.method_call.args.items[0];
                if (arg && !rs_type_is_unresolved(arg->type) &&
                    arg->type != RS_TY_VOID) {
                    size_t alen = csd->template_arg_array_lens[0];
                    if (!alen) alen = 8;
                    int tpl_sid = csd->is_instance ? csd->template_sid : recv->struct_id;
                    int nsid = rs_intern_generic_struct_array1(ctx->mod, tpl_sid,
                                                               arg->type, arg->struct_id,
                                                               alen, e->span);
                    if (nsid >= 0) {
                        refine_local_binding_type(ctx, e->u.method_call.receiver,
                                                  RS_TY_STRUCT, nsid);
                        e->u.method_call.recv_struct_id = nsid;
                        e->type = RS_TY_VOID;
                        e->struct_id = -1;
                        break;
                    }
                }
            }
            bool is_vec_like =
                type_name_starts_with_ident(csd->name, csd->name_len, "Vec") ||
                type_name_starts_with_ident(csd->name, csd->name_len, "VecDeque");
            if (is_vec_like && e->u.method_call.args.count == 0) {
                if ((cml == 3 && memcmp(cmn, "len", 3) == 0) ||
                    (cml == 8 && memcmp(cmn, "capacity", 8) == 0)) {
                    e->type = RS_TY_USIZE;
                    e->struct_id = -1;
                    break;
                }
                if (cml == 8 && memcmp(cmn, "is_empty", 8) == 0) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    break;
                }
                if ((cml == 5 && memcmp(cmn, "clear", 5) == 0) ||
                    (cml == 7 && memcmp(cmn, "reverse", 7) == 0) ||
                    (cml == 4 && memcmp(cmn, "sort", 4) == 0) ||
                    (cml == 13 && memcmp(cmn, "sort_unstable", 13) == 0)) {
                    e->type = RS_TY_VOID;
                    e->struct_id = -1;
                    break;
                }
                if ((cml == 5 && memcmp(cmn, "clone", 5) == 0) ||
                    (cml == 6 && memcmp(cmn, "to_vec", 6) == 0) ||
                    (cml == 8 && memcmp(cmn, "to_owned", 8) == 0)) {
                    e->type = recv->type;
                    e->struct_id = recv->struct_id;
                    break;
                }
            }
            if (is_vec_like && e->u.method_call.args.count == 1) {
                const char *vmn = e->u.method_call.name;
                size_t vml = e->u.method_call.name_len;
                if (((vml == 17 && memcmp(vmn, "extend_from_slice", 17) == 0) ||
                     (vml == 6 && memcmp(vmn, "extend", 6) == 0) ||
                     (vml == 6 && memcmp(vmn, "append", 6) == 0)) &&
                    e->u.method_call.receiver &&
                    e->u.method_call.receiver->kind == RS_EXPR_VAR) {
                    const RsExpr *arg = e->u.method_call.args.items[0];
                    RsTypeKind aet = RS_TY_INFER;
                    int aesid = -1;
                    RsTypeKind at = arg ? arg->type : RS_TY_INFER;
                    int asid = arg ? arg->struct_id : -1;
                    if (at == RS_TY_SLICE && asid >= 0 &&
                        (size_t)asid < ctx->mod->slice_count) {
                        aet = ctx->mod->slices[asid].elem_type;
                        aesid = ctx->mod->slices[asid].elem_struct_id;
                    } else if (at == RS_TY_ARRAY && arg) {
                        aet = arg->elem_type;
                        aesid = arg->elem_struct_id;
                    } else if (at == RS_TY_STRUCT && asid >= 0 &&
                               (size_t)asid < ctx->mod->struct_count) {
                        const RsStructDef *asd = &ctx->mod->structs[asid];
                        if (asd->template_arg_count >= 1 &&
                            type_name_starts_with_ident(asd->name, asd->name_len, "Vec")) {
                            aet = asd->template_args[0];
                            aesid = asd->template_arg_sids[0];
                        }
                    } else if (at == RS_TY_PTR && asid >= 0 &&
                               (size_t)asid < ctx->mod->ptr_count) {
                        const RsPtrDef *apd = &ctx->mod->ptrs[asid];
                        if (apd->elem_type == RS_TY_SLICE &&
                            apd->elem_struct_id >= 0 &&
                            (size_t)apd->elem_struct_id < ctx->mod->slice_count) {
                            aet = ctx->mod->slices[apd->elem_struct_id].elem_type;
                            aesid = ctx->mod->slices[apd->elem_struct_id].elem_struct_id;
                        } else if (apd->elem_type == RS_TY_STRUCT &&
                                   apd->elem_struct_id >= 0 &&
                                   (size_t)apd->elem_struct_id < ctx->mod->struct_count) {
                            const RsStructDef *asd =
                                &ctx->mod->structs[apd->elem_struct_id];
                            if (asd->template_arg_count >= 1 &&
                                type_name_starts_with_ident(asd->name, asd->name_len, "Vec")) {
                                aet = asd->template_args[0];
                                aesid = asd->template_arg_sids[0];
                            } else if (asd->template_arg_count >= 1 &&
                                       (type_name_starts_with_ident(asd->name, asd->name_len, "Box") ||
                                        type_name_starts_with_ident(asd->name, asd->name_len, "Arc") ||
                                        type_name_starts_with_ident(asd->name, asd->name_len, "Rc"))) {
                                RsTypeKind ity = asd->template_args[0];
                                int isid = asd->template_arg_sids[0];
                                if (ity == RS_TY_SLICE && isid >= 0 &&
                                    (size_t)isid < ctx->mod->slice_count) {
                                    aet = ctx->mod->slices[isid].elem_type;
                                    aesid = ctx->mod->slices[isid].elem_struct_id;
                                } else if (ity == RS_TY_ARRAY) {
                                    aet = asd->template_arg_elem_types[0];
                                    aesid = asd->template_arg_elem_sids[0];
                                }
                            }
                        } else if (apd->elem_type == RS_TY_ARRAY && arg) {
                            aet = arg->elem_type;
                            aesid = arg->elem_struct_id;
                        }
                    }
                    if (!rs_type_is_unresolved(aet)) {
                        int tpl_sid = csd->is_instance ? csd->template_sid
                                                       : recv->struct_id;
                        if (tpl_sid >= 0 && (size_t)tpl_sid < ctx->mod->struct_count &&
                            ctx->mod->structs[tpl_sid].type_param_count == 1) {
                            int nsid = rs_intern_generic_struct1(ctx->mod, tpl_sid,
                                                                 aet, aesid, e->span);
                            if (nsid >= 0 && nsid != recv->struct_id) {
                                refine_local_binding_type(ctx,
                                    e->u.method_call.receiver, RS_TY_STRUCT, nsid);
                                const RsSym *vs = find_sym(ctx,
                                    e->u.method_call.receiver->u.var.name,
                                    e->u.method_call.receiver->u.var.len);
                                if (vs && vs->decl && vs->decl->kind == RS_STMT_LET) {
                                    RsExpr *vi = vs->decl->u.let_s.init;
                                    if (vi && vi->kind == RS_EXPR_VEC_LIT) {
                                        vi->type = RS_TY_STRUCT;
                                        vi->struct_id = nsid;
                                        vi->elem_type = aet;
                                        vi->elem_struct_id = aesid;
                                    }
                                }
                                recv = e->u.method_call.receiver;
                                e->u.method_call.recv_struct_id = nsid;
                            }
                        }
                    }
                }
                if ((cml == 8 && memcmp(cmn, "truncate", 8) == 0) ||
                    (cml == 6 && memcmp(cmn, "retain", 6) == 0) ||
                    (cml == 10 && memcmp(cmn, "retain_mut", 10) == 0) ||
                    (cml == 6 && memcmp(cmn, "extend", 6) == 0) ||
                    (cml == 17 && memcmp(cmn, "extend_from_slice", 17) == 0) ||
                    (cml == 6 && memcmp(cmn, "append", 6) == 0) ||
                    (cml == 7 && memcmp(cmn, "sort_by", 7) == 0)) {
                    e->type = RS_TY_VOID;
                    e->struct_id = -1;
                    break;
                }
                if ((cml == 8 && memcmp(cmn, "contains", 8) == 0) ||
                    (cml == 11 && memcmp(cmn, "starts_with", 11) == 0) ||
                    (cml == 9 && memcmp(cmn, "ends_with", 9) == 0)) {
                    e->type = RS_TY_BOOL;
                    e->struct_id = -1;
                    break;
                }
            }
            if (is_vec_like && e->u.method_call.args.count == 2 &&
                cml == 6 && memcmp(cmn, "insert", 6) == 0) {
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                break;
            }
            if (is_container && e->u.method_call.args.count == 2 &&
                cml == 6 && memcmp(cmn, "resize", 6) == 0 &&
                e->u.method_call.receiver &&
                e->u.method_call.receiver->kind == RS_EXPR_VAR &&
                (csd->template_arg_count >= 1 || csd->type_param_count >= 1)) {
                const RsExpr *arg = e->u.method_call.args.items[1];
                int tpl_sid = csd->is_instance ? csd->template_sid
                                               : recv->struct_id;
                if (tpl_sid >= 0 && (size_t)tpl_sid < ctx->mod->struct_count &&
                    ctx->mod->structs[tpl_sid].type_param_count == 1 &&
                    arg && !rs_type_is_unresolved(arg->type)) {
                    int nsid = rs_intern_generic_struct1(ctx->mod, tpl_sid,
                                                         arg->type,
                                                         arg->struct_id,
                                                         e->span);
                    if (nsid >= 0) {
                        RS_SHIM(RS_SHIM_CHECK_CONTAINER_METHODS, e->span);
                        refine_local_binding_type(ctx,
                            e->u.method_call.receiver, RS_TY_STRUCT, nsid);
                        const RsSym *rs2 = find_sym(ctx,
                            e->u.method_call.receiver->u.var.name,
                            e->u.method_call.receiver->u.var.len);
                        if (rs2 && rs2->decl &&
                            rs2->decl->kind == RS_STMT_LET &&
                            rs2->decl->u.let_s.init) {
                            RsExpr *vi = rs2->decl->u.let_s.init;
                            if (vi->kind == RS_EXPR_VEC_LIT) {
                                vi->type = RS_TY_STRUCT;
                                vi->struct_id = nsid;
                                rs2->decl->u.let_s.type = RS_TY_STRUCT;
                                rs2->decl->u.let_s.struct_id = nsid;
                            }
                        }
                        e->u.method_call.recv_struct_id = nsid;
                        e->type = RS_TY_VOID;
                        e->struct_id = -1;
                        break;
                    }
                }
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
            e->u.method_call.name_len == 16 &&
            memcmp(e->u.method_call.name, "byte_offset_from", 16) == 0 &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
            e->type = RS_TY_ISIZE;
            e->struct_id = -1;
            break;
        }
        if (recv->type == RS_TY_PTR &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 10 &&
            memcmp(e->u.method_call.name, "is_aligned", 10) == 0 &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
            e->type = RS_TY_BOOL;
            e->struct_id = -1;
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
        if (recv->type == RS_TY_PTR &&
            e->u.method_call.args.count == 0 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "cast", 4) == 0 &&
            e->explicit_type_count == 1 &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
            bool is_mut = recv->struct_id >= 0 &&
                          (size_t)recv->struct_id < ctx->mod->ptr_count &&
                          ctx->mod->ptrs[recv->struct_id].is_mut;
            e->type = RS_TY_PTR;
            e->elem_type = e->explicit_types[0];
            e->elem_struct_id = e->explicit_sids[0];
            e->struct_id = rs_intern_ptr(ctx->mod, e->explicit_types[0],
                                         e->explicit_sids[0], is_mut);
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
        if (recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) {
            const char *pmn = e->u.method_call.name;
            size_t pml = e->u.method_call.name_len;
            const char *rtn = rs_type_name(recv->type);
            char pfm[160];
            int pfl = snprintf(pfm, sizeof(pfm), "%s__%.*s", rtn,
                               (int)(pml < 100 ? pml : 100), pmn);
            const RsFn *pfmfn = (pfl > 0 && (size_t)pfl < sizeof(pfm))
                                    ? find_fn(ctx->mod, pfm, (size_t)pfl) : NULL;
            if (!pfmfn) {
                /* Same-width alias impls: `impl Foo for isize` serves i64
                 * receivers (and usize/u64 likewise). */
                const char *aliasn = NULL;
                if (recv->type == RS_TY_I64) aliasn = "isize";
                else if (recv->type == RS_TY_ISIZE) aliasn = "i64";
                else if (recv->type == RS_TY_U64) aliasn = "usize";
                else if (recv->type == RS_TY_USIZE) aliasn = "u64";
                if (aliasn) {
                    int afl = snprintf(pfm, sizeof(pfm), "%s__%.*s", aliasn,
                                       (int)(pml < 100 ? pml : 100), pmn);
                    pfmfn = (afl > 0 && (size_t)afl < sizeof(pfm))
                                ? find_fn(ctx->mod, pfm, (size_t)afl) : NULL;
                }
            }
            if (pfmfn && pfmfn->is_trait_impl &&
                primitive_intrinsic_method(pmn, pml))
                pfmfn = NULL;
            if (pfmfn && pfmfn->module_id >= 0 &&
                !rs_module_crate_in_lower_deps(pfmfn->module_id))
                pfmfn = NULL;
            if (pfmfn && pfmfn->param_count == e->u.method_call.args.count + 1) {
                e->callee = pfmfn;
                e->type = pfmfn->ret_type;
                e->struct_id = pfmfn->ret_struct_id;
                e->u.method_call.recv_struct_id = -1;
                e->u.method_call.recv_is_ref = pfmfn->params[0].is_ref;
                break;
            }
            if (recv->type == RS_TY_BOOL && pml == 4 &&
                memcmp(pmn, "then", 4) == 0 &&
                e->u.method_call.args.count == 1) {
                const RsExpr *carg = e->u.method_call.args.items[0];
                const RsFn *cf = iter_closure(ctx->mod, carg);
                RsTypeKind rty = RS_TY_UNKNOWN;
                int rsid = -1;
                if (cf) {
                    int cfidx = (int)(cf - ctx->mod->fns);
                    if (cf->inferred_ret && !cf->checked)
                        check_fn_once(ctx->mod, &ctx->mod->fns[cfidx]);
                    cf = &ctx->mod->fns[cfidx];
                    rty = cf->ret_type;
                    rsid = cf->ret_struct_id;
                } else if (carg) {
                    rty = carg->type;
                    rsid = carg->struct_id;
                }
                if (!rs_type_is_unresolved(rty) && rty != RS_TY_VOID) {
                    int oeid = find_or_intern_option_enum(ctx->mod, rty, rsid);
                    if (oeid >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = oeid;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            if (pml >= 3 && memcmp(pmn, "to_", 3) == 0) {
                RsTypeKind tgt = rs_parse_type_name(pmn + 3, pml - 3);
                if (tgt >= RS_TY_I8 && tgt <= RS_TY_F64) {
                    int oeid = find_or_intern_option_enum(ctx->mod, tgt, -1);
                    e->type = RS_TY_ENUM;
                    e->struct_id = oeid;
                    break;
                }
            }
            if ((pml >= 3 && memcmp(pmn, "is_", 3) == 0) ||
                (pml >= 4 && memcmp(pmn, "has_", 4) == 0)) {
                e->type = RS_TY_BOOL;
                e->struct_id = -1;
                break;
            }
            if (pml == 8 && memcmp(pmn, "classify", 8) == 0) {
                int feid = rs_find_enum(ctx->mod, "FpCategory", 10);
                if (feid < 0) {
                    for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                        const RsEnumDef *fed = &ctx->mod->enums[ei];
                        if (fed->name_len >= 10 &&
                            memcmp(fed->name + fed->name_len - 10,
                                   "FpCategory", 10) == 0) {
                            feid = (int)ei;
                            break;
                        }
                    }
                }
                if (feid >= 0) {
                    e->type = RS_TY_ENUM;
                    e->struct_id = feid;
                    break;
                }
            }
            bool float_recv = recv->type == RS_TY_F32 || recv->type == RS_TY_F64;
            bool int_recv = recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128;
            if ((float_recv &&
                 ((pml == 5 && memcmp(pmn, "floor", 5) == 0) ||
                  (pml == 4 && memcmp(pmn, "ceil", 4) == 0) ||
                  (pml == 5 && memcmp(pmn, "round", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "trunc", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "fract", 5) == 0) ||
                  (pml == 3 && memcmp(pmn, "abs", 3) == 0) ||
                  (pml == 6 && memcmp(pmn, "signum", 6) == 0) ||
                  (pml == 4 && memcmp(pmn, "sqrt", 4) == 0) ||
                  (pml == 3 && memcmp(pmn, "exp", 3) == 0) ||
                  (pml == 4 && memcmp(pmn, "exp2", 4) == 0) ||
                  (pml == 2 && memcmp(pmn, "ln", 2) == 0) ||
                  (pml == 3 && memcmp(pmn, "log", 3) == 0) ||
                  (pml == 4 && memcmp(pmn, "log2", 4) == 0) ||
                  (pml == 5 && memcmp(pmn, "log10", 5) == 0) ||
                  (pml == 3 && memcmp(pmn, "sin", 3) == 0) ||
                  (pml == 3 && memcmp(pmn, "cos", 3) == 0) ||
                  (pml == 3 && memcmp(pmn, "tan", 3) == 0) ||
                  (pml == 4 && memcmp(pmn, "asin", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "acos", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "atan", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "sinh", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "cosh", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "tanh", 4) == 0) ||
                  (pml == 5 && memcmp(pmn, "asinh", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "acosh", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "atanh", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "recip", 5) == 0) ||
                  (pml == 10 && memcmp(pmn, "to_degrees", 10) == 0) ||
                  (pml == 10 && memcmp(pmn, "to_radians", 10) == 0) ||
                  (pml == 6 && memcmp(pmn, "exp_m1", 6) == 0) ||
                  (pml == 5 && memcmp(pmn, "ln_1p", 5) == 0) ||
                  (pml == 4 && memcmp(pmn, "cbrt", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "powi", 4) == 0) ||
                  (pml == 4 && memcmp(pmn, "powf", 4) == 0) ||
                  (pml == 5 && memcmp(pmn, "atan2", 5) == 0) ||
                  (pml == 5 && memcmp(pmn, "hypot", 5) == 0) ||
                  (pml == 8 && memcmp(pmn, "copysign", 8) == 0) ||
                  (pml == 7 && memcmp(pmn, "mul_add", 7) == 0) ||
                  (pml == 7 && memcmp(pmn, "abs_sub", 7) == 0))) ||
                (int_recv &&
                 ((pml == 3 && memcmp(pmn, "abs", 3) == 0) ||
                  (pml == 6 && memcmp(pmn, "signum", 6) == 0) ||
                  (pml == 3 && memcmp(pmn, "pow", 3) == 0) ||
                  (pml == 17 && memcmp(pmn, "next_power_of_two", 17) == 0) ||
                  (pml == 10 && memcmp(pmn, "div_euclid", 10) == 0) ||
                  (pml == 10 && memcmp(pmn, "rem_euclid", 10) == 0)))) {
                e->type = recv->type;
                e->struct_id = -1;
                break;
            }
            if (int_recv &&
                ((pml == 12 && memcmp(pmn, "leading_ones", 12) == 0) ||
                 (pml == 13 && memcmp(pmn, "trailing_ones", 13) == 0) ||
                 (pml == 5 && memcmp(pmn, "ilog2", 5) == 0))) {
                e->type = RS_TY_U32;
                e->struct_id = -1;
                break;
            }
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
        if (((recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128) ||
             recv->type == RS_TY_F32 || recv->type == RS_TY_F64) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "clamp", 5) == 0) {
            e->type = recv->type;
            e->struct_id = -1;
            break;
        }
        if (((recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128) ||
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
            if ((is_int_only && recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128) ||
                is_minmax) {
                e->type = recv->type;
                e->struct_id = -1;
                break;
            }
            bool is_checked =
                recv->type >= RS_TY_I8 && recv->type <= RS_TY_U128 &&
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
            {
                /* unwrap typing must not depend on whether a core
                 * Result/Option template fn happens to exist: when
                 * it does, the gate below skips this whole block and
                 * generic specialization binds the payload type
                 * wrongly (e.g. Result<ExitStatus> unwrap came back
                 * SLICE). Type it directly from the payload variant. */
                int sv9 = rs_find_enum_variant(ed, "Some", 4);
                int ok9 = rs_find_enum_variant(ed, "Ok", 2);
                int pv9 = sv9 >= 0 ? sv9 : ok9;
                if (pv9 >= 0 && e->u.method_call.args.count == 0 &&
                    ((ml == 6 && memcmp(mn, "unwrap", 6) == 0) ||
                     (ml == 16 && memcmp(mn, "unwrap_unchecked", 16) == 0))) {
                    e->type = ed->variants[pv9].payload_type;
                    e->struct_id = ed->variants[pv9].payload_struct_id;
                    e->elem_type = ed->variants[pv9].payload_elem_type;
                    e->elem_struct_id = ed->variants[pv9].payload_elem_struct_id;
                    e->array_len = ed->variants[pv9].payload_array_len;
                    e->array_inner_len = ed->variants[pv9].payload_array_inner_len;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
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
                if (ac == 0 && ml == 7 && memcmp(mn, "flatten", 7) == 0 &&
                    some_v >= 0 && none_v >= 0) {
                    RsTypeKind ipt = ed->variants[some_v].payload_type;
                    int ipsid = ed->variants[some_v].payload_struct_id;
                    if (ipt == RS_TY_ENUM && ipsid >= 0 &&
                        (size_t)ipsid < ctx->mod->enum_count &&
                        type_name_starts_with_ident(ctx->mod->enums[ipsid].name,
                                                    ctx->mod->enums[ipsid].name_len,
                                                    "Option")) {
                        RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                        e->type = RS_TY_ENUM;
                        e->struct_id = ipsid;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        break;
                    }
                }
                if (ac == 0 && some_v >= 0 && ok_v < 0 &&
                    ((ml == 6 && memcmp(mn, "copied", 6) == 0) ||
                     (ml == 6 && memcmp(mn, "cloned", 6) == 0))) {
                    RsTypeKind pty = ed->variants[some_v].payload_type;
                    int psid = ed->variants[some_v].payload_struct_id;
                    RsTypeKind rty = pty;
                    int rsid = psid;
                    if (ml == 6 && memcmp(mn, "copied", 6) == 0 &&
                        pty == RS_TY_PTR && psid >= 0 &&
                        (size_t)psid < ctx->mod->ptr_count) {
                        rty = ctx->mod->ptrs[psid].elem_type;
                        rsid = ctx->mod->ptrs[psid].elem_struct_id;
                    }
                    if (!rs_type_is_unresolved(rty)) {
                        int oeid = find_or_intern_option_enum(ctx->mod, rty, rsid);
                        if (oeid >= 0) {
                            RS_SHIM(RS_SHIM_CHECK_PROJECTION_METHODS, e->span);
                            e->type = RS_TY_ENUM;
                            e->struct_id = oeid;
                            e->u.method_call.recv_struct_id = recv->struct_id;
                            break;
                        }
                    }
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
                if (some_v >= 0 && none_v >= 0 && ac == 1 &&
                    ((ml == 5 && memcmp(mn, "ok_or", 5) == 0) ||
                     (ml == 10 && memcmp(mn, "ok_or_else", 10) == 0))) {
                    const RsExpr *arg = e->u.method_call.args.items[0];
                    RsTypeKind ety = RS_TY_UNKNOWN;
                    int esid = -1;
                    if (ml == 5) {
                        ety = arg ? arg->type : RS_TY_UNKNOWN;
                        esid = arg ? arg->struct_id : -1;
                    } else {
                        const RsFn *cf = iter_closure(ctx->mod, arg);
                        if (cf) {
                            if (cf->inferred_ret && !cf->checked)
                                check_fn_once(ctx->mod, (RsFn *)cf);
                            if (!rs_type_is_unresolved(cf->ret_type) &&
                                cf->ret_type != RS_TY_VOID) {
                                ety = cf->ret_type;
                                esid = cf->ret_struct_id;
                            }
                        }
                    }
                    int rid = find_or_intern_result_enum(
                        ctx->mod, ed->variants[some_v].payload_type,
                        ed->variants[some_v].payload_struct_id, ety, esid);
                    e->type = RS_TY_ENUM;
                    e->struct_id = rid;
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
                        RsTypeKind oty = RS_TY_UNKNOWN;
                        int osid = -1;
                        bool from_shared =
                            (fn_e->u.path.member_len == 4 &&
                             memcmp(fn_e->u.path.member, "from", 4) == 0) &&
                            (type_path_is_ident(fn_e->u.path.type_name,
                                                fn_e->u.path.type_len, "Arc") ||
                             type_path_is_ident(fn_e->u.path.type_name,
                                                fn_e->u.path.type_len, "Rc") ||
                             type_path_is_ident(fn_e->u.path.type_name,
                                                fn_e->u.path.type_len, "Box") ||
                             type_path_is_ident(fn_e->u.path.type_name,
                                                fn_e->u.path.type_len, "Weak"));
                        if (from_shared) {
                            const char *wanted = NULL;
                            size_t wanted_len = 0;
                            if (type_path_is_ident(fn_e->u.path.type_name,
                                                   fn_e->u.path.type_len, "Arc"))
                                wanted = "Arc", wanted_len = 3;
                            else if (type_path_is_ident(fn_e->u.path.type_name,
                                                        fn_e->u.path.type_len, "Rc"))
                                wanted = "Rc", wanted_len = 2;
                            else if (type_path_is_ident(fn_e->u.path.type_name,
                                                        fn_e->u.path.type_len, "Box"))
                                wanted = "Box", wanted_len = 3;
                            else
                                wanted = "Weak", wanted_len = 4;
                            int wsid = -1;
                            for (size_t si = 0; si < ctx->mod->struct_count; si++) {
                                const RsStructDef *ssd = &ctx->mod->structs[si];
                                if (type_name_starts_with_ident(ssd->name,
                                                                ssd->name_len,
                                                                wanted)) {
                                    wsid = (int)si;
                                    break;
                                }
                            }
                            RsTypeKind pty = ed->variants[pv].payload_type;
                            int psid = ed->variants[pv].payload_struct_id;
                            if (pty == RS_TY_PTR && psid >= 0 &&
                                (size_t)psid < ctx->mod->ptr_count) {
                                pty = ctx->mod->ptrs[psid].elem_type;
                                psid = ctx->mod->ptrs[psid].elem_struct_id;
                            }
                            if (wsid >= 0 && !rs_type_is_unresolved(pty)) {
                                int inst = rs_instantiate_generic_struct(
                                    ctx->mod, wsid, pty, psid, e->span);
                                if (inst >= 0) {
                                    oty = RS_TY_STRUCT;
                                    osid = inst;
                                }
                            }
                        }
                        int oeid = find_or_intern_option_enum(ctx->mod,
                                                              oty, osid);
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
                    if (cf && cf->param_count > cf->closure_cap_count &&
                        rs_type_is_unresolved(cf->params[0].type)) {
                        RsFn *mcf = (RsFn *)cf;
                        mcf->params[0].type = ed->variants[pv].payload_type;
                        mcf->params[0].struct_id =
                            ed->variants[pv].payload_struct_id;
                        mcf->checked = false;
                    }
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
                                (ml == 16 && memcmp(mn, "unwrap_unchecked", 16) == 0 && ac == 0) ||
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
                     (ml == 18 && memcmp(mn, "unwrap_err_unchecked", 18) == 0 && ac == 0 && ok_v >= 0) ||
                     (ml == 10 && memcmp(mn, "expect_err", 10) == 0 && ac == 1))) {
                    e->type = ed->variants[err_v].payload_type;
                    e->struct_id = ed->variants[err_v].payload_struct_id;
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    break;
                }
            }
        }
        if (e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 9 &&
              memcmp(e->u.method_call.name, "to_string", 9) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "into_owned", 10) == 0)) &&
            !find_receiver_method(ctx, recv, e->u.method_call.name,
                                  e->u.method_call.name_len)) {
            int ssid = rs_find_struct(ctx->mod, "String", 6);
            if (ssid >= 0) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_STRUCT;
                e->struct_id = ssid;
                e->u.method_call.recv_is_ref = true;
                break;
            }
        }
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count &&
            e->u.method_call.args.count == 0 &&
            ((e->u.method_call.name_len == 6 &&
              memcmp(e->u.method_call.name, "as_ptr", 6) == 0) ||
             (e->u.method_call.name_len == 10 &&
              memcmp(e->u.method_call.name, "as_mut_ptr", 10) == 0))) {
            const RsStructDef *nsd = &ctx->mod->structs[recv->struct_id];
            if (nsd->name_len >= 7 &&
                memmem(nsd->name, nsd->name_len, "NonNull", 7)) {
                RsTypeKind et = nsd->template_arg_count >= 1
                                    ? nsd->template_args[0] : RS_TY_U8;
                int esid = nsd->template_arg_count >= 1
                               ? nsd->template_arg_sids[0] : -1;
                bool is_mut = true;
                e->type = RS_TY_PTR;
                e->struct_id = rs_intern_ptr(ctx->mod, et, esid, is_mut);
                e->elem_type = et;
                e->elem_struct_id = esid;
                break;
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
        if (e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "join", 4) == 0 &&
            recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[recv->struct_id].name_len >= 10 &&
            memcmp(ctx->mod->structs[recv->struct_id].name, "JoinHandle", 10) == 0) {
            /* JoinHandle::join() -> Result<T, Box<dyn Any>> (typed here;
             * executed eagerly at spawn time in lowering). */
            const RsStructDef *hsd = &ctx->mod->structs[recv->struct_id];
            RsTypeKind tty = hsd->template_arg_count >= 1 ? hsd->template_args[0] : RS_TY_INFER;
            int tsid = hsd->template_arg_count >= 1 ? hsd->template_arg_sids[0] : -1;
            int dynid = rs_intern_dyn(ctx->mod, "Any", 3, false);
            int errpid = rs_intern_ptr(ctx->mod, RS_TY_DYN, dynid, false);
            int rid = find_or_intern_result_enum(ctx->mod, tty, tsid, RS_TY_PTR, errpid);
            e->type = RS_TY_ENUM;
            e->struct_id = rid;
            e->elem_type = tty;
            e->elem_struct_id = tsid;
            e->u.method_call.recv_struct_id = recv->struct_id;
            break;
        }
        bool recv_ptr_aggregate = recv->type == RS_TY_PTR &&
            recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->ptr_count &&
            (ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_STRUCT ||
             ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_ENUM);
        const char *pmn = e->u.method_call.name;
        size_t pml = e->u.method_call.name_len;
        size_t pac = e->u.method_call.args.count;
        bool ptr_has_real_method =
            find_receiver_method(ctx, recv, pmn, pml) != NULL;
            /* A fn-ptr receiver with a blanket (generic-impl) method must
             * reach generic resolution below, not the PTR fallback. */
            bool recv_fn_ptr_generic = recv->type == RS_TY_PTR &&
                recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count &&
                ctx->mod->ptrs[recv->struct_id].is_fn &&
                find_generic_impl_method(ctx->mod, "", 0, pmn, pml,
                                         &e->u.method_call.args, true) != NULL;
        if (recv->type == RS_TY_PTR && !ptr_has_real_method &&
             !recv_fn_ptr_generic) {
            RsTypeKind tgt_t = recv->elem_type;
            int tgt_sid = recv->elem_struct_id;
            if (recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->ptr_count) {
                tgt_t = ctx->mod->ptrs[recv->struct_id].elem_type;
                tgt_sid = ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            }
            if ((pml == 4 && memcmp(pmn, "load", 4) == 0) ||
                (pml == 4 && memcmp(pmn, "swap", 4) == 0)) {
                e->type = RS_TY_PTR;
                e->struct_id = recv->struct_id;
                e->elem_type = tgt_t;
                e->elem_struct_id = tgt_sid;
                break;
            }
            if (pml == 7 && memcmp(pmn, "get_mut", 7) == 0) {
                if (recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->ptr_count &&
                    ctx->mod->ptrs[recv->struct_id].is_atomic) {
                    e->type = RS_TY_PTR;
                    e->struct_id = rs_intern_ptr(ctx->mod, recv->type,
                                                 recv->struct_id, true);
                    e->elem_type = recv->type;
                    e->elem_struct_id = recv->struct_id;
                    break;
                }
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
        if (!find_receiver_method(ctx, recv, e->u.method_call.name, e->u.method_call.name_len) &&
            ((recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) ||
            recv->type == RS_TY_INFER || recv->type == RS_TY_UNKNOWN ||
            (recv->type == RS_TY_PTR && !recv_ptr_aggregate &&
             !ptr_has_real_method && !recv_fn_ptr_generic) ||
            recv_unresolved_ptr ||
            recv->type == RS_TY_SLICE || recv->type == RS_TY_ARRAY)) {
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
            if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->slice_count) {
                /* Blanket trait defaults on iterator receivers
                 * (e.g. `impl<I: Iterator> DigitCollection for I`):
                 * instantiate under the slice-iter struct name and
                 * resolve directly instead of typing as the slice. */
                const RsSliceDef *sl9 = &ctx->mod->slices[recv->struct_id];
                int iid9 = rs_intern_slice_iter(ctx->mod, sl9->elem_type,
                                                sl9->elem_struct_id, sl9->is_mut);
                if (iid9 >= 0 && (size_t)iid9 < ctx->mod->iter_count &&
                    ctx->mod->iters[iid9].struct_id >= 0 &&
                    (size_t)ctx->mod->iters[iid9].struct_id < ctx->mod->struct_count) {
                    const RsStructDef *isd9 = &ctx->mod->structs[ctx->mod->iters[iid9].struct_id];
                    if (rs_instantiate_any_trait_default(
                            ctx->mod, isd9->name, isd9->name_len,
                            e->u.method_call.name, e->u.method_call.name_len)) {
                        char mn9[1024];
                        size_t mnl9 = isd9->name_len < 800 ? isd9->name_len : 800;
                        memcpy(mn9, isd9->name, mnl9);
                        mn9[mnl9] = '_';
                        mn9[mnl9 + 1] = '_';
                        memcpy(mn9 + mnl9 + 2, e->u.method_call.name,
                               e->u.method_call.name_len);
                        const RsFn *bfn9 = find_fn(ctx->mod, mn9,
                                                   mnl9 + 2 + e->u.method_call.name_len);
                        if (!bfn9)
                            bfn9 = find_fn_incl_generic(ctx->mod, mn9,
                                                        mnl9 + 2 + e->u.method_call.name_len);
                        if (bfn9 && bfn9->param_count > 0) {
                            for (size_t ai9 = 0; ai9 < e->u.method_call.args.count &&
                                                ai9 + 1 < bfn9->param_count; ai9++) {
                                contextualize_arg(ctx, e->u.method_call.args.items[ai9],
                                                  bfn9->params[ai9 + 1].type,
                                                  bfn9->params[ai9 + 1].struct_id);
                                check_expr(ctx, e->u.method_call.args.items[ai9]);
                            }
                            e->callee = bfn9;
                            e->type = bfn9->ret_type;
                            e->struct_id = bfn9->ret_struct_id;
                            e->u.method_call.recv_struct_id = recv->struct_id;
                            e->u.method_call.recv_is_ref = bfn9->params[0].is_ref;
                            break;
                        }
                    }
                }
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
            const RsStructDef *rsd = &ctx->mod->structs[recv->struct_id];
            const char *smn = e->u.method_call.name;
            size_t sml = e->u.method_call.name_len;
            bool map_m = (sml == 3 && memcmp(smn, "map", 3) == 0);
            bool map_w = (sml == 9 && memcmp(smn, "map_width", 9) == 0);
            bool map_h = (sml == 10 && memcmp(smn, "map_height", 10) == 0);
            bool zip_m = ((sml == 7 && memcmp(smn, "zip_map", 7) == 0) ||
                          (sml == 8 && memcmp(smn, "zip_size", 8) == 0));
            if ((map_m || map_w || map_h || zip_m) &&
                e->u.method_call.args.count == (zip_m ? 2 : 1) &&
                rsd->is_instance && rsd->template_sid >= 0 &&
                (size_t)rsd->template_sid < ctx->mod->struct_count &&
                rsd->template_arg_count == 1) {
                RsTypeKind in_ty = rsd->template_args[0];
                int in_sid = rsd->template_arg_sids[0];
                RsTypeKind out_ty = in_ty;
                int out_sid = in_sid;
                if (zip_m) {
                    const RsExpr *oarg = e->u.method_call.args.items[0];
                    const RsExpr *farg = e->u.method_call.args.items[1];
                    RsTypeKind oty = RS_TY_INFER;
                    int osid_in = -1;
                    if (oarg && oarg->type == RS_TY_STRUCT &&
                        oarg->struct_id >= 0 &&
                        (size_t)oarg->struct_id < ctx->mod->struct_count) {
                        const RsStructDef *osd = &ctx->mod->structs[oarg->struct_id];
                        if (osd->template_arg_count == 1) {
                            oty = osd->template_args[0];
                            osid_in = osd->template_arg_sids[0];
                        }
                    }
                    if (farg && farg->kind == RS_EXPR_VAR) {
                        const RsFn *cf = find_fn(ctx->mod, farg->u.var.name,
                                                 farg->u.var.len);
                        if (cf) {
                            size_t ca = cf->param_count >= cf->closure_cap_count
                                            ? cf->param_count - cf->closure_cap_count : 0;
                            if (ca >= 2) {
                                if (rs_type_is_unresolved(cf->params[0].type))
                                    patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                                            in_ty, in_sid);
                                if (!rs_type_is_unresolved(oty) &&
                                    rs_type_is_unresolved(cf->params[1].type))
                                    patch_closure_item_type(ctx->mod, (RsFn *)cf, 1,
                                                            oty, osid_in);
                            }
                            if (cf->inferred_ret && !cf->checked)
                                check_fn_once(ctx->mod, (RsFn *)cf);
                            cf = find_fn(ctx->mod, farg->u.var.name,
                                         farg->u.var.len);
                            if (cf && !rs_type_is_unresolved(cf->ret_type)) {
                                out_ty = cf->ret_type;
                                out_sid = cf->ret_struct_id;
                            }
                        }
                    }
                    if (rs_type_is_unresolved(out_ty)) {
                        out_ty = in_ty;
                        out_sid = in_sid;
                    }
                } else if (map_m) {
                    const RsExpr *farg = e->u.method_call.args.items[0];
                    if (farg && farg->kind == RS_EXPR_PATH &&
                        farg->u.path.member_len == 4 &&
                        memcmp(farg->u.path.member, "Some", 4) == 0) {
                        out_ty = RS_TY_ENUM;
                        out_sid = find_or_intern_option_enum(ctx->mod, in_ty, in_sid);
                    } else if (farg && farg->kind == RS_EXPR_VAR) {
                        const RsFn *cf = find_fn(ctx->mod, farg->u.var.name,
                                                 farg->u.var.len);
                        if (cf) {
                            if (cf->param_count > cf->closure_cap_count &&
                                rs_type_is_unresolved(cf->params[0].type)) {
                                patch_closure_item_type(ctx->mod, (RsFn *)cf, 0,
                                                        in_ty, in_sid);
                            }
                            if (cf->inferred_ret && !cf->checked)
                                check_fn_once(ctx->mod, (RsFn *)cf);
                            cf = find_fn(ctx->mod, farg->u.var.name,
                                         farg->u.var.len);
                            if (cf && !rs_type_is_unresolved(cf->ret_type)) {
                                out_ty = cf->ret_type;
                                out_sid = cf->ret_struct_id;
                            }
                        }
                    }
                }
                if (!rs_type_is_unresolved(out_ty) || out_ty == RS_TY_VOID) {
                    int osid = rs_intern_generic_struct1(ctx->mod,
                                                         rsd->template_sid,
                                                         out_ty, out_sid,
                                                         e->span);
                    if (osid >= 0) {
                        e->type = RS_TY_STRUCT;
                        e->struct_id = osid;
                        e->u.method_call.recv_struct_id = recv->struct_id;
                        if (map_m) {
                            /* A user trait may provide `map` itself
                             * (e.g. `impl<T> map<T> for Vec<T>`): this
                             * container intercept must not shadow it.
                             * Specialize the impl template with the
                             * just-computed result type as expected
                             * return and call it directly. */
                            const RsFn *tpl9 = NULL;
                            const RsFn *cand9 = NULL;
                            {
                                /* Mono already instantiated this
                                 * receiver instance's method copy
                                 * (e.g. Vec__i64__map) with a placeholder
                                 * type argument; its template (recorded
                                 * in template_fidx) can now be specialized
                                 * with the result type computed above as
                                 * the expected return. */
                                char mm9[1024];
                                int mn9 = snprintf(mm9, sizeof(mm9), "%.*s__%.*s",
                                                   (int)rsd->name_len, rsd->name,
                                                   (int)sml, smn);
                                cand9 = mn9 > 0
                                    ? find_fn_incl_generic(ctx->mod, mm9, (size_t)mn9)
                                    : NULL;
                                if (cand9 && cand9->type_param_count > 0 &&
                                    check_type_has_unresolved(
                                        ctx->mod, cand9->ret_type,
                                        cand9->ret_struct_id, 0)) {
                                    /* No separate template fn survives
                                     * parse-time instantiation: the
                                     * instance copy itself is the
                                     * specialization source (its body is
                                     * cloned and re-checked). */
                                    tpl9 = cand9;
                                }
                            }
                            if (tpl9) {
                                const RsFn *sp9 = specialize_shared_fn(
                                    ctx, tpl9, recv, &e->u.method_call.args, e);
                                if (sp9 &&
                                    sp9->param_count ==
                                        e->u.method_call.args.count + 1 &&
                                    !check_type_has_unresolved(
                                        ctx->mod, sp9->ret_type,
                                        sp9->ret_struct_id, 0))
                                    e->callee = sp9;
                            }
                        }
                        break;
                    }
                }
            }
            tname = ctx->mod->structs[recv->struct_id].name;
            tlen = ctx->mod->structs[recv->struct_id].name_len;
        } else if (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->enum_count) {
            tname = ctx->mod->enums[recv->struct_id].name;
            tlen = ctx->mod->enums[recv->struct_id].name_len;
        } else if (recv->type == RS_TY_SLICE && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->slice_count) {
            /* Bare &[T] receiver (slice-typed param): synthetic
             * ref-target name at depth 1. */
            const RsSliceDef *sld8 = &ctx->mod->slices[recv->struct_id];
            const char *en8 = rs_type_name(sld8->elem_type);
            size_t snl8 = 0;
            char *sn8 = rs_synth_ref_name(&ctx->mod->arena, 1, en8, strlen(en8), &snl8);

            tname = sn8;
            tlen = snl8 > 0 ? (size_t)snl8 : 0;
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_SLICE &&
                   ctx->mod->ptrs[recv->struct_id].elem_struct_id >= 0 &&
                   (size_t)ctx->mod->ptrs[recv->struct_id].elem_struct_id <
                       ctx->mod->slice_count) {
            /* &[T] receiver: synthetic ref-target name matching
             * impl Trait for &[T] registration. */
            int sl_depth9 = 0;
            RsTypeKind sk9 = recv->type;
            int ssid9 = recv->struct_id;

            while (sk9 == RS_TY_PTR && ssid9 >= 0 &&
                   (size_t)ssid9 < ctx->mod->ptr_count &&
                   sl_depth9 < 16) {
                sl_depth9++;
                sk9 = ctx->mod->ptrs[ssid9].elem_type;
                ssid9 = ctx->mod->ptrs[ssid9].elem_struct_id;
            }
            const RsSliceDef *sld9 =
                &ctx->mod->slices[ctx->mod->ptrs[recv->struct_id].elem_struct_id];
            const char *en9 = rs_type_name(sld9->elem_type);
            size_t snl9 = 0;
            char *sn9 = rs_synth_ref_name(&ctx->mod->arena, (unsigned)sl_depth9, en9, strlen(en9), &snl9);

            tname = sn9;
            tlen = snl9 > 0 ? (size_t)snl9 : 0;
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
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   ctx->mod->ptrs[recv->struct_id].elem_type >= RS_TY_BOOL &&
                   ctx->mod->ptrs[recv->struct_id].elem_type <= RS_TY_F64) {
            /* `&T` receiver where T is primitive: resolve by pointee name. */
            tname = rs_type_name(ctx->mod->ptrs[recv->struct_id].elem_type);
            tlen = strlen(tname);
            {
                /* Impls for `&Primitive` register under the synth ref
                 * name (`__cf_ref1_u32`): prefer it when the method
                 * exists there. */
                unsigned rdepth9 = 0;
                RsTypeKind rk9 = recv->type;
                int rsid9 = recv->struct_id;
                while (rk9 == RS_TY_PTR && rsid9 >= 0 &&
                       (size_t)rsid9 < ctx->mod->ptr_count && rdepth9 < 8) {
                    rdepth9++;
                    rk9 = ctx->mod->ptrs[rsid9].elem_type;
                    rsid9 = ctx->mod->ptrs[rsid9].elem_struct_id;
                }
                size_t synl9 = 0;
                char *syn9 = rs_synth_ref_name(&ctx->mod->arena, rdepth9,
                                               tname, tlen, &synl9);
                if (syn9 && synl9 > 0 && synl9 + 2 +
                                              e->u.method_call.name_len <
                                          1024) {
                    char mb9[1024];
                    memcpy(mb9, syn9, synl9);
                    mb9[synl9] = '_';
                    mb9[synl9 + 1] = '_';
                    memcpy(mb9 + synl9 + 2, e->u.method_call.name,
                           e->u.method_call.name_len);
                    if (find_fn(ctx->mod, mb9,
                                synl9 + 2 + e->u.method_call.name_len)) {
                        tname = syn9;
                        tlen = synl9;
                    }
                }
            }
        } else if (recv->type == RS_TY_VOID) {
            /* Unit receiver: tuple-template impls (zero target args). */
            size_t tilen9 = 0;
            const char *tin9 = rs_tuple_impl_inst_name(ctx->mod, RS_TY_VOID,
                                                       -1, &tilen9);
            if (!tin9) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            tname = tin9;
            tlen = tilen9;
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->ptr_count &&
                   !ctx->mod->ptrs[recv->struct_id].is_fn &&
                   ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_VOID) {
            /* `&()` receiver: same unit tuple-template impls. */
            size_t tilen9 = 0;
            const char *tin9 = rs_tuple_impl_inst_name(ctx->mod, RS_TY_VOID,
                                                       -1, &tilen9);
            if (!tin9) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            tname = tin9;
            tlen = tilen9;
        } else if (recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64) {
            /* Primitive receivers can still resolve trait methods (for
             * example blanket impls) by their primitive type name. */
            tname = rs_type_name(recv->type);
            tlen = strlen(tname);
        } else if ((recv->type == RS_TY_TUPLE && recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->tuple_count) ||
                   (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                    (size_t)recv->struct_id < ctx->mod->ptr_count &&
                    ctx->mod->ptrs[recv->struct_id].elem_type == RS_TY_TUPLE)) {
            /* Tuple receiver: instantiate the matching tuple trait
             * impl on demand and resolve by its instance name. */
            RsTypeKind tty9 = recv->type == RS_TY_TUPLE
                                  ? RS_TY_TUPLE
                                  : ctx->mod->ptrs[recv->struct_id].elem_type;
            int tsid9 = recv->type == RS_TY_TUPLE
                            ? recv->struct_id
                            : ctx->mod->ptrs[recv->struct_id].elem_struct_id;
            size_t tilen9 = 0;
            const char *tin9 = rs_tuple_impl_inst_name(ctx->mod, tty9, tsid9, &tilen9);
            if (!tin9) {
                RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            tname = tin9;
            tlen = tilen9;
        } else if (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                           (size_t)recv->struct_id < ctx->mod->ptr_count &&
                           ctx->mod->ptrs[recv->struct_id].is_fn) {
                    size_t tilen9 = 0;
                    const char *tin9 = rs_tuple_impl_inst_name(
                        ctx->mod, RS_TY_PTR, recv->struct_id, &tilen9);

                    /* Fn-ptr (closure) receiver: blanket trait methods are
                     * resolved below by generic-impl search; the underlying
                     * fn name, when the receiver names one, is its identity. */
                    const RsFn *cfnfp9 = NULL;
                    if (recv->kind == RS_EXPR_VAR)
                        cfnfp9 = find_fn(ctx->mod, recv->u.var.name,
                                         recv->u.var.len);
                    if (tin9) {
                        tname = tin9;
                        tlen = tilen9;
                    } else 
                    if (cfnfp9) {
                        tname = cfnfp9->name;
                        tlen = cfnfp9->name_len;
                    } else {
                        tname = "";
                        tlen = 0;
                    }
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

        if (fn && !rs_type_is_unresolved(e->type)) {
            /* Same-name impls for one receiver with different trait
             * type arguments (MyTrait<usize> vs MyTrait<u8> get()):
             * prefer the candidate whose return type matches the
             * expected result type recorded by contextualize. */
            bool cur_ok = fn->ret_type == e->type &&
                (fn->ret_type != RS_TY_STRUCT && fn->ret_type != RS_TY_ENUM ||
                 fn->ret_struct_id == e->struct_id);
            if (!cur_ok) {
                for (size_t fi9 = 0; fi9 < ctx->mod->fn_count; fi9++) {
                    const RsFn *cf9 = &ctx->mod->fns[fi9];
                    bool name_ok9 = cf9->name_len == flen &&
                        memcmp(cf9->name, mangled, flen) == 0;
                    if (!name_ok9 && ctlen + 4 < cf9->name_len &&
                        memcmp(cf9->name, tname, ctlen) == 0 &&
                        cf9->name[ctlen] == '_' && cf9->name[ctlen + 1] == '_' &&
                        cf9->name[ctlen + 2] == 'o' && cf9->name[ctlen + 3] == 'v' &&
                        cf9->name_len >= ctlen + 4 + 2 + mlen &&
                        cf9->name[cf9->name_len - mlen - 1] == '_' &&
                        cf9->name[cf9->name_len - mlen - 2] == '_' &&
                        memcmp(cf9->name + cf9->name_len - mlen,
                               e->u.method_call.name, mlen) == 0)
                        name_ok9 = true;
                    if (!name_ok9)
                        continue;
                    if (cf9->ret_type == e->type &&
                        (cf9->ret_type != RS_TY_STRUCT &&
                         cf9->ret_type != RS_TY_ENUM ||
                         cf9->ret_struct_id == e->struct_id)) {
                        fn = cf9;
                        break;
                    }
                }
            }
        }

        if (!fn) fn = find_fn_incl_generic(ctx->mod, mangled, flen);
        if (!fn || fn->param_count != e->u.method_call.args.count + 1)
            fn = find_overloaded_method(ctx->mod, tname, ctlen,
                                        e->u.method_call.name, mlen, recv,
                                        &e->u.method_call.args);
        if (!fn &&
            rs_instantiate_blanket_trait_default(ctx->mod, tname, tlen,
                                                 e->u.method_call.name, mlen))
            fn = find_fn(ctx->mod, mangled, flen);
        if (!fn) {
            /* Generic impl methods for enum instances are instantiated
             * on demand: activate the receiver enum instance's impls. */
            int aeid = rs_find_enum(ctx->mod, tname, ctlen);
            if (aeid >= 0 && ctx->mod->enums[aeid].is_instance) {
                rs_activate_enum_instance(ctx->mod, aeid);
                fn = find_fn(ctx->mod, mangled, flen);
            }
        }
        if (!fn) {
            size_t al;
            const char *alias = rs_int_alias_name(tname, ctlen, &al);
            if (alias) {
                char amangled[1024];
                if (al + 2 + mlen < sizeof(amangled)) {
                    memcpy(amangled, alias, al);
                    amangled[al] = '_';
                    amangled[al + 1] = '_';
                    memcpy(amangled + al + 2, e->u.method_call.name, mlen);
                    fn = find_fn(ctx->mod, amangled, al + 2 + mlen);
                    if (!fn) fn = find_fn_incl_generic(ctx->mod, amangled, al + 2 + mlen);
                }
            }
        }
        if (!fn)
            fn = find_generic_impl_method(ctx->mod, tname, ctlen,
                                          e->u.method_call.name, mlen,
                                          &e->u.method_call.args,
                                           recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                                           (size_t)recv->struct_id < ctx->mod->ptr_count &&
                                           ctx->mod->ptrs[recv->struct_id].is_fn);
        if (!fn && recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count &&
            ctx->mod->structs[recv->struct_id].is_instance) {
            /* Instantiate the receiver instance's generic impls (e.g.
             * Vec<T>'s Deref) so autoderef resolution below can find
             * them by their instance-mangled names. */
            rs_activate_struct_instance_force(ctx->mod, recv->struct_id);
            fn = find_fn(ctx->mod, mangled, flen);
            if (!fn) fn = find_fn_incl_generic(ctx->mod, mangled, flen);
        }
        if (!fn && recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            /* Vec/String autoderef to a slice has no real deref fn
             * (lowering builds the slice pair); when the method lives
             * on the &[Elem] ref-target impl, resolve it directly and
             * let invoke()'s receiver conversion build the pair. */
            const RsStructDef *rsd9 = &ctx->mod->structs[recv->struct_id];
            bool is_vec9 = type_name_starts_with_ident(rsd9->name, rsd9->name_len, "Vec") ||

                type_name_starts_with_ident(rsd9->name, rsd9->name_len, "String");

            if (is_vec9 && rsd9->is_instance && rsd9->template_arg_count >= 1) {
                const char *en9 = rs_type_name(rsd9->template_args[0]);
                for (size_t ai9 = 0; ai9 < 2 && !fn; ai9++) {
                    const char *enm9 = en9;
                    if (ai9 == 1) {
                        size_t al9;
                        enm9 = rs_int_alias_name(en9, strlen(en9), &al9);
                        if (!enm9) break;
                    }
                    char sm9[1024];
                    int sn9 = snprintf(sm9, sizeof(sm9), "__cf_ref1_[%s]__%.*s",
                                       enm9, (int)e->u.method_call.name_len,
                                       e->u.method_call.name);
                    if (sn9 > 0)
                        fn = find_fn(ctx->mod, sm9, (size_t)sn9);
                    if (!fn && sn9 > 0)
                        fn = find_fn_incl_generic(ctx->mod, sm9, (size_t)sn9);
                }
            }
        }

        if (!fn || fn->param_count == 0) {
            if ((!fn || fn->param_count == 0) && ((recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count) ||
                (recv->type >= RS_TY_BOOL && recv->type <= RS_TY_F64))) {
                /* Blanket/generic impl template providing this method
                 * (e.g. `impl<I> DigitCollection for I` digit_iter for
                 * a synthetic iter receiver): specialize the template
                 * copy for the concrete receiver instead of erasing
                 * the call to a default value. */
                for (size_t fi9 = 0; fi9 < ctx->mod->fn_count; fi9++) {
                    const RsFn *cf9 = &ctx->mod->fns[fi9];
                    size_t mlen9 = e->u.method_call.name_len;
                    if (!cf9->generic_impl_body ||
                        cf9->param_count != e->u.method_call.args.count + 1 ||
                        cf9->name_len <= mlen9 + 2 ||
                        memcmp(cf9->name + cf9->name_len - mlen9,
                               e->u.method_call.name, mlen9) != 0 ||
                        cf9->name[cf9->name_len - mlen9 - 1] != '_' ||
                        cf9->name[cf9->name_len - mlen9 - 2] != '_')
                        continue;
                    fn = specialize_shared_fn(ctx, cf9, recv,
                    &e->u.method_call.args, e);
                    if (fn) break;
                }
            }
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
                    } else if (ac == 0 && ml == 5 && memcmp(mn, "chars", 5) == 0) {
                        rty = RS_TY_SLICE;
                        rsid = rs_intern_slice(ctx->mod, RS_TY_U32, -1, false);
                        matched = true;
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
                    } else if (ac == 0 && ml == 16 &&
                               memcmp(mn, "split_whitespace", 16) == 0) {
                        rty = RS_TY_STRUCT;
                        rsid = rs_intern_split_ws_iter(ctx->mod);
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
                if (dt == RS_TY_STRUCT && dsid >= 0 &&
                    (size_t)dsid < ctx->mod->struct_count &&
                    type_name_starts_with_ident(
                        ctx->mod->structs[dsid].name,
                        ctx->mod->structs[dsid].name_len, "String") &&
                    e->u.method_call.args.count == 0 &&
                    ((e->u.method_call.name_len == 6 &&
                      memcmp(e->u.method_call.name, "as_str", 6) == 0) ||
                     (e->u.method_call.name_len == 8 &&
                      memcmp(e->u.method_call.name, "as_bytes", 8) == 0))) {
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
                    e->type = RS_TY_SLICE;
                    e->struct_id = rs_intern_slice(ctx->mod, RS_TY_U8, -1, false);
                    e->elem_type = RS_TY_U8;
                    e->elem_struct_id = -1;
                    goto method_done;
                }
                const char *dtname = NULL;
                size_t dtlen = 0;
                if (dt == RS_TY_STRUCT && dsid >= 0 && (size_t)dsid < ctx->mod->struct_count) {
                    dtname = ctx->mod->structs[dsid].name;
                    dtlen = ctx->mod->structs[dsid].name_len;
                } else if (dt == RS_TY_ENUM && dsid >= 0 && (size_t)dsid < ctx->mod->enum_count) {
                    dtname = ctx->mod->enums[dsid].name;
                    dtlen = ctx->mod->enums[dsid].name_len;
                } else if (dt == RS_TY_SLICE && dsid >= 0 &&
                           (size_t)dsid < ctx->mod->slice_count) {
                    /* Deref target is a slice (`&[T]` from Vec/slice
                     * autoderef): impls on &[T] register under the
                     * synthetic __cf_ref1_[Elem] name. */
                    const RsSliceDef *sld9 = &ctx->mod->slices[dsid];
                    const char *en9 = rs_type_name(sld9->elem_type);
                    size_t snl9 = 0;
                    char *sn9 = rs_synth_ref_name(&ctx->mod->arena, 1, en9, strlen(en9), &snl9);
                    dtname = sn9;
                    dtlen = snl9 > 0 ? (size_t)snl9 : 0;
                }



                if (!dtname) continue;
                size_t cdt = dtlen < 80 ? dtlen : 80;
                char tm[192];
                memcpy(tm, dtname, cdt);
                tm[cdt] = '_';
                tm[cdt + 1] = '_';
                memcpy(tm + cdt + 2, e->u.method_call.name, mlen);
                const RsFn *tfn = find_fn(ctx->mod, tm, cdt + 2 + mlen);
                if (!tfn && dtlen > 11 && memcmp(dtname, "__cf_ref", 8) == 0) {
                    /* Integer-type aliases for the slice element name
                     * (i64<->isize, u64<->usize), mirroring receiver
                     * alias resolution: vec![1,2,3] defaults to i64
                     * elements while the impl may be on &[isize]. */
                    static const char *const k_alias9[4] = { "i64", "isize", "u64", "usize" };
                    static const char *const k_alias_rep9[4] = { "isize", "i64", "usize", "u64" };
                    const char *br9 = memchr(dtname, '[', dtlen);
                    if (br9) {
                        size_t pre9 = (size_t)(br9 - dtname) + 1;
                        size_t eln9 = dtlen - pre9 - 1;
                        for (size_t ai9 = 0; ai9 < 4 && !tfn; ai9++) {
                            if (strlen(k_alias9[ai9]) != eln9 ||
                                memcmp(dtname + pre9, k_alias9[ai9], eln9) != 0) continue;
                            char alt9[192];
                            size_t al9 = pre9 + strlen(k_alias_rep9[ai9]);
                            if (al9 + 2 + mlen >= sizeof(alt9)) continue;
                            memcpy(alt9, dtname, pre9);
                            memcpy(alt9 + pre9, k_alias_rep9[ai9], strlen(k_alias_rep9[ai9]));
                            alt9[al9] = ']';
                            alt9[al9 + 1] = '_';
                            alt9[al9 + 2] = '_';
                            memcpy(alt9 + al9 + 3, e->u.method_call.name, mlen);
                            tfn = find_fn(ctx->mod, alt9, al9 + 3 + mlen);
                            if (!tfn) tfn = find_fn_incl_generic(ctx->mod, alt9, al9 + 3 + mlen);
                        }
                    }
                }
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
            if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count &&
                type_name_starts_with_ident(
                    ctx->mod->structs[recv->struct_id].name,
                    ctx->mod->structs[recv->struct_id].name_len, "String")) {
                char sm[1024];
                size_t sml = e->u.method_call.name_len < 800
                                 ? e->u.method_call.name_len : 800;
                memcpy(sm, "str__", 5);
                memcpy(sm + 5, e->u.method_call.name, sml);
                const RsFn *sfn = find_fn(ctx->mod, sm, 5 + sml);
                if (sfn && sfn->param_count > 0 &&
                    e->u.method_call.args.count + 1 == sfn->param_count) {
                    for (size_t ai = 0; ai < e->u.method_call.args.count; ai++)
                        check_expr(ctx, e->u.method_call.args.items[ai]);
                    e->u.method_call.recv_struct_id = recv->struct_id;
                    e->u.method_call.recv_is_ref = true;
                    e->callee = sfn;
                    e->type = sfn->ret_type;
                    e->struct_id = sfn->ret_struct_id;
                    break;
                }
            }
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
            if (e->u.method_call.args.count == 0 &&
                recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count &&
                ((ml == 4 && memcmp(mn, "size", 4) == 0) ||
                 (ml == 5 && memcmp(mn, "align", 5) == 0))) {
                const RsStructDef *lsd = &ctx->mod->structs[recv->struct_id];
                if (lsd->name_len >= 6 &&
                    memcmp(lsd->name + lsd->name_len - 6, "Layout", 6) == 0) {
                    RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, e->span);
                    e->type = RS_TY_USIZE;
                    e->struct_id = -1;
                    break;
                }
            }
            bool lockish =
                (ml == 6 && memcmp(mn, "borrow", 6) == 0) ||
                (ml == 10 && memcmp(mn, "borrow_mut", 10) == 0) ||
                (ml == 4 && memcmp(mn, "lock", 4) == 0) ||
                (ml == 8 && memcmp(mn, "try_lock", 8) == 0) ||
                (ml == 4 && memcmp(mn, "read", 4) == 0) ||
                (ml == 5 && memcmp(mn, "write", 5) == 0);
            {
                /* `(&opt).unwrap()` and friends: keep the real method name
                 * and type it from the pointed-to enum's payload. */
                RsTypeKind ukind = recv->type;
                int usid = recv->struct_id;
                if (ukind == RS_TY_PTR && usid >= 0 &&
                    (size_t)usid < ctx->mod->ptr_count) {
                    ukind = ctx->mod->ptrs[usid].elem_type;
                    usid = ctx->mod->ptrs[usid].elem_struct_id;
                }
                bool uw_family =
                    (ml == 6 && memcmp(mn, "unwrap", 6) == 0) ||
                    (ml == 6 && memcmp(mn, "expect", 6) == 0) ||
                    (ml == 9 && memcmp(mn, "unwrap_or", 9) == 0) ||
                    (ml == 14 && memcmp(mn, "unwrap_or_else", 14) == 0) ||
                    (ml == 17 && memcmp(mn, "unwrap_or_default", 17) == 0);
                bool is_family =
                    e->u.method_call.args.count == 0 &&
                    ((ml == 7 && memcmp(mn, "is_some", 7) == 0) ||
                     (ml == 7 && memcmp(mn, "is_none", 7) == 0) ||
                     (ml == 6 && memcmp(mn, "is_ok", 6) == 0) ||
                     (ml == 7 && memcmp(mn, "is_err", 7) == 0));
                if (ukind == RS_TY_ENUM && usid >= 0 &&
                    (size_t)usid < ctx->mod->enum_count &&
                    (uw_family || is_family)) {
                    const RsEnumDef *ued = &ctx->mod->enums[usid];
                    e->u.method_call.recv_struct_id = usid;
                    if (is_family) {
                        e->type = RS_TY_BOOL;
                        e->struct_id = -1;
                    } else {
                        int okv2 = rs_find_enum_variant(ued, "Some", 4);
                        if (okv2 < 0) okv2 = rs_find_enum_variant(ued, "Ok", 2);
                        if (okv2 >= 0 && ued->variants[okv2].has_payload) {
                            e->type = ued->variants[okv2].payload_type;
                            e->struct_id = ued->variants[okv2].payload_struct_id;
                            e->elem_type = ued->variants[okv2].payload_elem_type;
                            e->elem_struct_id = ued->variants[okv2].payload_elem_struct_id;
                            e->array_len = ued->variants[okv2].payload_array_len;
                            e->array_inner_len = ued->variants[okv2].payload_array_inner_len;
                        } else {
                            e->type = RS_TY_INFER;
                            e->struct_id = -1;
                        }
                    }
                    break;
                }
            }
            if (lockish ||
                (ml == 6 && memcmp(mn, "unwrap", 6) == 0) ||
                (ml == 6 && memcmp(mn, "expect", 6) == 0) ||
                (ml == 9 && memcmp(mn, "unwrap_or", 9) == 0) ||
                (ml == 14 && memcmp(mn, "unwrap_or_else", 14) == 0) ||
                (ml == 17 && memcmp(mn, "unwrap_or_default", 17) == 0)) {
                e->u.method_call.name = lockish ? "__cf_lock_value" : "clone";
                e->u.method_call.name_len = lockish ? 15 : 5;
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
            if (e->u.method_call.args.count == 0 &&
                recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count &&
                ctx->mod->structs[recv->struct_id].name_len >= 6 &&
                memcmp(ctx->mod->structs[recv->struct_id].name, "String", 6) == 0 &&
                ((ml == 3 && memcmp(mn, "len", 3) == 0) ||
                 (ml == 8 && memcmp(mn, "is_empty", 8) == 0))) {
                /* String len/is_empty are lowered via strlen in method(). */
                e->type = ml == 3 ? RS_TY_USIZE : RS_TY_BOOL;
                e->struct_id = -1;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            if (e->u.method_call.args.count == 1 &&
                recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
                (size_t)recv->struct_id < ctx->mod->struct_count &&
                ctx->mod->structs[recv->struct_id].name_len >= 6 &&
                memcmp(ctx->mod->structs[recv->struct_id].name, "String", 6) == 0 &&
                ml == 8 && memcmp(mn, "push_str", 8) == 0) {
                /* String::push_str is lowered against the stored
                 * length in method()'s container block; keep the
                 * METHOD_CALL instead of erasing it to DEFAULT. */
                check_expr(ctx, e->u.method_call.args.items[0]);
                e->type = RS_TY_VOID;
                e->struct_id = -1;
                e->u.method_call.recv_struct_id = recv->struct_id;
                break;
            }
            {
                /* Cell<T>/UnsafeCell<T> get/set/replace/take are lowered
                 * against the heap cell in method(). */
                int csid2 = -1;
                RsTypeKind rkind = recv->type;
                int rsid2 = recv->struct_id;
                if (rkind == RS_TY_PTR && rsid2 >= 0 &&
                    (size_t)rsid2 < ctx->mod->ptr_count) {
                    rkind = ctx->mod->ptrs[rsid2].elem_type;
                    rsid2 = ctx->mod->ptrs[rsid2].elem_struct_id;
                }
                if (rkind == RS_TY_STRUCT && rsid2 >= 0 &&
                    (size_t)rsid2 < ctx->mod->struct_count) {
                    const RsStructDef *csd2 = &ctx->mod->structs[rsid2];
                    bool is_cell =
                        (csd2->name_len >= 4 && memcmp(csd2->name, "Cell", 4) == 0 &&
                         (csd2->name_len == 4 || csd2->name[4] == '_')) ||
                        (csd2->name_len >= 10 && memcmp(csd2->name, "UnsafeCell", 10) == 0 &&
                         (csd2->name_len == 10 || csd2->name[10] == '_'));
                    bool is_get = ml == 3 && memcmp(mn, "get", 3) == 0;
                    bool is_get_mut = ml == 7 && memcmp(mn, "get_mut", 7) == 0;
                    bool is_set = ml == 3 && memcmp(mn, "set", 3) == 0;
                    bool is_replace = ml == 7 && memcmp(mn, "replace", 7) == 0;
                    bool is_take = ml == 4 && memcmp(mn, "take", 4) == 0;
                    bool is_into_inner = ml == 10 && memcmp(mn, "into_inner", 10) == 0;
                    if (is_cell && (is_get || is_get_mut || is_set || is_replace ||
                                    is_take || is_into_inner)) {
                        RsTypeKind ity = RS_TY_INFER;
                        int isid = -1;
                        if (csd2->is_instance && csd2->template_arg_count >= 1 &&
                            !rs_type_is_unresolved(csd2->template_args[0])) {
                            ity = csd2->template_args[0];
                            isid = csd2->template_arg_sids[0];
                        }
                        e->u.method_call.recv_struct_id = rsid2;
                        if (is_set) {
                            e->type = RS_TY_VOID;
                            e->struct_id = -1;
                        } else if (is_get_mut) {
                            e->type = RS_TY_PTR;
                            e->struct_id = rs_intern_ptr(ctx->mod,
                                ity == RS_TY_INFER ? RS_TY_U8 : ity, isid, true);
                        } else {
                            e->type = ity;
                            e->struct_id = isid;
                        }
                        e->elem_type = ity;
                        e->elem_struct_id = isid;
                        break;
                    }
                }
            }
            if (ml == 4 && memcmp(mn, "swap", 4) == 0 &&

                e->u.method_call.args.count == 2 && recv &&

                recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&

                (size_t)recv->struct_id < ctx->mod->struct_count) {

                /* Vec::swap is lowered in method(); keep the call. */

                const RsStructDef *csd9 = &ctx->mod->structs[recv->struct_id];


                if (type_name_starts_with_ident(csd9->name, csd9->name_len, "Vec") ||

                    type_name_starts_with_ident(csd9->name, csd9->name_len, "VecDeque")) {

                    e->type = RS_TY_VOID;

                    e->struct_id = -1;

                    e->u.method_call.recv_struct_id = recv->struct_id;

                    e->u.method_call.recv_is_ref = true;

                    break;

                }

            }


            RsTypeKind rk = RS_TY_VOID;
            if ((ml >= 3 && memcmp(mn, "is_", 3) == 0) ||
                (ml >= 4 && memcmp(mn, "has_", 4) == 0))
                rk = RS_TY_BOOL;
            else if ((ml == 3 && memcmp(mn, "len", 3) == 0) ||
                     (ml == 5 && memcmp(mn, "count", 5) == 0) ||
                     (ml == 8 && memcmp(mn, "capacity", 8) == 0))
                rk = RS_TY_USIZE;
            if (rk == RS_TY_VOID && tname) {
                for (size_t gi = 0; gi < ctx->mod->generic_method_count; gi++) {
                    const RsGenericMethod *gm = &ctx->mod->generic_methods[gi];
                    if (gm->type_len == tlen && gm->method_len == mlen &&
                        memcmp(gm->type_name, tname, tlen) == 0 &&
                        memcmp(gm->method_name, mn, mlen) == 0) {
                        rk = RS_TY_UNKNOWN;
                        break;
                    }
                }
            }
            {
                /* Deferred calls (receiver instance may still be
                 * refined by later statements) keep their expr for
                 * block-end re-resolution instead of erasing to a
                 * default here. */
                bool deferred9 = false;
                for (unsigned di9 = 0; di9 < ctx->deferred_count; di9++)
                    if (ctx->deferred[di9].e == e) deferred9 = true;
                if (deferred9) break;
            }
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
        if (fn->generic_impl_body || fn->type_param_count > 0)
            fn = specialize_shared_fn(ctx, fn, recv, &e->u.method_call.args, e);
        /* Mono copies created with a placeholder type argument (e.g.
         * map<U> with U inferred only from the expected return type)
         * bypass specialize above: re-specialize from the template
         * when the copy's return type still contains unresolved
         * placeholders and the expected type can bind them. */
        if (fn->mono_instantiated && fn->template_fidx >= 0 &&
            (size_t)fn->template_fidx < ctx->mod->fn_count &&
            fn->template_fidx != (int)(fn - ctx->mod->fns) &&
            check_type_has_unresolved(ctx->mod, fn->ret_type,
                                      fn->ret_struct_id, 0)) {
            const RsFn *tpl9 = &ctx->mod->fns[fn->template_fidx];
            if (tpl9->type_param_count > 0 || tpl9->generic_impl_body) {
                const RsFn *nfn9 = specialize_shared_fn(
                    ctx, tpl9, recv, &e->u.method_call.args, e);
                if (nfn9 && !check_type_has_unresolved(
                                ctx->mod, nfn9->ret_type,
                                nfn9->ret_struct_id, 0))
                    fn = nfn9;
            }
        }
        /* Patch unresolved parameter types from the receiver and

         * arguments: template fns directly, and mono copies whose

         * parameters stayed UNKNOWN (type erased at parse time). */

        bool patch_params9 = !fn->mono_instantiated;


        if (!patch_params9) {

            for (size_t pi9 = 0; pi9 < fn->param_count; pi9++)

                if (rs_type_is_unresolved(fn->params[pi9].type)) {

                    patch_params9 = true;

                    break;

                }

        }

        if (patch_params9) {
            RsFn *mfn = (RsFn *)fn;
            bool ch = false;
            if (fn->param_count > 0 &&
                rs_type_is_unresolved(fn->params[0].type) &&
                !rs_type_is_unresolved(recv->type)) {
                mfn->params[0].type = recv->type;

                mfn->params[0].struct_id = recv->struct_id;

                mfn->params[0].elem_type = recv->elem_type;

                mfn->params[0].elem_struct_id = recv->elem_struct_id;
                ch = true;
            }
            for (size_t i = 0; i < e->u.method_call.args.count &&
                               i + 1 < fn->param_count; i++) {
                RsParam *pm = &mfn->params[i + 1];
                if (!rs_type_is_unresolved(pm->type)) continue;
                const RsExpr *arg = e->u.method_call.args.items[i];
                if (!arg || rs_type_is_unresolved(arg->type) ||
                    arg->type == RS_TY_VOID || arg->type == RS_TY_UNKNOWN)
                    continue;
                pm->type = arg->type;

                pm->struct_id = arg->struct_id;

                /* A reference-typed argument patched into an erased

                 * by-ref parameter becomes a plain value parameter:

                 * the callee must see the pointer itself, not fetch

                 * through it. */

                if (pm->is_ref && arg->type == RS_TY_PTR) { pm->is_ref = false; pm->addr_taken = false; }
                pm->elem_type = arg->elem_type;
                pm->elem_struct_id = arg->elem_struct_id;
                pm->array_len = arg->array_len;
                ch = true;
            }
            if (ch) mfn->checked = false;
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
        mark_addr_taken(ctx, e->u.borrow.expr);
        RsExpr *v = e->u.borrow.expr;
        /* A closure name is a function item with no storage. Give the
         * reference a concrete fn-pointer signature so a later call through
         * the reference knows the closure's argument and return types. */
        if (v->kind == RS_EXPR_VAR && v->type == RS_TY_PTR &&
            v->struct_id >= 0 && (size_t)v->struct_id < ctx->mod->ptr_count &&
            ctx->mod->ptrs[v->struct_id].is_fn &&
            rs_type_is_unresolved(ctx->mod->ptrs[v->struct_id].fn_ret_type)) {
            RsFn *cf = (RsFn *)find_fn(ctx->mod, v->u.var.name, v->u.var.len);
            if (cf && cf->name_len >= 12 &&
                memcmp(cf->name, "_rs_closure_", 12) == 0) {
                if (cf->inferred_ret && !cf->checked)
                    check_fn_once(ctx->mod, cf);
                size_t call_arity = cf->param_count >= cf->closure_cap_count
                    ? cf->param_count - cf->closure_cap_count : 0;
                RsTypeKind fargs[8];
                int fsids[8];
                size_t fargc = 0;
                for (size_t pi = cf->closure_cap_count;
                     pi < cf->param_count && fargc < 8; pi++) {
                    fargs[fargc] = cf->params[pi].type;
                    fsids[fargc] = cf->params[pi].struct_id;
                    fargc++;
                }
                (void)call_arity;
                v->struct_id = rs_intern_fn_ptr(ctx->mod, fargs, fsids, fargc,
                                                cf->ret_type,
                                                cf->ret_struct_id);
            }
        }
        /* A raw reference never coerces to a slice, even for arrays. */
        if (e->u.borrow.is_raw ||
            (v->type != RS_TY_ARRAY && v->type != RS_TY_SLICE)) {
            e->type = RS_TY_PTR;
            e->elem_type = v->type;
            e->elem_struct_id = v->struct_id;
            e->array_len = v->array_len;
            if (v->type == RS_TY_ARRAY)
                e->struct_id = rs_intern_ptr_array(ctx->mod, v->elem_type,
                                                   v->elem_struct_id,
                                                   v->array_len,
                                                   e->u.borrow.is_mut);
            else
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
        if (inner->type == RS_TY_STRUCT && inner->struct_id >= 0 &&
            (size_t)inner->struct_id < ctx->mod->struct_count) {
            const RsStructDef *isd = &ctx->mod->structs[inner->struct_id];
            if (memmem(isd->name, isd->name_len, "PollFn", 6) ||
                memmem(isd->name, isd->name_len, "Pending", 7)) {
                e->type = RS_TY_UNKNOWN;
                e->struct_id = -1;
                break;
            }
            RsTypeKind oty = RS_TY_INFER;
            int osid = -1;
            if (rs_lookup_impl_assoc_type(isd->name, isd->name_len,
                                          "Output", 6, &oty, &osid) &&
                !rs_type_is_unresolved(oty)) {
                e->type = oty;
                e->struct_id = osid;
                break;
            }
            if (memmem(isd->name, isd->name_len, "Select", 6)) {
                int either_tpl = -1;
                for (size_t ei = 0; ei < ctx->mod->enum_count; ei++) {
                    const RsEnumDef *ed = &ctx->mod->enums[ei];
                    if (!ed->is_instance && ed->type_param_count == 2 &&
                        ((ed->name_len == 6 && memcmp(ed->name, "Either", 6) == 0) ||
                         (ed->name_len > 8 &&
                          memcmp(ed->name + ed->name_len - 8, "__Either", 8) == 0))) {
                        either_tpl = (int)ei;
                        break;
                    }
                }
                if (either_tpl >= 0) {
                    RsTypeKind aargs[2] = { RS_TY_UNKNOWN, RS_TY_UNKNOWN };
                    int asids[2] = { -1, -1 };
                    int inst = rs_intern_generic_enum_n(ctx->mod, either_tpl,
                                                        aargs, asids, 2, e->span);
                    if (inst >= 0) {
                        e->type = RS_TY_ENUM;
                        e->struct_id = inst;
                        break;
                    }
                }
            }
        }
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
            if (ty == RS_TY_ARRAY && s->u.let_s.init->kind == RS_EXPR_ARRAY_LIT &&
                !rs_type_is_unresolved(ety))
                s->u.let_s.init->elem_type = ety;
            if (ty == RS_TY_ARRAY && s->u.let_s.init->kind == RS_EXPR_ARRAY_LIT &&
                !rs_type_is_unresolved(ety))
                s->u.let_s.init->elem_struct_id = esid;
            {
                /* Placeholder annotation (`Vec<_>`): contextualizing
                 * with it poisons the initializer with the unresolved
                 * instance; let it type naturally and adopt below. */
                bool placeholder_ann9 = false;
                if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0) {
                    if (ty == RS_TY_STRUCT &&
                        (size_t)sid < ctx->mod->struct_count &&
                        ctx->mod->structs[sid].is_instance) {
                        const RsStructDef *asd9 = &ctx->mod->structs[sid];
                        for (size_t k9 = 0; k9 < asd9->template_arg_count; k9++)
                            if (rs_type_is_unresolved(asd9->template_args[k9]))
                                placeholder_ann9 = true;
                    } else if (ty == RS_TY_ENUM &&
                               (size_t)sid < ctx->mod->enum_count &&
                               ctx->mod->enums[sid].is_instance) {
                        const RsEnumDef *aed9 = &ctx->mod->enums[sid];
                        for (size_t k9 = 0; k9 < aed9->template_arg_count; k9++)
                            if (rs_type_is_unresolved(aed9->template_args[k9]))
                                placeholder_ann9 = true;
                    }
                }
                if (ty != RS_TY_INFER && !placeholder_ann9)
                    contextualize_expr(ctx->mod, s->u.let_s.init, ty, sid);
            }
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
            if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0 &&
                s->u.let_s.init->type == ty && s->u.let_s.init->struct_id >= 0 &&
                s->u.let_s.init->struct_id != sid) {
                /* `Vec<_>`-style annotation: placeholder instance with
                 * unresolved template args — adopt the initializer's
                 * concrete instance of the same template. */
                bool unres9 = false;
                int tsid9 = -1;
                if (ty == RS_TY_STRUCT &&
                    (size_t)sid < ctx->mod->struct_count &&
                    ctx->mod->structs[sid].is_instance) {
                    const RsStructDef *asd9 = &ctx->mod->structs[sid];
                    tsid9 = asd9->template_sid;
                    for (size_t k9 = 0; k9 < asd9->template_arg_count; k9++)
                        if (rs_type_is_unresolved(asd9->template_args[k9]))
                            unres9 = true;
                } else if (ty == RS_TY_ENUM &&
                           (size_t)sid < ctx->mod->enum_count &&
                           ctx->mod->enums[sid].is_instance) {
                    const RsEnumDef *aed9 = &ctx->mod->enums[sid];
                    tsid9 = aed9->template_eid;
                    for (size_t k9 = 0; k9 < aed9->template_arg_count; k9++)
                        if (rs_type_is_unresolved(aed9->template_args[k9]))
                            unres9 = true;
                }
                if (unres9 && tsid9 >= 0) {
                    int isid9 = -1;
                    if (ty == RS_TY_STRUCT &&
                        (size_t)s->u.let_s.init->struct_id <
                            ctx->mod->struct_count)
                        isid9 = ctx->mod->structs[s->u.let_s.init->struct_id]
                                    .template_sid;
                    else if (ty == RS_TY_ENUM &&
                             (size_t)s->u.let_s.init->struct_id <
                                 ctx->mod->enum_count)
                        isid9 = ctx->mod->enums[s->u.let_s.init->struct_id]
                                    .template_eid;
                    if (isid9 == tsid9) {
                        sid = s->u.let_s.init->struct_id;
                        ety = s->u.let_s.init->elem_type;
                        esid = s->u.let_s.init->elem_struct_id;
                        alen = s->u.let_s.init->array_len;
                        s->u.let_s.struct_id = sid;
                        s->u.let_s.elem_type = ety;
                        s->u.let_s.elem_struct_id = esid;
                        s->u.let_s.array_len = alen;
                    }
                }
            }
            if (ty == RS_TY_PTR && sid >= 0 &&

                (size_t)sid < ctx->mod->ptr_count &&

                s->u.let_s.init->type == RS_TY_SLICE &&

                (rs_type_is_unresolved(ctx->mod->ptrs[sid].elem_type) ||

                 (ctx->mod->ptrs[sid].elem_type == RS_TY_SLICE &&

                  ctx->mod->ptrs[sid].elem_struct_id >= 0 &&

                  (size_t)ctx->mod->ptrs[sid].elem_struct_id <

                      ctx->mod->slice_count &&

                  rs_type_is_unresolved(

                      ctx->mod->slices[ctx->mod->ptrs[sid].elem_struct_id].elem_type)))) {
                const RsExpr *ini = s->u.let_s.init;
                ty = RS_TY_SLICE;
                sid = ini->struct_id;
                ety = ini->elem_type;
                esid = ini->elem_struct_id;
                alen = ini->array_len;
            }
            if (ty == RS_TY_SLICE && sid >= 0 &&

                (size_t)sid < ctx->mod->slice_count &&

                rs_type_is_unresolved(ctx->mod->slices[sid].elem_type) &&

                s->u.let_s.init->type == RS_TY_SLICE &&

                s->u.let_s.init->struct_id >= 0 &&

                (size_t)s->u.let_s.init->struct_id < ctx->mod->slice_count &&

                !rs_type_is_unresolved(ctx->mod->slices[s->u.let_s.init->struct_id].elem_type)) {

                /* `&[_]` annotation: adopt the initializer slice type. */

                const RsExpr *ini = s->u.let_s.init;

                sid = ini->struct_id;

                ety = ini->elem_type;

                esid = ini->elem_struct_id;

                alen = ini->array_len;

            }


            if (ty == RS_TY_PTR && sid >= 0 &&

                (size_t)sid < ctx->mod->ptr_count &&

                ctx->mod->ptrs[sid].elem_type == RS_TY_STRUCT &&

                ctx->mod->ptrs[sid].elem_struct_id >= 0 &&

                (size_t)ctx->mod->ptrs[sid].elem_struct_id < ctx->mod->struct_count &&

                s->u.let_s.init->type == RS_TY_PTR &&

                s->u.let_s.init->struct_id >= 0 &&

                (size_t)s->u.let_s.init->struct_id < ctx->mod->ptr_count &&

                ctx->mod->ptrs[s->u.let_s.init->struct_id].elem_type == RS_TY_STRUCT &&

                ctx->mod->ptrs[s->u.let_s.init->struct_id].elem_struct_id >= 0 &&

                (size_t)ctx->mod->ptrs[s->u.let_s.init->struct_id].elem_struct_id <

                    ctx->mod->struct_count) {

                /* `*const Foo<[_]>` annotation: adopt the concrete DST

                 * instance implied by the initializer array field. */

                const RsStructDef *dsd9 = &ctx->mod->structs[ctx->mod->ptrs[sid].elem_struct_id];

                const RsStructDef *ssd9 = &ctx->mod->structs[ctx->mod->ptrs[s->u.let_s.init->struct_id].elem_struct_id];


                if (dsd9->is_instance && ssd9->is_instance &&

                    dsd9->template_sid >= 0 &&

                    dsd9->template_sid == ssd9->template_sid &&

                    ctx->mod->structs[dsd9->template_sid].type_param_count == 1 &&

                    dsd9->field_count == ssd9->field_count && dsd9->field_count >= 1) {

                    size_t last9 = dsd9->field_count - 1;

                    const RsStructField *df9 = &dsd9->fields[last9];

                    const RsStructField *sf9 = &ssd9->fields[last9];


                    if (df9->type == RS_TY_SLICE && df9->struct_id >= 0 &&

                        (size_t)df9->struct_id < ctx->mod->slice_count &&

                        rs_type_is_unresolved(ctx->mod->slices[df9->struct_id].elem_type)) {

                        /* Concrete element type: from the source field, or from

                         * the initializer literal when both instances share the

                         * same hole slice definition. */

                        int csid9 = -1;


                        if (sf9->type == RS_TY_SLICE && sf9->struct_id >= 0 &&

                            (size_t)sf9->struct_id < ctx->mod->slice_count &&

                            !rs_type_is_unresolved(ctx->mod->slices[sf9->struct_id].elem_type))

                            csid9 = sf9->struct_id;

                        else if (sf9->type == RS_TY_ARRAY)

                            csid9 = rs_intern_slice(ctx->mod, sf9->elem_type,

                                                      sf9->elem_struct_id,

                                                      ctx->mod->slices[df9->struct_id].is_mut);

                        else {

                            const RsExpr *lit9 = s->u.let_s.init;


                            if (lit9->kind == RS_EXPR_BORROW) lit9 = lit9->u.borrow.expr;

                            if (lit9->kind == RS_EXPR_STRUCT_LIT) {

                                for (size_t fi9 = 0; fi9 < lit9->u.struct_lit.field_count; fi9++) {

                                    const RsExpr *fv9;

                                    RsTypeKind ek9 = RS_TY_INFER;

                                    int esid9 = -1;


                                    if (lit9->u.struct_lit.fields[fi9].index != last9) continue;

                                    fv9 = lit9->u.struct_lit.fields[fi9].value;

                                    if (!rs_type_is_unresolved(fv9->elem_type)) {

                                        ek9 = fv9->elem_type;

                                        esid9 = fv9->elem_struct_id;

                                    } else if (fv9->kind == RS_EXPR_ARRAY_LIT && fv9->u.array_lit.elems.count) {

                                        ek9 = fv9->u.array_lit.elems.items[0]->type;

                                        esid9 = fv9->u.array_lit.elems.items[0]->struct_id;

                                    } else if (fv9->kind == RS_EXPR_ARRAY_REPEAT) {

                                        ek9 = fv9->u.array_repeat.val->type;

                                        esid9 = fv9->u.array_repeat.val->struct_id;

                                    }

                                    if (!rs_type_is_unresolved(ek9))

                                        csid9 = rs_intern_slice(ctx->mod, ek9, esid9,

                                                                  ctx->mod->slices[df9->struct_id].is_mut);

                                    break;

                                }

                            }

                        }

                        if (csid9 >= 0) {

                            int cinst9 = rs_intern_generic_struct1(ctx->mod, dsd9->template_sid, RS_TY_SLICE, csid9, s->span);


                            if (cinst9 >= 0)

                                sid = rs_intern_ptr(ctx->mod, RS_TY_STRUCT, cinst9, ctx->mod->ptrs[sid].is_mut);

                        }

                    }

                }

            }


            if (ty == RS_TY_INFER || rs_type_is_unresolved(ty)) {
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
        s->binding = (unsigned)(ctx->sym_count - 1);
        ctx->syms[ctx->sym_count - 1].decl = s;
        ctx->syms[ctx->sym_count - 1].is_thread_local =
            s->u.let_s.is_thread_local;
        if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_VAR) {
            const RsSym *isym = find_sym(ctx, s->u.let_s.init->u.var.name,
                                         s->u.let_s.init->u.var.len);
            if (isym && isym->is_ref)
                ctx->syms[ctx->sym_count - 1].is_ref = true;
        }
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
                 !ctx->mod->ptrs[ptr->struct_id].is_mut)) {
                cf_micro_diag_error_at(s->span.line, s->span.col, "expected mutable pointer");
            }
            RsTypeKind vty = ptr->type;
            int vsid = ptr->struct_id;
            if (ptr->type == RS_TY_PTR && ptr->struct_id >= 0 &&
                (size_t)ptr->struct_id < ctx->mod->ptr_count) {
                const RsPtrDef *pd = &ctx->mod->ptrs[ptr->struct_id];
                vty = pd->elem_type;
                vsid = pd->elem_struct_id;
            } else if (ptr->type == RS_TY_STRUCT && ptr->struct_id >= 0 &&
                       (size_t)ptr->struct_id < ctx->mod->struct_count) {
                const RsFn *dfn = find_op_fn(ctx, ptr->struct_id, "deref", 1, RS_TY_UNKNOWN, -1);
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
                s->binding = (unsigned)gcid;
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
        if (!indirect_mut && s->u.assign_s.field) {
            /* Assignment through a `&mut` field (e.g. `slice.data[0] += 1`
             * where data: &'a mut [T]) is allowed on immutable bindings. */
            int msid = sym->struct_id;
            RsTypeKind mkind = sym->type;
            if (mkind == RS_TY_PTR && msid >= 0 &&
                (size_t)msid < ctx->mod->ptr_count &&
                ctx->mod->ptrs[msid].elem_type == RS_TY_STRUCT) {
                mkind = RS_TY_STRUCT;
                msid = ctx->mod->ptrs[msid].elem_struct_id;
            }
            if (mkind == RS_TY_STRUCT && msid >= 0 &&
                (size_t)msid < ctx->mod->struct_count) {
                int mfid = find_field(ctx->mod, msid, s->u.assign_s.field,
                                      s->u.assign_s.field_len);
                if (mfid >= 0) {
                    const RsStructField *mf =
                        &ctx->mod->structs[msid].fields[mfid];
                    if (mf->type == RS_TY_PTR && mf->struct_id >= 0 &&
                        (size_t)mf->struct_id < ctx->mod->ptr_count &&
                        ctx->mod->ptrs[mf->struct_id].is_mut)
                        indirect_mut = true;
                    else if (mf->type == RS_TY_SLICE && mf->struct_id >= 0 &&
                             (size_t)mf->struct_id < ctx->mod->slice_count &&
                             ctx->mod->slices[mf->struct_id].is_mut)
                        indirect_mut = true;
                }
            }
        }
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
                RsTypeKind ft_base = sym->type;
                int ft_sid = assign_struct_id;
                for (int fd = 0; fd < 8 && ft_base == RS_TY_PTR &&
                                    ft_sid >= 0 &&
                                    (size_t)ft_sid < ctx->mod->ptr_count; fd++) {
                    ft_base = ctx->mod->ptrs[ft_sid].elem_type;
                    ft_sid = ctx->mod->ptrs[ft_sid].elem_struct_id;
                }
                if (ft_base == RS_TY_STRUCT && ft_sid >= 0 &&
                    (size_t)ft_sid < ctx->mod->struct_count) {
                    assign_struct_id = ft_sid;
                } else if (sym->type != RS_TY_STRUCT) {
                    cf_micro_diag_error_at(s->span.line, s->span.col,
                                           "field assignment on non-struct variable '%.*s'",
                                           (int)s->u.assign_s.name_len, s->u.assign_s.name);
                }
                int fid = -1;
                for (int fd = 0; fd < 8; fd++) {
                    fid = find_field(ctx->mod, assign_struct_id,
                                     s->u.assign_s.field,
                                     s->u.assign_s.field_len);
                    if (fid >= 0) break;
                    if (assign_struct_id < 0 ||
                        (size_t)assign_struct_id >= ctx->mod->struct_count)
                        break;
                    const RsStructDef *gsd =
                        &ctx->mod->structs[assign_struct_id];
                    bool guard_wrapper =
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "RwLockReadGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "RwLockWriteGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "MutexGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedRwLockReadGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedRwLockWriteGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "MappedMutexGuard") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "GenerationalRef") ||
                        type_name_starts_with_ident(gsd->name, gsd->name_len, "GenerationalRefMut") ||
                        is_synthetic_ref_guard(gsd->name, gsd->name_len);
                    size_t gta = gsd->template_arg_count
                                     ? gsd->template_arg_count - 1 : 0;
                    if (guard_wrapper && gsd->template_arg_count >= 1 &&
                        gsd->template_args[gta] == RS_TY_STRUCT &&
                        gsd->template_arg_sids[gta] >= 0 &&
                        (size_t)gsd->template_arg_sids[gta] <
                            ctx->mod->struct_count) {
                        assign_struct_id = gsd->template_arg_sids[gta];
                        continue;
                    }
                    if (gsd->name_len >= 3 && memcmp(gsd->name, "Box", 3) == 0 &&
                        gsd->field_count >= 1 &&
                        gsd->fields[0].elem_type == RS_TY_STRUCT &&
                        gsd->fields[0].elem_struct_id >= 0 &&
                        (size_t)gsd->fields[0].elem_struct_id <
                            ctx->mod->struct_count) {
                        assign_struct_id = gsd->fields[0].elem_struct_id;
                        continue;
                    }
                    break;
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
        if (s->u.assign_s.index && s->u.assign_s.op == RS_ASSIGN_EQ) {
            RsTypeKind base_t = RS_TY_INFER;
            int base_sid = -1;
            RsTypeKind base_ety = RS_TY_INFER;
            int base_esid = -1;
            if (s->u.assign_s.field) {
                if (assign_struct_id >= 0 &&
                    (size_t)assign_struct_id < ctx->mod->struct_count &&
                    s->u.assign_s.field_index <
                        ctx->mod->structs[assign_struct_id].field_count) {
                    const RsStructField *sf =
                        &ctx->mod->structs[assign_struct_id].fields[
                            s->u.assign_s.field_index];
                    base_t = sf->type;
                    base_sid = sf->struct_id;
                    base_ety = sf->elem_type;
                    base_esid = sf->elem_struct_id;
                }
            } else {
                base_t = sym->type;
                base_sid = sym->struct_id;
                base_ety = sym->elem_type;
                base_esid = sym->elem_struct_id;
            }
            if (base_t == RS_TY_PTR && base_sid >= 0 &&
                (size_t)base_sid < ctx->mod->ptr_count) {
                base_t = ctx->mod->ptrs[base_sid].elem_type;
                base_sid = ctx->mod->ptrs[base_sid].elem_struct_id;
            }
            s->u.assign_s.index_struct_id =
                (base_t == RS_TY_STRUCT && base_sid >= 0 &&
                 (size_t)base_sid < ctx->mod->struct_count) ? base_sid : -1;
            RsTypeKind ety = RS_TY_INFER;
            int esid = -1;
            if (base_t == RS_TY_ARRAY) {
                ety = base_ety;
                esid = base_esid;
            } else if (base_t == RS_TY_SLICE && base_sid >= 0 &&
                       (size_t)base_sid < ctx->mod->slice_count) {
                ety = ctx->mod->slices[base_sid].elem_type;
                esid = ctx->mod->slices[base_sid].elem_struct_id;
            } else if (base_t == RS_TY_STRUCT && base_sid >= 0 &&
                       (size_t)base_sid < ctx->mod->struct_count) {
                const RsStructDef *csd = &ctx->mod->structs[base_sid];
                if (csd->template_arg_count >= 1) {
                    size_t ai = 0;
                    if ((type_name_starts_with_ident(csd->name, csd->name_len,
                                                     "HashMap") ||
                         type_name_starts_with_ident(csd->name, csd->name_len,
                                                     "BTreeMap") ||
                         type_name_starts_with_ident(csd->name, csd->name_len,
                                                     "SlotMap")) &&
                        csd->template_arg_count >= 2)
                        ai = 1;
                    ety = csd->template_args[ai];
                    esid = csd->template_arg_sids[ai];
                    if (type_name_starts_with_ident(csd->name, csd->name_len,
                                                    "SmallVec") &&
                        ety == RS_TY_ARRAY) {
                        ety = csd->template_arg_elem_types[ai];
                        esid = csd->template_arg_elem_sids[ai];
                    }
                }
            }
            if ((ety == RS_TY_ENUM || ety == RS_TY_STRUCT) &&
                !rs_type_is_unresolved(ety)) {
                contextualize_expr(ctx->mod, s->u.assign_s.value, ety, esid);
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
        if (s->u.ret_expr) check_expr(ctx, s->u.ret_expr);
        break;
    case RS_STMT_CONTINUE:
        break;
    }
}

static bool find_break_type_expr(const RsExpr *e, const char *label,
                                 size_t len, RsTypeKind *ty, int *sid);
static bool find_break_type_block(const RsBlock *blk, const char *label,
                                  size_t len, RsTypeKind *ty, int *sid) {
    if (!blk) return false;
    for (size_t i = 0; i < blk->count; i++) {
        const RsStmt *st = blk->items[i];
        if (!st) continue;
        if (st->kind == RS_STMT_BREAK && st->label && st->u.ret_expr &&
            st->label_len == len &&
            memcmp(st->label, label, len) == 0 &&
            !rs_type_is_unresolved(st->u.ret_expr->type)) {
            *ty = st->u.ret_expr->type;
            *sid = st->u.ret_expr->struct_id;
            return true;
        }
        if (st->kind == RS_STMT_IF) {
            if (find_break_type_block(&st->u.if_s.then_blk, label, len, ty, sid))
                return true;
            if (st->u.if_s.has_else &&
                find_break_type_block(&st->u.if_s.else_blk, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_BLOCK) {
            if (find_break_type_block(&st->u.block_s, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_WHILE) {
            if (find_break_type_block(&st->u.while_s.body, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_FOR) {
            if (find_break_type_block(&st->u.for_s.body, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_LOOP) {
            if (find_break_type_block(&st->u.loop_s.body, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_EXPR) {
            if (find_break_type_expr(st->u.expr, label, len, ty, sid))
                return true;
        } else if (st->kind == RS_STMT_LET) {
            if (find_break_type_expr(st->u.let_s.init, label, len, ty, sid))
                return true;
        }
    }
    if (blk->tail)
        return find_break_type_expr(blk->tail, label, len, ty, sid);
    return false;
}

static bool find_break_type_expr(const RsExpr *e, const char *label,
                                 size_t len, RsTypeKind *ty, int *sid) {
    if (!e) return false;
    if (e->kind == RS_EXPR_IF) {
        if (find_break_type_block(&e->u.if_expr.then_blk, label, len, ty, sid))
            return true;
        if (e->u.if_expr.has_else &&
            find_break_type_block(&e->u.if_expr.else_blk, label, len, ty, sid))
            return true;
    } else if (e->kind == RS_EXPR_MATCH) {
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
            if (find_break_type_expr(e->u.match_expr.arms[i].body, label, len, ty, sid))
                return true;
    } else if (e->kind == RS_EXPR_METHOD_CALL) {
        if (find_break_type_expr(e->u.method_call.receiver, label, len, ty, sid))
            return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            if (find_break_type_expr(e->u.method_call.args.items[i], label, len, ty, sid))
                return true;
    } else if (e->kind == RS_EXPR_CALL) {
        for (size_t i = 0; i < e->u.call.args.count; i++)
            if (find_break_type_expr(e->u.call.args.items[i], label, len, ty, sid))
                return true;
    } else if (e->kind == RS_EXPR_BORROW) {
        return find_break_type_expr(e->u.borrow.expr, label, len, ty, sid);
    } else if (e->kind == RS_EXPR_UNARY) {
        return find_break_type_expr(e->u.unary.operand, label, len, ty, sid);
    } else if (e->kind == RS_EXPR_CAST) {
        return find_break_type_expr(e->u.cast.expr, label, len, ty, sid);
    }
    return false;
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
    /* Deferred re-resolution for generic-instance receivers whose
     * instance was refined by a later statement in this block. */
    for (unsigned di9 = 0; di9 < ctx->deferred_count; di9++) {
        RsExpr *de9 = ctx->deferred[di9].e;
        if (!de9) continue;
        RsExpr *recv9 = de9->u.method_call.receiver;
        /* Checker rewrites may wrap the receiver (autoderef calls,
         * derefs, borrows): unwrap to the underlying variable. */
        while (recv9 && recv9->kind != RS_EXPR_VAR) {
            if (recv9->kind == RS_EXPR_METHOD_CALL)
                recv9 = recv9->u.method_call.receiver;
            else if (recv9->kind == RS_EXPR_UNARY)
                recv9 = recv9->u.unary.operand;
            else if (recv9->kind == RS_EXPR_BORROW)
                recv9 = recv9->u.borrow.expr;
            else
                break;
        }
        if (!recv9 || recv9->kind != RS_EXPR_VAR) {
            ctx->deferred[di9].e = NULL;
            continue;
        }
        unsigned b9 = recv9->binding;
        if (b9 >= ctx->sym_count) continue;
        RsSym *sym9 = &ctx->syms[b9];
        if (!sym9->name || sym9->len != recv9->u.var.len ||
            memcmp(sym9->name, recv9->u.var.name, sym9->len) != 0) {
            ctx->deferred[di9].e = NULL;
            continue;
        }
        if (sym9->type != RS_TY_STRUCT ||
            sym9->struct_id == ctx->deferred[di9].sid)
            continue;
        ctx->deferred[di9].e = NULL;
        recv9->type = sym9->type;
        recv9->struct_id = sym9->struct_id;
        recv9->elem_type = sym9->elem_type;
        recv9->elem_struct_id = sym9->elem_struct_id;
        recv9->array_len = sym9->array_len;
        const RsFn *fn9 = find_receiver_method(
            ctx, recv9, de9->u.method_call.name,
            de9->u.method_call.name_len);
        if (!fn9) {
            rs_activate_struct_instance_force(ctx->mod, sym9->struct_id);
            fn9 = find_receiver_method(ctx, recv9, de9->u.method_call.name,
                                       de9->u.method_call.name_len);
        }
        if (fn9 && fn9->param_count ==
                       de9->u.method_call.args.count + 1) {
            if (fn9->generic_impl_body || fn9->type_param_count > 0)
                fn9 = specialize_shared_fn(ctx, fn9, recv9,
                                           &de9->u.method_call.args, de9);
            if (fn9 && fn9 != de9->callee) {
                de9->callee = fn9;
                de9->type = fn9->ret_type;
                de9->struct_id = fn9->ret_struct_id;
                de9->u.method_call.recv_struct_id = recv9->struct_id;
                if (fn9->param_count > 0)
                    de9->u.method_call.recv_is_ref = fn9->params[0].is_ref;
            }
        }
    }
    if (ctx->fn && blk == &ctx->fn->body) {
        /* Deferred calls whose receiver instance never changed are
         * genuine resolution failures: keep the old behavior of
         * erasing them to a default value instead of reaching
         * lowering with no callee. (Calls whose receiver did change
         * but still have no callee are container intercepts that
         * lowering handles without one.) */
        for (unsigned di9 = 0; di9 < ctx->deferred_count; di9++) {
            RsExpr *de9 = ctx->deferred[di9].e;
            if (!de9 || de9->callee) continue;
            RsExpr *recv9 = de9->u.method_call.receiver;
            while (recv9 && recv9->kind != RS_EXPR_VAR) {
                if (recv9->kind == RS_EXPR_METHOD_CALL)
                    recv9 = recv9->u.method_call.receiver;
                else if (recv9->kind == RS_EXPR_UNARY)
                    recv9 = recv9->u.unary.operand;
                else if (recv9->kind == RS_EXPR_BORROW)
                    recv9 = recv9->u.borrow.expr;
                else
                    break;
            }
            if (!recv9 || recv9->kind != RS_EXPR_VAR) continue;
            unsigned b9 = recv9->binding;
            if (b9 >= ctx->sym_count) continue;
            RsSym *sym9 = &ctx->syms[b9];
            if (!sym9->name || sym9->len != recv9->u.var.len ||
                memcmp(sym9->name, recv9->u.var.name, sym9->len) != 0)
                continue;
            if (sym9->struct_id != ctx->deferred[di9].sid) continue;
            RsExpr *d9 = rs_new_expr(&ctx->mod->arena, RS_EXPR_DEFAULT,
                                     de9->span);
            d9->type = !rs_type_is_unresolved(de9->type) ? de9->type
                                                        : RS_TY_VOID;
            d9->struct_id = d9->type == RS_TY_VOID ? -1 : de9->struct_id;
            *de9 = *d9;
            ctx->deferred[di9].e = NULL;
        }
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
    if (fn->module_id >= 0 && !rs_module_crate_active(fn->module_id) &&
        !rs_module_crate_consumes_lower(fn->module_id))
        return;
    RsCheckCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod = mod;
    ctx.fn = fn;
    if (fn->name_len >= 12 && memcmp(fn->name, "_rs_closure_", 12) == 0) {
        for (size_t j = 0; j < fn->param_count; j++) {
            RsParam *p = &fn->params[j];
            if (rs_type_is_unresolved(p->type)) {
                p->type = rs_type_unknown(mod, p->span,
                                          RS_SHIM_CHECK_METHOD_FALLBACK,
                                          "closure parameter type unknown");
                p->struct_id = -1;
            }
        }
    }
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        bool can_mut = p->is_mut;
        if (p->type == RS_TY_SLICE && p->struct_id >= 0 &&
            (size_t)p->struct_id < mod->slice_count) {
            const RsSliceDef *sd = &mod->slices[p->struct_id];
            push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                          p->struct_id, sd->elem_type, sd->elem_struct_id, 0, p->span);
            ctx.syms[ctx.sym_count - 1].is_ref = p->is_ref;
        } else {
            push_sym_full(&ctx, p->name, p->name_len, can_mut, p->type,
                          p->struct_id, p->elem_type, p->elem_struct_id,
                          p->array_len, p->span);
            ctx.syms[ctx.sym_count - 1].array_inner_len = p->array_inner_len;
            ctx.syms[ctx.sym_count - 1].is_ref = p->is_ref;
        }
    }
    int saved_ctor_mod = s_ctor_module_id;
    const char *saved_ctor_path = s_ctor_source_path;
    const char *saved_ctor_source = s_ctor_source;
    s_ctor_module_id = fn->module_id;
    s_ctor_source_path = fn->source_path;
    s_ctor_source = fn->source;
    if (!fn->inferred_ret && fn->body.tail &&
        !rs_type_is_unresolved(fn->ret_type) && fn->ret_type != RS_TY_VOID)
        contextualize_expr(mod, fn->body.tail, fn->ret_type,
                           fn->ret_struct_id);
    bool tmpl_suppress = fn->type_param_count > 0;
    bool prev_suppress = cf_micro_diag_get_suppress();
    if (tmpl_suppress) cf_micro_diag_set_suppress(true);
    check_block(&ctx, &fn->body);
    if (tmpl_suppress) cf_micro_diag_set_suppress(prev_suppress);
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
        } else if (fn->name_len >= 12 &&
                   memcmp(fn->name, "_rs_closure_", 12) == 0 &&
                   rs_type_is_unresolved(fn->ret_type)) {
            RS_SHIM(RS_SHIM_CHECK_METHOD_FALLBACK, fn->span);
            fn->ret_type = rs_type_unknown(mod, fn->span,
                                           RS_SHIM_CHECK_METHOD_FALLBACK,
                                           "closure return type unknown");
            fn->ret_struct_id = -1;
        }
    }
    /* Mono copies whose declared return still contains unresolved
     * placeholders (a type param mono could not infer, e.g. map<U>
     * from a closure): bind them from the checked body tail type,
     * mirroring inferred_ret handling above. */
    if (!fn->inferred_ret && fn->mono_instantiated && fn->body.tail &&
        check_type_has_unresolved(mod, fn->ret_type, fn->ret_struct_id, 0) &&
        !rs_type_is_unresolved(fn->body.tail->type) &&
        fn->body.tail->type != RS_TY_VOID &&
        !check_type_has_unresolved(mod, fn->body.tail->type,
                                    fn->body.tail->struct_id, 0)) {
        RsTypeKind targs9[8];
        int tsids9[8];
        RsTypeKind telems9[8];
        int telemsids9[8];
        for (size_t k = 0; k < 8; k++) {
            targs9[k] = RS_TY_INFER;
            tsids9[k] = -1;
            telems9[k] = RS_TY_INFER;
            telemsids9[k] = -1;
        }
        infer_tpl_type_arg(mod, fn->ret_type, fn->ret_struct_id,
                           RS_TY_INFER, -1, fn->body.tail->type,
                           fn->body.tail->struct_id,
                           fn->body.tail->elem_type,
                           fn->body.tail->elem_struct_id, targs9, tsids9,
                           telems9, telemsids9);
        RsTypeKind nrty9 = fn->ret_type;
        int nrsid9 = fn->ret_struct_id;
        if (rs_subst_generic_type_ex(mod, &nrty9, &nrsid9, NULL, NULL, NULL,
                                     targs9, tsids9, 8, fn->span, telems9,
                                     telemsids9, NULL) &&
            !check_type_has_unresolved(mod, nrty9, nrsid9, 0)) {
            fn->ret_type = nrty9;
            fn->ret_struct_id = nrsid9;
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
        if (ti->is_template)
            continue;
        if (is_known_builtin_trait(ti->trait_name, ti->trait_len))
            continue;
        int tid = rs_find_trait(mod, ti->trait_name, ti->trait_len);
        if (tid < 0) {
            cf_micro_diag_error_at(ti->span.line, ti->span.col,
                                   "unknown trait '%.*s'",
                                   (int)ti->trait_len, ti->trait_name);
        }
        const RsTraitDef *td = &mod->traits[tid];
        if (rs_parse_type_name(ti->type_name, ti->type_len) != RS_TY_INFER)
            continue;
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
            /* Generic impl methods carry the impl type parameters on

             * the fn; find_fn skips templates, so fall back to the

             * incl-generic finder for the exact name. */

            if (!fn) fn = find_fn_incl_generic(mod, mangled, tlen + 2 + mlen);

            if (!fn) {
                for (size_t fi = 0; fi < mod->fn_count; fi++) {
                    const RsFn *cf = &mod->fns[fi];
                    if (cf->name_len < tlen + 2 + 2 + mlen) continue;
                    if (memcmp(cf->name, ti->type_name, tlen) != 0 ||
                        cf->name[tlen] != '_' || cf->name[tlen + 1] != '_')
                        continue;
                    if (cf->name[cf->name_len - mlen - 2] != '_' ||
                        cf->name[cf->name_len - mlen - 1] != '_' ||
                        memcmp(cf->name + cf->name_len - mlen, sig->name, mlen) != 0)
                        continue;
                    fn = cf;
                    break;
                }
            }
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

static void check_const_once(RsModule *mod, RsConstDef *cd) {
    if (!cd || cd->checked || !cd->value) return;
    cd->checked = true;
    RsCheckCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod = mod;
    ctx.const_name = cd->name;
    ctx.const_name_len = cd->name_len;
    if (cd->source_path && cd->source)
        cf_micro_diag_set_source("rust", cd->source_path, cd->source);
    if (cd->type == RS_TY_ARRAY) {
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

static void check_consts_for_crate(RsModule *mod, int crate) {
    for (size_t i = 0; i < mod->const_count; i++) {
        if (!rs_module_crate_active(mod->consts[i].module_id)) continue;
        if (crate >= 0 && rs_module_crate_index(mod->consts[i].module_id) != crate)
            continue;
        check_const_once(mod, &mod->consts[i]);
    }
}

static void check_fns_for_crate(RsModule *mod, int crate, int pass) {
    for (size_t step = 0; step < mod->fn_count; step++) {
        size_t i = pass == 1 ? mod->fn_count - 1 - step : step;
        RsFn *fn = &mod->fns[i];
        if (fn->is_test && !mod->test_mode) continue;
        if (fn->type_param_count > 0) continue;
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

static void check_consumer_fns(RsModule *mod, int crate) {
    if (!rs_module_has_lower_crate()) return;
    size_t fn_save = mod->fn_count;
    size_t ti_save = mod->trait_impl_count;
    RsFn *fns_before = mod->fns;
    size_t structs_before = mod->struct_count;
    size_t enums_before = mod->enum_count;
    cf_micro_diag_set_suppress(true);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t step = 0; step < fn_save; step++) {
            size_t idx = step;
            RsFn *fn = &mod->fns[idx];
            if (fn->is_test && !mod->test_mode) continue;
            if (fn->type_param_count > 0) continue;
            if (rs_module_crate_active(fn->module_id)) continue;
            if (!rs_module_crate_consumes_lower(fn->module_id)) continue;
            if (crate >= 0 && rs_module_crate_index(fn->module_id) != crate) continue;
            if (pass == 0 && fn->name_len >= 12 &&
                memcmp(fn->name, "_rs_closure_", 12) == 0)
                continue;
            if (fn->source_path && fn->source)
                cf_micro_diag_set_source("rust", fn->source_path, fn->source);
            check_fn_once(mod, fn);
        }
    }
    cf_micro_diag_set_suppress(false);
    mod->fn_count = fn_save;
    mod->trait_impl_count = ti_save;
}

void rs_check_module_begin(RsModule *mod) {
    reserve_fn_slots(mod, 16384);
    check_trait_impls(mod);
}

void rs_check_crate(RsModule *mod, int crate) {
    reserve_fn_slots(mod, 16384);
    check_consts_for_crate(mod, crate);
    check_fns_for_crate(mod, crate, 0);
    check_fns_for_crate(mod, crate, 1);
    check_fns_for_crate(mod, crate, 1);
    check_fns_for_crate(mod, crate, 1);
    check_consumer_fns(mod, crate);
}

void rs_check_module(RsModule *mod) {
    reserve_fn_slots(mod, 16384);
    check_trait_impls(mod);
    check_consts_for_crate(mod, -1);
    check_fns_for_crate(mod, -1, 0);
    check_fns_for_crate(mod, -1, 1);
    check_fns_for_crate(mod, -1, 1);
    check_fns_for_crate(mod, -1, 1);
    check_consumer_fns(mod, -1);
}
