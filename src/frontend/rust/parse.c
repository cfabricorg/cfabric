#include "internal.h"

#include "diag.h"

#include "cfabric_ir.h"

#include <ctype.h>

#include <stdio.h>

#include <stdlib.h>

#include <string.h>



static const char *expand_macro_rules(const char *src, RsArena *arena);

#include "parse_cfg.inc"

#include "parse_modules.inc"



static void rs_join_path(char *out, size_t cap, const char *const *segs,

                         const size_t *lens, size_t count) {

    size_t used = 0;

    if (cap) out[0] = '\0';

    for (size_t i = 0; i < count && used + 4 < cap; i++) {

        int n = snprintf(out + used, cap - used, "%s%.*s", i ? "::" : "",

                         (int)lens[i], segs[i]);

        if (n < 0) break;

        used += (size_t)n;

        if (used >= cap) used = cap - 1;

    }

}



static int s_parse_import_scope = 0;

static int s_next_parse_import_scope = 0;

static int *s_import_scope_parent = NULL;

static size_t s_import_scope_parent_cap = 0;



static void ensure_import_scope_parent(int scope) {

    if (scope < 0) return;

    size_t need = (size_t)scope + 1;

    if (need <= s_import_scope_parent_cap) return;

    size_t ncap = s_import_scope_parent_cap ? s_import_scope_parent_cap : 1024;

    while (ncap < need) ncap *= 2;

    s_import_scope_parent = (int *)realloc(s_import_scope_parent,

                                           ncap * sizeof(int));

    memset(s_import_scope_parent + s_import_scope_parent_cap, 0,

           (ncap - s_import_scope_parent_cap) * sizeof(int));

    s_import_scope_parent_cap = ncap;

}



static bool parse_import_scope_visible(int scope) {

    int cur = s_parse_import_scope;

    for (int depth = 0; depth < 256; depth++) {

        if (scope == cur) return true;

        if (cur <= 0 || (size_t)cur >= s_import_scope_parent_cap) break;

        cur = s_import_scope_parent[cur];

    }

    return false;

}



static const RsTok *cur(const RsParser *p) {

    return &p->lex.cur;

}



static RsAttr *parse_attrs(RsParser *p, int *out_enabled);

static void skip_parser_braces(RsParser *p);

static RsExpr *parse_pattern_expr(RsParser *p);

static RsExpr *parse_pattern_expr_ext(RsParser *p);

static void parse_push_pattern_locals(RsParser *p, const RsExpr *pat,

                                      const RsExpr *subject);

static void collect_pattern_bindings(const RsExpr *e, const char **names,

                                     size_t *lens, bool *muts, size_t *count);

static RsExpr *make_if_let_match(RsParser *p, RsExpr *pat_expr, RsExpr *subject,

                                 RsBlock then_blk, RsBlock else_blk,

                                 bool has_else, RsSpan span);



static int rs_lex_peek_is_coloncolon(RsParser *p) {

    RsLexer lx = p->lex;

    rs_lex_next(&lx);

    return lx.cur.kind == RS_TOK_COLONCOLON;

}



static void advance(RsParser *p) {

    rs_lex_next(&p->lex);

}



static void split_andand_to_amp(RsParser *p) {

    if (cur(p)->kind != RS_TOK_ANDAND) return;

    RsTok tok = *cur(p);

    tok.kind = RS_TOK_AMP;

    tok.text_len = 1;

    tok.span.len = 1;

    p->lex.cur = tok;

    p->lex.pos = tok.span.pos + 1;

    p->lex.col = tok.span.col + 1;

}



static void split_shl_to_lt(RsParser *p) {

    if (cur(p)->kind != RS_TOK_SHL) return;

    RsTok tok = *cur(p);

    tok.kind = RS_TOK_LT;

    tok.text_len = 1;

    tok.span.len = 1;

    p->lex.cur = tok;

    p->lex.pos = tok.span.pos + 1;

    p->lex.col = tok.span.col + 1;

}



/* `>>` / `>>=` where a single `>` is expected (nested generic
 * closers): split off the first `>`, leaving the rest to re-lex. */
static void split_shr_to_gt(RsParser *p) {

    if (cur(p)->kind != RS_TOK_SHR && cur(p)->kind != RS_TOK_SHREQ &&
        cur(p)->kind != RS_TOK_GE)
        return;

    RsTok tok = *cur(p);

    tok.kind = RS_TOK_GT;

    tok.text_len = 1;

    tok.span.len = 1;

    p->lex.cur = tok;

    p->lex.pos = tok.span.pos + 1;

    p->lex.col = tok.span.col + 1;

}



static void skip_angle_args_if_any(RsParser *p) {

    if (cur(p)->kind == RS_TOK_SHL) split_shl_to_lt(p);

    if (cur(p)->kind != RS_TOK_LT) return;

    int adepth = 1;

    advance(p);

    while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_LT) adepth++;

        else if (cur(p)->kind == RS_TOK_GT) adepth--;

        else if (cur(p)->kind == RS_TOK_SHR) {

            if (adepth >= 2) adepth -= 2;

            else {

                p->lex.cur.kind = RS_TOK_GT;

                p->lex.cur.text_len = 1;

                adepth = 0;

                break;

            }

        }

        advance(p);

    }

}



static bool match(RsParser *p, RsTokKind kind) {

    if (kind == RS_TOK_GT) split_shr_to_gt(p);

    if (cur(p)->kind == kind) {

        advance(p);

        return true;

    }

    return false;

}



static RsTok expect(RsParser *p, RsTokKind kind) {

    if (kind == RS_TOK_GT) split_shr_to_gt(p);

    RsTok tok = *cur(p);

    if (tok.kind != kind) {

        cf_micro_diag_error_at(tok.span.line, tok.span.col,

                               "expected %s, got %s",

                               rs_tok_name(kind), rs_tok_name(tok.kind));

    }

    advance(p);

    return tok;

}



static void push_struct(RsModule *mod, RsStructDef sd);

static const char *atomic_prim_type_name(const char *name, size_t len);

static void push_enum(RsModule *mod, RsEnumDef ed);

typedef struct {

    const char *name;

    size_t len;

    RsTypeKind type;

    int struct_id;

    RsTypeKind elem_type;

    int elem_struct_id;

    size_t array_len;

    RsTypeParam tps[8];

    size_t tp_count;

} RsTypeAlias;



static RsTypeAlias s_type_aliases[1024];

static size_t s_type_alias_count = 0;

static bool is_builtin_trait_name(const char *name, size_t len);

static const char *s_impl_self_name = NULL;

static const char *s_impl_trait_name = NULL;

static size_t s_impl_trait_len = 0;

static const RsTypeParam *s_active_tps = NULL;

static size_t s_active_tp_count = 0;

static int rs_active_tp_index(const char *name, size_t len) {
    if (!s_active_tps) return -1;
    for (size_t i = 0; i < s_active_tp_count; i++)
        if (!s_active_tps[i].is_const && s_active_tps[i].len == len &&
            memcmp(s_active_tps[i].name, name, len) == 0)
            return (int)i;
    return -1;
}

static const RsTypeParam *s_active_fn_tps = NULL;

static size_t s_active_fn_tp_count = 0;

static int s_no_pipe_binary = 0;

static bool s_parsing_pattern = false;
/* True while parsing a match/if/while scrutinee or condition, where
 * struct literals are not allowed (the following `{` opens the body). */
static bool s_no_struct_lit = false;



typedef struct {

    bool is_enum;

    int struct_id;

    const char *trait_name;

    size_t trait_len;

    RsTypeParam tps[8];

    size_t tp_count;

    size_t target_arg_count;

    size_t target_arg_to_tp[8];

    RsTypeKind target_arg_types[8];

    int target_arg_sids[8];

    bool has_target_arg_types;

    RsParser body_start;

    int module_id;

    bool active;

} RsGenericImplTpl;



static RsGenericImplTpl s_generic_impls[8192];

static size_t s_generic_impl_count = 0;

/* Trait impls for tuple (and unit) targets: `impl<T,U> Stream for (T,U)`.
 * These have no struct/enum template to key instantiation on, so they are
 * stored separately and instantiated on demand by receiver tuple type. */
static RsGenericImplTpl s_tuple_impls[1024];

static size_t s_tuple_impl_count = 0;

typedef struct {
    int tpl_index;
    RsTypeKind types[8];
    int sids[8];
    size_t count;
} RsTupleInstKey;

static RsTupleInstKey s_tuple_inst_keys[1024];

static size_t s_tuple_inst_key_count = 0;

typedef struct {
    const char *name;
    size_t len;
    RsTypeKind ty;
    int sid;
} RsTupleSelfType;

static RsTupleSelfType s_tuple_self_types[256];

static size_t s_tuple_self_type_count = 0;

static bool tuple_self_lookup(const char *name, size_t len,
                              RsTypeKind *out_ty, int *out_sid) {
    for (size_t i = 0; i < s_tuple_self_type_count; i++) {
        const RsTupleSelfType *e = &s_tuple_self_types[i];
        if (e->len == len && memcmp(e->name, name, len) == 0) {
            *out_ty = e->ty;
            *out_sid = e->sid;
            return true;
        }
    }
    return false;
}



typedef struct {

    size_t tpl_index;

    size_t arg_count;

    RsTypeKind types[8];

    int sids[8];

    size_t consts[8];

} RsImplInstKey;

static RsImplInstKey s_impl_inst_keys[32768];

static size_t s_impl_inst_key_count = 0;



typedef struct {

    const char *trait_name;

    size_t trait_len;

    const char *method_name;

    size_t method_len;

    RsParser start;

    int module_id;

    RsTypeParam tps[8];

    size_t tp_count;

} RsTraitDefaultTpl;



static RsTraitDefaultTpl s_trait_defaults[4096];

static size_t s_trait_default_count = 0;



typedef struct {

    const char *trait_name;

    size_t trait_len;

    const char *bound_name;

    size_t bound_len;

} RsBlanketImplTpl;

static RsBlanketImplTpl s_blanket_impls[1024];

static size_t s_blanket_impl_count = 0;



static bool s_active_subst = false;

static bool s_in_fn_bound_sig = false;

static RsTypeKind s_active_subst_types[8];

static int s_active_subst_sids[8];

static size_t s_active_subst_consts[8];

static size_t s_active_subst_arr_lens[8];

static RsTypeKind s_active_subst_elem_types[8];

static int s_active_subst_elem_sids[8];

static size_t s_last_arg_arr_lens[8];

static size_t s_last_arg_arr_inner_lens[8];

static RsTypeKind s_last_arg_elem_types[8];

static int s_last_arg_elem_sids[8];

static bool s_parsing_bound_args = false;



static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len);

static void instantiate_generic_impls(RsModule *mod, int tpl_sid, bool tpl_is_enum,

                                      const char *inst_name, size_t inst_len,

                                      const RsTypeKind *args,

                                      const int *arg_sids,

                                      const size_t *const_args,

                                      size_t arg_count);

static void instantiate_generic_impls_for_existing(RsModule *mod, int gsid);

static void instantiate_generic_impls_for_existing_enums(RsModule *mod, int geid);

static void activate_struct_instance(RsModule *mod, int sid);

static void activate_type_tree(RsModule *mod, RsTypeKind ty, int sid,

                               RsTypeKind ety, int esid, size_t alen,

                               int depth);



typedef struct {

    const char *self_name;

    size_t self_len;

    const char *trait_name;

    size_t trait_len;

    const char *name;

    size_t name_len;

    RsTypeKind type;

    int struct_id;

    RsTypeKind elem_type;

    int elem_struct_id;

    size_t array_len;

} RsImplAssocType;



static RsImplAssocType s_impl_assoc_types[4096];

static size_t s_impl_assoc_count = 0;



typedef struct {

    int sid;

    size_t param_index;

    const char *assoc_name;

    size_t assoc_len;

} RsAssocPlaceholder;

static RsAssocPlaceholder s_assoc_placeholders[4096];

static size_t s_assoc_placeholder_count = 0;

#define RS_ASSOC_SID_BASE (-2000000)



static int register_assoc_placeholder(size_t param_index,

                                      const char *assoc_name,

                                      size_t assoc_len) {

    for (size_t i = 0; i < s_assoc_placeholder_count; i++) {

        const RsAssocPlaceholder *e = &s_assoc_placeholders[i];

        if (e->param_index == param_index && e->assoc_len == assoc_len &&

            e->assoc_name && assoc_name &&

            memcmp(e->assoc_name, assoc_name, assoc_len) == 0)

            return e->sid;

    }

    if (s_assoc_placeholder_count >=

        sizeof(s_assoc_placeholders) / sizeof(s_assoc_placeholders[0]))

        return -1;

    int idx = (int)s_assoc_placeholder_count++;

    s_assoc_placeholders[idx] = (RsAssocPlaceholder){

        .sid = RS_ASSOC_SID_BASE - idx,

        .param_index = param_index,

        .assoc_name = assoc_name,

        .assoc_len = assoc_len

    };

    return s_assoc_placeholders[idx].sid;

}



static bool trait_bound_name_matches(const char *bound, size_t bl,

                                     const char *name, size_t nl);



static const RsAssocPlaceholder *find_assoc_placeholder(int sid) {

    if (sid > RS_ASSOC_SID_BASE) return NULL;

    size_t idx = (size_t)(RS_ASSOC_SID_BASE - sid);

    if (idx >= s_assoc_placeholder_count) return NULL;

    return &s_assoc_placeholders[idx];

}



static bool impl_trait_name_matches(const char *tn, size_t tl,

                                    const char *want, size_t wl) {

    if (!want || wl == 0) return true;

    if (!tn || tl == 0) return false;

    if (tl == wl && memcmp(tn, want, wl) == 0) return true;

    const char *base = tn;

    size_t bl = tl;

    for (size_t i = 0; i + 1 < tl; i++) {

        if (tn[i] == '_' && tn[i + 1] == '_') {

            base = tn + i + 2;

            bl = tl - i - 2;

        }

    }

    return bl == wl && memcmp(base, want, wl) == 0;

}



static const RsImplAssocType *find_impl_assoc_type_trait(

        const char *self_name, size_t self_len,

        const char *trait_name, size_t trait_len,

        const char *name, size_t name_len) {

    if (!self_name || !name) return NULL;

    for (size_t i = s_impl_assoc_count; i-- > 0;) {

        const RsImplAssocType *cand = &s_impl_assoc_types[i];

        if (cand->self_len == self_len && cand->self_name &&

            memcmp(cand->self_name, self_name, self_len) == 0 &&

            cand->name_len == name_len &&

            memcmp(cand->name, name, name_len) == 0 &&

            impl_trait_name_matches(cand->trait_name, cand->trait_len,

                                    trait_name, trait_len))

            return cand;

    }

    return NULL;

}



bool rs_lookup_impl_assoc_type_trait(const char *self_name, size_t self_len,

                                     const char *trait_name, size_t trait_len,

                                     const char *name, size_t name_len,

                                     RsTypeKind *out_type, int *out_sid) {

    const RsImplAssocType *at = find_impl_assoc_type_trait(

        self_name, self_len, trait_name, trait_len, name, name_len);

    if (!at) return false;

    if (out_type) *out_type = at->type;

    if (out_sid) *out_sid = at->struct_id;

    return true;

}



bool rs_lookup_impl_assoc_type(const char *self_name, size_t self_len,

                               const char *name, size_t name_len,

                               RsTypeKind *out_type, int *out_sid) {

    return rs_lookup_impl_assoc_type_trait(self_name, self_len, NULL, 0,

                                           name, name_len, out_type, out_sid);

}


/* Reverse lookup for a `<Param>::Assoc` payload placeholder: given the
 * concrete payload type supplied at a construction site, find the unique
 * candidate type for the owning type parameter whose trait impl binds the
 * associated type to exactly that payload type. */
bool rs_assoc_placeholder_reverse(RsModule *mod, int tpl_eid,

                                  int placeholder_sid, RsTypeKind want_ty,

                                  int want_sid, int *out_param_index,

                                  RsTypeKind *out_ty, int *out_sid) {

    const RsAssocPlaceholder *aph = find_assoc_placeholder(placeholder_sid);

    if (!aph || !mod || tpl_eid < 0 || (size_t)tpl_eid >= mod->enum_count)

        return false;

    const RsEnumDef *tpl = &mod->enums[tpl_eid];

    if ((size_t)aph->param_index >= tpl->type_param_count) return false;

    const RsTypeParam *tp = &tpl->type_params[aph->param_index];

    if (!tp->trait_bound || tp->trait_bound_len == 0) return false;

    RsTypeKind found_ty = RS_TY_INFER;

    int found_sid = -1;

    bool found_any = false;

    for (size_t i = 0; i < mod->trait_impl_count; i++) {

        const RsTraitImpl *ti = &mod->trait_impls[i];

        if (!trait_bound_name_matches(tp->trait_bound, tp->trait_bound_len,

                                      ti->trait_name, ti->trait_len))

            continue;

        RsTypeKind aty;

        int asid;

        if (!rs_lookup_impl_assoc_type_trait(ti->type_name, ti->type_len,

                                             ti->trait_name, ti->trait_len,

                                             aph->assoc_name, aph->assoc_len,

                                             &aty, &asid))

            continue;

        if (aty != want_ty || asid != want_sid) continue;

        RsTypeKind cty = rs_parse_type_name(ti->type_name, ti->type_len);

        int csid = -1;

        if (cty == RS_TY_INFER) {

            csid = rs_find_struct(mod, ti->type_name, ti->type_len);

            if (csid >= 0) cty = RS_TY_STRUCT;

            else {

                csid = rs_find_enum(mod, ti->type_name, ti->type_len);

                if (csid >= 0) cty = RS_TY_ENUM;

            }

        }

        if (cty == RS_TY_INFER) continue;

        if (found_any && (cty != found_ty || csid != found_sid))

            return false;

        found_any = true;

        found_ty = cty;

        found_sid = csid;

    }

    if (!found_any) return false;

    if (out_param_index) *out_param_index = (int)aph->param_index;

    if (out_ty) *out_ty = found_ty;

    if (out_sid) *out_sid = found_sid;

    return true;

}



static const RsImplAssocType *find_impl_assoc_type(const char *self_name,

                                                   size_t self_len,

                                                   const char *name,

                                                   size_t name_len) {

    if (!self_name || !name) return NULL;

    for (size_t i = s_impl_assoc_count; i-- > 0;) {

        const RsImplAssocType *at = &s_impl_assoc_types[i];

        if (at->self_len == self_len && at->self_name &&

            memcmp(at->self_name, self_name, self_len) == 0 &&

            at->name_len == name_len &&

            memcmp(at->name, name, name_len) == 0)

            return at;

    }

    return NULL;

}



static void record_impl_assoc_type(const char *self_name, size_t self_len,

                                   const char *trait_name, size_t trait_len,

                                   const char *name, size_t name_len,

                                   RsTypeKind ty, int sid,

                                   RsTypeKind elem_ty, int elem_sid,

                                   size_t arr_len) {

    if (!self_name || !name) return;

    for (size_t i = s_impl_assoc_count; i-- > 0;) {

        RsImplAssocType *at = &s_impl_assoc_types[i];

        if (at->self_len == self_len && at->self_name &&

            memcmp(at->self_name, self_name, self_len) == 0 &&

            at->name_len == name_len &&

            memcmp(at->name, name, name_len) == 0 &&

            at->trait_len == trait_len &&

            ((at->trait_len == 0 && trait_len == 0) ||

             (at->trait_name && trait_name &&

              memcmp(at->trait_name, trait_name, trait_len) == 0))) {

            /* Keep the first concrete associated type; duplicate impls can

             * come from macro expansions whose cfg gate only attaches to the

             * first generated item. */

            return;

        }

    }

    if (s_impl_assoc_count < sizeof(s_impl_assoc_types) / sizeof(s_impl_assoc_types[0])) {

        s_impl_assoc_types[s_impl_assoc_count++] = (RsImplAssocType){

            .self_name = self_name,

            .self_len = self_len,

            .trait_name = trait_name,

            .trait_len = trait_len,

            .name = name,

            .name_len = name_len,

            .type = ty,

            .struct_id = sid,

            .elem_type = elem_ty,

            .elem_struct_id = elem_sid,

            .array_len = arr_len,

        };

    }

}

static bool s_in_trait_body = false;

static size_t s_impl_self_len = 0;

static void push_const(RsModule *mod, RsConstDef cd);



/* Instantiated trait default methods are normally named `<type>__<method>`.

 * When an inherent method already owns that name, the default body is stored

 * as `<type>__<Trait>__<method>` instead so qualified trait calls can reach

 * it without recursing into the inherent method. This table records the

 * actual name of every instantiated default so call checking can find it. */

typedef struct {

    const char *inst_name;

    size_t inst_len;

    const char *trait_name;

    size_t trait_len;

    const char *method_name;

    size_t method_len;

    char fn_name[1024];

    size_t fn_len;

} RsTraitDefaultFn;

static RsTraitDefaultFn s_trait_default_fns[4096];

static size_t s_trait_default_fn_count = 0;



/* When instantiating a trait default whose plain `<type>__<method>` name is

 * taken by an inherent method, the function is named `<type>__<Trait>__<method>`

 * while `self` still resolves against the impl's type name. */

static const char *s_fn_name_prefix = NULL;

static size_t s_fn_name_prefix_len = 0;



static const char *text_last_segment(const char *s, size_t len,

                                     size_t *out_len) {

    const char *base = s;

    size_t bl = len;

    for (size_t i = 0; i + 1 < len; i++) {

        if (s[i] == '_' && s[i + 1] == '_') {

            base = s + i + 2;

            bl = len - i - 2;

        }

    }

    if (out_len) *out_len = bl;

    return base;

}



const char *rs_find_trait_default_fn(const char *inst_name, size_t inst_len,

                                     const char *trait_name, size_t trait_len,

                                     const char *method, size_t method_len,

                                     size_t *out_len) {

    if (out_len) *out_len = 0;

    if (!inst_name || !trait_name || !method) return NULL;

    size_t tl = 0;

    const char *tb = text_last_segment(trait_name, trait_len, &tl);

    for (int pass = 0; pass < 2; pass++) {

        for (size_t i = 0; i < s_trait_default_fn_count; i++) {

            const RsTraitDefaultFn *e = &s_trait_default_fns[i];

            if (e->inst_len != inst_len ||

                memcmp(e->inst_name, inst_name, inst_len) != 0)

                continue;

            if (e->method_len != method_len ||

                memcmp(e->method_name, method, method_len) != 0)

                continue;

            if (pass == 0) {

                if (e->trait_len != trait_len ||

                    memcmp(e->trait_name, trait_name, trait_len) != 0)

                    continue;

            } else {

                size_t etl = 0;

                const char *etb = text_last_segment(e->trait_name,

                                                    e->trait_len, &etl);

                if (etl != tl || memcmp(etb, tb, tl) != 0) continue;

            }

            if (out_len) *out_len = e->fn_len;

            return e->fn_name;

        }

    }

    return NULL;

}



static void record_trait_default_fn(const char *inst_name, size_t inst_len,

                                    const char *trait_name, size_t trait_len,

                                    const char *method, size_t method_len,

                                    const char *prefix, size_t prefix_len) {

    if (s_trait_default_fn_count >=

        sizeof(s_trait_default_fns) / sizeof(s_trait_default_fns[0]))

        return;

    RsTraitDefaultFn *e = &s_trait_default_fns[s_trait_default_fn_count];

    if (prefix_len + 2 + method_len >= sizeof(e->fn_name)) return;

    memset(e, 0, sizeof(*e));

    e->inst_name = inst_name;

    e->inst_len = inst_len;

    e->trait_name = trait_name;

    e->trait_len = trait_len;

    e->method_name = method;

    e->method_len = method_len;

    memcpy(e->fn_name, prefix, prefix_len);

    e->fn_name[prefix_len] = '_';

    e->fn_name[prefix_len + 1] = '_';

    memcpy(e->fn_name + prefix_len + 2, method, method_len);

    e->fn_len = prefix_len + 2 + method_len;

    s_trait_default_fn_count++;

}



static bool s_next_fn_async = false;



static RsTypeKind nonzero_prim_type(const char *name, size_t len) {

    if (len < 9 || memcmp(name, "NonZero", 7) != 0) return RS_TY_INFER;

    const char *rest = name + 7;

    size_t rl = len - 7;

    if (rl == 2 && memcmp(rest, "U8", 2) == 0) return RS_TY_U8;

    if (rl == 3 && memcmp(rest, "U16", 3) == 0) return RS_TY_U16;

    if (rl == 3 && memcmp(rest, "U32", 3) == 0) return RS_TY_U32;

    if (rl == 3 && memcmp(rest, "U64", 3) == 0) return RS_TY_U64;

    if (rl == 4 && memcmp(rest, "U128", 4) == 0) return RS_TY_U128;

    if (rl == 5 && memcmp(rest, "Usize", 5) == 0) return RS_TY_USIZE;

    if (rl == 2 && memcmp(rest, "I8", 2) == 0) return RS_TY_I8;

    if (rl == 3 && memcmp(rest, "I16", 3) == 0) return RS_TY_I16;

    if (rl == 3 && memcmp(rest, "I32", 3) == 0) return RS_TY_I32;

    if (rl == 3 && memcmp(rest, "I64", 3) == 0) return RS_TY_I64;

    if (rl == 4 && memcmp(rest, "I128", 4) == 0) return RS_TY_I128;

    if (rl == 5 && memcmp(rest, "Isize", 5) == 0) return RS_TY_ISIZE;

    return RS_TY_INFER;

}



static int core_simd_type_bytes(const char *name, size_t len) {

    static const struct { const char *name; int bytes; } types[] = {

        { "uint8x8_t", 8 }, { "int8x8_t", 8 },

        { "uint8x16_t", 16 }, { "int8x16_t", 16 },

        { "uint16x8_t", 16 }, { "int16x8_t", 16 },

        { "uint32x4_t", 16 }, { "int32x4_t", 16 },

        { "uint64x2_t", 16 }, { "int64x2_t", 16 },

        { "uint64x1_t", 8 }, { "int64x1_t", 8 },

        { "uint16x4_t", 8 }, { "int16x4_t", 8 },

        { "uint32x2_t", 8 }, { "int32x2_t", 8 },

        { "float32x4_t", 16 }, { "float64x2_t", 16 },

        { "__m128i", 16 }, { "__m128", 16 }, { "__m128d", 16 },

        { "__m256i", 32 }, { "__m256", 32 }, { "__m256d", 32 },

        { "__m512i", 64 }, { "__m512", 64 }, { "__m512d", 64 },

        { "v128", 16 }

    };

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {

        if (strlen(types[i].name) == len && memcmp(types[i].name, name, len) == 0)

            return types[i].bytes;

    }

    return 0;

}



int rs_core_simd_type_bytes(const char *name, size_t len) {

    return core_simd_type_bytes(name, len);

}



static int intern_core_simd_type(RsModule *mod, const char *name, size_t len,

                                 int bytes);



int rs_intern_core_simd_type(RsModule *mod, const char *name, size_t len) {

    int bytes = core_simd_type_bytes(name, len);

    if (bytes <= 0) return -1;

    return intern_core_simd_type(mod, name, len, bytes);

}



static int intern_core_simd_type(RsModule *mod, const char *name, size_t len,

                                 int bytes) {

    int sid = rs_find_struct(mod, name, len);

    if (sid >= 0) return sid;

    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    char *nm = (char *)rs_alloc(&mod->arena, len + 1);

    memcpy(nm, name, len);

    nm[len] = '\0';

    sd.name = nm;

    sd.name_len = len;

    sd.is_public = true;

    sd.field_count = 1;

    sd.fields = (RsStructField *)rs_alloc(&mod->arena, sizeof(RsStructField));

    memset(sd.fields, 0, sizeof(RsStructField));

    sd.fields[0].name = "bytes";

    sd.fields[0].name_len = 5;

    sd.fields[0].type = RS_TY_ARRAY;

    sd.fields[0].struct_id = -1;

    sd.fields[0].elem_type = RS_TY_U8;

    sd.fields[0].elem_struct_id = -1;

    sd.fields[0].array_len = (size_t)bytes;

    sd.derive_clone = true;

    sd.derive_copy = true;

    sd.derive_default = true;

    push_struct(mod, sd);

    return (int)mod->struct_count - 1;

}



static bool opaque_iter_adapter_type_name(const char *name, size_t len) {

    static const char *const names[] = {

        "Map", "Filter", "FilterMap", "Enumerate", "Rev", "Take", "Skip",

        "Chain", "Scan", "Flatten", "FlatMap", "Peekable", "Cycle", "Fuse",

        "Inspect", "StepBy", "Zip", "Cloned", "Copied", "TakeWhile",

        "SkipWhile", "MapWhile"

    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {

        if (len == strlen(names[i]) && memcmp(name, names[i], len) == 0)

            return true;

    }

    return false;

}



static int intern_opaque_builtin_struct(RsModule *mod, const char *name,

                                        size_t len, size_t tp_count) {

    int existing = rs_find_struct(mod, name, len);

    if (existing >= 0 && mod->structs[existing].type_param_count == tp_count)

        return existing;

    char *nm = (char *)rs_alloc(&mod->arena, len + 1);

    memcpy(nm, name, len);

    nm[len] = '\0';

    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    sd.name = nm;

    sd.name_len = len;

    sd.field_count = 0;

    if (opaque_iter_adapter_type_name(name, len)) {

        sd.field_count = 1;

        sd.fields = (RsStructField *)rs_alloc(&mod->arena, sizeof(RsStructField));

        memset(sd.fields, 0, sizeof(RsStructField));

        sd.fields[0].name = "data";

        sd.fields[0].name_len = 4;

        sd.fields[0].type = RS_TY_ARRAY;

        sd.fields[0].struct_id = -1;

        sd.fields[0].elem_type = RS_TY_U64;

        sd.fields[0].elem_struct_id = -1;

        sd.fields[0].array_len = 64;

    } else if (len == 6 && memcmp(name, "Cursor", 6) == 0 && tp_count >= 1) {

        sd.field_count = 2;

        sd.fields = (RsStructField *)rs_alloc(&mod->arena, 2 * sizeof(RsStructField));

        memset(sd.fields, 0, 2 * sizeof(RsStructField));

        sd.fields[0].name = "inner";

        sd.fields[0].name_len = 5;

        sd.fields[0].type = RS_TY_INFER;

        sd.fields[0].struct_id = rs_type_param_sid(0);

        sd.fields[1].name = "pos";

        sd.fields[1].name_len = 3;

        sd.fields[1].type = RS_TY_U64;

        sd.fields[1].struct_id = -1;

    } else if (len == 5 && memcmp(name, "Range", 5) == 0 && tp_count >= 1) {

        sd.field_count = 2;

        sd.fields = (RsStructField *)rs_alloc(&mod->arena, 2 * sizeof(RsStructField));

        memset(sd.fields, 0, 2 * sizeof(RsStructField));

        sd.fields[0].name = "start";

        sd.fields[0].name_len = 5;

        sd.fields[0].type = RS_TY_INFER;

        sd.fields[0].struct_id = rs_type_param_sid(0);

        sd.fields[1].name = "end";

        sd.fields[1].name_len = 3;

        sd.fields[1].type = RS_TY_INFER;

        sd.fields[1].struct_id = rs_type_param_sid(0);

    } else if (len == 14 && memcmp(name, "RangeInclusive", 14) == 0 && tp_count >= 1) {

        sd.field_count = 3;

        sd.fields = (RsStructField *)rs_alloc(&mod->arena, 3 * sizeof(RsStructField));

        memset(sd.fields, 0, 3 * sizeof(RsStructField));

        sd.fields[0].name = "start";

        sd.fields[0].name_len = 5;

        sd.fields[0].type = RS_TY_INFER;

        sd.fields[0].struct_id = rs_type_param_sid(0);

        sd.fields[1].name = "end";

        sd.fields[1].name_len = 3;

        sd.fields[1].type = RS_TY_INFER;

        sd.fields[1].struct_id = rs_type_param_sid(0);

        sd.fields[2].name = "exhausted";

        sd.fields[2].name_len = 9;

        sd.fields[2].type = RS_TY_BOOL;

        sd.fields[2].struct_id = -1;

    }

    sd.type_param_count = tp_count;

    sd.derive_default = true;

    sd.derive_clone = true;

    sd.derive_copy = true;

    for (size_t i = 0; i < tp_count && i < 8; i++) {

        char pn[8];

        int pl = snprintf(pn, sizeof(pn), "T%zu", i);

        char *pn_copy = (char *)rs_alloc(&mod->arena, (size_t)pl + 1);

        memcpy(pn_copy, pn, (size_t)pl + 1);

        sd.type_params[i].name = pn_copy;

        sd.type_params[i].len = (size_t)pl;

        sd.type_params[i].default_type = RS_TY_INFER;

        sd.type_params[i].default_sid = -1;

        sd.type_params[i].fn_ret_type = RS_TY_INFER;

        sd.type_params[i].fn_ret_sid = -1;

    }

    push_struct(mod, sd);

    return (int)mod->struct_count - 1;

}



static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,

                                  RsTypeKind *out_elem_type, int *out_elem_sid,

                                  size_t *out_arr_len);

static RsTypeKind parse_type_full_ex(RsParser *p, int *out_struct_id,

                                     RsTypeKind *out_elem_type, int *out_elem_sid,

                                     size_t *out_arr_len, size_t *out_arr_inner_len);



static int mangle_type_suffix(const RsModule *mod, char *buf, size_t cap,

                              RsTypeKind ty, int sid,

                              RsTypeKind elem_ty, int elem_sid,

                              size_t arr_len, size_t arr_inner_len) {

    if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0) {

        const char *n = (ty == RS_TY_STRUCT) ? mod->structs[sid].name : mod->enums[sid].name;

        size_t l = (ty == RS_TY_STRUCT) ? mod->structs[sid].name_len : mod->enums[sid].name_len;

        return snprintf(buf, cap, "__%.*s", (int)l, n);

    }

    if (ty == RS_TY_TUPLE || ty == RS_TY_SLICE || ty == RS_TY_PTR ||

        ty == RS_TY_DYN || ty == RS_TY_ARRAY) {

        char sfx[192];

        int sl = rs_stable_type_suffix(mod, sfx, sizeof(sfx), ty, sid,

                                       elem_ty, elem_sid, arr_len,

                                       arr_inner_len);

        if (sl <= 0) return sl;

        return snprintf(buf, cap, "__%s", sfx);

    }

    if (ty == RS_TY_INFER) {

        int pi = rs_type_param_sid_index(sid);

        if (pi >= 0) return snprintf(buf, cap, "__P%d", pi);

        const RsAssocPlaceholder *aph = find_assoc_placeholder(sid);

        if (aph && aph->assoc_name && aph->assoc_len > 0)

            return snprintf(buf, cap, "__A%zu_%.*s", aph->param_index,

                            (int)(aph->assoc_len < 32 ? aph->assoc_len : 32),

                            aph->assoc_name);

    }

    return snprintf(buf, cap, "__%s", rs_type_name(ty));

}



/* Set when the last active_const_param_value() hit came from the enclosing

 * function's const parameters (value unknown at parse time). */

static bool s_active_const_from_fn;



static bool active_const_param_value(const char *name, size_t nlen,

                                     size_t *out_val, int *out_index) {

    if (out_index) *out_index = -1;

    s_active_const_from_fn = false;

    if (s_active_tps) {

        for (size_t i = 0; i < s_active_tp_count && i < 8; i++) {

            if (s_active_tps[i].is_const && s_active_tps[i].len == nlen &&

                memcmp(s_active_tps[i].name, name, nlen) == 0) {

                if (out_val)

                    *out_val = s_active_subst ? s_active_subst_consts[i] : 0;

                if (out_index) *out_index = (int)i;

                return true;

            }

        }

    }

    if (s_active_fn_tps) {

        for (size_t i = 0; i < s_active_fn_tp_count && i < 8; i++) {

            if (s_active_fn_tps[i].is_const && s_active_fn_tps[i].len == nlen &&

                memcmp(s_active_fn_tps[i].name, name, nlen) == 0) {

                if (out_val) *out_val = 0;

                if (out_index) *out_index = (int)i;

                s_active_const_from_fn = true;

                return true;

            }

        }

    }

    return false;

}



static RsExpr *parse_expr(RsParser *p);

static bool eval_const_usize_expr(RsModule *mod, const RsExpr *e,

                                  uint64_t *out, int depth) {

    if (!e || depth > 16) return false;

    switch (e->kind) {

    case RS_EXPR_INT:

        *out = e->u.int_lit.val;

        return true;

    case RS_EXPR_VAR:

        for (size_t ci = 0; ci < mod->const_count; ci++) {

            const RsConstDef *cd = &mod->consts[ci];

            size_t nlen = e->u.var.len;

            const char *name = e->u.var.name;

            if (cd->name_len != nlen &&

                (cd->name_len < nlen + 2 ||

                 !(cd->name[cd->name_len - nlen - 1] == '_' &&

                   cd->name[cd->name_len - nlen - 2] == '_')))

                continue;

            if (memcmp(cd->name + cd->name_len - nlen, name, nlen) != 0) continue;

            return eval_const_usize_expr(mod, cd->value, out, depth + 1);

        }

        return false;

    case RS_EXPR_PATH: {

        const char *name = e->u.path.member ? e->u.path.member

                                            : e->u.path.type_name;

        size_t nlen = e->u.path.member ? e->u.path.member_len

                                       : e->u.path.type_len;

        if (!name || nlen == 0) return false;

        for (size_t ci = 0; ci < mod->const_count; ci++) {

            const RsConstDef *cd = &mod->consts[ci];

            if (cd->name_len != nlen &&

                (cd->name_len < nlen + 2 ||

                 !(cd->name[cd->name_len - nlen - 1] == '_' &&

                   cd->name[cd->name_len - nlen - 2] == '_')))

                continue;

            if (memcmp(cd->name + cd->name_len - nlen, name, nlen) != 0) continue;

            return eval_const_usize_expr(mod, cd->value, out, depth + 1);

        }

        return false;

    }

    case RS_EXPR_UNARY: {

        uint64_t v = 0;

        if (!eval_const_usize_expr(mod, e->u.unary.operand, &v, depth + 1))

            return false;

        if (e->u.unary.op == RS_UN_NEG) *out = (uint64_t)(-(int64_t)v);

        else if (e->u.unary.op == RS_UN_NOT) *out = !v;

        else if (e->u.unary.op == RS_UN_BITNOT) *out = ~v;

        else return false;

        return true;

    }

    case RS_EXPR_BINARY: {

        uint64_t a = 0, b = 0;

        if (!eval_const_usize_expr(mod, e->u.binary.lhs, &a, depth + 1) ||

            !eval_const_usize_expr(mod, e->u.binary.rhs, &b, depth + 1))

            return false;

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

        case RS_BIN_EQ: *out = a == b; return true;

        case RS_BIN_NEQ: *out = a != b; return true;

        case RS_BIN_LT: *out = a < b; return true;

        case RS_BIN_LE: *out = a <= b; return true;

        case RS_BIN_GT: *out = a > b; return true;

        case RS_BIN_GE: *out = a >= b; return true;

        case RS_BIN_AND: *out = a && b; return true;

        case RS_BIN_OR: *out = a || b; return true;

        default: return false;

        }

    }

    case RS_EXPR_BOOL:

        *out = e->u.bool_val ? 1 : 0;

        return true;

    case RS_EXPR_CAST:

        return eval_const_usize_expr(mod, e->u.cast.expr, out, depth + 1);

    default:

        return false;

    }

}



/* Index of the last array length that named a function const parameter,

 * or -1. Callers that keep types across monomorphization record it so the

 * value can be substituted later. */

static int s_last_array_len_param_idx = -1;



static bool parse_array_len_value(RsParser *p, size_t *out_len) {

    s_last_array_len_param_idx = -1;

    if (cur(p)->kind == RS_TOK_INT) {

        RsLexer plx = p->lex;

        rs_lex_next(&plx);

        /* Binary operators continue the length expression
         * (`[u8; 128 * 1024]`): use the general path below. */
        if (plx.cur.kind == RS_TOK_STAR || plx.cur.kind == RS_TOK_PLUS ||
            plx.cur.kind == RS_TOK_MINUS || plx.cur.kind == RS_TOK_SLASH ||
            plx.cur.kind == RS_TOK_PERCENT)
            goto parse_general;

        *out_len = (size_t)cur(p)->int_val;

        advance(p);

        if (match(p, RS_TOK_AS)) (void)parse_type_full(p, NULL, NULL, NULL, NULL);

        return true;

    }

    if (cur(p)->kind == RS_TOK_ID) {

        const char *name = cur(p)->text;

        size_t nlen = cur(p)->text_len;

        size_t cparam_val = 0;

        int cparam_idx = -1;

        if (active_const_param_value(name, nlen, &cparam_val, &cparam_idx)) {

            *out_len = cparam_val;

            if (s_active_const_from_fn && cparam_idx >= 0)

                s_last_array_len_param_idx = cparam_idx;

            advance(p);

            if (match(p, RS_TOK_AS)) (void)parse_type_full(p, NULL, NULL, NULL, NULL);

            return true;

        }

    }

parse_general:;

    RsLexer saved = p->lex;

    RsExpr *e = parse_expr(p);

    uint64_t v = 0;

    if (e && eval_const_usize_expr(p->mod, e, &v, 0)) {

        *out_len = (size_t)v;

        return true;

    }

    p->lex = saved;

    return false;

}



static size_t parse_type_arg_list(RsParser *p, RsTypeKind out_types[8],

                                  int out_sids[8], size_t out_consts[8]) {

    split_shl_to_lt(p);

    expect(p, RS_TOK_LT);

    size_t count = 0;

    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&

           cur(p)->kind != RS_TOK_GE && cur(p)->kind != RS_TOK_SHREQ &&

           cur(p)->kind != RS_TOK_EOF) {

        if (match(p, RS_TOK_LABEL)) {

            if (!match(p, RS_TOK_COMMA)) break;

            continue;

        }

        if (count >= 8) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many generic type arguments (max 8)");

        }

        out_sids[count] = -1;

        s_last_arg_arr_lens[count] = 0;

        s_last_arg_arr_inner_lens[count] = 0;

        s_last_arg_elem_types[count] = RS_TY_INFER;

        s_last_arg_elem_sids[count] = -1;

        if (out_consts) out_consts[count] = 0;

        if (cur(p)->kind == RS_TOK_INT) {

            if (out_consts) out_consts[count] = (size_t)cur(p)->int_val;

            out_types[count] = RS_TY_USIZE;

            advance(p);

        } else if (cur(p)->kind == RS_TOK_TRUE || cur(p)->kind == RS_TOK_FALSE) {

            if (out_consts) out_consts[count] = (cur(p)->kind == RS_TOK_TRUE) ? 1 : 0;

            out_types[count] = RS_TY_BOOL;

            advance(p);

        } else {

            size_t cval = 0;

            int cidx = -1;

            if (cur(p)->kind == RS_TOK_ID &&

                active_const_param_value(cur(p)->text, cur(p)->text_len,

                                         &cval, &cidx)) {

                out_types[count] = RS_TY_USIZE;

                out_sids[count] = s_active_subst ? -1 : rs_type_param_sid((size_t)cidx);

                if (out_consts) out_consts[count] = cval;

                advance(p);

                goto arg_done;

            }

            size_t alen = 0, ainner = 0;

            RsTypeKind ety = RS_TY_INFER;

            int esid = -1;

            out_types[count] = parse_type_full_ex(p, &out_sids[count], &ety, &esid,

                                                  &alen, &ainner);

            s_last_arg_arr_lens[count] = alen;

            s_last_arg_arr_inner_lens[count] = ainner;

            s_last_arg_elem_types[count] = ety;

            s_last_arg_elem_sids[count] = esid;

            /* Trait-object bounds: `Box<FnMut() + 'a>`, `Any + 'static`.
             * Skip sugar parens and `+ bound` chains; keep the first
             * type as the argument. */
            for (;;) {
                if (cur(p)->kind == RS_TOK_ARROW) {
                    advance(p);
                    int dsid = -1, desid = -1;
                    RsTypeKind dety = RS_TY_INFER;
                    size_t dalen = 0, dainner = 0;
                    (void)parse_type_full_ex(p, &dsid, &dety, &desid,
                                             &dalen, &dainner);
                    continue;
                }
                if (cur(p)->kind == RS_TOK_LPAREN) {
                    int pd2 = 0;
                    do {
                        if (cur(p)->kind == RS_TOK_LPAREN) pd2++;
                        else if (cur(p)->kind == RS_TOK_RPAREN) pd2--;
                        advance(p);
                    } while (pd2 > 0 && cur(p)->kind != RS_TOK_EOF);
                    continue;
                }
                if (cur(p)->kind != RS_TOK_PLUS) break;
                advance(p);
                if (cur(p)->kind == RS_TOK_LABEL) {
                    advance(p);
                } else {
                    int dsid = -1, desid = -1;
                    RsTypeKind dety = RS_TY_INFER;
                    size_t dalen = 0, dainner = 0;
                    (void)parse_type_full_ex(p, &dsid, &dety, &desid,
                                             &dalen, &dainner);
                }
            }

        }

    arg_done:

        count++;

        if (!match(p, RS_TOK_COMMA)) break;

    }

    if (cur(p)->kind == RS_TOK_SHR) {

        p->lex.cur.kind = RS_TOK_GT;

        p->lex.cur.text_len = 1;

    } else {

        expect(p, RS_TOK_GT);

    }

    return count;

}



static int instantiate_generic_struct(RsModule *mod, int tpl_sid,

                                      const RsTypeKind *args, const int *arg_sids,

                                      const size_t *const_args,

                                      size_t arg_count, RsSpan span);

static int instantiate_generic_enum(RsModule *mod, int tpl_eid,

                                    const RsTypeKind *args, const int *arg_sids,

                                    size_t arg_count, RsSpan span);

static bool trait_bound_name_matches(const char *bound, size_t bl,

                                     const char *name, size_t nl);

static bool generic_impl_bound_satisfied(RsModule *mod,

                                         const char *tb, size_t tbl,

                                         RsTypeKind arg, int arg_sid);



static void set_last_arg_meta(const RsTypeKind *ety, const int *esid,

                              const size_t *alen, const size_t *ainner,

                              size_t count) {

    for (size_t i = 0; i < 8; i++) {

        if (i < count && ety && esid && alen) {

            s_last_arg_elem_types[i] = ety[i];

            s_last_arg_elem_sids[i] = esid[i];

            s_last_arg_arr_lens[i] = alen[i];

            s_last_arg_arr_inner_lens[i] = ainner ? ainner[i] : 0;

        } else {

            s_last_arg_elem_types[i] = RS_TY_INFER;

            s_last_arg_elem_sids[i] = -1;

            s_last_arg_arr_lens[i] = 0;

            s_last_arg_arr_inner_lens[i] = 0;

        }

    }

}



/* Recursively substitute template type parameters inside a nested type.

 * Parameters are represented by RS_TY_INFER with a negative param sid, so

 * symbolic generic instances can be built while parsing a template and

 * concretized when the outer template is instantiated. */

static size_t s_inst_const_args[8];

static int s_inst_const_count = 0;



static bool subst_generic_type(RsModule *mod, RsTypeKind *ty, int *sid,

                               RsTypeKind *elem_ty, int *elem_sid,

                               size_t *arr_len,

                               const RsTypeKind *args, const int *arg_sids,

                               const RsTypeKind *arg_elem_types,

                               const int *arg_elem_sids,

                               const size_t *arg_arr_lens,

                               size_t arg_count, RsSpan span, int depth) {

    if (!ty || !sid || depth > 16) return false;

    if (*ty == RS_TY_INFER) {

        int pi = rs_type_param_sid_index(*sid);

        const RsAssocPlaceholder *aph = pi < 0 ? find_assoc_placeholder(*sid) : NULL;

        if (pi < 0 && aph) {

            pi = (int)aph->param_index;

            if (pi < 0 || (size_t)pi >= arg_count) return false;

            RsTypeKind aty = args[pi];

            int asid = arg_sids[pi];

            RsTypeKind rty = RS_TY_INFER;

            int rsid = -1;

            RsTypeKind rey = RS_TY_INFER;

            int res = -1;

            size_t rlen = 0;

            bool ok = false;

            if (aty == RS_TY_ARRAY &&

                aph->assoc_len == 4 &&

                memcmp(aph->assoc_name, "Item", 4) == 0) {

                rty = arg_elem_types ? arg_elem_types[pi] : RS_TY_INFER;

                rsid = arg_elem_sids ? arg_elem_sids[pi] : -1;

                rlen = arg_arr_lens ? arg_arr_lens[pi] : 0;

                ok = rty != RS_TY_INFER;

            } else if (aty == RS_TY_SLICE && asid >= 0 &&

                       (size_t)asid < mod->slice_count &&

                       aph->assoc_len == 4 &&

                       memcmp(aph->assoc_name, "Item", 4) == 0) {

                rty = mod->slices[asid].elem_type;

                rsid = mod->slices[asid].elem_struct_id;

                ok = true;

            } else if (aty == RS_TY_DYN && asid >= 0 &&

                       (size_t)asid < mod->dyn_count) {

                const RsDynDef *dd = &mod->dyns[asid];

                for (size_t ai = 0; ai < dd->assoc_count; ai++) {

                    if (dd->assoc_lens[ai] == aph->assoc_len &&

                        memcmp(dd->assoc_names[ai], aph->assoc_name,

                               aph->assoc_len) == 0) {

                        rty = dd->assoc_types[ai];

                        rsid = dd->assoc_sids[ai];

                        rey = dd->assoc_elem_types[ai];

                        res = dd->assoc_elem_sids[ai];

                        rlen = dd->assoc_array_lens[ai];

                        ok = true;

                        break;

                    }

                }

            } else {

                int unwrap = 0;

                while (aty == RS_TY_PTR && asid >= 0 &&

                       (size_t)asid < mod->ptr_count && unwrap++ < 8) {

                    aty = mod->ptrs[asid].elem_type;

                    asid = mod->ptrs[asid].elem_struct_id;

                }

                const char *selfn = NULL;

                size_t selfnl = 0;

                if (aty == RS_TY_STRUCT && asid >= 0 &&

                    (size_t)asid < mod->struct_count) {

                    selfn = mod->structs[asid].name;

                    selfnl = mod->structs[asid].name_len;

                } else if (aty == RS_TY_ENUM && asid >= 0 &&

                           (size_t)asid < mod->enum_count) {

                    selfn = mod->enums[asid].name;

                    selfnl = mod->enums[asid].name_len;

                } else if (aty >= RS_TY_BOOL && aty <= RS_TY_F64) {

                    selfn = rs_type_name(aty);

                    selfnl = strlen(selfn);

                }

                const RsImplAssocType *assoc = find_impl_assoc_type(

                    selfn, selfnl, aph->assoc_name, aph->assoc_len);

                if (!assoc && selfn) {

                    const char *base = selfn;

                    size_t bl = selfnl;

                    for (size_t z = 0; z + 2 < bl; z++) {

                        if (base[z] == '_' && base[z + 1] == '_') {

                            base = base + z + 2;

                            bl = bl - z - 2;

                            break;

                        }

                    }

                    if (bl != selfnl)

                        assoc = find_impl_assoc_type(base, bl,

                                                     aph->assoc_name,

                                                     aph->assoc_len);

                }

                if (!assoc && selfn) {

                    const char *alias3 = NULL;

                    if (selfnl == 3 && memcmp(selfn, "i64", 3) == 0) alias3 = "isize";

                    else if (selfnl == 5 && memcmp(selfn, "isize", 5) == 0) alias3 = "i64";

                    else if (selfnl == 3 && memcmp(selfn, "u64", 3) == 0) alias3 = "usize";

                    else if (selfnl == 5 && memcmp(selfn, "usize", 5) == 0) alias3 = "u64";

                    if (alias3)

                        assoc = find_impl_assoc_type(alias3, strlen(alias3),

                                                     aph->assoc_name, aph->assoc_len);

                }

                if (!assoc && aty == RS_TY_STRUCT && asid >= 0 &&

                    (size_t)asid < mod->struct_count &&

                    mod->structs[asid].is_instance &&

                    mod->structs[asid].template_sid >= 0 &&

                    (size_t)mod->structs[asid].template_sid < mod->struct_count) {

                    const RsStructDef *tsd = &mod->structs[mod->structs[asid].template_sid];

                    assoc = find_impl_assoc_type(tsd->name, tsd->name_len,

                                                 aph->assoc_name, aph->assoc_len);

                    if (!assoc && tsd->name) {

                        const char *base = tsd->name;

                        size_t bl = tsd->name_len;

                        for (size_t z = 0; z + 2 < bl; z++) {

                            if (base[z] == '_' && base[z + 1] == '_') {

                                base = base + z + 2;

                                bl = bl - z - 2;

                                break;

                            }

                        }

                        if (bl != tsd->name_len)

                            assoc = find_impl_assoc_type(base, bl,

                                                         aph->assoc_name,

                                                         aph->assoc_len);

                    }

                }

                if (!assoc && aty == RS_TY_ENUM && asid >= 0 &&

                    (size_t)asid < mod->enum_count &&

                    mod->enums[asid].is_instance &&

                    mod->enums[asid].template_eid >= 0 &&

                    (size_t)mod->enums[asid].template_eid < mod->enum_count) {

                    const RsEnumDef *ted = &mod->enums[mod->enums[asid].template_eid];

                    assoc = find_impl_assoc_type(ted->name, ted->name_len,

                                                 aph->assoc_name, aph->assoc_len);

                    if (!assoc && ted->name) {

                        const char *base = ted->name;

                        size_t bl = ted->name_len;

                        for (size_t z = 0; z + 2 < bl; z++) {

                            if (base[z] == '_' && base[z + 1] == '_') {

                                base = base + z + 2;

                                bl = bl - z - 2;

                                break;

                            }

                        }

                        if (bl != ted->name_len)

                            assoc = find_impl_assoc_type(base, bl,

                                                         aph->assoc_name,

                                                         aph->assoc_len);

                    }

                }

                if (assoc) {

                    rty = assoc->type;

                    rsid = assoc->struct_id;

                    rey = assoc->elem_type;

                    res = assoc->elem_struct_id;

                    rlen = assoc->array_len;

                    ok = true;

                }

            }

            if (!ok) return false;

            *ty = rty;

            *sid = rsid;

            if (elem_ty) *elem_ty = rey;

            if (elem_sid) *elem_sid = res;

            if (arr_len) *arr_len = rlen;

            return true;

        }

        if (pi < 0 || (size_t)pi >= arg_count) return false;

        RsTypeKind nty = args[pi];

        int nsid = arg_sids[pi];

        if (rs_type_is_unresolved(nty) && nsid < 0) {
            /* Keep the symbolic link to this parameter instead of
             * propagating a bare UNKNOWN: a later substitution pass
             * (checker refinement) can then still resolve it. */
            nty = RS_TY_INFER;
            nsid = rs_type_param_sid((size_t)pi);
        }

        bool is_array = nty == RS_TY_ARRAY;

        RsTypeKind nety = is_array && arg_elem_types

                              ? arg_elem_types[pi] : RS_TY_INFER;

        int nesid = is_array && arg_elem_sids ? arg_elem_sids[pi] : -1;

        size_t nlen = is_array && arg_arr_lens ? arg_arr_lens[pi] : 0;

        bool differs = *ty != nty || *sid != nsid;

        if (is_array) {

            if (elem_ty && *elem_ty != nety) differs = true;

            if (elem_sid && *elem_sid != nesid) differs = true;

            if (arr_len && *arr_len != nlen) differs = true;

        }

        *ty = nty;

        *sid = nsid;

        if (elem_ty) *elem_ty = nety;

        if (elem_sid) *elem_sid = nesid;

        if (arr_len) *arr_len = nlen;

        return differs;

    }

    if (*ty == RS_TY_DYN && *sid >= 0 &&

        (size_t)*sid < mod->dyn_count) {

        RsDynDef dd = mod->dyns[*sid];

        bool changed = false;

        for (size_t ai = 0; ai < dd.assoc_count; ai++) {

            RsTypeKind aty = dd.assoc_types[ai];

            int asid = dd.assoc_sids[ai];

            RsTypeKind aety = dd.assoc_elem_types[ai];

            int aesid = dd.assoc_elem_sids[ai];

            size_t alen = dd.assoc_array_lens[ai];

            RsTypeKind ney = aety;

            int nesid = aesid;

            size_t nlen = alen;

            bool ch = subst_generic_type(mod, &aty, &asid, &ney, &nesid, &nlen,

                                         args, arg_sids, arg_elem_types,

                                         arg_elem_sids, arg_arr_lens,

                                         arg_count, span, depth + 1);

            if (ch) {

                changed = true;

                dd.assoc_types[ai] = aty;

                dd.assoc_sids[ai] = asid;

                dd.assoc_elem_types[ai] = ney;

                dd.assoc_elem_sids[ai] = nesid;

                dd.assoc_array_lens[ai] = nlen;

            }

        }

        if (dd.is_fn) {

            RsTypeKind fargs[8];

            int fsids[8];

            for (size_t fi = 0; fi < dd.fn_arg_count && fi < 8; fi++) {

                fargs[fi] = dd.fn_arg_types[fi];

                fsids[fi] = dd.fn_arg_sids[fi];

                if (subst_generic_type(mod, &fargs[fi], &fsids[fi],

                                       NULL, NULL, NULL, args, arg_sids,

                                       arg_elem_types, arg_elem_sids,

                                       arg_arr_lens, arg_count, span,

                                       depth + 1)) {

                    changed = true;

                    dd.fn_arg_types[fi] = fargs[fi];

                    dd.fn_arg_sids[fi] = fsids[fi];

                }

            }

            RsTypeKind fret = dd.fn_ret_type;

            int frsid = dd.fn_ret_sid;

            if (subst_generic_type(mod, &fret, &frsid, NULL, NULL, NULL,

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens, arg_count,

                                   span, depth + 1)) {

                changed = true;

                dd.fn_ret_type = fret;

                dd.fn_ret_sid = frsid;

            }

        }

        if (changed) {

            int nid = rs_intern_dyn_assoc(

                mod, dd.trait_name, dd.trait_len, dd.is_mut, dd.is_fn,

                dd.fn_arg_types, dd.fn_arg_sids, dd.fn_arg_count,

                dd.fn_ret_type, dd.fn_ret_sid,

                dd.assoc_names, dd.assoc_lens, dd.assoc_types, dd.assoc_sids,

                dd.assoc_elem_types, dd.assoc_elem_sids,

                dd.assoc_array_lens, dd.assoc_array_inner_lens,

                dd.assoc_count);

            if (nid >= 0) {

                *sid = nid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_ARRAY) {

        RsTypeKind ety = elem_ty ? *elem_ty : RS_TY_INFER;

        int esid = elem_sid ? *elem_sid : -1;

        if (subst_generic_type(mod, &ety, &esid, NULL, NULL, NULL,

                               args, arg_sids, arg_elem_types,

                               arg_elem_sids, arg_arr_lens,

                               arg_count, span, depth + 1)) {

            if (elem_ty) *elem_ty = ety;

            if (elem_sid) *elem_sid = esid;

            return true;

        }

        return false;

    }

    if (*ty == RS_TY_TUPLE && *sid >= 0 &&

        (size_t)*sid < mod->tuple_count) {

        RsTupleDef td = mod->tuples[*sid];

        bool changed = false;

        for (size_t ti = 0; ti < td.count && ti < RS_MAX_TUPLE; ti++) {

            if (subst_generic_type(mod, &td.types[ti], &td.struct_ids[ti],

                                   &td.elem_types[ti], &td.elem_struct_ids[ti],

                                   &td.array_lens[ti], args, arg_sids,

                                   arg_elem_types, arg_elem_sids, arg_arr_lens,

                                   arg_count, span, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        int nid = rs_intern_tuple_ex(mod, td.types, td.struct_ids,

                                     td.elem_types, td.elem_struct_ids,

                                     td.array_lens, td.array_inner_lens,

                                     td.count);

        if (nid >= 0) {

            *sid = nid;

            return true;

        }

        return false;

    }

    if (*ty == RS_TY_SLICE && *sid >= 0 &&

        (size_t)*sid < mod->slice_count) {

        RsSliceDef sl = mod->slices[*sid];

        RsTypeKind ety = sl.elem_type;

        int esid = sl.elem_struct_id;

        bool sch = subst_generic_type(mod, &ety, &esid, NULL, NULL, NULL,

                               args, arg_sids, arg_elem_types,

                               arg_elem_sids, arg_arr_lens,

                               arg_count, span, depth + 1);

        if (sch) {

            int nsid = rs_intern_slice(mod, ety, esid, sl.is_mut);

            if (nsid >= 0) {

                *sid = nsid;

                if (elem_ty) *elem_ty = ety;

                if (elem_sid) *elem_sid = esid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_PTR && *sid >= 0 &&

        (size_t)*sid < mod->ptr_count && !mod->ptrs[*sid].is_fn) {

        RsPtrDef pd = mod->ptrs[*sid];

        RsTypeKind ety = pd.elem_type;

        int esid = pd.elem_struct_id;

        RsTypeKind ney9 = RS_TY_INFER;
        int nesid9 = -1;
        size_t nlen9 = 0;

        if (subst_generic_type(mod, &ety, &esid, &ney9, &nesid9, &nlen9,

                               args, arg_sids, arg_elem_types,

                               arg_elem_sids, arg_arr_lens,

                               arg_count, span, depth + 1)) {

            /* Preserve array element/length when the substituted
             * pointee is an array type. */
            int nsid = ety == RS_TY_ARRAY
                           ? rs_intern_ptr_array(mod, ney9, nesid9, nlen9,
                                                 pd.is_mut)
                           : rs_intern_ptr_ex(mod, ety, esid, pd.is_mut,

                                        pd.is_atomic, pd.is_raw);

            if (nsid >= 0) {

                *sid = nsid;

                if (elem_ty) *elem_ty = ety;

                if (elem_sid) *elem_sid = esid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_STRUCT && *sid >= 0 &&

        (size_t)*sid < mod->struct_count) {

        const RsStructDef *sd = &mod->structs[*sid];

        if (sd->iter_def > 0 &&

            (size_t)(sd->iter_def - 1) < mod->iter_count) {

            const RsIterDef *idf = &mod->iters[sd->iter_def - 1];

            if (idf->kind == RS_ITER_ENUMERATE) {

                RsTypeKind ety = idf->base_elem_type;

                int esid = idf->base_elem_sid;

                bool is_mut = idf->base_mut;

                if (subst_generic_type(mod, &ety, &esid, NULL, NULL, NULL,

                                       args, arg_sids, arg_elem_types,

                                       arg_elem_sids, arg_arr_lens,

                                       arg_count, span, depth + 1)) {

                    int nid = rs_intern_enumerate_iter(mod, ety, esid, is_mut, is_mut);

                    if (nid >= 0) {

                        *sid = nid;

                        return true;

                    }

                }

            }

            return false;

        }

        if (!sd->is_instance || sd->template_sid < 0 ||

            sd->template_arg_count == 0)

            return false;

        int tpl_sid = sd->template_sid;

        size_t ac = sd->template_arg_count < 8 ? sd->template_arg_count : 8;

        RsTypeKind nargs[8];

        int nsids[8];

        size_t ncargs[8];

        RsTypeKind nelems[8];

        int nesids[8];

        size_t nlens[8];

        for (size_t k = 0; k < ac; k++) {

            nargs[k] = sd->template_args[k];

            nsids[k] = sd->template_arg_sids[k];

            ncargs[k] = sd->template_const_args[k];

            nelems[k] = sd->template_arg_elem_types[k];

            nesids[k] = sd->template_arg_elem_sids[k];

            nlens[k] = sd->template_arg_array_lens[k];

        }

        bool changed = false;

        for (size_t k = 0; k < ac; k++) {

            if (nargs[k] == RS_TY_USIZE || nargs[k] == RS_TY_BOOL) {

                int cpi = rs_type_param_sid_index(nsids[k]);

                if (cpi >= 0 && cpi < s_inst_const_count) {

                    ncargs[k] = s_inst_const_args[cpi];

                    nsids[k] = -1;

                    changed = true;

                    continue;

                }

            }

            if (subst_generic_type(mod, &nargs[k], &nsids[k],

                                   &nelems[k], &nesids[k], &nlens[k],

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens,

                                   arg_count, span, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        set_last_arg_meta(nelems, nesids, nlens, NULL, ac);

        int nid = instantiate_generic_struct(mod, tpl_sid, nargs, nsids,

                                             ncargs, ac, span);

        if (nid >= 0) {

            *sid = nid;

            return true;

        }

        return false;

    }

    if (*ty == RS_TY_ENUM && *sid >= 0 && (size_t)*sid < mod->enum_count) {

        const RsEnumDef *ed = &mod->enums[*sid];

        if (!ed->is_instance || ed->template_eid < 0 ||

            ed->template_arg_count == 0)

            return false;

        int tpl_eid = ed->template_eid;

        size_t ac = ed->template_arg_count < 8 ? ed->template_arg_count : 8;

        RsTypeKind nargs[8];

        int nsids[8];

        RsTypeKind nelems[8];

        int nesids[8];

        size_t nlens[8];

        for (size_t k = 0; k < ac; k++) {

            nargs[k] = ed->template_args[k];

            nsids[k] = ed->template_arg_sids[k];

            nelems[k] = ed->template_arg_elem_types[k];

            nesids[k] = ed->template_arg_elem_sids[k];

            nlens[k] = ed->template_arg_array_lens[k];

        }

        bool changed = false;

        for (size_t k = 0; k < ac; k++) {

            if (subst_generic_type(mod, &nargs[k], &nsids[k],

                                   &nelems[k], &nesids[k], &nlens[k],

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens,

                                   arg_count, span, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        set_last_arg_meta(nelems, nesids, nlens, NULL, ac);

        int nid = instantiate_generic_enum(mod, tpl_eid, nargs, nsids,

                                           ac, span);

        if (nid >= 0) {

            *sid = nid;

            return true;

        }

        return false;

    }

    if (*ty == RS_TY_PTR && *sid >= 0 && (size_t)*sid < mod->ptr_count) {

        RsPtrDef pd = mod->ptrs[*sid];

        if (pd.is_fn) {

            bool changed = false;

            RsTypeKind fargs[8];

            int fsids[8];

            for (size_t fi = 0; fi < pd.fn_arg_count && fi < 8; fi++) {

                fargs[fi] = pd.fn_arg_types[fi];

                fsids[fi] = pd.fn_arg_sids[fi];

                if (subst_generic_type(mod, &fargs[fi], &fsids[fi], NULL, NULL, NULL,

                                       args, arg_sids, arg_elem_types, arg_elem_sids,

                                       arg_arr_lens, arg_count, span, depth + 1))

                    changed = true;

            }

            RsTypeKind fret = pd.fn_ret_type;

            int frsid = pd.fn_ret_sid;

            if (subst_generic_type(mod, &fret, &frsid, NULL, NULL, NULL,

                                   args, arg_sids, arg_elem_types, arg_elem_sids,

                                   arg_arr_lens, arg_count, span, depth + 1))

                changed = true;

            if (changed) {

                int nid = rs_intern_fn_ptr(mod, fargs, fsids, pd.fn_arg_count,

                                           fret, frsid);

                if (nid >= 0) {

                    *sid = nid;

                    return true;

                }

            }

            return false;

        }

        RsTypeKind ety = pd.elem_type;

        int esid = pd.elem_struct_id;

        if (subst_generic_type(mod, &ety, &esid, NULL, NULL, NULL,

                               args, arg_sids, arg_elem_types,

                               arg_elem_sids, arg_arr_lens,

                               arg_count, span, depth + 1)) {

            int nid = rs_intern_ptr_ex(mod, ety, esid, pd.is_mut,

                                       pd.is_atomic, pd.is_raw);

            if (nid >= 0) {

                *sid = nid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_SLICE && *sid >= 0 &&

        (size_t)*sid < mod->slice_count) {

        RsSliceDef sl = mod->slices[*sid];

        RsTypeKind ety = sl.elem_type;

        int esid = sl.elem_struct_id;

        if (subst_generic_type(mod, &ety, &esid, NULL, NULL, NULL,

                               args, arg_sids, arg_elem_types,

                               arg_elem_sids, arg_arr_lens,

                               arg_count, span, depth + 1)) {

            int nid = rs_intern_slice(mod, ety, esid, sl.is_mut);

            if (nid >= 0) {

                *sid = nid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_TUPLE && *sid >= 0 &&

        (size_t)*sid < mod->tuple_count) {

        RsTupleDef td = mod->tuples[*sid];

        RsTypeKind tt[RS_MAX_TUPLE];

        int ts[RS_MAX_TUPLE];

        bool changed = false;

        for (size_t i = 0; i < td.count && i < RS_MAX_TUPLE; i++) {

            tt[i] = td.types[i];

            ts[i] = td.struct_ids[i];

            if (subst_generic_type(mod, &tt[i], &ts[i], NULL, NULL, NULL,

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens,

                                   arg_count, span, depth + 1))

                changed = true;

        }

        if (changed) {

            int nid = rs_intern_tuple(mod, tt, ts, td.count);

            if (nid >= 0) {

                *sid = nid;

                return true;

            }

        }

        return false;

    }

    if (*ty == RS_TY_ARRAY && elem_ty && elem_sid)

        return subst_generic_type(mod, elem_ty, elem_sid, NULL, NULL, NULL,

                                  args, arg_sids, arg_elem_types,

                                  arg_elem_sids, arg_arr_lens,

                                  arg_count, span, depth + 1);

    return false;

}



static bool parse_type_path_is_std_io_result(const MgPath *path) {

    if (!path || path->count < 2) return false;

    const char *last = path->segs[path->count - 1];

    size_t last_len = path->lens[path->count - 1];

    if (last_len != 6 || memcmp(last, "Result", 6) != 0) return false;

    for (size_t i = 0; i + 1 < path->count; i++) {

        if (path->lens[i] == 2 && memcmp(path->segs[i], "io", 2) == 0)

            return true;

    }

    return false;

}



static bool parse_type_path_is_std_fmt_result(const MgPath *path) {

    if (!path || path->count < 2) return false;

    const char *last = path->segs[path->count - 1];

    size_t last_len = path->lens[path->count - 1];

    if (last_len != 6 || memcmp(last, "Result", 6) != 0) return false;

    for (size_t i = 0; i + 1 < path->count; i++) {

        if (path->lens[i] == 3 && memcmp(path->segs[i], "fmt", 3) == 0)

            return true;

    }

    return false;

}



static int instantiate_std_fmt_result(RsModule *mod, int eid, RsParser *p,

                                      RsSpan span) {

    RsTypeKind args[2];

    int arg_sids[2];

    args[0] = RS_TY_VOID;

    arg_sids[0] = -1;

    args[1] = RS_TY_PTR;

    arg_sids[1] = rs_intern_ptr(mod, RS_TY_U8, -1, true);

    if (cur(p)->kind == RS_TOK_LT) {

        RsTypeKind ignored[8];

        int ignored_sids[8];

        (void)parse_type_arg_list(p, ignored, ignored_sids, NULL);

    }

    rs_shim_use(RS_SHIM_PARSER_STD_FMT_RESULT, span.line, span.col);

    return instantiate_generic_enum(mod, eid, args, arg_sids, 2, span);

}



static int instantiate_std_io_result(RsModule *mod, int eid, RsParser *p,

                                     RsSpan span) {

    RsTypeKind args[8];

    int arg_sids[8];

    size_t ac = 0;

    if (cur(p)->kind == RS_TOK_LT) {

        ac = parse_type_arg_list(p, args, arg_sids, NULL);

    }

    if (ac == 1) {

        args[1] = RS_TY_PTR;

        arg_sids[1] = rs_intern_ptr(mod, RS_TY_U8, -1, true);

        ac = 2;

    }

    rs_shim_use(RS_SHIM_PARSER_STD_IO_RESULT, span.line, span.col);

    return instantiate_generic_enum(mod, eid, args, arg_sids, ac, span);

}



static int instantiate_generic_struct(RsModule *mod, int tpl_sid,

                                      const RsTypeKind *args, const int *arg_sids,

                                      const size_t *const_args,

                                      size_t arg_count, RsSpan span) {

    RsTypeKind arg_elem_types[8];

    int arg_elem_sids[8];

    size_t arg_arr_lens[8];

    size_t arg_inner_lens[8];

    for (size_t i = 0; i < 8; i++) {

        arg_elem_types[i] = s_last_arg_elem_types[i];

        arg_elem_sids[i] = s_last_arg_elem_sids[i];

        arg_arr_lens[i] = s_last_arg_arr_lens[i];

        arg_inner_lens[i] = s_last_arg_arr_inner_lens[i];

    }

    const RsStructDef *tpl = &mod->structs[tpl_sid];

    if (arg_count != tpl->type_param_count) {

        if (arg_count < tpl->type_param_count) {

            RsTypeKind full_args[8];

            int full_sids[8];

            size_t full_cargs[8] = {0};

            RsTypeKind full_elem[8];

            int full_esids[8];

            size_t full_lens[8];

            size_t full_inners[8];

            bool ok_defaults = true;

            for (size_t k = 0; k < tpl->type_param_count; k++) {

                full_elem[k] = RS_TY_INFER;

                full_esids[k] = -1;

                full_lens[k] = 0;

                full_inners[k] = 0;

                if (k < arg_count) {

                    full_args[k] = args[k];

                    full_sids[k] = arg_sids[k];

                    full_elem[k] = arg_elem_types[k];

                    full_esids[k] = arg_elem_sids[k];

                    full_lens[k] = arg_arr_lens[k];

                    full_inners[k] = arg_inner_lens[k];

                    if (const_args) full_cargs[k] = const_args[k];

                } else if (tpl->type_params[k].has_default) {

                    full_args[k] = tpl->type_params[k].default_type;

                    full_sids[k] = tpl->type_params[k].default_sid;

                } else {

                    ok_defaults = false;

                    break;

                }

            }

            if (ok_defaults) {

                for (size_t k = arg_count; k < tpl->type_param_count; k++) {

                    RsTypeKind da = full_args[k];

                    int ds = full_sids[k];

                    if (subst_generic_type(mod, &da, &ds, NULL, NULL, NULL,

                                           full_args, full_sids, NULL, NULL, NULL,

                                           tpl->type_param_count, span, 0)) {

                        full_args[k] = da;

                        full_sids[k] = ds;

                    }

                }

                set_last_arg_meta(full_elem, full_esids, full_lens,

                                  full_inners, tpl->type_param_count);

                return instantiate_generic_struct(mod, tpl_sid, full_args, full_sids,

                                                  const_args ? full_cargs : NULL,

                                                  tpl->type_param_count, span);

            }

        }

        cf_micro_diag_error_at(span.line, span.col,

                               "generic struct '%.*s' expects %zu type arg(s), got %zu",

                               (int)tpl->name_len, tpl->name,

                               tpl->type_param_count, arg_count);

    }

    bool tpl_placeholder = tpl->placeholder;

    char buf[256];

    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);

    if (n < 0) n = 0;

    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;

    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {

        int add;

        if (tpl->type_params[i].is_const)

            add = snprintf(buf + n, sizeof(buf) - (size_t)n, "__%zu",

                           const_args ? const_args[i] : 0);

        else

            add = mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n,

                                     args[i], arg_sids[i],

                                     arg_elem_types[i], arg_elem_sids[i],

                                     arg_arr_lens[i], arg_inner_lens[i]);

        if (add < 0) break;

        if ((size_t)add >= sizeof(buf) - (size_t)n) {

            n = (int)sizeof(buf) - 1;

            break;

        }

        n += add;

    }

    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;

    size_t mlen = (size_t)n;

    int existing = rs_find_struct(mod, buf, mlen);

    if (existing >= 0) {

        if (mod->structs[existing].instantiating)

            return existing;

        if (!(mod->structs[existing].is_instance &&

              mod->structs[existing].from_placeholder && !tpl_placeholder)) {

            if (s_parse_module_id >= 0 &&

                rs_module_crate_active(s_parse_module_id)) {

                activate_struct_instance(mod, existing);

            }

            return existing;

        }

    }



    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);

    memcpy(mangled, buf, mlen + 1);



    RsStructDef inst;

    memset(&inst, 0, sizeof(inst));

    inst.name = mangled;

    inst.name_len = mlen;

    inst.field_count = tpl->field_count;

    inst.derive_default = tpl->derive_default;

    inst.derive_props = tpl->derive_props;

    inst.derive_clone = tpl->derive_clone;

    inst.derive_copy = tpl->derive_copy;

    inst.derive_debug = tpl->derive_debug;

    inst.is_union = tpl->is_union;

    inst.layout_style_props = tpl->layout_style_props;

    inst.is_public = tpl->is_public;

    inst.repr_flags = tpl->repr_flags;

    inst.repr_align = tpl->repr_align;

    inst.span = tpl->span;

    inst.is_instance = true;

    inst.active_used = s_parse_module_id >= 0 &&

                       rs_module_crate_active(s_parse_module_id);

    inst.instantiating = true;

    inst.from_placeholder = tpl_placeholder;

    inst.template_sid = tpl_sid;

    inst.template_arg_count = arg_count;

    for (size_t ai = 0; ai < arg_count && ai < 8; ai++) {

        inst.template_args[ai] = args[ai];

        inst.template_arg_sids[ai] = arg_sids[ai];

        inst.template_arg_elem_types[ai] = arg_elem_types[ai];

        inst.template_arg_elem_sids[ai] = arg_elem_sids[ai];

        inst.template_arg_array_lens[ai] = arg_arr_lens[ai];

        inst.template_arg_array_inner_lens[ai] = arg_inner_lens[ai];

        inst.template_const_args[ai] = const_args ? const_args[ai] : 0;

    }

    int idx;

    if (existing >= 0) {

        idx = existing;

        inst.name = mod->structs[existing].name;

        inst.name_len = mod->structs[existing].name_len;

        mod->structs[existing] = inst;

    } else {

        idx = (int)mod->struct_count;

        push_struct(mod, inst);

    }



    RsStructField *fields = NULL;

    size_t field_count = inst.field_count;

    size_t saved_inst_const[8];

    int saved_inst_const_count = s_inst_const_count;

    memcpy(saved_inst_const, s_inst_const_args, sizeof(saved_inst_const));

    s_inst_const_count = 0;

    for (size_t k = 0; k < arg_count && k < 8; k++) {

        s_inst_const_args[k] = const_args ? const_args[k] : 0;

        s_inst_const_count = (int)(k + 1);

    }

    if (field_count > 0) {

        fields = (RsStructField *)rs_alloc(&mod->arena,

                                           field_count * sizeof(RsStructField));

        for (size_t i = 0; i < field_count; i++) {

            const RsStructDef *cur_tpl = &mod->structs[tpl_sid];

            fields[i] = cur_tpl->fields[i];

            bool direct_subst = false;

            if (cur_tpl->name_len == 3 && memcmp(cur_tpl->name, "Box", 3) == 0 &&

                arg_count == 1 && i == 0) {

                fields[0].elem_type = args[0];

                fields[0].elem_struct_id = arg_sids[0];

                if (args[0] == RS_TY_DYN) {

                    fields[0].type = RS_TY_DYN;

                    fields[0].struct_id = arg_sids[0];

                } else if (args[0] == RS_TY_SLICE) {

                    /* A slice pointee makes the Box field a fat
                     * pointer: re-intern it as a pointer to the
                     * slice type instead of keeping the template's
                     * thin *u8 pointer id, otherwise layout() sizes
                     * the field (and any struct embedding the Box)
                     * as one word and the length word is dropped
                     * when the Box is copied into its parent. */
                    fields[0].struct_id =
                        rs_intern_ptr(mod, RS_TY_SLICE, arg_sids[0],
                                      false);

                }

                continue;

            }

            if (cur_tpl->fields[i].type_param) {

                for (size_t k = 0; k < cur_tpl->type_param_count; k++) {

                    if (!cur_tpl->type_params[k].is_const &&

                        cur_tpl->type_params[k].len == cur_tpl->fields[i].type_param_len &&

                        memcmp(cur_tpl->type_params[k].name, cur_tpl->fields[i].type_param,

                               cur_tpl->fields[i].type_param_len) == 0 &&
                        !find_assoc_placeholder(cur_tpl->fields[i].struct_id)) {

                        fields[i].type = args[k];

                        fields[i].struct_id = arg_sids[k];

                        if (args[k] == RS_TY_ARRAY) {

                            fields[i].elem_type = arg_elem_types[k];

                            fields[i].elem_struct_id = arg_elem_sids[k];

                            fields[i].array_len = arg_arr_lens[k];

                            fields[i].array_inner_len = arg_inner_lens[k];

                        }

                        fields[i].type_param = NULL;

                        fields[i].type_param_len = 0;

                        direct_subst = true;

                        break;

                    }

                }

            }

            if (cur_tpl->fields[i].elem_type_param) {

                for (size_t k = 0; k < cur_tpl->type_param_count; k++) {

                    if (!cur_tpl->type_params[k].is_const &&

                        cur_tpl->type_params[k].len == cur_tpl->fields[i].elem_type_param_len &&

                        memcmp(cur_tpl->type_params[k].name, cur_tpl->fields[i].elem_type_param,

                               cur_tpl->fields[i].elem_type_param_len) == 0 &&
                        !find_assoc_placeholder(cur_tpl->fields[i].elem_struct_id)) {

                        fields[i].elem_type = args[k];

                        fields[i].elem_struct_id = arg_sids[k];

                        if (fields[i].type == RS_TY_SLICE) {

                            bool is_mut_sl = (fields[i].struct_id >= 0 &&

                                              (size_t)fields[i].struct_id < mod->slice_count)

                                             ? mod->slices[fields[i].struct_id].is_mut : false;

                            fields[i].struct_id = rs_intern_slice(mod, args[k], arg_sids[k], is_mut_sl);

                        } else if (fields[i].type == RS_TY_PTR) {

                            bool is_mut_pt = (fields[i].struct_id >= 0 &&

                                              (size_t)fields[i].struct_id < mod->ptr_count)

                                             ? mod->ptrs[fields[i].struct_id].is_mut : false;

                            bool is_at_pt = (fields[i].struct_id >= 0 &&

                                             (size_t)fields[i].struct_id < mod->ptr_count)

                                            ? mod->ptrs[fields[i].struct_id].is_atomic : false;

                            fields[i].struct_id = rs_intern_ptr_ex(mod, args[k], arg_sids[k], is_mut_pt, is_at_pt, false);

                        }

                        fields[i].elem_type_param = NULL;

                        fields[i].elem_type_param_len = 0;

                        direct_subst = true;

                        break;

                    }

                }

            }

            if (cur_tpl->fields[i].array_len_param) {

                for (size_t k = 0; k < cur_tpl->type_param_count; k++) {

                    if (cur_tpl->type_params[k].is_const &&

                        cur_tpl->type_params[k].len == cur_tpl->fields[i].array_len_param_len &&

                        memcmp(cur_tpl->type_params[k].name, cur_tpl->fields[i].array_len_param,

                               cur_tpl->fields[i].array_len_param_len) == 0) {

                        fields[i].array_len = const_args ? const_args[k] : 0;

                        fields[i].array_len_param = NULL;

                        fields[i].array_len_param_len = 0;

                        direct_subst = true;

                        break;

                    }

                }

            }

            if (!direct_subst || fields[i].type == RS_TY_ARRAY) {

                subst_generic_type(mod, &fields[i].type,

                                   &fields[i].struct_id,

                                   &fields[i].elem_type,

                                   &fields[i].elem_struct_id,

                                   &fields[i].array_len,

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens,

                                   arg_count, span, 0);

                if (cur_tpl->fields[i].type == RS_TY_INFER) {

                    int pi = rs_type_param_sid_index(cur_tpl->fields[i].struct_id);

                    if (pi >= 0 && (size_t)pi < arg_count &&

                        args[pi] == RS_TY_ARRAY) {

                        fields[i].array_len = arg_arr_lens[pi];

                        fields[i].array_inner_len = arg_inner_lens[pi];

                    }

                }

            }

            if (fields[i].type == RS_TY_STRUCT && fields[i].struct_id == tpl_sid)

                fields[i].struct_id = idx;

            else if (fields[i].type == RS_TY_PTR && fields[i].struct_id >= 0 &&

                     (size_t)fields[i].struct_id < mod->ptr_count &&

                     !mod->ptrs[fields[i].struct_id].is_fn &&

                     mod->ptrs[fields[i].struct_id].elem_type == RS_TY_STRUCT &&

                     mod->ptrs[fields[i].struct_id].elem_struct_id == tpl_sid) {

                fields[i].struct_id = rs_intern_ptr(mod, RS_TY_STRUCT, idx,

                                                     mod->ptrs[fields[i].struct_id].is_mut);

            }

        }

    }

    mod->structs[idx].fields = fields;

    memcpy(s_inst_const_args, saved_inst_const, sizeof(saved_inst_const));

    s_inst_const_count = saved_inst_const_count;

    mod->structs[idx].instantiating = false;

    set_last_arg_meta(arg_elem_types, arg_elem_sids, arg_arr_lens,

                      arg_inner_lens, arg_count);

    if (mod->structs[idx].active_used)

        activate_struct_instance(mod, idx);

    else

        instantiate_generic_impls(mod, tpl_sid, false, mod->structs[idx].name,

                                  mod->structs[idx].name_len,

                                  args, arg_sids, const_args, arg_count);

    return idx;

}



int rs_instantiate_generic_struct(RsModule *mod, int tpl_sid,

                                  RsTypeKind arg, int arg_sid, RsSpan span) {

    size_t const_args[1] = {0};

    return instantiate_generic_struct(mod, tpl_sid, &arg, &arg_sid,

                                      const_args, 1, span);

}





int rs_intern_opaque_builtin_struct(RsModule *mod, const char *name,

                                    size_t len, size_t tp_count) {

    return intern_opaque_builtin_struct(mod, name, len, tp_count);

}



bool rs_subst_generic_type_ex(RsModule *mod, RsTypeKind *ty, int *sid,

                              RsTypeKind *elem_ty, int *elem_sid,

                              size_t *arr_len, const RsTypeKind *args,

                              const int *arg_sids, size_t arg_count,

                              RsSpan span, const RsTypeKind *arg_elem_types,

                              const int *arg_elem_sids,

                              const size_t *arg_arr_lens) {

    return subst_generic_type(mod, ty, sid, elem_ty, elem_sid, arr_len,

                              args, arg_sids, arg_elem_types, arg_elem_sids,

                              arg_arr_lens, arg_count, span, 0);

}



bool rs_subst_generic_type(RsModule *mod, RsTypeKind *ty, int *sid,

                           RsTypeKind *elem_ty, int *elem_sid,

                           size_t *arr_len, const RsTypeKind *args,

                           const int *arg_sids, size_t arg_count, RsSpan span) {

    return rs_subst_generic_type_ex(mod, ty, sid, elem_ty, elem_sid, arr_len,

                                    args, arg_sids, arg_count, span,

                                    NULL, NULL, NULL);

}



int rs_intern_generic_struct_n(RsModule *mod, int tpl_sid,

                               const RsTypeKind *args, const int *arg_sids,

                               const size_t *const_args, size_t arg_count,

                               RsSpan span) {

    if (tpl_sid < 0 || (size_t)tpl_sid >= mod->struct_count)

        return -1;

    for (size_t i = 0; i < 8; i++) {

        s_last_arg_arr_lens[i] = 0;

        s_last_arg_arr_inner_lens[i] = 0;

        s_last_arg_elem_types[i] = RS_TY_INFER;

        s_last_arg_elem_sids[i] = -1;

    }

    return instantiate_generic_struct(mod, tpl_sid, args, arg_sids,

                                      const_args, arg_count, span);

}



int rs_intern_generic_struct1(RsModule *mod, int tpl_sid, RsTypeKind arg,

                              int arg_sid, RsSpan span) {

    if (tpl_sid < 0 || (size_t)tpl_sid >= mod->struct_count ||

        mod->structs[tpl_sid].type_param_count != 1)

        return -1;

    for (size_t i = 0; i < 4; i++) {

        s_last_arg_arr_lens[i] = 0;

        s_last_arg_arr_inner_lens[i] = 0;

        s_last_arg_elem_types[i] = RS_TY_INFER;

        s_last_arg_elem_sids[i] = -1;

    }

    size_t const_args[8] = {0};

    return instantiate_generic_struct(mod, tpl_sid, &arg, &arg_sid, const_args, 1, span);

}



int rs_intern_generic_struct_array1(RsModule *mod, int tpl_sid,

                                    RsTypeKind elem_ty, int elem_sid,

                                    size_t arr_len, RsSpan span) {

    if (tpl_sid < 0 || (size_t)tpl_sid >= mod->struct_count ||

        mod->structs[tpl_sid].type_param_count != 1)

        return -1;

    for (size_t i = 0; i < 4; i++) {

        s_last_arg_arr_lens[i] = 0;

        s_last_arg_arr_inner_lens[i] = 0;

        s_last_arg_elem_types[i] = RS_TY_INFER;

        s_last_arg_elem_sids[i] = -1;

    }

    s_last_arg_elem_types[0] = elem_ty;

    s_last_arg_elem_sids[0] = elem_sid;

    s_last_arg_arr_lens[0] = arr_len;

    s_last_arg_arr_inner_lens[0] = 0;

    RsTypeKind arg = RS_TY_ARRAY;

    int arg_sid = -1;

    size_t const_args[8] = {0};

    return instantiate_generic_struct(mod, tpl_sid, &arg, &arg_sid,

                                      const_args, 1, span);

}



/* Integer literals default to i64/u64, but a generic parameter with a
 * trait bound may only be implemented for one concrete integer type
 * (e.g. `K: UnifyKey` implemented only for `usize`). When the inferred
 * integer argument does not satisfy the bound and exactly one integer
 * type implements the trait, adapt the argument to that type so the
 * instance gets concrete associated-type layout instead of placeholders. */
static void adapt_int_arg_to_bound(RsModule *mod, const RsTypeParam *tp,

                                   RsTypeKind *arg, int *sid) {

    if (!tp->trait_bound || tp->trait_bound_len == 0) return;

    if (*arg < RS_TY_I8 || *arg > RS_TY_U128) return;

    if (generic_impl_bound_satisfied(mod, tp->trait_bound,

                                     tp->trait_bound_len, *arg, *sid))

        return;

    const char *found = NULL;

    size_t found_len = 0;

    RsTypeKind found_ty = RS_TY_INFER;

    bool ambiguous = false;

    for (size_t i = 0; i < mod->trait_impl_count; i++) {

        const RsTraitImpl *ti = &mod->trait_impls[i];

        if (!trait_bound_name_matches(tp->trait_bound, tp->trait_bound_len,

                                      ti->trait_name, ti->trait_len))

            continue;

        RsTypeKind k = rs_parse_type_name(ti->type_name, ti->type_len);

        if (k < RS_TY_I8 || k > RS_TY_U128) continue;

        if (!found) {

            found = ti->type_name;

            found_len = ti->type_len;

            found_ty = k;

        } else if (ti->type_len != found_len ||

                   memcmp(ti->type_name, found, found_len) != 0) {

            ambiguous = true;

            break;

        }

    }

    if (found && !ambiguous) {

        *arg = found_ty;

        *sid = -1;

    }

}

static int instantiate_generic_enum(RsModule *mod, int tpl_eid,

                                    const RsTypeKind *args, const int *arg_sids,

                                    size_t arg_count, RsSpan span) {

    RsTypeKind arg_elem_types[8];

    int arg_elem_sids[8];

    size_t arg_arr_lens[8];

    size_t arg_inner_lens[8];

    for (size_t i = 0; i < 8; i++) {

        arg_elem_types[i] = s_last_arg_elem_types[i];

        arg_elem_sids[i] = s_last_arg_elem_sids[i];

        arg_arr_lens[i] = s_last_arg_arr_lens[i];

        arg_inner_lens[i] = s_last_arg_arr_inner_lens[i];

    }

    const RsEnumDef *tpl = &mod->enums[tpl_eid];

    RsTypeKind full_args[8];

    int full_sids[8];

    if (tpl->name_len == 6 && memcmp(tpl->name, "Result", 6) == 0 &&

        tpl->type_param_count == 2 && arg_count == 1) {

        full_args[0] = args[0];

        full_sids[0] = arg_sids[0];

        full_args[1] = RS_TY_PTR;

        full_sids[1] = rs_intern_ptr(mod, RS_TY_U8, -1, true);

        rs_shim_use(RS_SHIM_PARSER_STD_IO_RESULT, span.line, span.col);

        args = full_args;

        arg_sids = full_sids;

        arg_count = 2;

        arg_elem_types[1] = RS_TY_INFER;

        arg_elem_sids[1] = -1;

        arg_arr_lens[1] = 0;

        arg_inner_lens[1] = 0;

    }

    if (arg_count != tpl->type_param_count) {

        cf_micro_diag_error_at(span.line, span.col,

                               "generic enum '%.*s' expects %zu type arg(s), got %zu",

                               (int)tpl->name_len, tpl->name,

                               tpl->type_param_count, arg_count);

    }

    size_t tpl_tp_count = tpl->type_param_count < 8 ? tpl->type_param_count : 8;

    RsTypeParam tpl_tps[8];

    for (size_t k = 0; k < tpl_tp_count; k++) tpl_tps[k] = tpl->type_params[k];

    RsTypeKind adj_args[8];

    int adj_sids[8];

    {

        bool adj_used = false;

        for (size_t k = 0; k < arg_count && k < 8; k++) {

            adj_args[k] = args[k];

            adj_sids[k] = arg_sids[k];

        }

        for (size_t k = 0; k < arg_count && k < tpl_tp_count; k++) {

            if (tpl_tps[k].is_const) continue;

            RsTypeKind before = adj_args[k];

            adapt_int_arg_to_bound(mod, &tpl_tps[k], &adj_args[k], &adj_sids[k]);

            if (adj_args[k] != before) adj_used = true;

        }

        if (adj_used) {

            args = adj_args;

            arg_sids = adj_sids;

        }

    }

    bool tpl_placeholder = tpl->placeholder;

    char buf[256];

    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);

    if (n < 0) n = 0;

    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;

    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {

        int add = mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n,

                                     args[i], arg_sids[i],

                                     arg_elem_types[i], arg_elem_sids[i],

                                     arg_arr_lens[i], arg_inner_lens[i]);

        if (add < 0) break;

        if ((size_t)add >= sizeof(buf) - (size_t)n) {

            n = (int)sizeof(buf) - 1;

            break;

        }

        n += add;

    }

    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;

    size_t mlen = (size_t)n;

    int existing = rs_find_enum(mod, buf, mlen);

    if (existing >= 0) {

        if (mod->enums[existing].instantiating)

            return existing;

        if (!(mod->enums[existing].is_instance &&

              mod->enums[existing].from_placeholder && !tpl_placeholder))

            return existing;

    }



    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);

    memcpy(mangled, buf, mlen + 1);



    RsEnumDef inst;

    memset(&inst, 0, sizeof(inst));

    inst.name = mangled;

    inst.name_len = mlen;

    inst.variant_count = tpl->variant_count;

    inst.has_any_payload = tpl->has_any_payload;

    inst.derive_default = tpl->derive_default;

    inst.derive_clone = tpl->derive_clone;

    inst.derive_copy = tpl->derive_copy;

    inst.derive_debug = tpl->derive_debug;

    inst.default_variant = tpl->default_variant;

    inst.repr_flags = tpl->repr_flags;

    inst.repr_align = tpl->repr_align;

    inst.repr_int_type = tpl->repr_int_type;

    inst.span = tpl->span;

    inst.is_instance = true;

    inst.instantiating = true;

    inst.from_placeholder = tpl_placeholder;

    inst.template_eid = tpl_eid;

    inst.template_arg_count = arg_count;

    for (size_t ai = 0; ai < arg_count && ai < 8; ai++) {

        inst.template_args[ai] = args[ai];

        inst.template_arg_sids[ai] = arg_sids[ai];

        inst.template_arg_elem_types[ai] = arg_elem_types[ai];

        inst.template_arg_elem_sids[ai] = arg_elem_sids[ai];

        inst.template_arg_array_lens[ai] = arg_arr_lens[ai];

        inst.template_arg_array_inner_lens[ai] = arg_inner_lens[ai];

    }

    int idx;

    if (existing >= 0) {

        idx = existing;

        inst.name = mod->enums[existing].name;

        inst.name_len = mod->enums[existing].name_len;

        mod->enums[existing] = inst;

    } else {

        idx = (int)mod->enum_count;

        push_enum(mod, inst);

    }



    size_t variant_count = inst.variant_count;

    RsEnumVariant *variants = NULL;

    if (variant_count > 0) {

        variants = (RsEnumVariant *)rs_alloc(&mod->arena,

                                             variant_count * sizeof(RsEnumVariant));

        for (size_t i = 0; i < variant_count; i++) {

            RsEnumVariant tv = mod->enums[tpl_eid].variants[i];

            variants[i] = tv;

            if (tv.fields && tv.field_count > 0) {

                RsStructField *nf = (RsStructField *)rs_alloc(

                    &mod->arena, tv.field_count * sizeof(RsStructField));

                for (size_t j = 0; j < tv.field_count; j++) {

                    nf[j] = tv.fields[j];

                    bool direct_subst = false;

                    if (nf[j].type_param) {

                        for (size_t k = 0; k < tpl_tp_count; k++) {

                            if (!tpl_tps[k].is_const &&

                                tpl_tps[k].len == nf[j].type_param_len &&

                                memcmp(tpl_tps[k].name, nf[j].type_param,

                                       nf[j].type_param_len) == 0) {

                                nf[j].type = args[k];

                                nf[j].struct_id = arg_sids[k];

                                if (args[k] == RS_TY_ARRAY) {

                                    nf[j].elem_type = arg_elem_types[k];

                                    nf[j].elem_struct_id = arg_elem_sids[k];

                                    nf[j].array_len = arg_arr_lens[k];

                                    nf[j].array_inner_len = arg_inner_lens[k];

                                }

                                nf[j].type_param = NULL;

                                nf[j].type_param_len = 0;

                                direct_subst = true;

                                break;

                            }

                        }

                    }

                    if (nf[j].elem_type_param) {

                        for (size_t k = 0; k < tpl_tp_count; k++) {

                            if (!tpl_tps[k].is_const &&

                                tpl_tps[k].len == nf[j].elem_type_param_len &&

                                memcmp(tpl_tps[k].name, nf[j].elem_type_param,

                                       nf[j].elem_type_param_len) == 0) {

                                nf[j].elem_type = args[k];

                                nf[j].elem_struct_id = arg_sids[k];

                                if (nf[j].type == RS_TY_SLICE) {

                                    bool is_mut_sl = (nf[j].struct_id >= 0 &&

                                                      (size_t)nf[j].struct_id < mod->slice_count)

                                                     ? mod->slices[nf[j].struct_id].is_mut : false;

                                    nf[j].struct_id = rs_intern_slice(mod, args[k], arg_sids[k], is_mut_sl);

                                } else if (nf[j].type == RS_TY_PTR) {

                                    bool is_mut_pt = (nf[j].struct_id >= 0 &&

                                                      (size_t)nf[j].struct_id < mod->ptr_count)

                                                     ? mod->ptrs[nf[j].struct_id].is_mut : false;

                                    bool is_at_pt = (nf[j].struct_id >= 0 &&

                                                     (size_t)nf[j].struct_id < mod->ptr_count)

                                                    ? mod->ptrs[nf[j].struct_id].is_atomic : false;

                                    nf[j].struct_id = rs_intern_ptr_ex(mod, args[k], arg_sids[k], is_mut_pt, is_at_pt, false);

                                }

                                nf[j].elem_type_param = NULL;

                                nf[j].elem_type_param_len = 0;

                                direct_subst = true;

                                break;

                            }

                        }

                    }

                    if (nf[j].array_len_param) {

                        for (size_t k = 0; k < tpl_tp_count; k++) {

                            if (tpl_tps[k].is_const &&

                                tpl_tps[k].len == nf[j].array_len_param_len &&

                                memcmp(tpl_tps[k].name, nf[j].array_len_param,

                                       nf[j].array_len_param_len) == 0) {

                                nf[j].array_len = 0;

                                nf[j].array_len_param = NULL;

                                nf[j].array_len_param_len = 0;

                                direct_subst = true;

                                break;

                            }

                        }

                    }

                    if (!direct_subst || nf[j].type == RS_TY_ARRAY) {

                        subst_generic_type(mod, &nf[j].type, &nf[j].struct_id,

                                           &nf[j].elem_type, &nf[j].elem_struct_id,

                                           &nf[j].array_len,

                                           args, arg_sids, arg_elem_types,

                                           arg_elem_sids, arg_arr_lens,

                                           arg_count, span, 0);

                        if (tv.fields[j].type == RS_TY_INFER) {

                            int pi = rs_type_param_sid_index(tv.fields[j].struct_id);

                            if (pi >= 0 && (size_t)pi < arg_count &&

                                args[pi] == RS_TY_ARRAY) {

                                nf[j].array_len = arg_arr_lens[pi];

                                nf[j].array_inner_len = arg_inner_lens[pi];

                            }

                        }

                    }

                }

                variants[i].fields = nf;

            }

            bool payload_direct = false;

            if (variants[i].payload_type_param) {

                for (size_t k = 0; k < tpl_tp_count; k++) {

                    if (tpl_tps[k].len == variants[i].payload_type_param_len &&

                        memcmp(tpl_tps[k].name, variants[i].payload_type_param,

                               variants[i].payload_type_param_len) == 0) {

                        /* Only a bare type-parameter payload takes the
                         * direct substitution; `<K>::Assoc` payloads keep
                         * their placeholder for subst_generic_type. */
                        if (find_assoc_placeholder(
                                variants[i].payload_struct_id))
                            break;
                        RsTypeKind outer = variants[i].payload_type;

                        if (outer == RS_TY_PTR) {

                            bool is_mut_pt = false;

                            int old_pt = variants[i].payload_struct_id;

                            if (old_pt >= 0 && (size_t)old_pt < mod->ptr_count)

                                is_mut_pt = mod->ptrs[old_pt].is_mut;

                            variants[i].payload_struct_id =

                                rs_intern_ptr(mod, args[k], arg_sids[k], is_mut_pt);

                        } else if (outer == RS_TY_SLICE) {

                            bool is_mut_sl = false;

                            int old_sl = variants[i].payload_struct_id;

                            if (old_sl >= 0 && (size_t)old_sl < mod->slice_count)

                                is_mut_sl = mod->slices[old_sl].is_mut;

                            variants[i].payload_struct_id =

                                rs_intern_slice(mod, args[k], arg_sids[k], is_mut_sl);

                        } else {

                            variants[i].payload_type = args[k];

                            variants[i].payload_struct_id = arg_sids[k];

                        }

                        if (args[k] == RS_TY_ARRAY) {

                            variants[i].payload_elem_type = arg_elem_types[k];

                            variants[i].payload_elem_struct_id = arg_elem_sids[k];

                            variants[i].payload_array_len = arg_arr_lens[k];

                            variants[i].payload_array_inner_len = arg_inner_lens[k];

                        }

                        variants[i].payload_type_param = NULL;

                        variants[i].payload_type_param_len = 0;

                        payload_direct = true;

                        break;

                    }

                }

            }

            if (!payload_direct)

                subst_generic_type(mod, &variants[i].payload_type,

                                   &variants[i].payload_struct_id,

                                   &variants[i].payload_elem_type,

                                   &variants[i].payload_elem_struct_id,

                                   &variants[i].payload_array_len,

                                   args, arg_sids, arg_elem_types,

                                   arg_elem_sids, arg_arr_lens,

                                   arg_count, span, 0);

            if (variants[i].payload_type == RS_TY_STRUCT &&

                variants[i].payload_struct_id >= 0 &&

                (size_t)variants[i].payload_struct_id < mod->struct_count &&

                mod->structs[variants[i].payload_struct_id].type_param_count > 0) {

                set_last_arg_meta(arg_elem_types, arg_elem_sids, arg_arr_lens,

                                  arg_inner_lens, arg_count);

                int inst_sid = instantiate_generic_struct(

                    mod, variants[i].payload_struct_id, args, arg_sids,

                    NULL, arg_count, span);

                variants[i].payload_struct_id = inst_sid;

            }

        }

    }

    mod->enums[idx].variants = variants;

    mod->enums[idx].instantiating = false;

    instantiate_generic_impls_for_existing_enums(mod, tpl_eid);

    return idx;

}



int rs_intern_generic_enum_n(RsModule *mod, int tpl_eid,

                             const RsTypeKind *args, const int *arg_sids,

                             size_t arg_count, RsSpan span) {

    for (size_t i = 0; i < 8; i++) {

        s_last_arg_elem_types[i] = RS_TY_INFER;

        s_last_arg_elem_sids[i] = -1;

        s_last_arg_arr_lens[i] = 0;

        s_last_arg_arr_inner_lens[i] = 0;

    }

    return instantiate_generic_enum(mod, tpl_eid, args, arg_sids, arg_count, span);

}



int rs_intern_generic_enum1(RsModule *mod, int tpl_eid, RsTypeKind arg,

                            int arg_sid, RsSpan span) {

    if (tpl_eid < 0 || (size_t)tpl_eid >= mod->enum_count ||

        mod->enums[tpl_eid].type_param_count != 1)

        return -1;

    for (size_t i = 0; i < 4; i++) {

        s_last_arg_arr_lens[i] = 0;

        s_last_arg_arr_inner_lens[i] = 0;

        s_last_arg_elem_types[i] = RS_TY_INFER;

        s_last_arg_elem_sids[i] = -1;

    }

    return instantiate_generic_enum(mod, tpl_eid, &arg, &arg_sid, 1, span);

}



static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,

                                  RsTypeKind *out_elem_type, int *out_elem_sid,

                                  size_t *out_arr_len) {

    return parse_type_full_ex(p, out_struct_id, out_elem_type, out_elem_sid,

                              out_arr_len, NULL);

}



static RsTypeKind parse_type_full_ex(RsParser *p, int *out_struct_id,

                                     RsTypeKind *out_elem_type, int *out_elem_sid,

                                     size_t *out_arr_len,

                                     size_t *out_arr_inner_len) {

    if (out_struct_id) *out_struct_id = -1;

    if (out_elem_type) *out_elem_type = RS_TY_INFER;

    if (out_elem_sid) *out_elem_sid = -1;

    if (out_arr_len) *out_arr_len = 0;

    if (out_arr_inner_len) *out_arr_inner_len = 0;

    split_shl_to_lt(p);

    split_andand_to_amp(p);

    while (cur(p)->kind == RS_TOK_COLONCOLON) advance(p);

    if (match(p, RS_TOK_BANG)) return RS_TY_VOID;

    if (cur(p)->kind == RS_TOK_FOR ||

        (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

         memcmp(cur(p)->text, "for", 3) == 0)) {

        RsLexer lx = p->lex;

        rs_lex_next(&lx);

        if (lx.cur.kind == RS_TOK_LT || lx.cur.kind == RS_TOK_SHL) {

            advance(p);

            split_shl_to_lt(p);

            if (cur(p)->kind == RS_TOK_LT) {

                int hdepth = 1;

                advance(p);

                while (hdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) hdepth++;

                    else if (cur(p)->kind == RS_TOK_GT) hdepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (hdepth >= 2) hdepth -= 2;

                        else {

                            p->lex.cur.kind = RS_TOK_GT;

                            p->lex.cur.text_len = 1;

                            hdepth = 0;

                            break;

                        }

                    }

                    advance(p);

                }

            }

            return parse_type_full_ex(p, out_struct_id, out_elem_type,

                                      out_elem_sid, out_arr_len,

                                      out_arr_inner_len);

        }

    }



    if (match(p, RS_TOK_LT)) {

        const char *self_name = NULL;

        size_t self_len = 0;

        if (cur(p)->kind == RS_TOK_ID) {

            self_name = cur(p)->text;

            self_len = cur(p)->text_len;

        }

        (void)parse_type_full(p, NULL, NULL, NULL, NULL);

        expect(p, RS_TOK_AS);

        const char *trait_name = NULL;

        size_t trait_len = 0;

        if (cur(p)->kind == RS_TOK_ID) {

            trait_name = cur(p)->text;

            trait_len = cur(p)->text_len;

            advance(p);

        }

        while (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            if (cur(p)->kind == RS_TOK_ID) {

                trait_name = cur(p)->text;

                trait_len = cur(p)->text_len;

                advance(p);

            }

        }

        if (cur(p)->kind == RS_TOK_LT) {

            int depth = 1;

            advance(p);

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) depth++;

                else if (cur(p)->kind == RS_TOK_GT) depth--;

                else if (cur(p)->kind == RS_TOK_SHR) {

                    if (depth >= 2) depth -= 2;

                    else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; depth = 0; break; }

                }

                advance(p);

            }

        }

        if (cur(p)->kind == RS_TOK_SHR) {

            p->lex.cur.kind = RS_TOK_GT;

            p->lex.cur.text_len = 1;

        } else {

            expect(p, RS_TOK_GT);

        }

        const char *assoc_name = NULL;

        size_t assoc_len = 0;

        if (match(p, RS_TOK_COLONCOLON)) {

            while (cur(p)->kind == RS_TOK_ID) {

                assoc_name = cur(p)->text;

                assoc_len = cur(p)->text_len;

                advance(p);

                if (!match(p, RS_TOK_COLONCOLON)) break;

            }

            skip_angle_args_if_any(p);

        }

        /* `<T as Trait>::Assoc` names a concrete associated type whenever the

         * impl is already known; otherwise leave it for later inference. */

        const RsImplAssocType *at = NULL;

        if (self_name && trait_name && assoc_name)

            at = find_impl_assoc_type_trait(self_name, self_len,

                                            trait_name, trait_len,

                                            assoc_name, assoc_len);

        if (!at && self_name && trait_name && assoc_name &&

            self_len == 4 && memcmp(self_name, "Self", 4) == 0 &&

            s_impl_self_name) {

            /* `<Self as Trait>::Assoc` inside an impl: the table is keyed

             * by the impl's concrete self type name. */

            at = find_impl_assoc_type_trait(s_impl_self_name, s_impl_self_len,

                                            trait_name, trait_len,

                                            assoc_name, assoc_len);

        }

        if (!at && self_name && trait_name && assoc_name) {

            /* Concrete `<Vec<bool> as Trait>::Assoc`: only the first

             * path segment was captured; match instance keys by prefix. */

            for (size_t i2 = s_impl_assoc_count; i2-- > 0;) {

                const RsImplAssocType *cand = &s_impl_assoc_types[i2];

                if (cand->trait_len == trait_len && cand->trait_name &&

                    memcmp(cand->trait_name, trait_name, trait_len) == 0 &&

                    cand->name_len == assoc_len &&

                    memcmp(cand->name, assoc_name, assoc_len) == 0 &&

                    cand->self_len > self_len &&

                    memcmp(cand->self_name, self_name, self_len) == 0 &&

                    cand->self_name[self_len] == '_') {

                    at = cand;

                    break;

                }

            }

        }

        if (at) {

            if (out_struct_id) *out_struct_id = at->struct_id;

            if (out_elem_type) *out_elem_type = at->elem_type;

            if (out_elem_sid) *out_elem_sid = at->elem_struct_id;

            if (out_arr_len) *out_arr_len = at->array_len;

            return at->type;

        }

        /* `<I as Foo>::A` with I a type parameter: leave an assoc

         * placeholder so monomorphization can substitute the concrete

         * impl's associated type (as the `I::A` form already does). */

        if (self_name && assoc_name && out_struct_id) {

            int pi2 = -1;

            if (s_active_fn_tps) {

                for (size_t i2 = 0; i2 < s_active_fn_tp_count; i2++)

                    if (!s_active_fn_tps[i2].is_const &&

                        s_active_fn_tps[i2].len == self_len &&

                        memcmp(s_active_fn_tps[i2].name, self_name, self_len) == 0) {

                        pi2 = (int)i2;

                        break;

                    }

            }

            if (pi2 < 0 && s_active_tps) {

                for (size_t i2 = 0; i2 < s_active_tp_count; i2++)

                    if (!s_active_tps[i2].is_const &&

                        s_active_tps[i2].len == self_len &&

                        memcmp(s_active_tps[i2].name, self_name, self_len) == 0) {

                        pi2 = (int)i2;

                        break;

                    }

            }

            if (pi2 >= 0)

                *out_struct_id = register_assoc_placeholder((size_t)pi2,

                                                            assoc_name, assoc_len);

        }

        return RS_TY_INFER;

    }



    bool fn_ptr = false;

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "unsafe", 6) == 0) {

        advance(p);

        fn_ptr = true;

    }

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "extern", 6) == 0) {

        advance(p);

        if (cur(p)->kind == RS_TOK_STR || cur(p)->kind == RS_TOK_BSTR)

            advance(p);

        fn_ptr = true;

    }

    if (cur(p)->kind == RS_TOK_FN) {

        advance(p);

        fn_ptr = true;

    }

    if (fn_ptr) {

        expect(p, RS_TOK_LPAREN);

        RsTypeKind fn_args[8];

        int fn_sids[8];

        size_t fn_argc = 0;

        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

            if (cur(p)->kind == RS_TOK_LABEL) {

                advance(p);

                if (!match(p, RS_TOK_COMMA)) break;

                continue;

            }

            if (cur(p)->kind == RS_TOK_ID) {

                RsLexer nx = p->lex;

                rs_lex_next(&nx);

                if (nx.cur.kind == RS_TOK_COLON) {

                    advance(p); /* name */

                    advance(p); /* : */

                }

            }

            int asid = -1;

            RsTypeKind aty = parse_type_full(p, &asid, NULL, NULL, NULL);

            if (fn_argc < 8) {

                fn_args[fn_argc] = aty;

                fn_sids[fn_argc] = asid;

                fn_argc++;

            }

            if (!match(p, RS_TOK_COMMA)) break;

        }

        expect(p, RS_TOK_RPAREN);

        RsTypeKind fn_ret = RS_TY_VOID;

        int fn_ret_sid = -1;

        if (match(p, RS_TOK_ARROW))

            fn_ret = parse_type_full(p, &fn_ret_sid, NULL, NULL, NULL);

        if (out_struct_id)

            *out_struct_id = rs_intern_fn_ptr(p->mod, fn_args, fn_sids,

                                              fn_argc, fn_ret, fn_ret_sid);

        return RS_TY_PTR;

    }



    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

        memcmp(cur(p)->text, "dyn", 3) == 0) {

        advance(p);

        RsTok tname = expect(p, RS_TOK_ID);

        MgPath dpath;

        memset(&dpath, 0, sizeof(dpath));

        dpath.segs[0] = tname.text;

        dpath.lens[0] = tname.text_len;

        dpath.count = 1;

        while (match(p, RS_TOK_COLONCOLON)) {

            RsTok seg = expect(p, RS_TOK_ID);

            if (dpath.count < RS_MG_MAX_PATH) {

                dpath.segs[dpath.count] = seg.text;

                dpath.lens[dpath.count] = seg.text_len;

                dpath.count++;

            }

        }

        bool is_fn_trait =

            (tname.text_len == 2 && memcmp(tname.text, "Fn", 2) == 0) ||

            (tname.text_len == 5 && memcmp(tname.text, "FnMut", 5) == 0) ||

            (tname.text_len == 6 && memcmp(tname.text, "FnOnce", 6) == 0);

        RsTypeKind dfn_args[8];

        int dfn_sids[8];

        size_t dfn_argc = 0;

        RsTypeKind dfn_ret = RS_TY_VOID;

        int dfn_ret_sid = -1;

        bool has_dfn_sig = false;

        const char *dassoc_names[4] = {0};

        size_t dassoc_lens[4] = {0};

        RsTypeKind dassoc_types[4] = {RS_TY_INFER, RS_TY_INFER, RS_TY_INFER, RS_TY_INFER};

        int dassoc_sids[4] = {-1, -1, -1, -1};

        RsTypeKind dassoc_etypes[4] = {RS_TY_INFER, RS_TY_INFER, RS_TY_INFER, RS_TY_INFER};

        int dassoc_esids[4] = {-1, -1, -1, -1};

        size_t dassoc_alens[4] = {0};

        size_t dassoc_ainners[4] = {0};

        size_t dassoc_count = 0;

        if (match(p, RS_TOK_LPAREN)) {

            if (is_fn_trait) {

                has_dfn_sig = true;

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LABEL) {

                        advance(p);

                        if (!match(p, RS_TOK_COMMA)) break;

                        continue;

                    }

                    int dsid = -1;

                    bool saved_sig = s_in_fn_bound_sig;

                    s_in_fn_bound_sig = true;

                    RsTypeKind dty = parse_type_full(p, &dsid, NULL, NULL, NULL);

                    s_in_fn_bound_sig = saved_sig;

                    if (dfn_argc < 8) {

                        dfn_args[dfn_argc] = dty;

                        dfn_sids[dfn_argc] = dsid;

                        dfn_argc++;

                    }

                    if (!match(p, RS_TOK_COMMA)) break;

                }

                expect(p, RS_TOK_RPAREN);

            } else {

                int pdepth = 1;

                while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                    else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                    advance(p);

                }

            }

            if (match(p, RS_TOK_ARROW)) {

                if (is_fn_trait) {

                    bool saved_sig = s_in_fn_bound_sig;

                    s_in_fn_bound_sig = true;

                    dfn_ret = parse_type_full(p, &dfn_ret_sid, NULL, NULL, NULL);

                    s_in_fn_bound_sig = saved_sig;

                } else {

                    (void)parse_type_full(p, NULL, NULL, NULL, NULL);

                }

            }

        } else if (cur(p)->kind == RS_TOK_LT) {

            advance(p);

            int adepth = 1;

            while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) { adepth++; advance(p); continue; }

                if (cur(p)->kind == RS_TOK_GT) { adepth--; advance(p); continue; }

                if (cur(p)->kind == RS_TOK_SHR) {

                    if (adepth >= 2) { adepth -= 2; advance(p); continue; }

                    p->lex.cur.kind = RS_TOK_GT;

                    p->lex.cur.text_len = 1;

                    adepth = 0;

                    continue;

                }

                if (adepth == 1 && cur(p)->kind == RS_TOK_ID) {

                    RsTok an = *cur(p);

                    advance(p);

                    if (match(p, RS_TOK_EQ) && dassoc_count < 4) {

                        size_t ai = dassoc_count++;

                        dassoc_names[ai] = an.text;

                        dassoc_lens[ai] = an.text_len;

                        dassoc_types[ai] = parse_type_full_ex(

                            p, &dassoc_sids[ai], &dassoc_etypes[ai],

                            &dassoc_esids[ai], &dassoc_alens[ai],

                            &dassoc_ainners[ai]);

                    }

                    continue;

                }

                advance(p);

            }

        }

        while (match(p, RS_TOK_PLUS)) {

            if (match(p, RS_TOK_LABEL)) continue;

            if (cur(p)->kind == RS_TOK_ID) {

                advance(p);

                while (match(p, RS_TOK_COLONCOLON)) (void)expect(p, RS_TOK_ID);

            }

        }

        if (out_struct_id) {

            size_t mlen = 0;

            const char *mname = NULL;

            RsMgResolved dres;

            char derr[192];

            derr[0] = '\0';

            int drc = mg_lookup_path(s_parse_module_id, dpath.segs, dpath.lens,

                                     dpath.count, &dres, derr, sizeof(derr));

            const char *dlast = dpath.segs[dpath.count - 1];

            size_t dlast_len = dpath.lens[dpath.count - 1];

            if (drc > 0 && dres.kind == RS_MG_ITEM_TRAIT) {

                mname = dres.mangled;

                mlen = dres.mlen;

            } else if (is_builtin_trait_name(dlast, dlast_len)) {

                mname = dlast;

                mlen = dlast_len;

            } else {

                mname = mg_mangle_decl(p->mod, s_parse_module_id,

                                       dlast, dlast_len, &mlen);

            }

            *out_struct_id = rs_intern_dyn_assoc(

                p->mod, mname, mlen, false,

                has_dfn_sig, dfn_args, dfn_sids, dfn_argc, dfn_ret, dfn_ret_sid,

                dassoc_names, dassoc_lens, dassoc_types, dassoc_sids,

                dassoc_etypes, dassoc_esids, dassoc_alens, dassoc_ainners,

                dassoc_count);

        }

        return RS_TY_DYN;

    }

    if (cur(p)->kind == RS_TOK_IMPL) {

        advance(p);

        bool is_iter = false;

        RsTok trait_tok = {0};

        MgPath impl_dpath;

        memset(&impl_dpath, 0, sizeof(impl_dpath));

        if (cur(p)->kind == RS_TOK_ID) {

            /* Recognize Iterator or a qualified path ending in Iterator. */

            while (cur(p)->kind == RS_TOK_ID) {

                trait_tok = *cur(p);

                if (impl_dpath.count < RS_MG_MAX_PATH) {

                    impl_dpath.segs[impl_dpath.count] = cur(p)->text;

                    impl_dpath.lens[impl_dpath.count] = cur(p)->text_len;

                    impl_dpath.count++;

                }

                is_iter = (cur(p)->text_len == 8 &&

                           memcmp(cur(p)->text, "Iterator", 8) == 0);

                advance(p);

                if (!match(p, RS_TOK_COLONCOLON)) break;

            }

        }

        RsTypeKind item_ty = RS_TY_I64;

        int item_sid = -1;

        if (!is_iter) {

            if (match(p, RS_TOK_LPAREN)) {

                int pdepth = 1;

                while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                    else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                    advance(p);

                }

            }

            if (match(p, RS_TOK_ARROW))

                (void)parse_type_full(p, NULL, NULL, NULL, NULL);

        }

        if (is_iter && match(p, RS_TOK_LT)) {

            while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&

           cur(p)->kind != RS_TOK_GE && cur(p)->kind != RS_TOK_SHREQ &&

                   cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

                    memcmp(cur(p)->text, "Item", 4) == 0) {

                    advance(p);

                    if (match(p, RS_TOK_EQ)) {

                        item_ty = parse_type_full(p, &item_sid, NULL, NULL, NULL);

                    }

                    continue;

                }

                if (cur(p)->kind == RS_TOK_LT) {

                    int depth = 1;

                    advance(p);

                    while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) depth++;

                        else if (cur(p)->kind == RS_TOK_GT) depth--;

                        else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;

                        advance(p);

                    }

                    continue;

                }

                advance(p);

            }

            if (cur(p)->kind == RS_TOK_SHR) {

                p->lex.cur.kind = RS_TOK_GT;

                p->lex.cur.text_len = 1;

            } else {

                expect(p, RS_TOK_GT);

            }

        }

        while (cur(p)->kind != RS_TOK_EOF &&

               cur(p)->kind != RS_TOK_LBRACE &&

               cur(p)->kind != RS_TOK_SEMI &&

               cur(p)->kind != RS_TOK_COMMA &&

               cur(p)->kind != RS_TOK_RPAREN &&

               cur(p)->kind != RS_TOK_GT &&

               cur(p)->kind != RS_TOK_SHR &&

               cur(p)->kind != RS_TOK_EQ) {

            if (cur(p)->kind == RS_TOK_LT) {

                int depth = 1;

                advance(p);

                while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) depth++;

                    else if (cur(p)->kind == RS_TOK_GT) depth--;

                    else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;

                    advance(p);

                }

                continue;

            }

            if (cur(p)->kind == RS_TOK_ID &&

                cur(p)->text_len == 5 && memcmp(cur(p)->text, "where", 5) == 0)

                break;

            advance(p);

        }

        if (is_iter) {

            if (item_ty == RS_TY_INFER) {

                item_ty = RS_TY_I64;

                item_sid = -1;

            }

            if (item_ty == RS_TY_TUPLE && item_sid >= 0 &&

                (size_t)item_sid < p->mod->tuple_count) {

                const RsTupleDef *td = &p->mod->tuples[item_sid];

                RsTypeKind tt[RS_MAX_TUPLE];

                int ts[RS_MAX_TUPLE];

                size_t cnt = td->count < RS_MAX_TUPLE ? td->count : RS_MAX_TUPLE;

                for (size_t i = 0; i < cnt; i++) {

                    tt[i] = td->types[i];

                    ts[i] = td->struct_ids[i];

                    if (tt[i] == RS_TY_INFER) {

                        tt[i] = RS_TY_I64;

                        ts[i] = -1;

                    }

                }

                item_sid = rs_intern_tuple(p->mod, tt, ts, cnt);

            }

            int abs = rs_intern_abstract_iter(p->mod, item_ty, item_sid);

            if (out_struct_id) *out_struct_id = abs;

            return RS_TY_STRUCT;

        }

        bool is_fn_trait =

            (trait_tok.text_len == 2 && memcmp(trait_tok.text, "Fn", 2) == 0) ||

            (trait_tok.text_len == 5 && memcmp(trait_tok.text, "FnMut", 5) == 0) ||

            (trait_tok.text_len == 6 && memcmp(trait_tok.text, "FnOnce", 6) == 0);

        if (!is_fn_trait && trait_tok.text_len > 0 && impl_dpath.count > 0) {

            const char *mname = NULL;

            size_t mlen = 0;

            RsMgResolved dres;

            char derr[192];

            derr[0] = '\0';

            int drc = mg_lookup_path(s_parse_module_id, impl_dpath.segs,

                                     impl_dpath.lens, impl_dpath.count,

                                     &dres, derr, sizeof(derr));

            if (drc > 0 && dres.kind == RS_MG_ITEM_TRAIT) {

                mname = dres.mangled;

                mlen = dres.mlen;

            } else {

                mname = mg_mangle_decl(p->mod, s_parse_module_id,

                                       trait_tok.text, trait_tok.text_len,

                                       &mlen);

            }

            if (out_struct_id)

                *out_struct_id = rs_intern_dyn_ex(p->mod, mname, mlen, false,

                                                  false, NULL, NULL, 0,

                                                  RS_TY_VOID, -1);

            return RS_TY_DYN;

        }

        return RS_TY_I64;

    }

    if (cur(p)->kind == RS_TOK_LPAREN) {

        advance(p);

        if (match(p, RS_TOK_RPAREN)) return RS_TY_VOID;

        RsTypeKind types[RS_MAX_TUPLE];

        int sids[RS_MAX_TUPLE];

        RsTypeKind etypes[RS_MAX_TUPLE];

        int esids[RS_MAX_TUPLE];

        size_t alens[RS_MAX_TUPLE];

        size_t ainners[RS_MAX_TUPLE];

        size_t count = 0;

        for (;;) {

            if (count >= RS_MAX_TUPLE) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "too many tuple elements (max %d)",

                                       RS_MAX_TUPLE);

            }

            sids[count] = -1;

            etypes[count] = RS_TY_INFER;

            esids[count] = -1;

            alens[count] = 0;

            ainners[count] = 0;

            types[count] = parse_type_full_ex(p, &sids[count], &etypes[count],

                                              &esids[count], &alens[count],

                                              &ainners[count]);

            count++;

            while (cur(p)->kind == RS_TOK_PLUS) {

                advance(p);

                if (cur(p)->kind == RS_TOK_LABEL) advance(p);

                else (void)parse_type_full(p, NULL, NULL, NULL, NULL);

            }

            if (!match(p, RS_TOK_COMMA)) break;

            if (cur(p)->kind == RS_TOK_RPAREN) break;

        }

        expect(p, RS_TOK_RPAREN);

        if (count == 1) {

            if (out_struct_id) *out_struct_id = sids[0];

            if (out_elem_type) *out_elem_type = etypes[0];

            if (out_elem_sid) *out_elem_sid = esids[0];

            if (out_arr_len) *out_arr_len = alens[0];

            if (out_arr_inner_len) *out_arr_inner_len = ainners[0];

            return types[0];

        }

        if (out_struct_id) *out_struct_id = rs_intern_tuple_ex(

            p->mod, types, sids, etypes, esids, alens, ainners, count);

        return RS_TY_TUPLE;

    }

    if (match(p, RS_TOK_AMP)) {

        (void)match(p, RS_TOK_LABEL);

        bool is_mut_slice = match(p, RS_TOK_MUT);

        bool bare_fn_trait = false;

        if (cur(p)->kind == RS_TOK_ID &&

            ((cur(p)->text_len == 2 && memcmp(cur(p)->text, "Fn", 2) == 0) ||

             (cur(p)->text_len == 5 && memcmp(cur(p)->text, "FnMut", 5) == 0) ||

             (cur(p)->text_len == 6 && memcmp(cur(p)->text, "FnOnce", 6) == 0))) {

            RsLexer lx2 = p->lex;

            rs_lex_next(&lx2);

            bare_fn_trait = lx2.cur.kind == RS_TOK_LPAREN;

        }

        if ((cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

             memcmp(cur(p)->text, "dyn", 3) == 0) || bare_fn_trait) {

            if (!bare_fn_trait) advance(p);

            RsTok tname = bare_fn_trait ? *cur(p) : expect(p, RS_TOK_ID);

            if (bare_fn_trait) advance(p);

            MgPath dpath;

            memset(&dpath, 0, sizeof(dpath));

            dpath.segs[0] = tname.text;

            dpath.lens[0] = tname.text_len;

            dpath.count = 1;

            while (match(p, RS_TOK_COLONCOLON)) {

                RsTok seg = expect(p, RS_TOK_ID);

                if (dpath.count < RS_MG_MAX_PATH) {

                    dpath.segs[dpath.count] = seg.text;

                    dpath.lens[dpath.count] = seg.text_len;

                    dpath.count++;

                }

            }

            bool is_fn_trait =

                (tname.text_len == 2 && memcmp(tname.text, "Fn", 2) == 0) ||

                (tname.text_len == 5 && memcmp(tname.text, "FnMut", 5) == 0) ||

                (tname.text_len == 6 && memcmp(tname.text, "FnOnce", 6) == 0);

            RsTypeKind dfn_args[8];

            int dfn_sids[8];

            size_t dfn_argc = 0;

            RsTypeKind dfn_ret = RS_TY_VOID;

            int dfn_ret_sid = -1;

            bool has_dfn_sig = false;

            if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) { if (adepth >= 2) adepth -= 2; else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; } }

                    advance(p);

                }

            }

            if (match(p, RS_TOK_LPAREN)) {

                if (is_fn_trait) {

                    has_dfn_sig = true;

                    while (cur(p)->kind != RS_TOK_RPAREN &&

                           cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LABEL) {

                            advance(p);

                            if (!match(p, RS_TOK_COMMA)) break;

                            continue;

                        }

                        int dsid = -1;

                        bool saved_sig = s_in_fn_bound_sig;

                        s_in_fn_bound_sig = true;

                        RsTypeKind dty = parse_type_full(p, &dsid, NULL, NULL, NULL);

                        s_in_fn_bound_sig = saved_sig;

                        if (dfn_argc < 8) {

                            dfn_args[dfn_argc] = dty;

                            dfn_sids[dfn_argc] = dsid;

                            dfn_argc++;

                        }

                        if (!match(p, RS_TOK_COMMA)) break;

                    }

                    expect(p, RS_TOK_RPAREN);

                } else {

                    int pdepth = 1;

                    while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                        else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                        advance(p);

                    }

                }

                if (match(p, RS_TOK_ARROW)) {

                    if (is_fn_trait) {

                        bool saved_sig = s_in_fn_bound_sig;

                        s_in_fn_bound_sig = true;

                        dfn_ret = parse_type_full(p, &dfn_ret_sid, NULL, NULL, NULL);

                        s_in_fn_bound_sig = saved_sig;

                    } else {

                        (void)parse_type_full(p, NULL, NULL, NULL, NULL);

                    }

                }

            }

            while (match(p, RS_TOK_PLUS)) {

                if (match(p, RS_TOK_LABEL)) continue;

                if (cur(p)->kind == RS_TOK_ID) {

                    advance(p);

                    while (match(p, RS_TOK_COLONCOLON)) {

                        if (cur(p)->kind == RS_TOK_ID) advance(p);

                    }

                }

            }

            if (out_struct_id) {

                size_t mlen = 0;

                const char *mname = NULL;

                RsMgResolved dres;

                char derr[192];

                derr[0] = '\0';

                int drc = mg_lookup_path(s_parse_module_id, dpath.segs, dpath.lens,

                                         dpath.count, &dres, derr, sizeof(derr));

                const char *dlast = dpath.segs[dpath.count - 1];

                size_t dlast_len = dpath.lens[dpath.count - 1];

                if (drc > 0 && dres.kind == RS_MG_ITEM_TRAIT) {

                    mname = dres.mangled;

                    mlen = dres.mlen;

                } else if (is_builtin_trait_name(dlast, dlast_len)) {

                    mname = dlast;

                    mlen = dlast_len;

                } else {

                    mname = mg_mangle_decl(p->mod, s_parse_module_id,

                                           dlast, dlast_len, &mlen);

                }

                *out_struct_id = rs_intern_dyn_ex(p->mod, mname, mlen,

                                                  is_mut_slice, has_dfn_sig,

                                                  dfn_args, dfn_sids, dfn_argc,

                                                  dfn_ret, dfn_ret_sid);

            }

            return RS_TY_DYN;

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

            memcmp(cur(p)->text, "str", 3) == 0) {

            advance(p);

            if (out_elem_type) *out_elem_type = RS_TY_U8;

            if (out_elem_sid) *out_elem_sid = -1;

            if (out_struct_id) *out_struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, is_mut_slice);

            return RS_TY_SLICE;

        }

        if (match(p, RS_TOK_LBRACKET)) {

            int esid = -1;

            RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);

            if (match(p, RS_TOK_SEMI)) {

                /* `&[T; N]` is a reference to an array, not a slice. */

                size_t alen = 0;

                if (!parse_array_len_value(p, &alen)) {

                    int adepth = 0;

                    while (cur(p)->kind != RS_TOK_EOF) {

                        if (adepth == 0 && cur(p)->kind == RS_TOK_RBRACKET) break;

                        if (cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_LBRACKET)

                            adepth++;

                        else if ((cur(p)->kind == RS_TOK_RPAREN ||

                                  cur(p)->kind == RS_TOK_RBRACKET) && adepth > 0)

                            adepth--;

                        advance(p);

                    }

                }

                expect(p, RS_TOK_RBRACKET);

                if (out_elem_type) *out_elem_type = RS_TY_ARRAY;

                if (out_elem_sid) *out_elem_sid = esid;

                if (out_arr_len) *out_arr_len = alen;

                if (out_struct_id)

                    *out_struct_id = rs_intern_ptr_array(p->mod, ety, esid, alen,

                                                         is_mut_slice);

                return RS_TY_PTR;

            }

            expect(p, RS_TOK_RBRACKET);

            if (out_elem_type) *out_elem_type = ety;

            if (out_elem_sid) *out_elem_sid = esid;

            int sl_id = rs_intern_slice(p->mod, ety, esid, is_mut_slice);

            if (out_struct_id) *out_struct_id = sl_id;

            return RS_TY_SLICE;

        }

        int isid = -1, iesid = -1;

        RsTypeKind iety = RS_TY_INFER;

        size_t ialen = 0;

        RsTypeKind ity = parse_type_full(p, &isid, &iety, &iesid, &ialen);

        if (ity == RS_TY_DYN) {

            if (out_struct_id) *out_struct_id = isid;

            return RS_TY_DYN;

        }

        if (out_elem_type) *out_elem_type = iety;

        if (out_elem_sid) *out_elem_sid = iesid;

        if (out_arr_len) *out_arr_len = ialen;

        if (ity == RS_TY_SLICE) {

            int sl_id = isid;

            if (iety != RS_TY_INFER) {

                sl_id = rs_intern_slice(p->mod, iety, iesid, is_mut_slice);

            } else if (isid >= 0 && (size_t)isid < p->mod->slice_count) {

                const RsSliceDef *sl = &p->mod->slices[isid];

                sl_id = rs_intern_slice(p->mod, sl->elem_type, sl->elem_struct_id, is_mut_slice);

            }

            if (out_struct_id) *out_struct_id = sl_id;

            return RS_TY_SLICE;

        }

        int pid = rs_intern_ptr(p->mod, ity, isid, is_mut_slice);

        if (out_struct_id) *out_struct_id = pid;

        return RS_TY_PTR;

    }

    if (match(p, RS_TOK_STAR)) {

        bool is_mut_ptr = false;

        if (match(p, RS_TOK_MUT)) {

            is_mut_ptr = true;

        } else if (cur(p)->kind == RS_TOK_CONST) {

            advance(p);

        } else {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "expected 'const' or 'mut' after '*' in raw pointer type");

        }

        int esid = -1;

        RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);

        if (out_elem_type) *out_elem_type = ety;

        if (out_elem_sid) *out_elem_sid = esid;

        if (out_struct_id) *out_struct_id = rs_intern_raw_ptr(p->mod, ety, esid, is_mut_ptr);

        return RS_TY_PTR;

    }

    if (match(p, RS_TOK_LBRACKET)) {

        int esid = -1;

        RsTypeKind inner_elem = RS_TY_INFER;

        int inner_esid = -1;

        size_t inner_arr_len = 0, inner_inner_len = 0;

        RsTypeKind ety = parse_type_full_ex(p, &esid, &inner_elem, &inner_esid,

                                            &inner_arr_len, &inner_inner_len);

        if (match(p, RS_TOK_RBRACKET)) {

            if (out_elem_type) *out_elem_type = ety;

            if (out_elem_sid) *out_elem_sid = esid;

            if (out_struct_id) *out_struct_id = rs_intern_slice(p->mod, ety, esid, false);

            return RS_TY_SLICE;

        }

        expect(p, RS_TOK_SEMI);

        size_t alen = 0;

        if (!parse_array_len_value(p, &alen)) {

            int adepth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                if (adepth == 0 && cur(p)->kind == RS_TOK_RBRACKET) break;

                if (cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_LBRACKET)

                    adepth++;

                else if ((cur(p)->kind == RS_TOK_RPAREN ||

                          cur(p)->kind == RS_TOK_RBRACKET) && adepth > 0)

                    adepth--;

                advance(p);

            }

        }

        expect(p, RS_TOK_RBRACKET);

        if (ety == RS_TY_ARRAY) {

            if (out_elem_type) *out_elem_type = inner_elem;

            if (out_elem_sid) *out_elem_sid = inner_esid;

            if (out_arr_len) *out_arr_len = alen * inner_arr_len;

            if (out_arr_inner_len) *out_arr_inner_len = inner_arr_len;

        } else {

            if (out_elem_type) *out_elem_type = ety;

            if (out_elem_sid) *out_elem_sid = esid;

            if (out_arr_len) *out_arr_len = alen;

            if (out_arr_inner_len) *out_arr_inner_len = 0;

        }

        return RS_TY_ARRAY;

    }

    RsTok id = expect(p, RS_TOK_ID);

    if (id.text_len == 1 && id.text[0] == '_') {

        if (out_struct_id) *out_struct_id = -1;

        return RS_TY_INFER;

    }

    if (s_active_fn_tps && s_active_fn_tp_count > 0) {

        for (size_t i = 0; i < s_active_fn_tp_count; i++) {

            if (s_active_fn_tps[i].is_const &&

                s_active_fn_tps[i].len == id.text_len &&

                memcmp(s_active_fn_tps[i].name, id.text, id.text_len) == 0) {

                if (out_struct_id) *out_struct_id = -1;

                return RS_TY_USIZE;

            }

            if (!s_active_fn_tps[i].is_const &&

                s_active_fn_tps[i].len == id.text_len &&

                memcmp(s_active_fn_tps[i].name, id.text, id.text_len) == 0) {

                if (match(p, RS_TOK_COLONCOLON)) {

                    const char *an = NULL;

                    size_t anl = 0;

                    if (cur(p)->kind == RS_TOK_ID) {

                        an = cur(p)->text;

                        anl = cur(p)->text_len;

                        advance(p);

                        while (match(p, RS_TOK_COLONCOLON)) {

                            if (cur(p)->kind != RS_TOK_ID) break;

                            an = cur(p)->text;

                            anl = cur(p)->text_len;

                            advance(p);

                        }

                    }

                    skip_angle_args_if_any(p);

                    if (out_struct_id) {

                        *out_struct_id = (an && anl > 0)

                            ? register_assoc_placeholder(i, an, anl) : -1;

                    }

                    return RS_TY_INFER;

                }

                if (out_struct_id) *out_struct_id = rs_type_param_sid(i);

                return RS_TY_INFER;

            }

        }

    }

    if (s_active_tps && s_active_tp_count > 0) {

        for (size_t i = 0; i < s_active_tp_count; i++) {

            if (s_active_tps[i].is_const &&

                s_active_tps[i].len == id.text_len &&

                memcmp(s_active_tps[i].name, id.text, id.text_len) == 0) {

                if (out_struct_id) *out_struct_id = -1;

                return RS_TY_USIZE;

            }

            if (!s_active_tps[i].is_const &&

                s_active_tps[i].len == id.text_len &&

                memcmp(s_active_tps[i].name, id.text, id.text_len) == 0) {

                if (s_active_subst) {

                    if (match(p, RS_TOK_COLONCOLON)) {

                        RsTok aname = expect(p, RS_TOK_ID);

                        if (s_active_subst_types[i] == RS_TY_ARRAY &&

                            mg_text_eq(aname.text, aname.text_len, "Item")) {

                            if (out_struct_id) *out_struct_id = s_active_subst_elem_sids[i];

                            return s_active_subst_elem_types[i];

                        }

                        if (s_active_subst_types[i] == RS_TY_DYN &&

                            s_active_subst_sids[i] >= 0 &&

                            (size_t)s_active_subst_sids[i] < p->mod->dyn_count) {

                            const RsDynDef *dd =

                                &p->mod->dyns[s_active_subst_sids[i]];

                            bool dfound = false;

                            RsTypeKind rty = RS_TY_INFER;

                            int rsid = -1;

                            RsTypeKind rety = RS_TY_INFER;

                            int resids = -1;

                            size_t ralen = 0;

                            for (size_t ai = 0; ai < dd->assoc_count; ai++) {

                                if (dd->assoc_lens[ai] == aname.text_len &&

                                    memcmp(dd->assoc_names[ai], aname.text,

                                           aname.text_len) == 0) {

                                    rty = dd->assoc_types[ai];

                                    rsid = dd->assoc_sids[ai];

                                    rety = dd->assoc_elem_types[ai];

                                    resids = dd->assoc_elem_sids[ai];

                                    ralen = dd->assoc_array_lens[ai];

                                    dfound = true;

                                    break;

                                }

                            }

                            if (dfound) {

                                while (match(p, RS_TOK_COLONCOLON)) {

                                    if (cur(p)->kind != RS_TOK_ID) break;

                                    advance(p);

                                }

                                skip_angle_args_if_any(p);

                                if (out_struct_id) *out_struct_id = rsid;

                                if (out_elem_type) *out_elem_type = rety;

                                if (out_elem_sid) *out_elem_sid = resids;

                                if (out_arr_len) *out_arr_len = ralen;

                                return rty;

                            }

                        }

                        const char *selfn = NULL;

                        size_t selfnl = 0;

                        if (s_active_subst_types[i] == RS_TY_STRUCT &&

                            s_active_subst_sids[i] >= 0 &&

                            (size_t)s_active_subst_sids[i] < p->mod->struct_count) {

                            selfn = p->mod->structs[s_active_subst_sids[i]].name;

                            selfnl = p->mod->structs[s_active_subst_sids[i]].name_len;

                        } else if (s_active_subst_types[i] == RS_TY_ENUM &&

                                   s_active_subst_sids[i] >= 0 &&

                                   (size_t)s_active_subst_sids[i] < p->mod->enum_count) {

                            selfn = p->mod->enums[s_active_subst_sids[i]].name;

                            selfnl = p->mod->enums[s_active_subst_sids[i]].name_len;

                        }

                        const RsImplAssocType *assoc =

                            find_impl_assoc_type(selfn, selfnl, aname.text, aname.text_len);

                        if (assoc) {

                            RsTypeKind rty = assoc->type;

                            int rsid = assoc->struct_id;

                            RsTypeKind rety = assoc->elem_type;

                            int resids = assoc->elem_struct_id;

                            size_t ralen = assoc->array_len;

                            while (match(p, RS_TOK_COLONCOLON)) {

                                if (cur(p)->kind != RS_TOK_ID) break;

                                advance(p);

                            }

                            if (cur(p)->kind == RS_TOK_LT) {

                                RsTypeKind aargs[8];

                                int asids[8];

                                size_t aconsts[8] = {0};

                                RsTypeKind aelems[8];

                                int aesids[8];

                                size_t alens[8];

                                size_t ac = parse_type_arg_list(p, aargs, asids,

                                                                aconsts);

                                for (size_t ai = 0; ai < ac && ai < 8; ai++) {

                                    aelems[ai] = s_last_arg_elem_types[ai];

                                    aesids[ai] = s_last_arg_elem_sids[ai];

                                    alens[ai] = s_last_arg_arr_lens[ai];

                                }

                                if (ac > 0) {

                                    subst_generic_type(p->mod, &rty, &rsid,

                                                       &rety, &resids, &ralen,

                                                       aargs, asids, aelems,

                                                       aesids, alens, ac,

                                                       id.span, 0);

                                }

                            } else {

                                skip_angle_args_if_any(p);

                            }

                            if (out_struct_id) *out_struct_id = rsid;

                            if (out_elem_type) *out_elem_type = rety;

                            if (out_elem_sid) *out_elem_sid = resids;

                            if (out_arr_len) *out_arr_len = ralen;

                            return rty;

                        }

                        while (match(p, RS_TOK_COLONCOLON)) {

                            if (cur(p)->kind != RS_TOK_ID) break;

                            advance(p);

                        }

                        skip_angle_args_if_any(p);

                        RS_SHIM(RS_SHIM_PARSER_ASSOC_TYPE_PLACEHOLDER, id.span);

                        if (out_struct_id) *out_struct_id = -1;

                        return RS_TY_I64;

                    }

                    if (out_struct_id) *out_struct_id = s_active_subst_sids[i];

                    if (out_elem_type) *out_elem_type = s_active_subst_elem_types[i];

                    if (out_elem_sid) *out_elem_sid = s_active_subst_elem_sids[i];

                    if (out_arr_len) *out_arr_len = s_active_subst_arr_lens[i];

                    return s_active_subst_types[i];

                }

                if (match(p, RS_TOK_COLONCOLON)) {

                    const char *an = NULL;

                    size_t anl = 0;

                    if (cur(p)->kind == RS_TOK_ID) {

                        an = cur(p)->text;

                        anl = cur(p)->text_len;

                        advance(p);

                        while (match(p, RS_TOK_COLONCOLON)) {

                            if (cur(p)->kind != RS_TOK_ID) break;

                            an = cur(p)->text;

                            anl = cur(p)->text_len;

                            advance(p);

                        }

                    }

                    skip_angle_args_if_any(p);

                    if (out_struct_id) {

                        int asid = (an && anl > 0)

                            ? register_assoc_placeholder(i, an, anl) : -1;

                        *out_struct_id = asid;

                    }

                    return RS_TY_INFER;

                }

                if (out_struct_id) *out_struct_id = rs_type_param_sid(i);

                return RS_TY_INFER;

            }

        }

    }

    bool is_self_type = false;

    if ((s_impl_self_name || s_in_trait_body) &&

        id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {

        if (match(p, RS_TOK_COLONCOLON)) {

            RsTok aname = expect(p, RS_TOK_ID);

            if (s_in_trait_body) {

                if (cur(p)->kind == RS_TOK_LT) {

                    int adepth = 1;

                    advance(p);

                    while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) adepth++;

                        else if (cur(p)->kind == RS_TOK_GT) adepth--;

                        else if (cur(p)->kind == RS_TOK_SHR) { if (adepth >= 2) adepth -= 2; else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; } }

                        advance(p);

                    }

                }

                /* Keep the associated type's identity so dyn dispatch can

                 * substitute it from the trait object's assoc bindings. */

                if (out_struct_id)

                    *out_struct_id = aname.text_len > 0

                        ? register_assoc_placeholder(0, aname.text, aname.text_len)

                        : -1;

                return RS_TY_INFER;

            }

            for (size_t i = s_impl_assoc_count; i-- > 0;) {

                const RsImplAssocType *at = &s_impl_assoc_types[i];

                if (at->self_len == s_impl_self_len &&

                    at->self_name && s_impl_self_name &&

                    memcmp(at->self_name, s_impl_self_name, s_impl_self_len) == 0 &&

                    at->name_len == aname.text_len &&

                    memcmp(at->name, aname.text, aname.text_len) == 0) {

                    RsTypeKind rty = at->type;

                    int rsid = at->struct_id;

                    RsTypeKind rety = at->elem_type;

                    int resids = at->elem_struct_id;

                    size_t ralen = at->array_len;

                    if (s_active_subst)

                        subst_generic_type(p->mod, &rty, &rsid, &rety, &resids,

                                           &ralen, s_active_subst_types,

                                           s_active_subst_sids,

                                           s_active_subst_elem_types,

                                           s_active_subst_elem_sids,

                                           s_active_subst_arr_lens,

                                           s_active_tp_count, id.span, 0);

                    if (out_struct_id) *out_struct_id = rsid;

                    if (out_elem_type) *out_elem_type = rety;

                    if (out_elem_sid) *out_elem_sid = resids;

                    if (out_arr_len) *out_arr_len = ralen;

                    if (cur(p)->kind == RS_TOK_LT) {

                        int adepth = 1;

                        advance(p);

                        while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                            if (cur(p)->kind == RS_TOK_LT) adepth++;

                            else if (cur(p)->kind == RS_TOK_GT) adepth--;

                            else if (cur(p)->kind == RS_TOK_SHR) { if (adepth >= 2) adepth -= 2; else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; } }

                            advance(p);

                        }

                    }

                    return rty;

                }

            }

            if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (adepth >= 2) adepth -= 2;

                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                    }

                    advance(p);

                }

            }

            if (out_struct_id) *out_struct_id = -1;

            return RS_TY_INFER;

        }

        if (s_in_trait_body) return RS_TY_INFER;

        is_self_type = true;

    }

    MgPath path;

    memset(&path, 0, sizeof(path));

    path.segs[0] = id.text;

    path.lens[0] = id.text_len;

    path.count = 1;

    if (!is_self_type) {

        while (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            if (cur(p)->kind != RS_TOK_ID)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected type name after '::'");

            if (path.count >= RS_MG_MAX_PATH)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "type path is too long (max %d segments)",

                                       RS_MG_MAX_PATH);

            path.segs[path.count] = cur(p)->text;

            path.lens[path.count] = cur(p)->text_len;

            path.count++;

            advance(p);

        }

    }

    if (path.count >= 1) {

        for (size_t li = p->mod->local_import_count; li > 0; li--) {

            const RsLocalImport *imp = &p->mod->local_imports[li - 1];

            if (imp->path_count == 0 || imp->module != s_parse_module_id ||

                !parse_import_scope_visible(imp->scope) ||

                imp->alias_len != path.lens[0] ||

                memcmp(imp->alias, path.segs[0], path.lens[0]) != 0)

                continue;

            MgPath expanded;

            memset(&expanded, 0, sizeof(expanded));

            for (size_t si = 0; si < imp->path_count && expanded.count < RS_MG_MAX_PATH; si++) {

                expanded.segs[expanded.count] = imp->path_segs[si];

                expanded.lens[expanded.count] = imp->path_lens[si];

                expanded.count++;

            }

            for (size_t si = 1; si < path.count && expanded.count < RS_MG_MAX_PATH; si++) {

                expanded.segs[expanded.count] = path.segs[si];

                expanded.lens[expanded.count] = path.lens[si];

                expanded.count++;

            }

            path = expanded;

            break;

        }

    }

    char raw_path[256];

    rs_join_path(raw_path, sizeof(raw_path), path.segs, path.lens, path.count);

    if (path.count >= 1) {

        const char *sseg = path.segs[path.count - 1];

        size_t slen = path.lens[path.count - 1];

        int sbytes = core_simd_type_bytes(sseg, slen);

        if (sbytes > 0) {

            RS_SHIM(RS_SHIM_PARSER_CORE_SIMD_TYPES, id.span);

            int sid = intern_core_simd_type(p->mod, sseg, slen, sbytes);

            if (out_struct_id) *out_struct_id = sid;

            return RS_TY_STRUCT;

        }

    }

    if (cur(p)->kind == RS_TOK_LT) {

        const char *wseg = path.segs[path.count - 1];

        size_t wlen = path.lens[path.count - 1];

        bool transparent =

            (wlen == 3 && memcmp(wseg, "Rev", 3) == 0) ||

            (wlen == 8 && memcmp(wseg, "Wrapping", 8) == 0) ||

            (wlen == 10 && memcmp(wseg, "Saturating", 10) == 0) ||

            (wlen == 16 && memcmp(wseg, "AssertUnwindSafe", 16) == 0) ||

            (wlen == 7 && memcmp(wseg, "Reverse", 7) == 0);

        if (transparent) {

            RsTypeKind args[8];

            int arg_sids[8];

            size_t const_args[8] = {0};

            size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

            if (ac >= 1) {

                if (out_struct_id) *out_struct_id = arg_sids[0];

                return args[0];

            }

            if (out_struct_id) *out_struct_id = -1;

            return RS_TY_INFER;

        }

    }

    bool iter_unqualified = false;

    if (path.count == 1 && cur(p)->kind == RS_TOK_LT) {

        const char *un = path.segs[0];

        size_t unl = path.lens[0];

        bool looks_iter =

            (unl == 9 && memcmp(un, "Enumerate", 9) == 0) ||

            (unl == 4 && memcmp(un, "Iter", 4) == 0) ||

            (unl == 7 && memcmp(un, "IterMut", 7) == 0) ||

            (unl == 8 && memcmp(un, "IntoIter", 8) == 0) ||

            (unl == 5 && memcmp(un, "Drain", 5) == 0);

        if (looks_iter) {

            RsMgResolved ir;

            char ierr[64];

            ierr[0] = '\0';

            int irc = mg_lookup_path(s_parse_module_id, path.segs, path.lens,

                                     path.count, &ir, ierr, sizeof(ierr));

            if (irc <= 0 || ir.kind == RS_MG_ITEM_BUILTIN)

                iter_unqualified = true;

        }

    }

    bool iter_alias_prefix = iter_unqualified ||

        (path.count >= 2 &&

         (mg_text_eq(path.segs[0], path.lens[0], "core") ||

          mg_text_eq(path.segs[0], path.lens[0], "std") ||

          mg_text_eq(path.segs[0], path.lens[0], "alloc") ||

          mg_text_eq(path.segs[0], path.lens[0], "slice") ||

          mg_text_eq(path.segs[0], path.lens[0], "vec") ||

          mg_text_eq(path.segs[0], path.lens[0], "iter")));

    if (iter_alias_prefix && cur(p)->kind == RS_TOK_LT) {

        const char *iseg = path.segs[path.count - 1];

        size_t ilen = path.lens[path.count - 1];

        bool is_enumerate = ilen == 9 && memcmp(iseg, "Enumerate", 9) == 0;

        bool is_slice_iter =

            (ilen == 4 && memcmp(iseg, "Iter", 4) == 0) ||

            (ilen == 7 && memcmp(iseg, "IterMut", 7) == 0) ||

            (ilen == 8 && memcmp(iseg, "IntoIter", 8) == 0) ||

            (ilen == 5 && memcmp(iseg, "Drain", 5) == 0);

        if (is_enumerate || is_slice_iter) {

            RsTypeKind args[8];

            int arg_sids[8];

            size_t const_args[8] = {0};

            size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

            if (is_enumerate && ac >= 1 && args[0] == RS_TY_SLICE &&

                arg_sids[0] >= 0 &&

                (size_t)arg_sids[0] < p->mod->slice_count) {

                const RsSliceDef *sl = &p->mod->slices[arg_sids[0]];

                RS_SHIM(RS_SHIM_PARSER_CORE_ITERATOR_TYPES, id.span);

                int sid = rs_intern_enumerate_iter(p->mod, sl->elem_type,

                                                   sl->elem_struct_id,

                                                   sl->is_mut, sl->is_mut);

                if (out_struct_id) *out_struct_id = sid;

                return RS_TY_STRUCT;

            }

            if (is_slice_iter && ac >= 1) {

                RS_SHIM(RS_SHIM_PARSER_CORE_ITERATOR_TYPES, id.span);

                bool is_mut = ilen == 7 && memcmp(iseg, "IterMut", 7) == 0;

                int it_id = rs_intern_slice_iter(p->mod, args[0], arg_sids[0],

                                                 is_mut);

                int it_sid = (it_id >= 0 && (size_t)it_id < p->mod->iter_count)

                                 ? p->mod->iters[it_id].struct_id : -1;

                if (out_struct_id) *out_struct_id = it_sid;

                if (out_elem_type) *out_elem_type = args[0];

                if (out_elem_sid) *out_elem_sid = arg_sids[0];

                return RS_TY_STRUCT;

            }

            if (out_struct_id) *out_struct_id = -1;

            return RS_TY_INFER;

        }

    }

    if (path.count >= 2 &&

        path.lens[path.count - 1] == 5 &&

        memcmp(path.segs[path.count - 1], "Error", 5) == 0) {

        bool has_fmt = false;

        for (size_t pi = 0; pi + 1 < path.count; pi++)

            if (path.lens[pi] == 3 && memcmp(path.segs[pi], "fmt", 3) == 0)

                has_fmt = true;

        if (has_fmt) {

            int pid = rs_intern_ptr(p->mod, RS_TY_U8, -1, true);

            if (out_struct_id) *out_struct_id = pid;

            return RS_TY_PTR;

        }

    }

    if (path.count >= 2 &&

        (mg_text_eq(path.segs[0], path.lens[0], "core") ||

         mg_text_eq(path.segs[0], path.lens[0], "std") ||

         (mg_text_eq(path.segs[0], path.lens[0], "alloc") &&

          !(g_cf.cli_flags & CLI_VERILOG)))) {

        const char *last = path.segs[path.count - 1];

        size_t last_len = path.lens[path.count - 1];

        RsTypeKind prim = rs_parse_type_name(last, last_len);

        if (prim != RS_TY_INFER) {

            if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (adepth >= 2) adepth -= 2;

                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                    }

                    advance(p);

                }

            }

            if (out_struct_id) *out_struct_id = -1;

            return prim;

        }

        if (((last_len == 12 && memcmp(last, "ManuallyDrop", 12) == 0) ||

             (last_len == 11 && memcmp(last, "MaybeUninit", 11) == 0)) &&

            cur(p)->kind == RS_TOK_LT) {

            RsTypeKind args[8];

            int arg_sids[8];

            size_t const_args[8] = {0};

            size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

            if (ac >= 1) {

                if (out_struct_id) *out_struct_id = arg_sids[0];

                return args[0];

            }

            if (out_struct_id) *out_struct_id = -1;

            return RS_TY_INFER;

        }

        if (last_len == 5 && memcmp(last, "Error", 5) == 0) {

            bool has_fmt = false;

            for (size_t pi = 0; pi + 1 < path.count; pi++)

                if (path.lens[pi] == 3 && memcmp(path.segs[pi], "fmt", 3) == 0)

                    has_fmt = true;

            if (has_fmt) {

                int pid = rs_intern_ptr(p->mod, RS_TY_U8, -1, true);

                if (out_struct_id) *out_struct_id = pid;

                return RS_TY_PTR;

            }

        }

        int bsid = rs_find_struct(p->mod, last, last_len);

        if (bsid >= 0) {

            if (p->mod->structs[bsid].type_param_count > 0) {

                RsTypeKind args[8];

                int arg_sids[8];

                size_t const_args[8] = {0};

                size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

                bsid = instantiate_generic_struct(p->mod, bsid, args, arg_sids,

                                                  const_args, ac, id.span);

            } else if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (adepth >= 2) adepth -= 2;

                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                    }

                    advance(p);

                }

            }

            if (out_struct_id) *out_struct_id = bsid;

            return RS_TY_STRUCT;

        }

        int beid = rs_find_enum(p->mod, last, last_len);

        if (beid >= 0) {

            if (last_len == 6 && memcmp(last, "Result", 6) == 0 &&

                cur(p)->kind != RS_TOK_LT) {

                if (parse_type_path_is_std_fmt_result(&path) &&

                    p->mod->enums[beid].type_param_count > 0) {

                    beid = instantiate_std_fmt_result(p->mod, beid, p, id.span);

                    if (out_struct_id) *out_struct_id = beid;

                    return RS_TY_ENUM;

                }

                if (out_struct_id) *out_struct_id = -1;

                return RS_TY_INFER;

            }

            if (parse_type_path_is_std_io_result(&path) &&

                p->mod->enums[beid].type_param_count > 0) {

                beid = instantiate_std_io_result(p->mod, beid, p, id.span);

            } else if (p->mod->enums[beid].type_param_count > 0) {

                RsTypeKind args[8];

                int arg_sids[8];

                size_t ac = parse_type_arg_list(p, args, arg_sids, NULL);

                beid = instantiate_generic_enum(p->mod, beid, args, arg_sids, ac, id.span);

            } else if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (adepth >= 2) adepth -= 2;

                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                    }

                    advance(p);

                }

            }

            if (out_struct_id) *out_struct_id = beid;

            return RS_TY_ENUM;

        }

        if (cur(p)->kind == RS_TOK_LT) {

            RsTypeKind gargs[8];

            int gsids[8];

            size_t gcargs[8] = {0};

            size_t gac = parse_type_arg_list(p, gargs, gsids, gcargs);

            RS_SHIM(RS_SHIM_PARSER_CORE_PRELUDE_PATHS, id.span);

            int osid = intern_opaque_builtin_struct(p->mod, last, last_len, gac);

            if (gac > 0 && osid >= 0 &&

                p->mod->structs[osid].type_param_count > 0) {

                osid = instantiate_generic_struct(p->mod, osid, gargs, gsids,

                                                  gcargs, gac, id.span);

            }

            if (out_struct_id) *out_struct_id = osid;

            return RS_TY_STRUCT;

        }

        if (out_struct_id) *out_struct_id = -1;

        return RS_TY_INFER;

    }

    const char *resolved_name = NULL;

    size_t resolved_len = 0;

    int resolved_kind = 0; /* RS_MG_ITEM_ALIAS when an alias */

    if (is_self_type) {

        resolved_name = s_impl_self_name;

        resolved_len = s_impl_self_len;

        resolved_kind = RS_MG_ITEM_STRUCT;

    } else {

        RsMgResolved res;

        char err[192];

        err[0] = '\0';

        int rc = mg_lookup_path_ns(s_parse_module_id, path.segs, path.lens,

                                   path.count, 2, &res, err, sizeof(err));

        if (rc == 0) {

            err[0] = '\0';

            rc = mg_lookup_path(s_parse_module_id, path.segs, path.lens,

                                path.count, &res, err, sizeof(err));

        }

        if (rc < 0)

            cf_micro_diag_error_at(id.span.line, id.span.col, "%s",

                                   err[0] ? err : "invalid type path");

        if (rc > 0) {

            if (res.kind == RS_MG_ITEM_STRUCT && path.count == 1 &&

                cur(p)->kind == RS_TOK_LT &&

                ((res.mlen == 3 && memcmp(res.mangled, "Arc", 3) == 0) ||

                 (res.mlen == 2 && memcmp(res.mangled, "Rc", 2) == 0) ||

                 (res.mlen == 5 && memcmp(res.mangled, "Mutex", 5) == 0) ||

                 (res.mlen == 3 && memcmp(res.mangled, "Cow", 3) == 0) ||

                 (res.mlen == 7 && memcmp(res.mangled, "RefCell", 7) == 0))) {

                RsTypeKind _t[8];

                int _s[8];

                size_t _c[8] = {0};

                size_t _ac = parse_type_arg_list(p, _t, _s, _c);

                if (_ac >= 1) {

                    if (out_struct_id) *out_struct_id = _s[0];

                    return _t[0];

                }

                if (out_struct_id) *out_struct_id = -1;

                return RS_TY_INFER;

            }

            if (res.kind == RS_MG_ITEM_ALIAS ||

                res.kind == RS_MG_ITEM_STRUCT ||

                res.kind == RS_MG_ITEM_ENUM) {

                resolved_name = res.mangled;

                resolved_len = res.mlen;

                resolved_kind = res.kind;

            } else if (res.kind == RS_MG_ITEM_BUILTIN) {

                RsTypeKind prim_builtin = rs_parse_type_name(res.mangled, res.mlen);

                if (prim_builtin == RS_TY_INFER)

                    prim_builtin = nonzero_prim_type(res.mangled, res.mlen);

                if (prim_builtin != RS_TY_INFER) {

                    if (out_struct_id) *out_struct_id = -1;

                    return prim_builtin;

                }

                if (res.mlen == 3 && memcmp(res.mangled, "str", 3) == 0) {

                    if (out_struct_id)

                        *out_struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);

                    if (out_elem_type) *out_elem_type = RS_TY_U8;

                    if (out_elem_sid) *out_elem_sid = -1;

                    return RS_TY_SLICE;

                }

                if (((res.mlen == 12 && memcmp(res.mangled, "ManuallyDrop", 12) == 0) ||

                     (res.mlen == 11 && memcmp(res.mangled, "MaybeUninit", 11) == 0)) &&

                    cur(p)->kind == RS_TOK_LT) {

                    RsTypeKind args[8];

                    int arg_sids[8];

                    size_t const_args[8] = {0};

                    size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

                    if (ac >= 1) {

                        if (out_struct_id) *out_struct_id = arg_sids[0];

                        return args[0];

                    }

                    if (out_struct_id) *out_struct_id = -1;

                    return RS_TY_INFER;

                }

                bool known_builtin_path =

                    path.count == 1 ||

                    (res.mlen == 6 && memcmp(res.mangled, "Result", 6) == 0) ||

                    (res.mlen == 6 && memcmp(res.mangled, "Option", 6) == 0) ||

                    (res.mlen == 4 && memcmp(res.mangled, "Poll", 4) == 0) ||

                    (res.mlen == 5 && memcmp(res.mangled, "Bound", 5) == 0) ||

                    (res.mlen == 8 && memcmp(res.mangled, "Ordering", 8) == 0) ||

                    (res.mlen == 8 && memcmp(res.mangled, "SeekFrom", 8) == 0) ||

                    (res.mlen == 3 && memcmp(res.mangled, "Box", 3) == 0) ||

                    (res.mlen == 3 && memcmp(res.mangled, "Vec", 3) == 0) ||

                    (res.mlen == 6 && memcmp(res.mangled, "String", 6) == 0) ||

                    (res.mlen == 3 && memcmp(res.mangled, "Arc", 3) == 0) ||

                    (res.mlen == 4 && memcmp(res.mangled, "Weak", 4) == 0) ||

                    (res.mlen == 2 && memcmp(res.mangled, "Rc", 2) == 0) ||

                    (res.mlen == 5 && memcmp(res.mangled, "Mutex", 5) == 0) ||

                    (res.mlen == 7 && memcmp(res.mangled, "RefCell", 7) == 0) ||

                    (res.mlen == 7 && memcmp(res.mangled, "HashMap", 7) == 0) ||

                    (res.mlen == 8 && memcmp(res.mangled, "BTreeMap", 8) == 0) ||

                    (res.mlen == 8 && memcmp(res.mangled, "VecDeque", 8) == 0) ||

                    (res.mlen == 5 && memcmp(res.mangled, "Waker", 5) == 0) ||

                    (res.mlen == 7 && memcmp(res.mangled, "Context", 7) == 0) ||

                    (res.mlen == 8 && memcmp(res.mangled, "RawWaker", 8) == 0) ||

                    (res.mlen == 15 && memcmp(res.mangled, "RawWakerVTable", 15) == 0);

                int sid = known_builtin_path

                              ? rs_find_struct(p->mod, res.mangled, res.mlen)

                              : -1;

                if (sid >= 0) {

                    if (p->mod->structs[sid].type_param_count > 0) {

                        RsTypeKind args[8];

                        int arg_sids[8];

                        size_t const_args[8] = {0};

                        int ac = parse_type_arg_list(p, args, arg_sids, const_args);

                        sid = instantiate_generic_struct(p->mod, sid, args,

                                                         arg_sids, const_args,

                                                         ac, id.span);

                    } else if (cur(p)->kind == RS_TOK_LT) {

                        RsTypeKind _t[8];

                        int _s[8];

                        size_t _c[8];

                        (void)parse_type_arg_list(p, _t, _s, _c);

                    }

                    if (out_struct_id) *out_struct_id = sid;

                    return RS_TY_STRUCT;

                }

                int eid = known_builtin_path

                              ? rs_find_enum(p->mod, res.mangled, res.mlen)

                              : -1;

                if (eid >= 0) {

                    split_shl_to_lt(p);

                    if (p->mod->enums[eid].name_len == 6 &&

                        memcmp(p->mod->enums[eid].name, "Result", 6) == 0 &&

                        cur(p)->kind != RS_TOK_LT) {

                        if (parse_type_path_is_std_fmt_result(&path) &&

                            p->mod->enums[eid].type_param_count > 0) {

                            eid = instantiate_std_fmt_result(p->mod, eid, p,

                                                             id.span);

                            if (out_struct_id) *out_struct_id = eid;

                            return RS_TY_ENUM;

                        }

                        if (out_struct_id) *out_struct_id = -1;

                        return RS_TY_INFER;

                    }

                    if (parse_type_path_is_std_io_result(&path) &&

                        p->mod->enums[eid].type_param_count > 0) {

                        eid = instantiate_std_io_result(p->mod, eid, p, id.span);

                    } else if (p->mod->enums[eid].type_param_count > 0) {

                        RsTypeKind args[8];

                        int arg_sids[8];

                        int ac = parse_type_arg_list(p, args, arg_sids, NULL);

                        eid = instantiate_generic_enum(p->mod, eid, args,

                                                       arg_sids, ac, id.span);

                    }

                    if (out_struct_id) *out_struct_id = eid;

                    return RS_TY_ENUM;

                }

                if (path.count == 1 && res.mlen > 6 &&

                    memcmp(res.mangled, "Atomic", 6) == 0) {

                    RsTypeKind _at = RS_TY_U8;

                    int _asid = -1;

                    bool _has_at = false;

                    if (cur(p)->kind == RS_TOK_LT) {

                        RsTypeKind _t[8];

                        int _s[8];

                        size_t _c[8] = {0};

                        size_t _ac = parse_type_arg_list(p, _t, _s, _c);

                        if (_ac >= 1) {

                            _at = _t[0];

                            _asid = _s[0];

                            _has_at = true;

                        }

                    }

                    if (out_struct_id) *out_struct_id = -1;

                    RsTypeKind aty = RS_TY_USIZE;

                    if (res.mlen == 10 && memcmp(res.mangled, "AtomicBool", 10) == 0) aty = RS_TY_BOOL;

                    else if (res.mlen == 11 && memcmp(res.mangled, "AtomicUsize", 11) == 0) aty = RS_TY_USIZE;

                    else if (res.mlen == 11 && memcmp(res.mangled, "AtomicIsize", 11) == 0) aty = RS_TY_ISIZE;

                    else if (res.mlen == 8 && memcmp(res.mangled, "AtomicU8", 8) == 0) aty = RS_TY_U8;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicU16", 9) == 0) aty = RS_TY_U16;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicU32", 9) == 0) aty = RS_TY_U32;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicU64", 9) == 0) aty = RS_TY_U64;

                    else if (res.mlen == 8 && memcmp(res.mangled, "AtomicI8", 8) == 0) aty = RS_TY_I8;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicI16", 9) == 0) aty = RS_TY_I16;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicI32", 9) == 0) aty = RS_TY_I32;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicI64", 9) == 0) aty = RS_TY_I64;

                    else if (res.mlen == 9 && memcmp(res.mangled, "AtomicPtr", 9) == 0) aty = RS_TY_PTR;

                    if (aty == RS_TY_PTR && out_struct_id)

                        *out_struct_id = rs_intern_ptr_ex(p->mod,

                                                          _has_at ? _at : RS_TY_U8,

                                                          _has_at ? _asid : -1,

                                                          true, true, true);

                    return aty;

                }

                RsTypeKind gargs[8];

                int gsids[8];

                size_t gcargs[8] = {0};

                size_t gac = 0;

                if (cur(p)->kind == RS_TOK_LT) {

                    gac = parse_type_arg_list(p, gargs, gsids, gcargs);

                    if (path.count == 1 && gac >= 1 &&

                        res.mlen == 3 && memcmp(res.mangled, "Pin", 3) == 0) {

                        if (out_struct_id) *out_struct_id = gsids[0];

                        return gargs[0];

                    }

                    if (path.count == 1 && gac >= 1 &&

                        ((res.mlen == 10 && memcmp(res.mangled, "UnsafeCell", 10) == 0) ||

                         (res.mlen == 4 && memcmp(res.mangled, "Cell", 4) == 0))) {

                        int upid = rs_intern_ptr(p->mod, gargs[0], gsids[0], true);

                        if (out_struct_id) *out_struct_id = upid;

                        return RS_TY_PTR;

                    }

                }

                if (path.count == 1 && gac >= 1 &&

                    res.mlen == 3 && memcmp(res.mangled, "Cow", 3) == 0) {

                    if (out_struct_id) *out_struct_id = gsids[gac - 1];

                    return gargs[gac - 1];

                }

                RS_SHIM(RS_SHIM_PARSER_CORE_PRELUDE_PATHS, id.span);

                int osid = intern_opaque_builtin_struct(p->mod, res.mangled,

                                                        res.mlen, gac);

                if (gac > 0 && osid >= 0 &&

                    p->mod->structs[osid].type_param_count > 0) {

                    osid = instantiate_generic_struct(p->mod, osid, gargs, gsids,

                                                      gcargs, gac, id.span);

                }

                if (out_struct_id) *out_struct_id = osid;

                return RS_TY_STRUCT;

            } else if (res.kind == RS_MG_ITEM_TRAIT) {

                /* Bare trait object type (`&Foo<A=Bar>`, `Box<dyn Trait>`):

                 * capture assoc bindings and intern a dyn type. */

                const char *dassoc_names[4] = {0};

                size_t dassoc_lens[4] = {0};

                RsTypeKind dassoc_types[4] = {RS_TY_INFER, RS_TY_INFER, RS_TY_INFER, RS_TY_INFER};

                int dassoc_sids[4] = {-1, -1, -1, -1};

                RsTypeKind dassoc_etypes[4] = {RS_TY_INFER, RS_TY_INFER, RS_TY_INFER, RS_TY_INFER};

                int dassoc_esids[4] = {-1, -1, -1, -1};

                size_t dassoc_alens[4] = {0};

                size_t dassoc_ainners[4] = {0};

                size_t dassoc_count = 0;

                if (cur(p)->kind == RS_TOK_LT) {

                    advance(p);

                    int adepth = 1;

                    while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) { adepth++; advance(p); continue; }

                        if (cur(p)->kind == RS_TOK_GT) { adepth--; advance(p); continue; }

                        if (cur(p)->kind == RS_TOK_SHR) {

                            if (adepth >= 2) { adepth -= 2; advance(p); continue; }

                            p->lex.cur.kind = RS_TOK_GT;

                            p->lex.cur.text_len = 1;

                            adepth = 0;

                            continue;

                        }

                        if (adepth == 1 && cur(p)->kind == RS_TOK_ID) {

                            RsTok an = *cur(p);

                            advance(p);

                            if (match(p, RS_TOK_EQ) && dassoc_count < 4) {

                                size_t ai = dassoc_count++;

                                dassoc_names[ai] = an.text;

                                dassoc_lens[ai] = an.text_len;

                                dassoc_types[ai] = parse_type_full_ex(

                                    p, &dassoc_sids[ai], &dassoc_etypes[ai],

                                    &dassoc_esids[ai], &dassoc_alens[ai],

                                    &dassoc_ainners[ai]);

                            }

                            continue;

                        }

                        advance(p);

                    }

                }

                while (match(p, RS_TOK_PLUS)) {

                    if (match(p, RS_TOK_LABEL)) continue;

                    if (cur(p)->kind == RS_TOK_ID) {

                        advance(p);

                        while (match(p, RS_TOK_COLONCOLON)) (void)expect(p, RS_TOK_ID);

                        if (cur(p)->kind == RS_TOK_LT) {

                            int d2 = 1;

                            advance(p);

                            while (d2 > 0 && cur(p)->kind != RS_TOK_EOF) {

                                if (cur(p)->kind == RS_TOK_LT) d2++;

                                else if (cur(p)->kind == RS_TOK_GT) d2--;

                                else if (cur(p)->kind == RS_TOK_SHR) {

                                    if (d2 >= 2) d2 -= 2;

                                    else {

                                        p->lex.cur.kind = RS_TOK_GT;

                                        p->lex.cur.text_len = 1;

                                        d2 = 0;

                                        break;

                                    }

                                }

                                advance(p);

                            }

                        }

                    }

                }

                if (out_struct_id)

                    *out_struct_id = rs_intern_dyn_assoc(

                        p->mod, res.mangled, res.mlen, false,

                        false, NULL, NULL, 0, RS_TY_VOID, -1,

                        dassoc_names, dassoc_lens, dassoc_types, dassoc_sids,

                        dassoc_etypes, dassoc_esids, dassoc_alens, dassoc_ainners,

                        dassoc_count);

                return RS_TY_DYN;

            } else if (res.kind == RS_MG_ITEM_TRAIT &&

                       mg_builtin_trait_name(res.mangled, res.mlen)) {

                if (cur(p)->kind == RS_TOK_LT) {

                    int depth = 1;

                    advance(p);

                    while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) depth++;

                        else if (cur(p)->kind == RS_TOK_GT) depth--;

                        else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;

                        advance(p);

                    }

                }

                if (out_struct_id) *out_struct_id = -1;

                return RS_TY_INFER;

            } else {

                if (s_in_fn_bound_sig) {

                    if (out_struct_id) *out_struct_id = -1;

                    return RS_TY_INFER;

                }

                cf_micro_diag_error_at(id.span.line, id.span.col,

                                       "'%s' is not a type", raw_path);

            }

        }

    }

    if (resolved_kind == RS_MG_ITEM_ALIAS) {

        for (size_t ai = 0; ai < s_type_alias_count; ai++) {

            if (s_type_aliases[ai].len == resolved_len &&

                memcmp(s_type_aliases[ai].name, resolved_name,

                       resolved_len) == 0) {

                RsTypeAlias *al = &s_type_aliases[ai];

                RsTypeKind aty = al->type;

                int asid = al->struct_id;

                RsTypeKind aety = al->elem_type;

                int aesid = al->elem_struct_id;

                size_t aalen = al->array_len;

                if (cur(p)->kind == RS_TOK_LT) {

                    RsTypeKind at[8];

                    int as[8];

                    size_t ac[8] = {0};

                    size_t acount = parse_type_arg_list(p, at, as, ac);

                    if (al->tp_count > 0 && acount > 0) {

                        rs_subst_generic_type(p->mod, &aty, &asid,

                                              &aety, &aesid, &aalen,

                                              at, as, al->tp_count, id.span);

                    } else if (aty == RS_TY_INFER) {

                        if (out_struct_id) *out_struct_id = -1;

                        return RS_TY_INFER;

                    }

                } else if (al->tp_count > 0 && al->type == RS_TY_INFER) {

                    if (out_struct_id) *out_struct_id = -1;

                    return RS_TY_INFER;

                }

                if (out_struct_id) *out_struct_id = asid;

                if (out_elem_type) *out_elem_type = aety;

                if (out_elem_sid) *out_elem_sid = aesid;

                if (out_arr_len) *out_arr_len = aalen;

                return aty;

            }

        }

        if (cur(p)->kind == RS_TOK_LT) {

            int adepth = 1;

            advance(p);

            while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) adepth++;

                else if (cur(p)->kind == RS_TOK_GT) adepth--;

                else if (cur(p)->kind == RS_TOK_SHR) {

                    if (adepth >= 2) adepth -= 2;

                    else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                }

                advance(p);

            }

        }

        {

            const char *nm = raw_path;

            size_t nl = strlen(raw_path);

            for (size_t z = 0; z + 2 < nl; z++) {

                if (nm[z] == ':' && nm[z + 1] == ':') {

                    nm = nm + z + 2;

                    nl = nl - z - 2;

                    z = 0;

                }

            }

            RsTypeKind fty = RS_TY_INFER;

            if (nl == 6 && memcmp(nm, "c_char", 6) == 0) fty = RS_TY_I8;

            else if (nl == 7 && memcmp(nm, "c_schar", 7) == 0) fty = RS_TY_I8;

            else if (nl == 7 && memcmp(nm, "c_uchar", 7) == 0) fty = RS_TY_U8;

            else if (nl == 7 && memcmp(nm, "c_short", 7) == 0) fty = RS_TY_I16;

            else if (nl == 8 && memcmp(nm, "c_ushort", 8) == 0) fty = RS_TY_U16;

            else if (nl == 5 && memcmp(nm, "c_int", 5) == 0) fty = RS_TY_I32;

            else if (nl == 6 && memcmp(nm, "c_uint", 6) == 0) fty = RS_TY_U32;

            else if (nl == 6 && memcmp(nm, "c_long", 6) == 0) fty = RS_TY_I64;

            else if (nl == 7 && memcmp(nm, "c_ulong", 7) == 0) fty = RS_TY_U64;

            else if (nl == 10 && memcmp(nm, "c_longlong", 10) == 0) fty = RS_TY_I64;

            else if (nl == 11 && memcmp(nm, "c_ulonglong", 11) == 0) fty = RS_TY_U64;

            else if (nl == 7 && memcmp(nm, "c_float", 7) == 0) fty = RS_TY_F32;

            else if (nl == 8 && memcmp(nm, "c_double", 8) == 0) fty = RS_TY_F64;

            else if (nl == 6 && memcmp(nm, "c_void", 6) == 0) fty = RS_TY_U8;

            else if (nl == 7 && memcmp(nm, "size_t", 7) == 0) fty = RS_TY_USIZE;

            else if (nl == 8 && memcmp(nm, "ssize_t", 8) == 0) fty = RS_TY_ISIZE;

            else if (nl == 9 && memcmp(nm, "ptrdiff_t", 9) == 0) fty = RS_TY_ISIZE;

            else if (nl == 9 && memcmp(nm, "intptr_t", 9) == 0) fty = RS_TY_ISIZE;

            else if (nl == 10 && memcmp(nm, "uintptr_t", 10) == 0) fty = RS_TY_USIZE;

            else if (nl == 6 && memcmp(nm, "int8_t", 6) == 0) fty = RS_TY_I8;

            else if (nl == 7 && memcmp(nm, "int16_t", 7) == 0) fty = RS_TY_I16;

            else if (nl == 7 && memcmp(nm, "int32_t", 7) == 0) fty = RS_TY_I32;

            else if (nl == 7 && memcmp(nm, "int64_t", 7) == 0) fty = RS_TY_I64;

            else if (nl == 7 && memcmp(nm, "uint8_t", 7) == 0) fty = RS_TY_U8;

            else if (nl == 8 && memcmp(nm, "uint16_t", 8) == 0) fty = RS_TY_U16;

            else if (nl == 8 && memcmp(nm, "uint32_t", 8) == 0) fty = RS_TY_U32;

            else if (nl == 8 && memcmp(nm, "uint64_t", 8) == 0) fty = RS_TY_U64;

            if (fty != RS_TY_INFER) {

                if (out_struct_id) *out_struct_id = -1;

                return fty;

            }

        }

        if (out_struct_id) *out_struct_id = -1;

        return RS_TY_INFER;

    }

    if (!resolved_name && !is_self_type) {

        RsTypeKind prim = rs_parse_type_name(id.text, id.text_len);

        if (prim != RS_TY_INFER) return prim;

        if (id.text_len == 3 && memcmp(id.text, "str", 3) == 0) {

            if (out_struct_id)

                *out_struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);

            if (out_elem_type) *out_elem_type = RS_TY_U8;

            return RS_TY_SLICE;

        }

        /* Prelude enums and legacy raw declarations. */

        resolved_name = id.text;

        resolved_len = id.text_len;

    }

    if (!resolved_name)

        cf_micro_diag_error_at(id.span.line, id.span.col,

                               "unknown type '%s'", raw_path);

    if (is_self_type) {

        RsTypeKind self_prim = rs_parse_type_name(resolved_name, resolved_len);

        if (self_prim != RS_TY_INFER) {

            if (out_struct_id) *out_struct_id = -1;

            return self_prim;

        }

    }

    int sid = rs_find_struct(p->mod, resolved_name, resolved_len);

    if (sid >= 0) {

        if (!is_self_type && p->mod->structs[sid].type_param_count > 0) {

            RsTypeKind args[8];

            int arg_sids[8];

            size_t const_args[8] = {0};

            size_t ac = 0;

            if (cur(p)->kind == RS_TOK_LT) {

                ac = parse_type_arg_list(p, args, arg_sids, const_args);

            } else {

                const RsStructDef *tpl = &p->mod->structs[sid];

                bool ok = true;

                for (size_t di = 0; di < tpl->type_param_count; di++) {

                    if (!tpl->type_params[di].has_default) { ok = false; break; }

                    args[di] = tpl->type_params[di].default_type;

                    arg_sids[di] = tpl->type_params[di].default_sid;

                    const_args[di] = 0;

                }

                if (ok) ac = tpl->type_param_count;

                else ac = parse_type_arg_list(p, args, arg_sids, const_args);

                if (ok) {

                    for (size_t di = 0; di < ac; di++) {

                        RsTypeKind da = args[di];

                        int ds = arg_sids[di];

                        if (subst_generic_type(p->mod, &da, &ds, NULL, NULL, NULL,

                                               args, arg_sids, NULL, NULL, NULL,

                                               ac, id.span, 0)) {

                            args[di] = da;

                            arg_sids[di] = ds;

                        }

                    }

                }

            }

            sid = instantiate_generic_struct(p->mod, sid, args, arg_sids, const_args, ac, id.span);

        } else if (!is_self_type && cur(p)->kind == RS_TOK_LT) {

            int adepth = 1;

            advance(p);

            while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) adepth++;

                else if (cur(p)->kind == RS_TOK_GT) adepth--;

                else if (cur(p)->kind == RS_TOK_SHR) {

                    if (adepth >= 2) adepth -= 2;

                    else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                }

                advance(p);

            }

        }

        if (out_struct_id) *out_struct_id = sid;

        return RS_TY_STRUCT;

    }

    int eid = rs_find_enum(p->mod, resolved_name, resolved_len);

    if (eid >= 0) {

        split_shl_to_lt(p);

        if (p->mod->enums[eid].name_len == 6 &&

            memcmp(p->mod->enums[eid].name, "Result", 6) == 0 &&

            cur(p)->kind != RS_TOK_LT) {

            if (parse_type_path_is_std_fmt_result(&path) &&

                p->mod->enums[eid].type_param_count > 0) {

                eid = instantiate_std_fmt_result(p->mod, eid, p, id.span);

                if (out_struct_id) *out_struct_id = eid;

                return RS_TY_ENUM;

            }

            if (out_struct_id) *out_struct_id = -1;

            return RS_TY_INFER;

        }

        if (p->mod->enums[eid].type_param_count > 0) {

            RsTypeKind args[8];

            int arg_sids[8];

            size_t ac = 0;

            if (cur(p)->kind == RS_TOK_LT) {

                ac = parse_type_arg_list(p, args, arg_sids, NULL);

            } else {

                const RsEnumDef *tpl = &p->mod->enums[eid];

                bool ok = true;

                for (size_t di = 0; di < tpl->type_param_count; di++) {

                    if (!tpl->type_params[di].has_default) { ok = false; break; }

                    args[di] = tpl->type_params[di].default_type;

                    arg_sids[di] = tpl->type_params[di].default_sid;

                }

                if (ok) ac = tpl->type_param_count;

                else ac = parse_type_arg_list(p, args, arg_sids, NULL);

            }

            eid = instantiate_generic_enum(p->mod, eid, args, arg_sids, ac, id.span);

        } else if (cur(p)->kind == RS_TOK_LT) {

            int adepth = 1;

            advance(p);

            while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) adepth++;

                else if (cur(p)->kind == RS_TOK_GT) adepth--;

                else if (cur(p)->kind == RS_TOK_SHR) {

                    if (adepth >= 2) adepth -= 2;

                    else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                }

                advance(p);

            }

        }

        if (out_struct_id) *out_struct_id = eid;

        return RS_TY_ENUM;

    }

    if (s_active_fn_tps && s_active_fn_tp_count > 0) {

        if (match(p, RS_TOK_LT)) {

            int depth = 1;

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) depth++;

                else if (cur(p)->kind == RS_TOK_GT) depth--;

                else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;

                advance(p);

            }

        }

        if (out_struct_id) *out_struct_id = -1;

        return RS_TY_INFER;

    }

    if (s_in_fn_bound_sig || s_parsing_bound_args) {

        if (cur(p)->kind == RS_TOK_LT) {

            int depth = 1;

            advance(p);

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) depth++;

                else if (cur(p)->kind == RS_TOK_GT) depth--;

                else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;

                advance(p);

            }

        }

        if (out_struct_id) *out_struct_id = -1;

        return RS_TY_INFER;

    }

    cf_micro_diag_error_at(id.span.line, id.span.col,

                           "unknown type '%s'", raw_path);

    if (out_struct_id) *out_struct_id = -1;

    return RS_TY_INFER;

}



static RsTypeKind parse_type(RsParser *p, int *out_struct_id) {

    return parse_type_full(p, out_struct_id, NULL, NULL, NULL);

}



typedef struct {

    RsTypeKind kind;

    int sid;

    RsTypeKind elem_type;

    int elem_sid;

    size_t array_len;

    size_t array_inner_len;

} RsConstTypeShape;



static RsConstTypeShape parse_const_type_shape(RsParser *p) {

    RsConstTypeShape sh;

    memset(&sh, 0, sizeof(sh));

    sh.kind = RS_TY_INFER;

    sh.sid = -1;

    sh.elem_type = RS_TY_INFER;

    sh.elem_sid = -1;

    if (cur(p)->kind == RS_TOK_LBRACKET) {

        advance(p);

        RsConstTypeShape inner = parse_const_type_shape(p);

        if (match(p, RS_TOK_RBRACKET)) {

            RsTypeKind ety = inner.kind;

            int esid = inner.sid;

            if (inner.kind == RS_TY_ARRAY) {

                ety = inner.elem_type;

                esid = inner.elem_sid;

            }

            sh.kind = RS_TY_SLICE;

            sh.elem_type = ety;

            sh.elem_sid = esid;

            sh.array_len = (inner.kind == RS_TY_ARRAY) ? inner.array_len : 0;

            sh.sid = rs_intern_slice(p->mod, ety, esid, false);

            return sh;

        }

        expect(p, RS_TOK_SEMI);

        size_t outer = 0;

        if (!parse_array_len_value(p, &outer)) {

            int adepth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                if (adepth == 0 && cur(p)->kind == RS_TOK_RBRACKET) break;

                if (cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_LBRACKET)

                    adepth++;

                else if ((cur(p)->kind == RS_TOK_RPAREN ||

                          cur(p)->kind == RS_TOK_RBRACKET) && adepth > 0)

                    adepth--;

                advance(p);

            }

        }

        expect(p, RS_TOK_RBRACKET);

        if (inner.kind == RS_TY_ARRAY) {

            sh.kind = RS_TY_ARRAY;

            sh.elem_type = inner.elem_type;

            sh.elem_sid = inner.elem_sid;

            sh.array_inner_len = inner.array_len;

            sh.array_len = outer * inner.array_len;

            sh.sid = -1;

        } else {

            sh.kind = RS_TY_ARRAY;

            sh.elem_type = inner.kind;

            sh.elem_sid = inner.sid;

            sh.array_inner_len = 0;

            sh.array_len = outer;

            sh.sid = -1;

        }

        return sh;

    }

    sh.kind = parse_type_full_ex(p, &sh.sid, &sh.elem_type, &sh.elem_sid,

                                 &sh.array_len, &sh.array_inner_len);

    return sh;

}



static RsExpr *parse_expr(RsParser *p);

static RsExpr *parse_bin(RsParser *p, int min_prec);

static void rewrite_loop_breaks(RsArena *arena, RsBlock *blk,

                                const char *var_name, size_t var_len);

static void parse_block(RsParser *p, RsBlock *blk);



static void push_fn(RsModule *mod, RsFn fn);



typedef struct {

    const char *name;

    size_t len;

    RsTypeKind type;

    int struct_id;

    RsTypeKind elem_type;

    int elem_sid;

    bool is_mut;

} RsParseLocal;



typedef struct {

    const char *name;

    size_t len;

    RsTypeKind type;

    int struct_id;

    bool is_mut;

} RsParseParam;



static RsParseLocal s_parse_locals[128];

static RsParseParam s_fn_params[64];

static size_t s_fn_param_count = 0;

static bool s_capture_muts[16];

static bool s_parse_item_is_public = false;

static size_t s_parse_local_count = 0;

static const RsParseLocal *find_parse_local(const char *name, size_t len) {

    for (size_t i = s_parse_local_count; i > 0; i--) {

        if (s_parse_locals[i - 1].len == len &&

            memcmp(s_parse_locals[i - 1].name, name, len) == 0) {

            return &s_parse_locals[i - 1];

        }

    }

    return NULL;

}



/* `static` items declared so far in the current block, so an initializer

 * may refer to them while other locals are rejected. */

static const char *s_parse_fn_statics[32];

static size_t s_parse_fn_static_lens[32];

static size_t s_parse_fn_static_count;



static bool rs_name_is_fn_static(const char *name, size_t len) {

    for (size_t i = 0; i < s_parse_fn_static_count; i++)

        if (s_parse_fn_static_lens[i] == len &&

            memcmp(s_parse_fn_statics[i], name, len) == 0)

            return true;

    return false;

}



/* Does this expression name a runtime local (or parameter)? Static

 * initializers may only refer to constants and other statics. */

static bool rs_expr_refs_fn_local(const RsExpr *e) {

    if (!e) return false;

    switch (e->kind) {

    case RS_EXPR_VAR: {

        const RsParseLocal *loc = find_parse_local(e->u.var.name, e->u.var.len);

        return loc && !rs_name_is_fn_static(e->u.var.name, e->u.var.len);

    }

    case RS_EXPR_UNARY: return rs_expr_refs_fn_local(e->u.unary.operand);

    case RS_EXPR_BINARY:

        return rs_expr_refs_fn_local(e->u.binary.lhs) ||

               rs_expr_refs_fn_local(e->u.binary.rhs);

    case RS_EXPR_CAST: return rs_expr_refs_fn_local(e->u.cast.expr);

    case RS_EXPR_FIELD: return rs_expr_refs_fn_local(e->u.field.base);

    case RS_EXPR_INDEX:

        return rs_expr_refs_fn_local(e->u.index.base) ||

               rs_expr_refs_fn_local(e->u.index.index);

    case RS_EXPR_BORROW: return rs_expr_refs_fn_local(e->u.borrow.expr);

    case RS_EXPR_RANGE:

        return rs_expr_refs_fn_local(e->u.range_expr.lo) ||

               rs_expr_refs_fn_local(e->u.range_expr.hi);

    case RS_EXPR_TUPLE_LIT:

        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)

            if (rs_expr_refs_fn_local(e->u.tuple_lit.elems.items[i])) return true;

        return false;

    case RS_EXPR_ARRAY_LIT:

        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)

            if (rs_expr_refs_fn_local(e->u.array_lit.elems.items[i])) return true;

        return false;

    case RS_EXPR_ARRAY_REPEAT:

        return rs_expr_refs_fn_local(e->u.array_repeat.val);

    case RS_EXPR_STRUCT_LIT:

        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)

            if (rs_expr_refs_fn_local(e->u.struct_lit.fields[i].value)) return true;

        return false;

    case RS_EXPR_CALL:

        if (e->u.call.callee_expr && rs_expr_refs_fn_local(e->u.call.callee_expr))

            return true;

        for (size_t i = 0; i < e->u.call.args.count; i++)

            if (rs_expr_refs_fn_local(e->u.call.args.items[i])) return true;

        return false;

    case RS_EXPR_METHOD_CALL:

        if (rs_expr_refs_fn_local(e->u.method_call.receiver)) return true;

        for (size_t i = 0; i < e->u.method_call.args.count; i++)

            if (rs_expr_refs_fn_local(e->u.method_call.args.items[i])) return true;

        return false;

    case RS_EXPR_PATH:

        if (e->u.path.is_call)

            for (size_t i = 0; i < e->u.path.args.count; i++)

                if (rs_expr_refs_fn_local(e->u.path.args.items[i])) return true;

        if (e->u.path.is_struct_lit)

            for (size_t i = 0; i < e->u.path.field_count; i++)

                if (rs_expr_refs_fn_local(e->u.path.fields[i].value)) return true;

        return false;

    default:

        return false;

    }

}



typedef struct {

    const char *local_name;

    size_t local_len;

    const char *fn_name;

    size_t fn_len;

    const char *cap_names[16];

    size_t cap_lens[16];

    size_t cap_count;

    const char *nested_prefix;

    size_t nested_prefix_len;

    bool nested_predeclared;

    bool nested_bound;

} RsClosureAlias;



static RsClosureAlias *s_closures = NULL;

static size_t s_closure_count = 0;

static size_t s_closure_cap = 0;

static size_t s_closure_seq = 0;
static unsigned s_macro_hyg_seq = 0;



static RsClosureAlias *push_closure_alias(void) {

    if (s_closure_count == s_closure_cap) {

        size_t ncap = s_closure_cap ? s_closure_cap * 2 : 64;

        s_closures = (RsClosureAlias *)realloc(s_closures,

                                                ncap * sizeof(RsClosureAlias));

        s_closure_cap = ncap;

    }

    RsClosureAlias *ca = &s_closures[s_closure_count++];

    memset(ca, 0, sizeof(*ca));

    return ca;

}



static void collect_captures_block(const RsBlock *blk, const RsParam *params, size_t pcount,

                                   const char *cap_names[16], size_t cap_lens[16],

                                   RsTypeKind cap_types[16], int cap_sids[16], size_t *cap_count);



static RsModule *s_parse_current_mod = NULL;



static void collect_captures(const RsExpr *e, const RsParam *params, size_t pcount,

                             const char *cap_names[16], size_t cap_lens[16],

                             RsTypeKind cap_types[16], int cap_sids[16], size_t *cap_count) {

    if (!e ||  *cap_count >= 16) return;

    switch (e->kind) {

    case RS_EXPR_VAR: {

        if (e->u.var.len >= 12 &&

            memcmp(e->u.var.name, "_rs_closure_", 12) == 0) {

            const RsFn *cf = NULL;

            if (s_parse_current_mod) {

                for (size_t fi = 0; fi < s_parse_current_mod->fn_count; fi++) {

                    const RsFn *f = &s_parse_current_mod->fns[fi];

                    if (f->name_len == e->u.var.len &&

                        memcmp(f->name, e->u.var.name, e->u.var.len) == 0) {

                        cf = f;

                        break;

                    }

                }

            }

            if (cf && cf->closure_cap_count > 0 && cf->param_count >= cf->closure_cap_count) {

                size_t arity = cf->param_count - cf->closure_cap_count;

                for (size_t ci = arity; ci < cf->param_count && *cap_count < 16; ci++) {

                    const RsParam *cp = &cf->params[ci];

                    RsExpr sv;

                    memset(&sv, 0, sizeof(sv));

                    sv.kind = RS_EXPR_VAR;

                    sv.span = e->span;

                    sv.u.var.name = cp->name;

                    sv.u.var.len = cp->name_len;

                    collect_captures(&sv, params, pcount, cap_names, cap_lens,

                                     cap_types, cap_sids, cap_count);

                }

            }

            return;

        }

        for (size_t i = 0; i < pcount; i++) {

            if (params[i].name_len == e->u.var.len &&

                memcmp(params[i].name, e->u.var.name, e->u.var.len) == 0) return;

        }

        for (size_t i = 0; i < *cap_count; i++) {

            if (cap_lens[i] == e->u.var.len &&

                memcmp(cap_names[i], e->u.var.name, e->u.var.len) == 0) return;

        }

        const RsParseLocal *pl = find_parse_local(e->u.var.name, e->u.var.len);

        RsTypeKind frame_type = RS_TY_INFER;

        int frame_sid = -1;

        bool found_frame = false;

        if (!pl) {

            for (size_t fi = s_fn_param_count; fi > 0; fi--) {

                if (s_fn_params[fi - 1].len == e->u.var.len &&

                    memcmp(s_fn_params[fi - 1].name, e->u.var.name,

                           e->u.var.len) == 0) {

                    frame_type = s_fn_params[fi - 1].type;

                    frame_sid = s_fn_params[fi - 1].struct_id;

                    found_frame = true;

                    break;

                }

            }

        }

        if (pl && *cap_count < 16) {

            cap_names[*cap_count] = e->u.var.name;

            cap_lens[*cap_count] = e->u.var.len;

            cap_types[*cap_count] = pl->type;

            cap_sids[*cap_count] = pl->struct_id;

            s_capture_muts[*cap_count] = pl->is_mut;

            (*cap_count)++;

        } else if (!pl && found_frame && *cap_count < 16) {

            cap_names[*cap_count] = e->u.var.name;

            cap_lens[*cap_count] = e->u.var.len;

            cap_types[*cap_count] = frame_type;

            cap_sids[*cap_count] = frame_sid;

            bool fm = false;

            for (size_t fi = s_fn_param_count; fi > 0; fi--) {

                if (s_fn_params[fi - 1].len == e->u.var.len &&

                    memcmp(s_fn_params[fi - 1].name, e->u.var.name,

                           e->u.var.len) == 0) {

                    fm = s_fn_params[fi - 1].is_mut;

                    break;

                }

            }

            s_capture_muts[*cap_count] = fm;

            (*cap_count)++;

        } else if (!pl && e->u.var.len == 4 &&

                   memcmp(e->u.var.name, "self", 4) == 0 &&

                   *cap_count < 16) {

            RS_SHIM(RS_SHIM_MONO_CLOSURE_CAPTURE_FALLBACK, e->span);

            cap_names[*cap_count] = e->u.var.name;

            cap_lens[*cap_count] = e->u.var.len;

            cap_types[*cap_count] = RS_TY_INFER;

            cap_sids[*cap_count] = -1;

            s_capture_muts[*cap_count] = true;

            (*cap_count)++;

        }

        break;

    }

    case RS_EXPR_UNARY: collect_captures(e->u.unary.operand, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;

    case RS_EXPR_BINARY:

        collect_captures(e->u.binary.lhs, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        collect_captures(e->u.binary.rhs, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_CAST: collect_captures(e->u.cast.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;

    case RS_EXPR_CALL: {

        collect_captures(e->u.call.callee_expr, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        const char *cn = e->u.call.name;

        size_t cl = e->u.call.name_len;

        if (cn && cl > 0 && *cap_count < 16) {

            bool is_param = false;

            for (size_t i = 0; i < pcount; i++) {

                if (params[i].name_len == cl &&

                    memcmp(params[i].name, cn, cl) == 0) {

                    is_param = true;

                    break;

                }

            }

            if (!is_param) {

                const RsParseLocal *pl = find_parse_local(cn, cl);

                RsTypeKind cty = RS_TY_INFER;

                int csid = -1;

                bool known = false;

                bool cmut = false;

                if (pl) {

                    cty = pl->type;

                    csid = pl->struct_id;

                    cmut = pl->is_mut;

                    known = true;

                } else {

                    for (size_t fi = s_fn_param_count; fi > 0; fi--) {

                        if (s_fn_params[fi - 1].len == cl &&

                            memcmp(s_fn_params[fi - 1].name, cn, cl) == 0) {

                            cty = s_fn_params[fi - 1].type;

                            csid = s_fn_params[fi - 1].struct_id;

                            cmut = s_fn_params[fi - 1].is_mut;

                            known = true;

                            break;

                        }

                    }

                }

                if (known) {

                    bool dup = false;

                    for (size_t i = 0; i < *cap_count; i++) {

                        if (cap_lens[i] == cl &&

                            memcmp(cap_names[i], cn, cl) == 0) {

                            dup = true;

                            break;

                        }

                    }

                    if (!dup) {

                        cap_names[*cap_count] = cn;

                        cap_lens[*cap_count] = cl;

                        cap_types[*cap_count] = cty;

                        cap_sids[*cap_count] = csid;

                        s_capture_muts[*cap_count] = cmut;

                        (*cap_count)++;

                    }

                }

            }

        }

        for (size_t i = 0; i < e->u.call.args.count; i++)

            collect_captures(e->u.call.args.items[i], params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    }

    case RS_EXPR_METHOD_CALL:

        collect_captures(e->u.method_call.receiver, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        for (size_t i = 0; i < e->u.method_call.args.count; i++)

            collect_captures(e->u.method_call.args.items[i], params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_BORROW:

        collect_captures(e->u.borrow.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_IF:

        collect_captures(e->u.if_expr.cond, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        collect_captures_block(&e->u.if_expr.then_blk, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        if (e->u.if_expr.has_else)

            collect_captures_block(&e->u.if_expr.else_blk, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_PATH:

        if (e->u.path.is_call) {

            for (size_t i = 0; i < e->u.path.args.count; i++)

                collect_captures(e->u.path.args.items[i], params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        }

        if (e->u.path.is_struct_lit) {

            for (size_t i = 0; i < e->u.path.field_count; i++)

                collect_captures(e->u.path.fields[i].value, params, pcount,

                                 cap_names, cap_lens, cap_types, cap_sids, cap_count);

        }

        break;

    case RS_EXPR_FIELD: collect_captures(e->u.field.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;

    case RS_EXPR_TUPLE_INDEX:

        collect_captures(e->u.tuple_index.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_INDEX:

        collect_captures(e->u.index.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        collect_captures(e->u.index.index, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_TRY: collect_captures(e->u.try_expr.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;

    case RS_EXPR_TUPLE_LIT:

        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)

            collect_captures(e->u.tuple_lit.elems.items[i], params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_ARRAY_LIT:

        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)

            collect_captures(e->u.array_lit.elems.items[i], params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_ARRAY_REPEAT:

        collect_captures(e->u.array_repeat.val, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_VEC_LIT:

        if (e->u.vec_lit.is_repeat) {

            collect_captures(e->u.vec_lit.repeat_val, params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(e->u.vec_lit.repeat_count, params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        } else {

            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)

                collect_captures(e->u.vec_lit.elems.items[i], params, pcount,

                                 cap_names, cap_lens, cap_types, cap_sids, cap_count);

        }

        break;

    case RS_EXPR_RANGE:

        collect_captures(e->u.range_expr.lo, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        collect_captures(e->u.range_expr.hi, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_STRUCT_LIT:

        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)

            collect_captures(e->u.struct_lit.fields[i].value, params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_AWAIT:

        collect_captures(e->u.await_expr.expr, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_MATCH:

        collect_captures(e->u.match_expr.subject, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {

            collect_captures(e->u.match_expr.arms[i].guard, params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(e->u.match_expr.arms[i].body, params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        }

        break;

    case RS_EXPR_ASSERT:

        collect_captures(e->u.assert_expr.cond, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_PRINTLN:

        for (size_t i = 0; i < e->u.println.args.count; i++)

            collect_captures(e->u.println.args.items[i], params, pcount,

                             cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL:

        collect_captures(e->u.sizeof_val.expr, params, pcount,

                         cap_names, cap_lens, cap_types, cap_sids, cap_count);

        break;

    default: break;

    }

}



static void collect_captures_block(const RsBlock *blk, const RsParam *params, size_t pcount,

                                   const char *cap_names[16], size_t cap_lens[16],

                                   RsTypeKind cap_types[16], int cap_sids[16], size_t *cap_count) {

    if (!blk) return;

    for (size_t i = 0; i < blk->count; i++) {

        const RsStmt *s = blk->items[i];

        switch (s->kind) {

        case RS_STMT_LET:

            collect_captures(s->u.let_s.init, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_EXPR:

            collect_captures(s->u.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_RETURN:

        case RS_STMT_BREAK:

            collect_captures(s->u.ret_expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_IF:

            collect_captures(s->u.if_s.cond, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures_block(&s->u.if_s.then_blk, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            if (s->u.if_s.has_else)

                collect_captures_block(&s->u.if_s.else_blk, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_WHILE:

            collect_captures(s->u.while_s.cond, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures_block(&s->u.while_s.body, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_FOR:

            collect_captures(s->u.for_s.start, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(s->u.for_s.end, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures_block(&s->u.for_s.body, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_LOOP:

            collect_captures_block(&s->u.loop_s.body, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_BLOCK:

            collect_captures_block(&s->u.block_s, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            break;

        case RS_STMT_ASSIGN:

            collect_captures(s->u.assign_s.value, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(s->u.assign_s.index, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(s->u.assign_s.target, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            collect_captures(s->u.assign_s.deref_target, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

            if (s->u.assign_s.name && s->u.assign_s.name_len > 0) {

                RsExpr nv;

                memset(&nv, 0, sizeof(nv));

                nv.kind = RS_EXPR_VAR;

                nv.span = s->span;

                nv.u.var.name = s->u.assign_s.name;

                nv.u.var.len = s->u.assign_s.name_len;

                collect_captures(&nv, params, pcount, cap_names, cap_lens,

                                 cap_types, cap_sids, cap_count);

            }

            break;

        default:

            break;

        }

    }

    collect_captures(blk->tail, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);

}



static const RsClosureAlias *find_closure_alias(const char *name, size_t len) {

    for (size_t i = s_closure_count; i > 0; i--) {

        if (s_closures[i - 1].local_len == len &&

            memcmp(s_closures[i - 1].local_name, name, len) == 0) {

            return &s_closures[i - 1];

        }

    }

    return NULL;

}



static void parse_closure_let(RsParser *p, RsBlock *blk, RsTok let_tok,

                              const char *var_name, size_t var_len) {

    RS_SHIM(RS_SHIM_PARSER_GENERIC_UNKNOWN, let_tok.span);

    RsParam tmp[16];

    size_t pcount = 0;

    bool have_destr = false;
    const char *destr_names[16];
    size_t destr_lens[16];
    bool destr_mut[16];
    bool destr_is_field[16];
    const char *destr_fields[16];
    size_t destr_field_lens[16];
    size_t destr_count = 0;
    const char *destr_synth = NULL;
    size_t destr_synth_len = 0;

    if (match(p, RS_TOK_OROR)) {

        /* zero-arg closure: || expr */

    } else {

        expect(p, RS_TOK_PIPE);

        if (cur(p)->kind != RS_TOK_PIPE) {

            for (;;) {

                if (pcount >= 16) {

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "too many closure parameters (max 16)");

                }

                split_andand_to_amp(p);

                (void)match(p, RS_TOK_AMP);

                (void)match(p, RS_TOK_LABEL);

                bool is_mut = match(p, RS_TOK_MUT);

                if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&
                    memcmp(cur(p)->text, "ref", 3) == 0) {

                    advance(p);

                    if (match(p, RS_TOK_MUT)) is_mut = true;

                }

                    if (match(p, RS_TOK_LPAREN)) {

                        const char *dnames[16];
                        size_t dlens[16];
                        bool dmuts[16];
                        size_t dcount = 0;
                        RsSpan dspan = cur(p)->span;

                        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

                            bool emut = match(p, RS_TOK_MUT);

                            (void)match(p, RS_TOK_AMP);

                            RsTok ename = expect(p, RS_TOK_ID);

                            if (dcount < 16) {
                                dnames[dcount] = ename.text;
                                dlens[dcount] = ename.text_len;
                                dmuts[dcount] = emut;
                                dcount++;
                            }

                            if (!match(p, RS_TOK_COMMA)) break;

                        }

                        expect(p, RS_TOK_RPAREN);

                        int dsid = -1;
                        RsTypeKind dty = RS_TY_INFER;
                        bool annotated = false;
                        if (match(p, RS_TOK_COLON)) {
                            annotated = true;
                            dty = parse_type(p, &dsid);
                        }
                        if (annotated && !have_destr) {
                            have_destr = true;
                            destr_count = dcount;
                            for (size_t di = 0; di < dcount; di++) {
                                destr_names[di] = dnames[di];
                                destr_lens[di] = dlens[di];
                                destr_mut[di] = dmuts[di];
                                destr_is_field[di] = false;
                                destr_fields[di] = NULL;
                                destr_field_lens[di] = 0;
                            }
                            char *pn = (char *)rs_alloc(&p->mod->arena, 32);
                            int pnl = snprintf(pn, 32, "_rs_dp_%zu", ++s_closure_seq);
                            destr_synth = pn;
                            destr_synth_len = (size_t)pnl;
                            if (pcount < 16) {
                                tmp[pcount++] = (RsParam){
                                    .name = pn,
                                    .name_len = (size_t)pnl,
                                    .type = dty,
                                    .struct_id = dsid,
                                    .span = dspan
                                };
                            }
                        } else {
                            for (size_t di = 0; di < dcount && pcount < 16; di++) {
                                tmp[pcount++] = (RsParam){
                                    .name = dnames[di],
                                    .name_len = dlens[di],
                                    .is_mut = dmuts[di],
                                    .type = rs_type_unknown(p->mod, dspan,
                                                            RS_SHIM_PARSER_GENERIC_UNKNOWN,
                                                            "untyped closure parameter"),
                                    .struct_id = -1,
                                    .span = dspan
                                };
                            }
                        }

                        if (!match(p, RS_TOK_COMMA)) break;

                        if (cur(p)->kind == RS_TOK_PIPE) break;

                        continue;

                    }

                {
                    RsLexer slx = p->lex;
                    rs_lex_next(&slx);
                    if (cur(p)->kind == RS_TOK_ID &&
                        slx.cur.kind == RS_TOK_LBRACE && !have_destr) {
                        /* Struct pattern parameter: `|Foo { x: x, y }|`
                         * becomes one destructure parameter. */
                        RsSpan sspan = cur(p)->span;
                        advance(p);
                        advance(p);
                        const char *fnames[16];
                        size_t flens[16];
                        const char *snames[16];
                        size_t slens[16];
                        size_t fcount = 0;
                        while (cur(p)->kind != RS_TOK_RBRACE &&
                               cur(p)->kind != RS_TOK_EOF) {
                            if (match(p, RS_TOK_DOTDOT)) {
                                if (!match(p, RS_TOK_COMMA)) break;
                                continue;
                            }
                            RsTok ft = expect(p, RS_TOK_ID);
                            RsTok st = ft;
                            if (match(p, RS_TOK_COLON)) {
                                (void)match(p, RS_TOK_AMP);
                                (void)match(p, RS_TOK_MUT);
                                if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 && memcmp(cur(p)->text, "ref", 3) == 0) { advance(p); (void)match(p, RS_TOK_MUT); }
                                st = expect(p, RS_TOK_ID);
                            }
                            if (fcount < 16) {
                                fnames[fcount] = ft.text;
                                flens[fcount] = ft.text_len;
                                snames[fcount] = st.text;
                                slens[fcount] = st.text_len;
                                fcount++;
                            }
                            if (!match(p, RS_TOK_COMMA)) break;
                        }
                        expect(p, RS_TOK_RBRACE);
                        int dsid = -1;
                        RsTypeKind dty = RS_TY_INFER;
                        if (match(p, RS_TOK_COLON)) dty = parse_type(p, &dsid);
                        have_destr = true;
                        destr_count = fcount;
                        for (size_t di = 0; di < fcount; di++) {
                            destr_names[di] = snames[di];
                            destr_lens[di] = slens[di];
                            destr_mut[di] = false;
                            destr_is_field[di] = true;
                            destr_fields[di] = fnames[di];
                            destr_field_lens[di] = flens[di];
                        }
                        {
                            char *pn = (char *)rs_alloc(&p->mod->arena, 32);
                            int pnl = snprintf(pn, 32, "_rs_dp_%zu", ++s_closure_seq);
                            destr_synth = pn;
                            destr_synth_len = (size_t)pnl;
                            if (pcount < 16) {
                                tmp[pcount++] = (RsParam){
                                    .name = pn,
                                    .name_len = (size_t)pnl,
                                    .type = dty,
                                    .struct_id = dsid,
                                    .span = sspan
                                };
                            }
                        }
                        if (!match(p, RS_TOK_COMMA)) break;
                        if (cur(p)->kind == RS_TOK_PIPE) break;
                        continue;
                    }
                }

                if (cur(p)->kind == RS_TOK_ID) {

                    RsLexer lx = p->lex;

                    rs_lex_next(&lx);

                    if (lx.cur.kind == RS_TOK_LPAREN) {

                        advance(p);

                        advance(p);

                        while (cur(p)->kind != RS_TOK_RPAREN &&

                               cur(p)->kind != RS_TOK_EOF) {

                            (void)match(p, RS_TOK_AMP);

                            if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                                memcmp(cur(p)->text, "ref", 3) == 0)

                                advance(p);

                            bool emut = match(p, RS_TOK_MUT);

                            RsTok ename = expect(p, RS_TOK_ID);

                            if (pcount < 16) {

                                tmp[pcount++] = (RsParam){

                                    .name = ename.text,

                                    .name_len = ename.text_len,

                                    .is_mut = emut,

                                    .type = rs_type_unknown(p->mod, ename.span,

                                                            RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                            "untyped closure parameter"),

                                    .struct_id = -1,

                                    .span = ename.span

                                };

                            }

                            if (!match(p, RS_TOK_COMMA)) break;

                        }

                        expect(p, RS_TOK_RPAREN);

                        if (match(p, RS_TOK_COLON)) (void)parse_type(p, NULL);

                        if (!match(p, RS_TOK_COMMA)) break;

                        if (cur(p)->kind == RS_TOK_PIPE) break;

                        continue;

                    }

                }

                RsTok pname = expect(p, RS_TOK_ID);

                int psid = -1;

                RsTypeKind pty = rs_type_unknown(p->mod, pname.span,

                                                  RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                  "untyped closure parameter");

                if (match(p, RS_TOK_COLON)) {

                    pty = parse_type(p, &psid);

                }

                tmp[pcount++] = (RsParam){

                    .name = pname.text,

                    .name_len = pname.text_len,

                    .is_mut = is_mut,

                    .type = pty,

                    .struct_id = psid,

                    .span = pname.span

                };

                if (!match(p, RS_TOK_COMMA)) break;

                if (cur(p)->kind == RS_TOK_PIPE) break;

            }

        }

        expect(p, RS_TOK_PIPE);

    }



    RsTypeKind ret_ty = rs_type_unknown(p->mod, let_tok.span,

                                         RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                         "closure return type inferred later");

    int ret_sid = -1;

    bool inferred_ret = true;

    if (match(p, RS_TOK_ARROW)) {

        ret_ty = parse_type(p, &ret_sid);

        inferred_ret = false;

    }



    RsFn fn;

    memset(&fn, 0, sizeof(fn));

    char *mangled = (char *)rs_alloc(&p->mod->arena, 40);

    size_t mlen = (size_t)snprintf(mangled, 40, "_rs_closure_%zu", ++s_closure_seq);

    fn.name = mangled;

    fn.name_len = mlen;

    fn.ret_type = ret_ty;

    fn.ret_struct_id = ret_sid;

    fn.inferred_ret = inferred_ret;

    fn.span = let_tok.span;

    const char *cap_names[16] = {0};

    size_t cap_lens[16] = {0};

    RsTypeKind cap_types[16] = {0};

    int cap_sids[16] = {0};

    size_t cap_count = 0;

    if (cur(p)->kind == RS_TOK_LBRACE) {

        parse_block(p, &fn.body);

    } else {

        fn.body.tail = parse_expr(p);

    }

    if (have_destr) {
        /* Extract tuple-pattern bindings from the synthetic param. */
        RsStmt **nitems = (RsStmt **)rs_alloc(
            &p->mod->arena, (destr_count + fn.body.count) * sizeof(RsStmt *));
        for (size_t di = 0; di < destr_count; di++) {
            RsExpr *pref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, let_tok.span);
            pref->u.var.name = destr_synth;
            pref->u.var.len = destr_synth_len;
            pref->struct_id = -1;
            RsExpr *idx;
            if (destr_is_field[di]) {
                idx = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, let_tok.span);
                idx->u.field.base = pref;
                idx->u.field.name = destr_fields[di];
                idx->u.field.name_len = destr_field_lens[di];
            } else {
                idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, let_tok.span);
                idx->u.tuple_index.base = pref;
                idx->u.tuple_index.index = di;
                idx->u.tuple_index.implicit_for = true;
            }
            idx->struct_id = -1;
            RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, let_tok.span);
            bs->u.let_s.is_mut = destr_mut[di];
            bs->u.let_s.name = destr_names[di];
            bs->u.let_s.name_len = destr_lens[di];
            bs->u.let_s.type = RS_TY_INFER;
            bs->u.let_s.struct_id = -1;
            bs->u.let_s.init = idx;
            nitems[di] = bs;
        }
        for (size_t bi = 0; bi < fn.body.count; bi++)
            nitems[destr_count + bi] = fn.body.items[bi];
        fn.body.items = nitems;
        fn.body.count += destr_count;
        fn.body.cap = fn.body.count;
    }

    expect(p, RS_TOK_SEMI);

    memset(s_capture_muts, 0, sizeof(s_capture_muts));

    collect_captures_block(&fn.body, tmp, pcount, cap_names, cap_lens, cap_types, cap_sids, &cap_count);

        for (size_t ci = 0; ci < cap_count && pcount < 16; ci++) {

        tmp[pcount++] = (RsParam){

            .name = cap_names[ci],

            .name_len = cap_lens[ci],

            .is_mut = s_capture_muts[ci],

            .is_ref = s_capture_muts[ci],

            .type = (cap_types[ci] == RS_TY_INFER &&

                     rs_type_param_sid_index(cap_sids[ci]) < 0)

                        ? rs_type_unknown(p->mod, let_tok.span,

                                          RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                          "closure capture type unknown")

                        : cap_types[ci],

            .struct_id = cap_sids[ci],

            .span = let_tok.span

        };

    }

    fn.param_count = pcount;

    fn.closure_cap_count = cap_count;

    fn.from_generic_template = (s_active_fn_tp_count > 0);

    fn.module_id = s_parse_module_id;

    if (s_parse_module_id >= 0 && s_parse_module_id < s_mg.module_count) {

        fn.source_path = s_mg.modules[s_parse_module_id].path;

        fn.source = s_mg.modules[s_parse_module_id].source;

    }

    if (pcount > 0) {

        fn.params = (RsParam *)rs_alloc(&p->mod->arena, pcount * sizeof(RsParam));

        memcpy(fn.params, tmp, pcount * sizeof(RsParam));

    }

    push_fn(p->mod, fn);



    {

        RsClosureAlias *ca = push_closure_alias();

        ca->local_name = var_name;

        ca->local_len = var_len;

        ca->fn_name = mangled;

        ca->fn_len = mlen;

        ca->cap_count = cap_count;

        for (size_t ci = 0; ci < cap_count; ci++) {

            ca->cap_names[ci] = cap_names[ci];

            ca->cap_lens[ci] = cap_lens[ci];

        }

    }

    (void)blk;

}



static RsExpr *parse_struct_lit_body(RsParser *p, int sid, const char *tname,

                                     size_t tlen, RsSpan span) {

    advance(p); /* '{' */

    RsFieldInit tmp[64];

    size_t count = 0;

    RsExpr *update_base = NULL;

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        int field_enabled = 1;

        (void)parse_attrs(p, &field_enabled);

        if (!field_enabled) {

            int fdepth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTokKind fk = cur(p)->kind;

                if (fdepth == 0 && (fk == RS_TOK_COMMA || fk == RS_TOK_RBRACE))

                    break;

                if (fk == RS_TOK_LPAREN || fk == RS_TOK_LBRACKET ||

                    fk == RS_TOK_LBRACE || fk == RS_TOK_LT) fdepth++;

                else if (fk == RS_TOK_RPAREN || fk == RS_TOK_RBRACKET ||

                         fk == RS_TOK_RBRACE) { if (fdepth > 0) fdepth--; }

                else if (fk == RS_TOK_GT && fdepth > 0) fdepth--;

                else if (fk == RS_TOK_SHR && fdepth > 0)

                    fdepth = fdepth >= 2 ? fdepth - 2 : 0;

                advance(p);

            }

            (void)match(p, RS_TOK_COMMA);

            continue;

        }

        if (match(p, RS_TOK_DOTDOT)) {

            if (cur(p)->kind != RS_TOK_RBRACE)

                update_base = parse_expr(p);

            (void)match(p, RS_TOK_COMMA);

            break;

        }

        if (count >= 64) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many struct field initializers (max 64)");

        }

        bool field_is_mut = false;

        bool field_is_ref = false;

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

            memcmp(cur(p)->text, "ref", 3) == 0) {

            field_is_ref = true;

            advance(p);

            field_is_mut = match(p, RS_TOK_MUT);

        } else if (match(p, RS_TOK_MUT)) {

            field_is_mut = true;

        }

        RsTok fname;

        if (cur(p)->kind == RS_TOK_INT) {

            fname = *cur(p);

            advance(p);

        } else {

            fname = expect(p, RS_TOK_ID);

        }

        RsExpr *fval = NULL;

        if (match(p, RS_TOK_COLON)) {

            if (match(p, RS_TOK_MUT)) field_is_mut = true;

            fval = parse_expr(p);

            if (field_is_ref && fval) fval->binding_ref = true;

            if (field_is_mut && fval) fval->binding_mut = true;

        } else {

            fval = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, fname.span);

            fval->u.var.name = fname.text;

            fval->u.var.len = fname.text_len;

            fval->struct_id = -1;

            fval->binding_mut = field_is_mut;

            fval->binding_ref = field_is_ref;

        }

        tmp[count++] = (RsFieldInit){

            .name = fname.text,

            .name_len = fname.text_len,

            .value = fval,

            .span = fname.span

        };

        if (!match(p, RS_TOK_COMMA)) break;

    }

    expect(p, RS_TOK_RBRACE);

    if (update_base && sid >= 0 && (size_t)sid < p->mod->struct_count) {

        const RsStructDef *sd = &p->mod->structs[sid];

        for (size_t fi = 0; fi < sd->field_count && count < 64; fi++) {

            const RsStructField *sf = &sd->fields[fi];

            bool found = false;

            for (size_t k = 0; k < count; k++) {

                if (tmp[k].name_len == sf->name_len &&

                    memcmp(tmp[k].name, sf->name, sf->name_len) == 0) {

                    found = true;

                    break;

                }

            }

            if (!found) {

                RsExpr *fe;

                if (update_base->kind == RS_EXPR_DEFAULT) {

                    fe = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                    fe->type = sf->type;

                    fe->struct_id = sf->struct_id;

                    fe->elem_type = sf->elem_type;

                    fe->elem_struct_id = sf->elem_struct_id;

                    fe->array_len = sf->array_len;

                } else {

                    fe = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, span);

                    fe->u.field.base = update_base;

                    fe->u.field.name = sf->name;

                    fe->u.field.name_len = sf->name_len;

                    fe->struct_id = -1;

                }

                tmp[count++] = (RsFieldInit){

                    .name = sf->name,

                    .name_len = sf->name_len,

                    .value = fe,

                    .span = span

                };

            }

        }

    }

    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STRUCT_LIT, span);

    e->type = RS_TY_STRUCT;

    e->struct_id = sid;

    e->u.struct_lit.name = tname;

    e->u.struct_lit.name_len = tlen;

    e->u.struct_lit.struct_id = sid;

    e->u.struct_lit.field_count = count;

    if (count > 0) {

        e->u.struct_lit.fields = (RsFieldInit *)rs_alloc(

            &p->mod->arena, count * sizeof(RsFieldInit));

        memcpy(e->u.struct_lit.fields, tmp, count * sizeof(RsFieldInit));

    }

    return e;

}



static RsExpr *parse_tuple_struct_lit_body(RsParser *p, int sid,

                                            const char *tname, size_t tlen,

                                            RsSpan span) {

    expect(p, RS_TOK_LPAREN);

    RsFieldInit tmp[64];

    size_t count = 0;

    size_t written = 0;

    const RsStructDef *sd = (sid >= 0 && (size_t)sid < p->mod->struct_count)

                                ? &p->mod->structs[sid] : NULL;

    while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

        if (count >= 64) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many tuple struct fields (max 64)");

        }

        bool is_rest = s_parsing_pattern &&
                       cur(p)->kind == RS_TOK_DOTDOT;
        RsExpr *val = parse_expr(p);
        if (is_rest) {
            /* `..` in a tuple pattern is a wildcard for this field,
             * not an expression: rewrite the synthetic unit marker
             * parse_expr produced into a `_` pattern. */
            RsExpr *wild = rs_new_expr(&p->mod->arena, RS_EXPR_VAR,
                                       val->span);
            wild->u.var.name = "_";
            wild->u.var.len = 1;
            wild->struct_id = -1;
            val = wild;
        }

        const char *fname = NULL;

        size_t flen = 0;

        if (sd && count < sd->field_count) {

            fname = sd->fields[count].name;

            flen = sd->fields[count].name_len;

        } else {

            char *gen = (char *)rs_alloc(&p->mod->arena, 16);

            snprintf(gen, 16, "_%zu", count);

            fname = gen;

            flen = strlen(gen);

        }

        if (is_rest && sd && count >= sd->field_count) {
            /* `..` past the last field (e.g. unit struct B(..)):
             * consumes the marker without inventing a field. */
            count++;
        } else {
            tmp[written++] = (RsFieldInit){

                .name = fname,

                .name_len = flen,

                .value = val,

                .span = val->span

            };

            count++;
        }

        if (!match(p, RS_TOK_COMMA)) break;

        if (cur(p)->kind == RS_TOK_RPAREN) break;

    }

    expect(p, RS_TOK_RPAREN);

    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STRUCT_LIT, span);

    e->type = RS_TY_STRUCT;

    e->struct_id = sid;

    e->u.struct_lit.name = tname;

    e->u.struct_lit.name_len = tlen;

    e->u.struct_lit.struct_id = sid;

    e->u.struct_lit.field_count = written;

    if (written > 0) {

        e->u.struct_lit.fields = (RsFieldInit *)rs_alloc(

            &p->mod->arena, written * sizeof(RsFieldInit));

        memcpy(e->u.struct_lit.fields, tmp, written * sizeof(RsFieldInit));

    }

    return e;

}



static bool parse_local_shadowed(const char *name, size_t len) {

    for (size_t i = s_parse_local_count; i > 0; i--) {

        if (s_parse_locals[i - 1].len == len &&

            memcmp(s_parse_locals[i - 1].name, name, len) == 0)

            return true;

    }

    return false;

}



static void parse_call_args_list(RsParser *p, RsExprList *args) {

    if (cur(p)->kind != RS_TOK_RPAREN) {

        for (;;) {

            int arg_enabled = 1;

            (void)parse_attrs(p, &arg_enabled);

            if (!arg_enabled) {

                int adepth = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    RsTokKind ak = cur(p)->kind;

                    if (adepth == 0 && (ak == RS_TOK_COMMA || ak == RS_TOK_RPAREN))

                        break;

                    if (ak == RS_TOK_LPAREN || ak == RS_TOK_LBRACKET ||

                        ak == RS_TOK_LBRACE) adepth++;

                    else if ((ak == RS_TOK_RPAREN || ak == RS_TOK_RBRACKET ||

                              ak == RS_TOK_RBRACE) && adepth > 0)

                        adepth--;

                    advance(p);

                }

                if (match(p, RS_TOK_COMMA)) {

                    if (cur(p)->kind == RS_TOK_RPAREN) break;

                    continue;

                }

                break;

            }

            int saved_nopipe = s_no_pipe_binary;

            s_no_pipe_binary = 0;

            RsExpr *arg_expr = parse_expr(p);

            s_no_pipe_binary = saved_nopipe;

            rs_expr_list_push(&p->mod->arena, args, arg_expr);

            if (!match(p, RS_TOK_COMMA)) break;

            if (cur(p)->kind == RS_TOK_RPAREN) break;

        }

    }

    expect(p, RS_TOK_RPAREN);

}



/* Resolve a path used as a type prefix in an expression (enum variants,

 * associated functions/constants). Returns 1 for a type, 0 otherwise. */

static int resolve_type_prefix(RsParser *p, MgPath *path, RsSpan span,

                               const char **out_name, size_t *out_len,

                               RsTypeKind *out_kind, int *out_sid) {

    RsMgResolved res;

    char err[192];

    err[0] = '\0';

    int rc = mg_lookup_path_ns(s_parse_module_id, path->segs, path->lens,

                               path->count, 2, &res, err, sizeof(err));

    if (rc == 0) {

        err[0] = '\0';

        rc = mg_lookup_path(s_parse_module_id, path->segs, path->lens,

                            path->count, &res, err, sizeof(err));

    }

    if (rc < 0)

        cf_micro_diag_error_at(span.line, span.col, "%s",

                               err[0] ? err : "invalid type path");

    if (rc > 0) {

        if (res.kind == RS_MG_ITEM_STRUCT) {

            int sid = rs_find_struct(p->mod, res.mangled, res.mlen);

            if (sid < 0) return 0;

            *out_kind = RS_TY_STRUCT;

            *out_sid = sid;

            *out_name = p->mod->structs[sid].name;

            *out_len = p->mod->structs[sid].name_len;

            return 1;

        }

        if (res.kind == RS_MG_ITEM_ENUM) {

            int eid = rs_find_enum(p->mod, res.mangled, res.mlen);

            if (eid < 0) return 0;

            *out_kind = RS_TY_ENUM;

            *out_sid = eid;

            *out_name = p->mod->enums[eid].name;

            *out_len = p->mod->enums[eid].name_len;

            return 1;

        }

        if (res.kind == RS_MG_ITEM_BUILTIN) {

            int sid = rs_find_struct(p->mod, res.mangled, res.mlen);

            if (sid >= 0) {

                *out_name = p->mod->structs[sid].name;

                *out_len = p->mod->structs[sid].name_len;

                *out_kind = RS_TY_STRUCT;

                *out_sid = sid;

                return 1;

            }

            int eid = rs_find_enum(p->mod, res.mangled, res.mlen);

            if (eid >= 0) {

                *out_name = p->mod->enums[eid].name;

                *out_len = p->mod->enums[eid].name_len;

                *out_kind = RS_TY_ENUM;

                *out_sid = eid;

                return 1;

            }

            return 0;

        }

        if (res.kind == RS_MG_ITEM_ALIAS) {

            for (size_t ai = 0; ai < s_type_alias_count; ai++) {

                if (s_type_aliases[ai].len != res.mlen ||

                    memcmp(s_type_aliases[ai].name, res.mangled, res.mlen) != 0)

                    continue;

                RsTypeKind kind = s_type_aliases[ai].type;

                int sid = s_type_aliases[ai].struct_id;

                *out_kind = kind;

                *out_sid = sid;

                if (kind == RS_TY_STRUCT && sid >= 0 &&

                    (size_t)sid < p->mod->struct_count) {

                    *out_name = p->mod->structs[sid].name;

                    *out_len = p->mod->structs[sid].name_len;

                } else if (kind == RS_TY_ENUM && sid >= 0 &&

                           (size_t)sid < p->mod->enum_count) {

                    *out_name = p->mod->enums[sid].name;

                    *out_len = p->mod->enums[sid].name_len;

                } else {

                    const char *tn = rs_type_name(kind);

                    *out_name = tn;

                    *out_len = strlen(tn);

                }

                return 1;

            }

            return 0;

        }

        if (path->count >= 2 &&

            (mg_text_eq(path->segs[0], path->lens[0], "core") ||

             mg_text_eq(path->segs[0], path->lens[0], "std") ||

             mg_text_eq(path->segs[0], path->lens[0], "alloc"))) {

            const char *last = path->segs[path->count - 1];

            size_t last_len = path->lens[path->count - 1];

            RsTypeKind prim = rs_parse_type_name(last, last_len);

            if (prim != RS_TY_INFER) {

                *out_name = last;

                *out_len = last_len;

                *out_kind = prim;

                *out_sid = -1;

                return 1;

            }

            int sid = rs_find_struct(p->mod, last, last_len);

            if (sid >= 0) {

                *out_name = p->mod->structs[sid].name;

                *out_len = p->mod->structs[sid].name_len;

                *out_kind = RS_TY_STRUCT;

                *out_sid = sid;

                return 1;

            }

            int eid = rs_find_enum(p->mod, last, last_len);

            if (eid >= 0) {

                *out_name = p->mod->enums[eid].name;

                *out_len = p->mod->enums[eid].name_len;

                *out_kind = RS_TY_ENUM;

                *out_sid = eid;

                return 1;

            }

        }

        return 0;

    }

    if (path->count >= 2 &&

        (mg_text_eq(path->segs[0], path->lens[0], "core") ||

         mg_text_eq(path->segs[0], path->lens[0], "std") ||

         (mg_text_eq(path->segs[0], path->lens[0], "alloc") &&

          !(g_cf.cli_flags & CLI_VERILOG)))) {

        const char *last = path->segs[path->count - 1];

        size_t last_len = path->lens[path->count - 1];

        RsTypeKind prim = rs_parse_type_name(last, last_len);

        if (prim != RS_TY_INFER) {

            *out_name = last;

            *out_len = last_len;

            *out_kind = prim;

            *out_sid = -1;

            return 1;

        }

        int sid = rs_find_struct(p->mod, last, last_len);

        if (sid >= 0) {

            *out_name = p->mod->structs[sid].name;

            *out_len = p->mod->structs[sid].name_len;

            *out_kind = RS_TY_STRUCT;

            *out_sid = sid;

            return 1;

        }

        int eid = rs_find_enum(p->mod, last, last_len);

        if (eid >= 0) {

            *out_name = p->mod->enums[eid].name;

            *out_len = p->mod->enums[eid].name_len;

            *out_kind = RS_TY_ENUM;

            *out_sid = eid;

            return 1;

        }

    }

    if (path->count == 1) {

        const char *name = path->segs[0];

        size_t len = path->lens[0];

        RsTypeKind prim = rs_parse_type_name(name, len);

        if (prim != RS_TY_INFER) {

            *out_name = name;

            *out_len = len;

            *out_kind = prim;

            *out_sid = -1;

            return 1;

        }

        if (s_impl_self_name && len == 4 && memcmp(name, "Self", 4) == 0) {

            RsTypeKind self_prim = rs_parse_type_name(s_impl_self_name,

                                                      s_impl_self_len);

            if (self_prim != RS_TY_INFER) {

                const char *sn = rs_type_name(self_prim);

                *out_name = sn;

                *out_len = strlen(sn);

                *out_kind = self_prim;

                *out_sid = -1;

                return 1;

            }

            int sid = rs_find_struct(p->mod, s_impl_self_name, s_impl_self_len);

            if (sid >= 0) {

                *out_name = p->mod->structs[sid].name;

                *out_len = p->mod->structs[sid].name_len;

                *out_kind = RS_TY_STRUCT;

                *out_sid = sid;

                return 1;

            }

            int eid = rs_find_enum(p->mod, s_impl_self_name, s_impl_self_len);

            if (eid >= 0) {

                *out_name = p->mod->enums[eid].name;

                *out_len = p->mod->enums[eid].name_len;

                *out_kind = RS_TY_ENUM;

                *out_sid = eid;

                return 1;

            }

        }

        int sid = rs_find_struct(p->mod, name, len);

        if (sid >= 0) {

            *out_name = p->mod->structs[sid].name;

            *out_len = p->mod->structs[sid].name_len;

            *out_kind = RS_TY_STRUCT;

            *out_sid = sid;

            return 1;

        }

        int eid = rs_find_enum(p->mod, name, len);

        if (eid >= 0) {

            *out_name = p->mod->enums[eid].name;

            *out_len = p->mod->enums[eid].name_len;

            *out_kind = RS_TY_ENUM;

            *out_sid = eid;

            return 1;

        }

    }

    return 0;

}



static RsExpr *finish_path_expr(RsParser *p, MgPath *path, RsSpan span) {

    if (path->count >= 2 && cur(p)->kind == RS_TOK_LPAREN &&
        path->lens[path->count - 1] == 5 &&
        memcmp(path->segs[path->count - 1], "spawn", 5) == 0 &&
        path->lens[path->count - 2] == 6 &&
        memcmp(path->segs[path->count - 2], "thread", 6) == 0) {
        advance(p);
        RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);
        ce->struct_id = -1;
        ce->u.call.name = "__cf_thread_spawn";
        ce->u.call.name_len = 17;
        parse_call_args_list(p, &ce->u.call.args);
        return ce;
    }

    if (path->count >= 2 && cur(p)->kind == RS_TOK_LPAREN) {

        const char *mem = path->segs[path->count - 1];

        size_t meml = path->lens[path->count - 1];

        const char *tn = path->segs[path->count - 2];

        size_t tnl = path->lens[path->count - 2];

        bool atomic_ctor =

            tnl >= 6 && memcmp(tn, "Atomic", 6) == 0 &&

            ((meml == 3 && memcmp(mem, "new", 3) == 0) ||

             (meml == 4 && memcmp(mem, "from", 4) == 0));

        if (atomic_ctor) {

            advance(p);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            e->struct_id = -1;

            e->u.path.type_name = tn;

            e->u.path.type_len = tnl;

            e->u.path.member = mem;

            e->u.path.member_len = meml;

            e->u.path.is_call = true;

            parse_call_args_list(p, &e->u.path.args);

            return e;

        }

    }

    if (path->count == 2 &&

        mg_text_eq(path->segs[0], path->lens[0], "Cow") &&

        (mg_text_eq(path->segs[1], path->lens[1], "Borrowed") ||

         mg_text_eq(path->segs[1], path->lens[1], "Owned")) &&

        cur(p)->kind == RS_TOK_LPAREN) {

        advance(p);

        RsExpr *arg = parse_expr(p);

        while (match(p, RS_TOK_COMMA) && cur(p)->kind != RS_TOK_RPAREN)

            (void)parse_expr(p);

        expect(p, RS_TOK_RPAREN);

        return arg;

    }

    MgPath local_resolved;

    bool try_local_import = path->count >= 2 ||

        (path->count == 1 &&

         !parse_local_shadowed(path->segs[0], path->lens[0]));

    if (try_local_import) {

        for (size_t li = p->mod->local_import_count; li > 0; li--) {

            const RsLocalImport *imp = &p->mod->local_imports[li - 1];

            if (imp->path_count == 0 || imp->module != s_parse_module_id ||

                !parse_import_scope_visible(imp->scope) ||

                imp->alias_len != path->lens[0] ||

                memcmp(imp->alias, path->segs[0], path->lens[0]) != 0)

                continue;

            memset(&local_resolved, 0, sizeof(local_resolved));

            for (size_t si = 0; si < imp->path_count && local_resolved.count < RS_MG_MAX_PATH; si++) {

                local_resolved.segs[local_resolved.count] = imp->path_segs[si];

                local_resolved.lens[local_resolved.count] = imp->path_lens[si];

                local_resolved.count++;

            }

            for (size_t si = 1; si < path->count && local_resolved.count < RS_MG_MAX_PATH; si++) {

                local_resolved.segs[local_resolved.count] = path->segs[si];

                local_resolved.lens[local_resolved.count] = path->lens[si];

                local_resolved.count++;

            }

            if (path->count == 1) {

                RsMgResolved imp_res;

                char ierr[192];

                ierr[0] = '\0';

                int irc = mg_lookup_path_ns(s_parse_module_id,

                                            local_resolved.segs,

                                            local_resolved.lens,

                                            local_resolved.count, 1,

                                            &imp_res, ierr, sizeof(ierr));

                if (irc <= 0)

                    irc = mg_lookup_path(s_parse_module_id,

                                         local_resolved.segs,

                                         local_resolved.lens,

                                         local_resolved.count,

                                         &imp_res, ierr, sizeof(ierr));

                if (irc > 0 &&

                    (imp_res.kind == RS_MG_ITEM_ENUM ||

                     imp_res.kind == RS_MG_ITEM_TRAIT ||

                     imp_res.kind == RS_MG_ITEM_MODULE ||

                     imp_res.kind == RS_MG_ITEM_ALIAS))

                    continue;

            }

            path = &local_resolved;

            break;

        }

    }

    if (path->count == 2) {

        RsTypeKind pty0 = rs_parse_type_name(path->segs[0], path->lens[0]);

        if (pty0 != RS_TY_INFER) {

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            e->struct_id = -1;

            e->u.path.type_name = path->segs[0];

            e->u.path.type_len = path->lens[0];

            e->u.path.member = path->segs[1];

            e->u.path.member_len = path->lens[1];

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                e->u.path.is_call = true;

                parse_call_args_list(p, &e->u.path.args);

            }

            return e;

        }

    }

    if (path->count >= 2 && cur(p)->kind == RS_TOK_LPAREN) {

        const char *tn = path->segs[path->count - 2];

        size_t tnl = path->lens[path->count - 2];

        const char *mn = path->segs[path->count - 1];

        size_t mnl = path->lens[path->count - 1];

        bool is_nz = nonzero_prim_type(tn, tnl) != RS_TY_INFER;

        bool is_unchecked = mnl == 13 && memcmp(mn, "new_unchecked", 13) == 0;

        bool is_new = mnl == 3 && memcmp(mn, "new", 3) == 0;

        if (is_nz && (is_unchecked || is_new)) {

            advance(p);

            RsExprList args;

            memset(&args, 0, sizeof(args));

            parse_call_args_list(p, &args);

            if (args.count >= 1) {

                if (is_unchecked) return args.items[0];

                RsExpr *call = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                call->u.call.name = "Some";

                call->u.call.name_len = 4;

                rs_expr_list_push(&p->mod->arena, &call->u.call.args,

                                  args.items[0]);

                call->struct_id = -1;

                return call;

            }

        }

    }

    if (path->count == 2 &&

        path->lens[1] == 7 && memcmp(path->segs[1], "default", 7) == 0 &&

        path->lens[0] == 7 && memcmp(path->segs[0], "Default", 7) == 0) {

        if (match(p, RS_TOK_LPAREN)) expect(p, RS_TOK_RPAREN);

        RsExpr *de = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

        de->type = RS_TY_INFER;

        de->struct_id = -1;

        return de;

    }

    if (path->count == 2 &&

        path->lens[1] == 7 && memcmp(path->segs[1], "default", 7) == 0 &&

        cur(p)->kind == RS_TOK_LPAREN) {

        bool is_default_trait = path->lens[0] == 7 &&

                                memcmp(path->segs[0], "Default", 7) == 0;

        if (is_default_trait) {

            advance(p);

            expect(p, RS_TOK_RPAREN);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

            e->type = RS_TY_INFER;

            e->struct_id = -1;

            return e;

        }

        MgPath tp;

        memset(&tp, 0, sizeof(tp));

        tp.segs[0] = path->segs[0];

        tp.lens[0] = path->lens[0];

        tp.count = 1;

        const char *tn = NULL;

        size_t tl = 0;

        RsTypeKind tk = RS_TY_INFER;

        int tsid = -1;

        if (resolve_type_prefix(p, &tp, span, &tn, &tl, &tk, &tsid)) {

            advance(p);

            expect(p, RS_TOK_RPAREN);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

            e->type = tk;

            e->struct_id = tsid;

            return e;

        }

        if (s_active_tps && s_active_tp_count > 0 && s_active_subst) {

            for (size_t i = 0; i < s_active_tp_count; i++) {

                if (!s_active_tps[i].is_const &&

                    s_active_tps[i].len == path->lens[0] &&

                    memcmp(s_active_tps[i].name, path->segs[0], path->lens[0]) == 0) {

                    advance(p);

                    expect(p, RS_TOK_RPAREN);

                    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                    e->type = s_active_subst_types[i];

                    e->struct_id = s_active_subst_sids[i];

                    e->elem_type = s_active_subst_elem_types[i];

                    e->elem_struct_id = s_active_subst_elem_sids[i];

                    e->array_len = s_active_subst_arr_lens[i];

                    return e;

                }

            }

        }

    }

    char raw[256];

    rs_join_path(raw, sizeof(raw), path->segs, path->lens, path->count);

    if (path->count == 1) {

        const char *name = path->segs[0];

        size_t len = path->lens[0];

        for (size_t ti = 0; s_active_tps && ti < s_active_tp_count; ti++) {

            if (s_active_tps[ti].is_const &&

                s_active_tps[ti].len == len &&

                memcmp(s_active_tps[ti].name, name, len) == 0) {

                size_t cval = (s_active_subst && ti < 8) ? s_active_subst_consts[ti] : 0;

                RsTypeKind cty = (s_active_subst && ti < 8) ? s_active_subst_types[ti] : RS_TY_USIZE;

                if (cty == RS_TY_BOOL) {

                    RsExpr *be = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);

                    be->type = RS_TY_BOOL;

                    be->u.bool_val = cval != 0;

                    return be;

                }

                RsExpr *ie = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);

                ie->type = RS_TY_USIZE;

                ie->u.int_lit.val = (int64_t)cval;

                ie->u.int_lit.suffix = RS_TY_USIZE;

                return ie;

            }

        }

        for (size_t ti = 0; s_active_fn_tps && ti < s_active_fn_tp_count; ti++) {

            if (s_active_fn_tps[ti].is_const &&

                s_active_fn_tps[ti].len == len &&

                memcmp(s_active_fn_tps[ti].name, name, len) == 0) {

                RsExpr *ie = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);

                ie->type = RS_TY_USIZE;

                ie->u.int_lit.val = 0;

                ie->u.int_lit.suffix = RS_TY_USIZE;

                return ie;

            }

        }

        const RsClosureAlias *ca = find_closure_alias(name, len);

        if (ca && !parse_local_shadowed(name, len)) {

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            e->u.var.name = ca->fn_name;

            e->u.var.len = ca->fn_len;

            e->struct_id = -1;

            return e;

        }

        for (size_t li = p->mod->local_import_count; li > 0; li--) {

            const RsLocalImport *imp = &p->mod->local_imports[li - 1];

            if (imp->path_count == 0 || imp->module != s_parse_module_id ||

                !parse_import_scope_visible(imp->scope) || imp->alias_len != 1 ||

                imp->alias[0] != '*')

                continue;

            MgPath ep;

            memset(&ep, 0, sizeof(ep));

            for (size_t si = 0; si < imp->path_count && si < RS_MG_MAX_PATH; si++) {

                ep.segs[ep.count] = imp->path_segs[si];

                ep.lens[ep.count] = imp->path_lens[si];

                ep.count++;

            }

            RsMgResolved eres;

            char eerr[192];

            eerr[0] = '\0';

            if (mg_lookup_path(s_parse_module_id, ep.segs, ep.lens,

                               ep.count, &eres, eerr, sizeof(eerr)) <= 0 ||

                eres.kind != RS_MG_ITEM_ENUM)

                continue;

            int eid = rs_find_enum(p->mod, eres.mangled, eres.mlen);

            if (eid < 0) continue;

            int vid = rs_find_enum_variant(&p->mod->enums[eid], name, len);

            if (vid < 0) continue;

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            e->struct_id = -1;

            e->u.path.type_name = p->mod->enums[eid].name;

            e->u.path.type_len = p->mod->enums[eid].name_len;

            e->u.path.member = name;

            e->u.path.member_len = len;

            e->type = RS_TY_ENUM;

            e->struct_id = eid;

            if (cur(p)->kind == RS_TOK_LBRACE &&

                p->mod->enums[eid].variants[vid].is_struct_variant) {

                int psid2 = p->mod->enums[eid].variants[vid].payload_struct_id;

                RsExpr *lit = parse_struct_lit_body(p, psid2, e->u.path.type_name,

                                                    e->u.path.type_len, span);

                e->u.path.is_struct_lit = true;

                e->u.path.fields = lit->u.struct_lit.fields;

                e->u.path.field_count = lit->u.struct_lit.field_count;

                return e;

            }

            if (cur(p)->kind == RS_TOK_LPAREN &&

                p->mod->enums[eid].variants[vid].has_payload) {

                advance(p);

                e->u.path.is_call = true;

                parse_call_args_list(p, &e->u.path.args);

                return e;

            }

            return e;

        }

        if (parse_local_shadowed(name, len)) {

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                e->u.call.name = name;

                e->u.call.name_len = len;

                parse_call_args_list(p, &e->u.call.args);

                return e;

            }

            const RsMgVarAlias *va = mg_find_var_alias(s_parse_module_id, name, len);

            if (va) {

                RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                pe->u.path.type_name = va->enum_name;

                pe->u.path.type_len = va->enum_len;

                pe->u.path.member = va->var_name;

                pe->u.path.member_len = va->var_len;

                pe->u.path.is_call = false;

                pe->struct_id = -1;

                int veid = rs_find_enum(p->mod, va->enum_name, va->enum_len);

                if (veid >= 0) {

                    int vvid = rs_find_enum_variant(&p->mod->enums[veid],

                                                    va->var_name, va->var_len);

                    if (vvid >= 0 && cur(p)->kind == RS_TOK_LBRACE &&

                        p->mod->enums[veid].variants[vvid].is_struct_variant) {

                        int psid2 = p->mod->enums[veid].variants[vvid].payload_struct_id;

                        RsExpr *lit = parse_struct_lit_body(p, psid2, va->enum_name,

                                                            va->enum_len, span);

                        pe->u.path.is_struct_lit = true;

                        pe->u.path.fields = lit->u.struct_lit.fields;

                        pe->u.path.field_count = lit->u.struct_lit.field_count;

                        pe->type = RS_TY_ENUM;

                        pe->struct_id = veid;

                    } else if (vvid >= 0 && cur(p)->kind == RS_TOK_LPAREN &&

                               p->mod->enums[veid].variants[vvid].has_payload) {

                        advance(p);

                        pe->u.path.is_call = true;

                        parse_call_args_list(p, &pe->u.path.args);

                    }

                }

                return pe;

            }

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            e->u.var.name = name;

            e->u.var.len = len;

            e->struct_id = -1;

            return e;

        }

        if (s_impl_self_name && len == 4 && memcmp(name, "Self", 4) == 0) {

            int sid = rs_find_struct(p->mod, s_impl_self_name, s_impl_self_len);

            if (sid >= 0 && cur(p)->kind == RS_TOK_LBRACE)

                return parse_struct_lit_body(p, sid, s_impl_self_name,

                                             s_impl_self_len, span);

            if (sid >= 0 && cur(p)->kind == RS_TOK_LPAREN)

                return parse_tuple_struct_lit_body(p, sid, s_impl_self_name,

                                                   s_impl_self_len, span);

            if (sid >= 0) {

                RsExpr *se = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                se->type = RS_TY_PTR;

                se->struct_id = -1;

                return se;

            }

        }

    }

    if (path->count == 1 && !parse_local_shadowed(path->segs[0], path->lens[0])) {

        /* Top-level glob-imported variants used as bare constructors:

         * `Variant(payload)` and unit `Variant`. */

        for (int ui = 0; ui < s_mg.use_count; ui++) {

            const RsMgUse *gu = &s_mg.uses[ui];

            if (!gu->is_glob || !gu->resolved ||

                gu->module != s_parse_module_id || gu->seg_count == 0)

                continue;

            const char *eseg = gu->segs[gu->seg_count - 1];

            size_t elen = gu->lens[gu->seg_count - 1];

            int geid = rs_find_enum(p->mod, eseg, elen);

            for (size_t ei2 = 0; geid < 0 && ei2 < p->mod->enum_count; ei2++) {

                const RsEnumDef *ed2 = &p->mod->enums[ei2];

                if (ed2->name_len >= elen &&

                    memcmp(ed2->name + ed2->name_len - elen, eseg, elen) == 0 &&

                    (ed2->name_len == elen ||

                     ed2->name[ed2->name_len - elen - 1] == '_' ||

                     ed2->name[ed2->name_len - elen - 1] == ':'))

                    geid = (int)ei2;

            }

            if (geid < 0) continue;

            int gvid = rs_find_enum_variant(&p->mod->enums[geid],

                                            path->segs[0], path->lens[0]);

            if (gvid < 0) continue;

            const RsEnumVariant *gv = &p->mod->enums[geid].variants[gvid];

            if (gv->is_struct_variant) break;

            if (cur(p)->kind == RS_TOK_LPAREN && gv->has_payload) {

                const RsEnumDef *ged = &p->mod->enums[geid];

                RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                pe->u.path.type_name = ged->name;

                pe->u.path.type_len = ged->name_len;

                pe->u.path.member = gv->name;

                pe->u.path.member_len = gv->name_len;

                pe->struct_id = -1;

                pe->type = RS_TY_ENUM;

                pe->struct_id = geid;

                advance(p);

                pe->u.path.is_call = true;

                parse_call_args_list(p, &pe->u.path.args);

                return pe;

            }

            if (!gv->has_payload && cur(p)->kind != RS_TOK_LPAREN) {

                const RsEnumDef *ged = &p->mod->enums[geid];

                RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                pe->u.path.type_name = ged->name;

                pe->u.path.type_len = ged->name_len;

                pe->u.path.member = gv->name;

                pe->u.path.member_len = gv->name_len;

                pe->u.path.is_call = false;

                pe->struct_id = -1;

                pe->type = RS_TY_ENUM;

                pe->struct_id = geid;

                return pe;

            }

            break;

        }

    }

    if (path->count == 1 && cur(p)->kind == RS_TOK_LBRACE) {

        const char *stn = NULL;

        size_t stl = 0;

        RsTypeKind stk = RS_TY_INFER;

        int stsid = -1;

        {

            const RsMgVarAlias *va = mg_find_var_alias(s_parse_module_id,

                                                        path->segs[0],

                                                        path->lens[0]);

            if (!va && !parse_local_shadowed(path->segs[0], path->lens[0])) {

                /* A top-level glob import (`use Enum::*`) brings variants

                 * into scope; their aliases can only be resolved now that

                 * the enum definition itself has been parsed. */

                for (int ui = 0; ui < s_mg.use_count; ui++) {

                    const RsMgUse *gu = &s_mg.uses[ui];

                    if (!gu->is_glob || !gu->resolved ||

                        gu->module != s_parse_module_id || gu->seg_count == 0)

                        continue;

                    const char *eseg = gu->segs[gu->seg_count - 1];

                    size_t elen = gu->lens[gu->seg_count - 1];

                    int geid = rs_find_enum(p->mod, eseg, elen);

                    for (size_t ei2 = 0; geid < 0 && ei2 < p->mod->enum_count; ei2++) {

                        const RsEnumDef *ed2 = &p->mod->enums[ei2];

                        if (ed2->name_len >= elen &&

                            memcmp(ed2->name + ed2->name_len - elen, eseg, elen) == 0 &&

                            (ed2->name_len == elen ||

                             ed2->name[ed2->name_len - elen - 1] == '_' ||

                             ed2->name[ed2->name_len - elen - 1] == ':'))

                            geid = (int)ei2;

                    }

                    if (geid < 0) continue;

                    int gvid = rs_find_enum_variant(&p->mod->enums[geid],

                                                    path->segs[0],

                                                    path->lens[0]);

                    if (gvid >= 0 &&

                        p->mod->enums[geid].variants[gvid].is_struct_variant) {

                        const RsEnumDef *ged = &p->mod->enums[geid];

                        RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                        pe->u.path.type_name = ged->name;

                        pe->u.path.type_len = ged->name_len;

                        pe->u.path.member = ged->variants[gvid].name;

                        pe->u.path.member_len = ged->variants[gvid].name_len;

                        pe->u.path.is_call = false;

                        pe->struct_id = -1;

                        int psid2 = ged->variants[gvid].payload_struct_id;

                        RsExpr *lit = parse_struct_lit_body(p, psid2, ged->name,

                                                            ged->name_len, span);

                        pe->u.path.is_struct_lit = true;

                        pe->u.path.fields = lit->u.struct_lit.fields;

                        pe->u.path.field_count = lit->u.struct_lit.field_count;

                        /* Patterns keep the struct-literal shape; the

                         * pattern walker reads fields from PATH nodes. */

                        pe->type = RS_TY_ENUM;

                        pe->struct_id = geid;

                        return pe;

                    }

                }

            }

            if (va && !parse_local_shadowed(path->segs[0], path->lens[0])) {

                int veid = rs_find_enum(p->mod, va->enum_name, va->enum_len);

                if (veid >= 0) {

                    int vvid = rs_find_enum_variant(&p->mod->enums[veid],

                                                    va->var_name, va->var_len);

                    if (vvid >= 0 &&

                        p->mod->enums[veid].variants[vvid].is_struct_variant) {

                        RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                        pe->u.path.type_name = va->enum_name;

                        pe->u.path.type_len = va->enum_len;

                        pe->u.path.member = va->var_name;

                        pe->u.path.member_len = va->var_len;

                        pe->u.path.is_call = false;

                        pe->struct_id = -1;

                        int psid2 = p->mod->enums[veid].variants[vvid].payload_struct_id;

                        RsExpr *lit = parse_struct_lit_body(p, psid2, va->enum_name,

                                                            va->enum_len, span);

                        pe->u.path.is_struct_lit = true;

                        pe->u.path.fields = lit->u.struct_lit.fields;

                        pe->u.path.field_count = lit->u.struct_lit.field_count;

                        pe->type = RS_TY_ENUM;

                        pe->struct_id = veid;

                        return pe;

                    }

                }

            }

        }

        if (!s_no_struct_lit &&
            resolve_type_prefix(p, path, span, &stn, &stl, &stk, &stsid) &&

            stk == RS_TY_STRUCT && stsid >= 0) {

            if (p->mod->structs[stsid].type_param_count > 0 &&

                s_impl_self_name && s_impl_self_len > 0) {

                int isid = rs_find_struct(p->mod, s_impl_self_name,

                                          s_impl_self_len);

                if (isid >= 0 && isid < (int)p->mod->struct_count &&

                    p->mod->structs[isid].is_instance &&

                    p->mod->structs[isid].template_sid == stsid) {

                    stsid = isid;

                    stn = p->mod->structs[isid].name;

                    stl = p->mod->structs[isid].name_len;

                }

            }

            if (cur(p)->kind == RS_TOK_LPAREN)
                return parse_tuple_struct_lit_body(p, stsid, stn, stl, span);

            return parse_struct_lit_body(p, stsid, stn, stl, span);

        }

    }

    RsMgResolved full;

    char err[192];

    err[0] = '\0';

    int rc = mg_lookup_path_ns(s_parse_module_id, path->segs, path->lens,

                               path->count, 1, &full, err, sizeof(err));

    if (rc == 0) {

        err[0] = '\0';

        rc = mg_lookup_path(s_parse_module_id, path->segs, path->lens,

                            path->count, &full, err, sizeof(err));

    }

    if (rc < 0)

        cf_micro_diag_error_at(span.line, span.col, "%s",

                               err[0] ? err : "invalid path");

    bool builtin_has_synth_type =

        path->count >= 2 &&

        (rs_find_enum(p->mod, path->segs[0], path->lens[0]) >= 0 ||

         rs_find_struct(p->mod, path->segs[0], path->lens[0]) >= 0);

    bool builtin_module_type_path =

        full.kind == RS_MG_ITEM_BUILTIN && path->count >= 2 &&

        (mg_text_eq(path->segs[0], path->lens[0], "core") ||

         mg_text_eq(path->segs[0], path->lens[0], "std") ||

         mg_text_eq(path->segs[0], path->lens[0], "alloc"));

    bool builtin_type_member_path = false;

    if (full.kind == RS_MG_ITEM_BUILTIN && path->count >= 3) {

        MgPath bpre = *path;

        bpre.count--;

        const char *btn = NULL;

        size_t btl = 0;

        RsTypeKind btk = RS_TY_INFER;

        int btsid = -1;

        if (resolve_type_prefix(p, &bpre, span, &btn, &btl, &btk, &btsid))

            builtin_type_member_path = true;

    }

    bool is_std_env_var = false;

    const char *env_synth = NULL;

    size_t env_synth_len = 0;

    if (rc > 0 && full.kind == RS_MG_ITEM_BUILTIN && path->count >= 2 &&

        path->lens[path->count - 2] == 3 &&

        memcmp(path->segs[path->count - 2], "env", 3) == 0 &&

        (path->count == 2 ||

         (path->lens[0] == 3 && memcmp(path->segs[0], "std", 3) == 0))) {

        const char *last = path->segs[path->count - 1];
        size_t ll = path->lens[path->count - 1];
        if (ll == 3 && memcmp(last, "var", 3) == 0) {
            env_synth = "__cf_std_env_var";
            env_synth_len = 16;
        } else if (ll == 6 && memcmp(last, "var_os", 6) == 0) {
            env_synth = "__cf_env_var_os";
            env_synth_len = 15;
        } else if ((ll == 4 && memcmp(last, "vars", 4) == 0) ||
                   (ll == 7 && memcmp(last, "vars_os", 7) == 0)) {
            env_synth = "__cf_env_vars";
            env_synth_len = 13;
        }
        is_std_env_var = env_synth != NULL;

    }

    if (is_std_env_var && cur(p)->kind == RS_TOK_LPAREN) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

        e->u.call.name = env_synth;

        e->u.call.name_len = env_synth_len;

        parse_call_args_list(p, &e->u.call.args);

        return e;

    }

    if (rc > 0 && !builtin_has_synth_type && !builtin_module_type_path &&

        !builtin_type_member_path) {

        if (full.kind == RS_MG_ITEM_FN) {

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                e->u.call.name = full.mangled;

                e->u.call.name_len = full.mlen;

                parse_call_args_list(p, &e->u.call.args);

                return e;

            }

            if (path->count == 1) {

                const RsMgVarAlias *va = mg_find_var_alias(s_parse_module_id, path->segs[0], path->lens[0]);

                if (va) {

                    RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                    pe->u.path.type_name = va->enum_name;

                    pe->u.path.type_len = va->enum_len;

                    pe->u.path.member = va->var_name;

                    pe->u.path.member_len = va->var_len;

                    pe->u.path.is_call = false;

                    pe->struct_id = -1;

                    return pe;

                }

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

                e->u.var.name = full.mangled;

                e->u.var.len = full.mlen;

                e->struct_id = -1;

                return e;

            }

            RsExpr *fe = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            fe->u.var.name = full.mangled;

            fe->u.var.len = full.mlen;

            fe->struct_id = -1;

            return fe;

        }

        if (full.kind == RS_MG_ITEM_CONST) {

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            e->u.var.name = full.mangled;

            e->u.var.len = full.mlen;

            e->struct_id = -1;

            return e;

        }

        if (full.kind == RS_MG_ITEM_BUILTIN) {

            if (path->count >= 2 &&

                !mg_text_eq(path->segs[0], path->lens[0], "core") &&

                !mg_text_eq(path->segs[0], path->lens[0], "std") &&

                !mg_text_eq(path->segs[0], path->lens[0], "alloc") &&

                cur(p)->kind == RS_TOK_LPAREN) {

                if (s_parsing_pattern) {

                    advance(p);

                    RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                    pe->struct_id = -1;

                    pe->u.path.type_name = path->segs[path->count - 2];

                    pe->u.path.type_len = path->lens[path->count - 2];

                    pe->u.path.member = path->segs[path->count - 1];

                    pe->u.path.member_len = path->lens[path->count - 1];

                    pe->u.path.is_call = true;

                    parse_call_args_list(p, &pe->u.path.args);

                    return pe;

                }

                advance(p);

                RsExpr *dummy = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                parse_call_args_list(p, &dummy->u.call.args);

                if (path->count == 2 && path->lens[0] == 3 &&

                    memcmp(path->segs[0], "Pin", 3) == 0 &&

                    ((path->lens[1] == 3 && memcmp(path->segs[1], "new", 3) == 0) ||

                     (path->lens[1] == 13 &&

                      memcmp(path->segs[1], "new_unchecked", 13) == 0)) &&

                    dummy->u.call.args.count >= 1)

                    return dummy->u.call.args.items[0];

                if (path->count >= 2 && dummy->u.call.args.count >= 1) {

                    const char *wt = path->segs[path->count - 2];

                    size_t wl = path->lens[path->count - 2];

                    const char *mt = path->segs[path->count - 1];

                    size_t ml = path->lens[path->count - 1];

                    bool md = wl == 12 && memcmp(wt, "ManuallyDrop", 12) == 0;

                    bool mu = wl == 11 && memcmp(wt, "MaybeUninit", 11) == 0;

                    bool nn = wl == 7 && memcmp(wt, "NonNull", 7) == 0;

                    if (nn && ((ml == 4 && memcmp(mt, "from", 4) == 0) ||

                               (ml == 13 && memcmp(mt, "new_unchecked", 13) == 0)))

                        return dummy->u.call.args.items[0];

                    bool new_m = (ml == 3 && memcmp(mt, "new", 3) == 0) ||

                                 (ml == 11 && memcmp(mt, "assume_init", 11) == 0);

                    if ((md && ml == 3 && memcmp(mt, "new", 3) == 0) ||

                        (mu && new_m))

                        return dummy->u.call.args.items[0];

                    if (md && ml == 4 && memcmp(mt, "take", 4) == 0) {

                        RsExpr *d = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, span);

                        d->u.unary.op = RS_UN_DEREF;

                        d->u.unary.operand = dummy->u.call.args.items[0];

                        d->struct_id = -1;

                        return d;

                    }

                }

                RS_SHIM(RS_SHIM_PARSER_ASSOC_PATH_PLACEHOLDER, span);

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                e->struct_id = -1;

                return e;

            }

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                e->u.call.name = full.mangled;

                e->u.call.name_len = full.mlen;

                parse_call_args_list(p, &e->u.call.args);

                return e;

            }

            if (path->count >= 2 &&

                !mg_text_eq(path->segs[0], path->lens[0], "core") &&

                !mg_text_eq(path->segs[0], path->lens[0], "std") &&

                !mg_text_eq(path->segs[0], path->lens[0], "alloc")) {

                /* Builtin associated function used as a value (e.g.

                 * Pin::get_mut passed to Iterator::map). Prefer the real

                 * function item when the impl was already parsed. */

                const char *atn = path->segs[path->count - 2];

                size_t atl = path->lens[path->count - 2];

                const char *amn = path->segs[path->count - 1];

                size_t aml = path->lens[path->count - 1];

                for (size_t fi = 0; fi < p->mod->fn_count; fi++) {

                    const RsFn *cf = &p->mod->fns[fi];

                    if (cf->name_len < atl + 2 + aml) continue;

                    if (memcmp(cf->name + cf->name_len - aml, amn, aml) != 0)

                        continue;

                    if (cf->name[cf->name_len - aml - 1] != '_' ||

                        cf->name[cf->name_len - aml - 2] != '_')

                        continue;

                    size_t pos = cf->name_len - aml - 2;

                    if (pos < atl || memcmp(cf->name + pos - atl, atn, atl) != 0)

                        continue;

                    RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

                    ve->u.var.name = cf->name;

                    ve->u.var.len = cf->name_len;

                    ve->struct_id = -1;

                    return ve;

                }

                RS_SHIM(RS_SHIM_PARSER_ASSOC_PATH_PLACEHOLDER, span);

                RsExpr *de = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                de->struct_id = -1;

                return de;

            }

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            e->u.var.name = full.mangled;

            e->u.var.len = full.mlen;

            e->struct_id = -1;

            return e;

        }

        if (full.kind == RS_MG_ITEM_STRUCT) {

            if (cur(p)->kind == RS_TOK_LPAREN) {

                /* A free fn sharing the struct's name wins the call

                 * (`fn cat(...) -> cat` used as `cat(x)`). */

                bool has_same_named_fn = false;

                for (size_t fi9 = 0; fi9 < p->mod->fn_count; fi9++)

                    if (p->mod->fns[fi9].name_len == full.mlen &&

                        memcmp(p->mod->fns[fi9].name, full.mangled, full.mlen) == 0) {

                        has_same_named_fn = true;

                        break;

                    }

                if (has_same_named_fn) {

                    advance(p);

                    RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                    ce->u.call.name = full.mangled;

                    ce->u.call.name_len = full.mlen;

                    parse_call_args_list(p, &ce->u.call.args);

                    ce->struct_id = -1;

                    return ce;

                }

                int sid = rs_find_struct(p->mod, full.mangled, full.mlen);

                if (sid < 0)

                    cf_micro_diag_error_at(span.line, span.col,

                                           "unknown struct '%s'", raw);

                return parse_tuple_struct_lit_body(p, sid, full.mangled,

                                                   full.mlen, span);

            }

            if (!s_no_struct_lit && cur(p)->kind == RS_TOK_LBRACE) {

                int sid = rs_find_struct(p->mod, full.mangled, full.mlen);

                if (sid < 0)

                    cf_micro_diag_error_at(span.line, span.col,

                                           "unknown struct '%s'", raw);

                return parse_struct_lit_body(p, sid, full.mangled, full.mlen,

                                             span);

            }

            int unit_sid = rs_find_struct(p->mod, full.mangled, full.mlen);

            if (unit_sid >= 0 && (size_t)unit_sid < p->mod->struct_count &&

                p->mod->structs[unit_sid].field_count > 0 &&

                p->mod->structs[unit_sid].fields &&

                p->mod->structs[unit_sid].fields[0].name_len > 0 &&

                p->mod->structs[unit_sid].fields[0].name[0] == '_') {

                RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

                ce->u.var.name = p->mod->structs[unit_sid].name;

                ce->u.var.len = p->mod->structs[unit_sid].name_len;

                ce->struct_id = -1;

                return ce;

            }

            if (unit_sid >= 0 && (size_t)unit_sid < p->mod->struct_count &&

                p->mod->structs[unit_sid].field_count == 0) {

                RsExpr *ue = rs_new_expr(&p->mod->arena, RS_EXPR_STRUCT_LIT, span);

                ue->type = RS_TY_STRUCT;

                ue->struct_id = unit_sid;

                ue->u.struct_lit.name = p->mod->structs[unit_sid].name;

                ue->u.struct_lit.name_len = p->mod->structs[unit_sid].name_len;

                ue->u.struct_lit.struct_id = unit_sid;

                ue->u.struct_lit.field_count = 0;

                return ue;

            }

            /* Braced structs only occupy the type namespace. A constant with

             * the same name may exist in the value namespace. */

            const char *last = path->segs[path->count - 1];

            size_t last_len = path->lens[path->count - 1];

            for (int ii = 0; ii < s_mg.item_count; ii++) {

                RsMgItem *item = &s_mg.items[ii];

                if (item->kind == RS_MG_ITEM_CONST &&

                    item->home_module == full.home_module &&

                    item->len == last_len &&

                    memcmp(item->name, last, last_len) == 0) {

                    RsExpr *cv = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

                    cv->u.var.name = item->mangled;

                    cv->u.var.len = item->mlen;

                    cv->struct_id = -1;

                    return cv;

                }

            }

            cf_micro_diag_error_at(span.line, span.col,

                                   "expected '{' after struct name '%s'", raw);

        }

        if (s_parsing_pattern && path->count == 1) {

            RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            pe->u.var.name = path->segs[0];

            pe->u.var.len = path->lens[0];

            pe->struct_id = -1;

            return pe;

        }

        cf_micro_diag_error_at(span.line, span.col, "'%s' is not a value",

                               raw);

    }

    if (path->count >= 2) {

        if (s_active_tps && s_active_tp_count > 0 && s_active_subst) {

            for (size_t i = 0; i < s_active_tp_count; i++) {

                if (!s_active_tps[i].is_const &&

                    s_active_tps[i].len == path->lens[0] &&

                    memcmp(s_active_tps[i].name, path->segs[0], path->lens[0]) == 0) {

                    if (s_active_subst_types[i] == RS_TY_ARRAY &&

                        path->count == 2 &&

                        mg_text_eq(path->segs[1], path->lens[1], "default") &&

                        match(p, RS_TOK_LPAREN)) {

                        expect(p, RS_TOK_RPAREN);

                        RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);

                        zero->type = s_active_subst_elem_types[i];

                        zero->u.int_lit.val = 0;

                        zero->u.int_lit.suffix = s_active_subst_elem_types[i];

                        RsExpr *rep = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_REPEAT, span);

                        rep->type = RS_TY_ARRAY;

                        rep->array_len = s_active_subst_arr_lens[i];

                        rep->elem_type = s_active_subst_elem_types[i];

                        rep->elem_struct_id = s_active_subst_elem_sids[i];

                        rep->u.array_repeat.val = zero;

                        rep->u.array_repeat.count = s_active_subst_arr_lens[i];

                        return rep;

                    }

                    if (s_active_subst_types[i] == RS_TY_ARRAY &&

                        path->count == 2 &&

                        mg_text_eq(path->segs[1], path->lens[1], "CAPACITY")) {

                        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);

                        e->type = RS_TY_USIZE;

                        e->u.int_lit.val = (int64_t)s_active_subst_arr_lens[i];

                        e->u.int_lit.suffix = RS_TY_USIZE;

                        return e;

                    }

                    if (path->count >= 3 &&

                        (s_active_subst_types[i] == RS_TY_STRUCT ||

                         s_active_subst_types[i] == RS_TY_ENUM) &&

                        s_active_subst_sids[i] >= 0) {

                        const char *selfn = s_active_subst_types[i] == RS_TY_STRUCT

                            ? p->mod->structs[s_active_subst_sids[i]].name

                            : p->mod->enums[s_active_subst_sids[i]].name;

                        size_t selfnl = s_active_subst_types[i] == RS_TY_STRUCT

                            ? p->mod->structs[s_active_subst_sids[i]].name_len

                            : p->mod->enums[s_active_subst_sids[i]].name_len;

                        const RsImplAssocType *assoc =

                            find_impl_assoc_type(selfn, selfnl,

                                                 path->segs[1], path->lens[1]);

                        if (assoc) {

                            const char *atn = NULL;

                            size_t atnl = 0;

                            if (assoc->type == RS_TY_STRUCT &&

                                assoc->struct_id >= 0 &&

                                (size_t)assoc->struct_id < p->mod->struct_count) {

                                atn = p->mod->structs[assoc->struct_id].name;

                                atnl = p->mod->structs[assoc->struct_id].name_len;

                            } else if (assoc->type == RS_TY_ENUM &&

                                       assoc->struct_id >= 0 &&

                                       (size_t)assoc->struct_id < p->mod->enum_count) {

                                atn = p->mod->enums[assoc->struct_id].name;

                                atnl = p->mod->enums[assoc->struct_id].name_len;

                            } else if (!rs_type_is_unresolved(assoc->type)) {

                                atn = rs_type_name(assoc->type);

                                atnl = strlen(atn);

                            }

                            if (atn && atnl > 0) {

                                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                                e->struct_id = -1;

                                e->u.path.type_name = atn;

                                e->u.path.type_len = atnl;

                                e->u.path.member = path->segs[path->count - 1];

                                e->u.path.member_len = path->lens[path->count - 1];

                                if (cur(p)->kind == RS_TOK_LPAREN) {

                                    advance(p);

                                    e->u.path.is_call = true;

                                    parse_call_args_list(p, &e->u.path.args);

                                }

                                return e;

                            }

                        }

                    }

                    if (path->count == 2) {

                        const char *mname = path->segs[1];

                        size_t mlen = path->lens[1];

                        bool is_trait_const =

                            (mlen == 4 && memcmp(mname, "ZERO", 4) == 0) ||

                            (mlen == 4 && memcmp(mname, "AUTO", 4) == 0) ||

                            (mlen == 11 && memcmp(mname, "MIN_CONTENT", 11) == 0) ||

                            (mlen == 11 && memcmp(mname, "MAX_CONTENT", 11) == 0) ||

                            (mlen == 8 && memcmp(mname, "CAPACITY", 8) == 0) ||

                            (mlen == 7 && memcmp(mname, "DEFAULT", 7) == 0);

                        if (is_trait_const) {

                            RsExpr *de = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                            de->type = s_active_subst_types[i];

                            de->struct_id = ((s_active_subst_types[i] == RS_TY_STRUCT ||

                                              s_active_subst_types[i] == RS_TY_ENUM)

                                             && s_active_subst_sids[i] >= 0)

                                                ? s_active_subst_sids[i] : -1;

                            return de;

                        }

                    }

                    if ((s_active_subst_types[i] == RS_TY_STRUCT ||

                         s_active_subst_types[i] == RS_TY_ENUM) &&

                        s_active_subst_sids[i] >= 0) {

                        int sid = s_active_subst_sids[i];

                        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                        e->struct_id = -1;

                        if (s_active_subst_types[i] == RS_TY_STRUCT) {

                            e->u.path.type_name = p->mod->structs[sid].name;

                            e->u.path.type_len = p->mod->structs[sid].name_len;

                        } else {

                            e->u.path.type_name = p->mod->enums[sid].name;

                            e->u.path.type_len = p->mod->enums[sid].name_len;

                        }

                        e->u.path.member = path->segs[path->count - 1];

                        e->u.path.member_len = path->lens[path->count - 1];

                        if (cur(p)->kind == RS_TOK_LPAREN) {

                            advance(p);

                            e->u.path.is_call = true;

                            parse_call_args_list(p, &e->u.path.args);

                        }

                        return e;

                    }

                    break;

                }

            }

        }

        MgPath prefix = *path;

        prefix.count--;

        bool active_tp_prefix = false;

        for (size_t ti = 0; s_active_fn_tps && ti < s_active_fn_tp_count; ti++) {

            if (!s_active_fn_tps[ti].is_const &&

                s_active_fn_tps[ti].len == prefix.lens[0] &&

                memcmp(s_active_fn_tps[ti].name, prefix.segs[0], prefix.lens[0]) == 0)

                active_tp_prefix = true;

        }

        for (size_t ti = 0; s_active_tps && ti < s_active_tp_count; ti++) {

            if (!s_active_tps[ti].is_const &&

                s_active_tps[ti].len == prefix.lens[0] &&

                memcmp(s_active_tps[ti].name, prefix.segs[0], prefix.lens[0]) == 0)

                active_tp_prefix = true;

        }

        if (active_tp_prefix) {

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                ce->u.call.name = "__cf_generic_trait_fn";

                ce->u.call.name_len = 21;

                parse_call_args_list(p, &ce->u.call.args);

                ce->struct_id = -1;

                return ce;

            }

            const char *tp_nm = prefix.segs[0];

            size_t tp_nl = prefix.lens[0];

            const char *mem_nm = path->segs[path->count - 1];

            size_t mem_nl = path->lens[path->count - 1];

            size_t vn_len = 26 + tp_nl + 2 + mem_nl;

            char *vn = (char *)rs_alloc(&p->mod->arena, vn_len + 1);

            int vn_n = snprintf(vn, vn_len + 1,

                                "__cf_generic_trait_const__%.*s__%.*s",

                                (int)tp_nl, tp_nm, (int)mem_nl, mem_nm);

            RsExpr *cv = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            cv->u.var.name = vn;

            cv->u.var.len = vn_n > 0 ? (size_t)vn_n : 0;

            cv->struct_id = -1;

            return cv;

        }

        RsMgResolved trait_res;

        char trait_err[192];

        trait_err[0] = '\0';

        int trait_rc = mg_lookup_path(s_parse_module_id, prefix.segs,

                                      prefix.lens, prefix.count, &trait_res,

                                      trait_err, sizeof(trait_err));

        if (trait_rc > 0 && trait_res.kind == RS_MG_ITEM_TRAIT) {

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            e->struct_id = -1;

            e->u.path.type_name = trait_res.mangled;

            e->u.path.type_len = trait_res.mlen;

            e->u.path.member = path->segs[path->count - 1];

            e->u.path.member_len = path->lens[path->count - 1];

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                e->u.path.is_call = true;

                parse_call_args_list(p, &e->u.path.args);

            }

            return e;

        }

        const char *tname = NULL;

        size_t tlen = 0;

        RsTypeKind tkind = RS_TY_INFER;

        int tsid = -1;

        bool resolved_prefix = resolve_type_prefix(p, &prefix, span, &tname, &tlen, &tkind,

                                &tsid);

        if (resolved_prefix) {

            if ((tkind == RS_TY_STRUCT || tkind == RS_TY_ENUM) && tsid >= 0 &&

                tname && tlen > 5 && memcmp(tname, "_rs_m", 5) == 0) {

                size_t tpc = (tkind == RS_TY_STRUCT)

                    ? ((size_t)tsid < p->mod->struct_count

                       ? p->mod->structs[tsid].type_param_count : 0)

                    : ((size_t)tsid < p->mod->enum_count

                       ? p->mod->enums[tsid].type_param_count : 0);

                if (tpc > 0 && tpc <= 8) {

                    RsTypeKind pa[8];

                    int ps[8];

                    size_t pc[8] = {0};

                    for (size_t k = 0; k < tpc; k++) {

                        pa[k] = rs_type_unknown(p->mod, span,

                                                RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                "generic type arguments unavailable");

                        if (tkind == RS_TY_STRUCT &&

                            p->mod->structs[tsid].type_params[k].is_const)

                            pa[k] = RS_TY_USIZE;

                        else if (tkind == RS_TY_ENUM &&

                                 p->mod->enums[tsid].type_params[k].is_const)

                            pa[k] = RS_TY_USIZE;

                        ps[k] = -1;

                    }

                    if (tkind == RS_TY_STRUCT) {

                        (void)instantiate_generic_struct(p->mod, tsid, pa, ps,

                                                         pc, tpc, span);

                    } else {

                        (void)instantiate_generic_enum(p->mod, tsid, pa, ps,

                                                       tpc, span);

                    }

                }

            }

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            e->struct_id = -1;

            e->u.path.type_name = tname;

            e->u.path.type_len = tlen;

            e->u.path.member = path->segs[path->count - 1];

            e->u.path.member_len = path->lens[path->count - 1];

            if (cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                e->u.path.is_call = true;

                parse_call_args_list(p, &e->u.path.args);

            }

            if (tkind == RS_TY_ENUM && tsid >= 0 &&

                (size_t)tsid < p->mod->enum_count &&

                cur(p)->kind == RS_TOK_LBRACE) {

                const RsEnumDef *ped = &p->mod->enums[tsid];

                int vid = rs_find_enum_variant(ped, path->segs[path->count - 1],

                                               path->lens[path->count - 1]);

                if (vid >= 0 && ped->variants[vid].is_struct_variant) {

                    int psid2 = ped->variants[vid].payload_struct_id;

                    RsExpr *lit = parse_struct_lit_body(p, psid2, tname, tlen, span);

                    e->u.path.is_struct_lit = true;

                    e->u.path.fields = lit->u.struct_lit.fields;

                    e->u.path.field_count = lit->u.struct_lit.field_count;

                    e->type = RS_TY_ENUM;

                    e->struct_id = tsid;

                    return e;

                }

                if (vid >= 0) {

                    if (!s_parsing_pattern) return e;

                    {

                        int psid2 = ped->variants[vid].payload_struct_id;

                        RsExpr *lit = parse_struct_lit_body(p, psid2, tname, tlen, span);

                        e->u.path.is_struct_lit = true;

                        e->u.path.fields = lit->u.struct_lit.fields;

                        e->u.path.field_count = lit->u.struct_lit.field_count;

                    }

                    e->type = RS_TY_ENUM;

                    e->struct_id = tsid;

                    return e;

                }

            }

            if (e->u.path.is_call && tkind == RS_TY_STRUCT && tsid >= 0 &&

                (size_t)tsid < p->mod->struct_count &&

                p->mod->structs[tsid].type_param_count == 1 &&

                e->u.path.args.count > 0) {

                const RsExpr *a0 = e->u.path.args.items[0];

                RsTypeKind it_ty = RS_TY_INFER;

                int it_sid = -1;

                if (a0->kind == RS_EXPR_BORROW && a0->u.borrow.expr->kind == RS_EXPR_VAR) {

                    const RsParseLocal *pl = find_parse_local(a0->u.borrow.expr->u.var.name,

                                                              a0->u.borrow.expr->u.var.len);

                    if (pl && pl->elem_type != RS_TY_INFER) {

                        it_ty = pl->elem_type;

                        it_sid = pl->elem_sid;

                    }

                }

                if (it_ty != RS_TY_INFER) {

                    RsTypeKind args[1] = { it_ty };

                    int arg_sids[1] = { it_sid };

                    size_t const_args[1] = { 0 };

                    int inst = instantiate_generic_struct(p->mod, tsid, args, arg_sids,

                                                          const_args, 1, span);

                    if (inst >= 0) {

                        e->u.path.type_name = p->mod->structs[inst].name;

                        e->u.path.type_len = p->mod->structs[inst].name_len;

                    }

                }

            }

            return e;

        }

        MgPath vprefix = *path;

        vprefix.count--;

        RsMgResolved pres;

        char perr[192];

        perr[0] = '\0';

        if (mg_lookup_path(s_parse_module_id, vprefix.segs, vprefix.lens,

                           vprefix.count, &pres, perr, sizeof(perr)) > 0 &&

            pres.kind == RS_MG_ITEM_MODULE) {

            const char *vname = path->segs[path->count - 1];

            size_t vlen = path->lens[path->count - 1];

            for (int mi = 0; mi < s_mg.item_count; mi++) {

                RsMgItem *it = &s_mg.items[mi];

                if (it->home_module != pres.target_module ||

                    it->kind != RS_MG_ITEM_ENUM)

                    continue;

                int eid = rs_find_enum(p->mod, it->mangled, it->mlen);

                if (eid < 0) continue;

                if (rs_find_enum_variant(&p->mod->enums[eid], vname, vlen) < 0)

                    continue;

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                e->struct_id = -1;

                e->u.path.type_name = p->mod->enums[eid].name;

                e->u.path.type_len = p->mod->enums[eid].name_len;

                e->u.path.member = vname;

                e->u.path.member_len = vlen;

                if (cur(p)->kind == RS_TOK_LPAREN) {

                    advance(p);

                    e->u.path.is_call = true;

                    parse_call_args_list(p, &e->u.path.args);

                }

                return e;

            }

        }

        if (path->count >= 3 &&

            (mg_text_eq(path->segs[0], path->lens[0], "core") ||

             mg_text_eq(path->segs[0], path->lens[0], "std"))) {

            const char *lastn = path->segs[path->count - 1];

            size_t lastl = path->lens[path->count - 1];

            const char *prevn = path->segs[path->count - 2];

            size_t prevl = path->lens[path->count - 2];

            if (lastl == 6 && memcmp(lastn, "caller", 6) == 0 &&

                prevl == 8 && memcmp(prevn, "Location", 8) == 0 &&

                cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_RPAREN);

                int loc_sid = rs_find_struct(p->mod, "Location", 8);

                if (loc_sid < 0)

                    loc_sid = intern_opaque_builtin_struct(p->mod, "Location", 8, 0);

                RsExpr *d = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, span);

                d->type = RS_TY_PTR;

                d->struct_id = rs_intern_ptr(p->mod, RS_TY_STRUCT, loc_sid, false);

                d->elem_type = RS_TY_STRUCT;

                d->elem_struct_id = loc_sid;

                return d;

            }

        }

        if (path->count >= 2 &&

            (mg_text_eq(path->segs[0], path->lens[0], "core") ||

             mg_text_eq(path->segs[0], path->lens[0], "std") ||

             mg_text_eq(path->segs[0], path->lens[0], "alloc"))) {

            const char *lastn = path->segs[path->count - 1];

            size_t lastl = path->lens[path->count - 1];

            if ((lastl == 8 && memcmp(lastn, "from_ref", 8) == 0) ||

                (lastl == 8 && memcmp(lastn, "from_mut", 8) == 0)) {

                if (cur(p)->kind == RS_TOK_LPAREN) {

                    advance(p);

                    RsExpr *arg = parse_expr(p);

                    while (match(p, RS_TOK_COMMA) &&

                           cur(p)->kind != RS_TOK_RPAREN)

                        (void)parse_expr(p);

                    expect(p, RS_TOK_RPAREN);

                    return arg;

                }

            }

        }

        if (path->count >= 3 &&

            (mg_text_eq(path->segs[0], path->lens[0], "core") ||

             mg_text_eq(path->segs[0], path->lens[0], "std") ||

             mg_text_eq(path->segs[0], path->lens[0], "alloc"))) {

            const char *tn = path->segs[path->count - 2];

            size_t tnl = path->lens[path->count - 2];

            const char *mn = path->segs[path->count - 1];

            size_t mnl = path->lens[path->count - 1];

            RsTypeKind pty = rs_parse_type_name(tn, tnl);

            bool fconst =

                (mnl == 3 && memcmp(mn, "NAN", 3) == 0) ||

                (mnl == 8 && memcmp(mn, "INFINITY", 8) == 0) ||

                (mnl == 12 && memcmp(mn, "NEG_INFINITY", 12) == 0) ||

                (mnl == 7 && memcmp(mn, "EPSILON", 7) == 0) ||

                (mnl == 12 && memcmp(mn, "MIN_POSITIVE", 12) == 0);

            if (fconst && (pty == RS_TY_F32 || pty == RS_TY_F64)) {

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_FLOAT, span);

                e->type = pty;

                e->u.float_lit.val = rs_float_const_value(mn, mnl, pty);

                e->u.float_lit.suffix = pty;

                return e;

            }

        }

        cf_micro_diag_error_at(span.line, span.col, "unknown path '%s'", raw);

    }

    if (cur(p)->kind == RS_TOK_LPAREN) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

        e->u.call.name = path->segs[0];

        e->u.call.name_len = path->lens[0];

        parse_call_args_list(p, &e->u.call.args);

        return e;

    }

    const RsMgVarAlias *va = mg_find_var_alias(s_parse_module_id, path->segs[0], path->lens[0]);

    if (va) {

        RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

        pe->u.path.type_name = va->enum_name;

        pe->u.path.type_len = va->enum_len;

        pe->u.path.member = va->var_name;

        pe->u.path.member_len = va->var_len;

        pe->u.path.is_call = false;

        pe->struct_id = -1;

        int veid = rs_find_enum(p->mod, va->enum_name, va->enum_len);

        if (veid >= 0) {

            int vvid = rs_find_enum_variant(&p->mod->enums[veid],

                                            va->var_name, va->var_len);

            if (vvid >= 0 && cur(p)->kind == RS_TOK_LBRACE &&

                p->mod->enums[veid].variants[vvid].is_struct_variant) {

                int psid2 = p->mod->enums[veid].variants[vvid].payload_struct_id;

                RsExpr *lit = parse_struct_lit_body(p, psid2, va->enum_name,

                                                    va->enum_len, span);

                pe->u.path.is_struct_lit = true;

                pe->u.path.fields = lit->u.struct_lit.fields;

                pe->u.path.field_count = lit->u.struct_lit.field_count;

                pe->type = RS_TY_ENUM;

                pe->struct_id = veid;

            } else if (vvid >= 0 && cur(p)->kind == RS_TOK_LPAREN &&

                       p->mod->enums[veid].variants[vvid].has_payload) {

                advance(p);

                pe->u.path.is_call = true;

                parse_call_args_list(p, &pe->u.path.args);

            }

        }

        return pe;

    }

    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

    e->u.var.name = path->segs[0];

    e->u.var.len = path->lens[0];

    e->struct_id = -1;

    return e;

}



static RsExpr *finish_turbofish_path(RsParser *p, MgPath *base, RsSpan span) {

    MgPath local_resolved;

    bool try_local_import = base->count >= 2 ||

        (base->count == 1 &&

         !parse_local_shadowed(base->segs[0], base->lens[0]));

    if (try_local_import) {

        for (size_t li = p->mod->local_import_count; li > 0; li--) {

            const RsLocalImport *imp = &p->mod->local_imports[li - 1];

            if (imp->path_count == 0 || imp->module != s_parse_module_id ||

                !parse_import_scope_visible(imp->scope) ||

                imp->alias_len != base->lens[0] ||

                memcmp(imp->alias, base->segs[0], base->lens[0]) != 0)

                continue;

            memset(&local_resolved, 0, sizeof(local_resolved));

            for (size_t si = 0; si < imp->path_count && local_resolved.count < RS_MG_MAX_PATH; si++) {

                local_resolved.segs[local_resolved.count] = imp->path_segs[si];

                local_resolved.lens[local_resolved.count] = imp->path_lens[si];

                local_resolved.count++;

            }

            for (size_t si = 1; si < base->count && local_resolved.count < RS_MG_MAX_PATH; si++) {

                local_resolved.segs[local_resolved.count] = base->segs[si];

                local_resolved.lens[local_resolved.count] = base->lens[si];

                local_resolved.count++;

            }

            base = &local_resolved;

            break;

        }

    }

    char raw[256];

    rs_join_path(raw, sizeof(raw), base->segs, base->lens, base->count);

    RsMgResolved fn_res;

    char ferr[192];

    ferr[0] = '\0';

    int frc = mg_lookup_path(s_parse_module_id, base->segs, base->lens,

                             base->count, &fn_res, ferr, sizeof(ferr));

    if (frc > 0 && fn_res.kind == RS_MG_ITEM_FN) {

        RsTypeKind fargs[8];

        int fsids[8];

        size_t fcargs[8] = {0};

        size_t fac = parse_type_arg_list(p, fargs, fsids, fcargs);

        RsExpr *fe = NULL;

        if (cur(p)->kind == RS_TOK_LPAREN) {

            advance(p);

            fe = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

            fe->u.call.name = fn_res.mangled;

            fe->u.call.name_len = fn_res.mlen;

            parse_call_args_list(p, &fe->u.call.args);

        } else {

            fe = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            fe->u.var.name = fn_res.mangled;

            fe->u.var.len = fn_res.mlen;

            fe->struct_id = -1;

        }

        fe->explicit_type_count = fac;

        for (size_t i = 0; i < fac && i < 8; i++) {

            fe->explicit_types[i] = fargs[i];

            fe->explicit_sids[i] = fsids[i];

        }

        return fe;

    }

    const char *last_seg = base->segs[base->count - 1];

    size_t last_seg_len = base->lens[base->count - 1];

    if (base->count == 1 &&

        ((last_seg_len == 2 && memcmp(last_seg, "Ok", 2) == 0) ||

         (last_seg_len == 3 && memcmp(last_seg, "Err", 3) == 0) ||

         (last_seg_len == 4 && memcmp(last_seg, "Some", 4) == 0) ||

         (last_seg_len == 4 && memcmp(last_seg, "None", 4) == 0))) {

        rs_shim_use(RS_SHIM_PARSER_SYNTHETIC_PRELUDE, span.line, span.col);

        RsTypeKind targs[8];

        int tsids[8];

        size_t tcargs[8] = {0};

        size_t tac = parse_type_arg_list(p, targs, tsids, tcargs);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

        e->struct_id = -1;

        e->explicit_type_count = tac < 8 ? tac : 8;

        for (size_t ti5 = 0; ti5 < e->explicit_type_count; ti5++) {

            e->explicit_types[ti5] = targs[ti5];

            e->explicit_sids[ti5] = tsids[ti5];

        }

        e->u.path.type_name = last_seg_len == 2 ? "Result" :

                              last_seg_len == 3 ? "Result" : "Option";

        e->u.path.type_len = 6;

        e->u.path.member = last_seg;

        e->u.path.member_len = last_seg_len;

        if (cur(p)->kind == RS_TOK_LPAREN) {

            advance(p);

            e->u.path.is_call = true;

            parse_call_args_list(p, &e->u.path.args);

        }

        return e;

    }

    if ((last_seg_len == 11 && memcmp(last_seg, "MaybeUninit", 11) == 0) ||

        (last_seg_len == 12 && memcmp(last_seg, "ManuallyDrop", 12) == 0)) {

        RsTypeKind targs[8];

        int tsids[8];

        size_t tcargs[8] = {0};

        (void)parse_type_arg_list(p, targs, tsids, tcargs);

        if (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            if (cur(p)->kind == RS_TOK_ID) {

                RsTok method = *cur(p);

                advance(p);

                if (cur(p)->kind == RS_TOK_LPAREN) {

                    advance(p);

                    RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                    ce->u.call.name = "__cf_builtin_generic";

                    ce->u.call.name_len = 20;

                    (void)method;

                    parse_call_args_list(p, &ce->u.call.args);

                    ce->struct_id = -1;

                    return ce;

                }

                (void)method;

            }

        }

        RsExpr *be = rs_new_expr(&p->mod->arena, RS_EXPR_IF, span);

        RsExpr *bc = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);

        bc->type = RS_TY_BOOL;

        bc->u.bool_val = true;

        be->type = RS_TY_INFER;

        be->u.if_expr.cond = bc;

        return be;

    }

    const char *tname = NULL;

    size_t tlen = 0;

    RsTypeKind tkind = RS_TY_INFER;

    int tsid = -1;

    if (!resolve_type_prefix(p, base, span, &tname, &tlen, &tkind, &tsid) ||

        (tkind != RS_TY_STRUCT && tkind != RS_TY_ENUM)) {

        if (base->count >= 2) {

            /* Assoc fn with turbofish (`Type::method::<T>(...)`): build a

             * proper PATH expr from the type prefix + last segment. */

            MgPath tp2 = *base;

            tp2.count--;

            const char *tn2 = NULL;

            size_t tl2 = 0;

            RsTypeKind tk2 = RS_TY_INFER;

            int ts2 = -1;

            if (resolve_type_prefix(p, &tp2, span, &tn2, &tl2, &tk2, &ts2) &&

                (tk2 == RS_TY_STRUCT || tk2 == RS_TY_ENUM)) {

                (void)match(p, RS_TOK_COLONCOLON);

                RsTypeKind ta2[8];

                int ts2a[8];

                size_t tc2[8] = {0};

                size_t tac2 = 0;

                if (cur(p)->kind == RS_TOK_LT)

                    tac2 = parse_type_arg_list(p, ta2, ts2a, tc2);

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

                e->struct_id = -1;

                e->u.path.type_name = tn2;

                e->u.path.type_len = tl2;

                e->u.path.member = base->segs[base->count - 1];

                e->u.path.member_len = base->lens[base->count - 1];

                e->explicit_type_count = tac2 < 8 ? tac2 : 8;

                for (size_t ti4 = 0; ti4 < e->explicit_type_count; ti4++) {

                    e->explicit_types[ti4] = ta2[ti4];

                    e->explicit_sids[ti4] = ts2a[ti4];

                }

                if (cur(p)->kind == RS_TOK_LPAREN) {

                    advance(p);

                    e->u.path.is_call = true;

                    parse_call_args_list(p, &e->u.path.args);

                }

                return e;

            }

        }

        if (cur(p)->kind == RS_TOK_LT) {

            RsTypeKind _a[8];

            int _s[8];

            size_t _c[8] = {0};

            (void)parse_type_arg_list(p, _a, _s, _c);

        }

        const char *mname = "__cf_turbofish_fn";

        size_t mlen = 17;

        if (match(p, RS_TOK_COLONCOLON) && cur(p)->kind == RS_TOK_ID) {

            RsTok mt = *cur(p);

            advance(p);

            mname = mt.text;

            mlen = mt.text_len;

            if (cur(p)->kind == RS_TOK_LT) {

                RsTypeKind _a[8];

                int _s[8];

                size_t _c[8] = {0};

                (void)parse_type_arg_list(p, _a, _s, _c);

            }

        }

        if (cur(p)->kind == RS_TOK_LPAREN) {

            advance(p);

            RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

            ce->u.call.name = mname;

            ce->u.call.name_len = mlen;

            parse_call_args_list(p, &ce->u.call.args);

            ce->struct_id = -1;

            return ce;

        }

        RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

        ve->u.var.name = mname;

        ve->u.var.len = mlen;

        ve->struct_id = -1;

        return ve;

    }

    RsTypeKind args[8];

    int arg_sids[8];

    size_t const_args[8] = {0};

    size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

    if (tkind == RS_TY_STRUCT) {

        if (tsid < 0 || (size_t)tsid >= p->mod->struct_count ||

            p->mod->structs[tsid].type_param_count == 0)

            cf_micro_diag_error_at(span.line, span.col,

                                   "'%s' is not a generic struct", raw);

        int sid = instantiate_generic_struct(p->mod, tsid, args, arg_sids,

                                             const_args, ac, span);

        tname = p->mod->structs[sid].name;

        tlen = p->mod->structs[sid].name_len;

        if (cur(p)->kind == RS_TOK_LBRACE)

            return parse_struct_lit_body(p, sid, tname, tlen, span);

        if (cur(p)->kind == RS_TOK_LPAREN) {

            /* `name::<T>(args)` where a fn and a generic struct share the

             * name: the call wins when a function of that name exists. */

            for (size_t fi2 = 0; fi2 < p->mod->fn_count; fi2++) {

                const RsFn *cf2 = &p->mod->fns[fi2];

                if (cf2->name_len == last_seg_len &&

                    memcmp(cf2->name, last_seg, last_seg_len) == 0) {

                    advance(p);

                    RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);

                    ce->u.call.name = cf2->name;

                    ce->u.call.name_len = cf2->name_len;

                    parse_call_args_list(p, &ce->u.call.args);

                    ce->struct_id = -1;

                    ce->explicit_type_count = ac;

                    for (size_t ti2 = 0; ti2 < ac && ti2 < 8; ti2++) {

                        ce->explicit_types[ti2] = args[ti2];

                        ce->explicit_sids[ti2] = arg_sids[ti2];

                    }

                    return ce;

                }

            }

        }

        if (s_parsing_pattern && cur(p)->kind == RS_TOK_LPAREN) {

            /* Tuple-struct pattern with turbofish: `Foo::<T>(x, y)`. */
            RsExpr *pe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

            pe->struct_id = -1;

            pe->u.path.type_name = tname;

            pe->u.path.type_len = tlen;

            pe->u.path.member = last_seg;

            pe->u.path.member_len = last_seg_len;

            advance(p);

            pe->u.path.is_call = true;

            parse_call_args_list(p, &pe->u.path.args);

            return pe;

        }

        if (cur(p)->kind != RS_TOK_COLONCOLON) {

            /* `UnitStruct::<T>` as a plain value (e.g. PhantomData::<T>). */

            RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

            ve->u.var.name = tname;

            ve->u.var.len = tlen;

            ve->struct_id = -1;

            return ve;

        }

    } else {

        if (tsid < 0 || (size_t)tsid >= p->mod->enum_count ||

            p->mod->enums[tsid].type_param_count == 0)

            cf_micro_diag_error_at(span.line, span.col,

                                   "'%s' is not a generic enum", raw);

        int eid = instantiate_generic_enum(p->mod, tsid, args, arg_sids, ac,

                                           span);

        tname = p->mod->enums[eid].name;

        tlen = p->mod->enums[eid].name_len;

    }

    expect(p, RS_TOK_COLONCOLON);

    RsTok member = expect(p, RS_TOK_ID);

    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);

    e->struct_id = -1;

    e->u.path.type_name = tname;

    e->u.path.type_len = tlen;

    e->u.path.member = member.text;

    e->u.path.member_len = member.text_len;

    if (match(p, RS_TOK_LPAREN)) {

        e->u.path.is_call = true;

        parse_call_args_list(p, &e->u.path.args);

    }

    return e;

}



static bool is_lvalue_expr(const RsExpr *e);

static const RsExpr *assign_root_var(const RsExpr *e);



#include "core_prelude.inc"



static void skip_parser_braces(RsParser *p);



static RsExpr *parse_primary(RsParser *p) {

    if (cur(p)->kind == RS_TOK_SHL) split_shl_to_lt(p);

    RsTok tok = *cur(p);

    if (s_parsing_pattern && tok.kind == RS_TOK_MINUS) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);

        e->struct_id = -1;

        e->u.unary.op = RS_UN_NEG;

        e->u.unary.operand = parse_primary(p);

        return e;

    }

    if (tok.kind == RS_TOK_COLONCOLON) {

        advance(p);

        RsTok first = expect(p, RS_TOK_ID);

        if (cur(p)->kind == RS_TOK_COLONCOLON &&

            ((first.text_len == 4 && memcmp(first.text, "core", 4) == 0) ||

             (first.text_len == 3 && memcmp(first.text, "std", 3) == 0)))

            return try_parse_core_prelude(p, first);

        MgPath path;

        memset(&path, 0, sizeof(path));

        /* Leading :: is an absolute (crate-root) path. */
        path.segs[0] = "crate";

        path.lens[0] = 5;

        path.segs[1] = first.text;

        path.lens[1] = first.text_len;

        path.count = 2;

        while (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            split_shl_to_lt(p);

            if (cur(p)->kind == RS_TOK_LT)

                return finish_turbofish_path(p, &path, tok.span);

            if (cur(p)->kind != RS_TOK_ID)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected identifier after '::'");

            if (path.count >= RS_MG_MAX_PATH)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "path is too long (max %d segments)",

                                       RS_MG_MAX_PATH);

            path.segs[path.count] = cur(p)->text;

            path.lens[path.count] = cur(p)->text_len;

            path.count++;

            advance(p);

        }

        return finish_path_expr(p, &path, tok.span);

    }

    if (tok.kind == RS_TOK_LT) {

        advance(p);

        int qsid = -1;

        RsTypeKind qety = RS_TY_INFER;

        int qesid = -1;

        size_t qlen = 0, qinner = 0;

        const char *qtext = NULL;

        size_t qtext_len = 0;

        {
            RsLexer qlx = p->lex;
            if (qlx.cur.kind == RS_TOK_ID) {
                qtext = qlx.cur.text;
                qtext_len = qlx.cur.text_len;
                rs_lex_next(&qlx);
                if (qtext_len == 3 && memcmp(qtext, "dyn", 3) == 0 &&
                    qlx.cur.kind == RS_TOK_ID) {
                    qtext = qlx.cur.text;
                    qtext_len = qlx.cur.text_len;
                }
            }
        }

        RsTypeKind qkind = parse_type_full_ex(p, &qsid, &qety, &qesid,

                                              &qlen, &qinner);

        bool has_as = match(p, RS_TOK_AS);

        MgPath tpath;

        memset(&tpath, 0, sizeof(tpath));

        const char *trait_name;

        size_t trait_len;

        if (has_as) {

            RsTok first = expect(p, RS_TOK_ID);

            tpath.segs[0] = first.text;

            tpath.lens[0] = first.text_len;

            tpath.count = 1;

            while (cur(p)->kind == RS_TOK_COLONCOLON) {

                advance(p);

                RsTok seg = expect(p, RS_TOK_ID);

                if (tpath.count < RS_MG_MAX_PATH) {

                    tpath.segs[tpath.count] = seg.text;

                    tpath.lens[tpath.count] = seg.text_len;

                    tpath.count++;

                }

            }

            trait_name = tpath.segs[tpath.count - 1];

            trait_len = tpath.lens[tpath.count - 1];

            RsMgResolved tres;

            char terr[192];

            terr[0] = '\0';

            int trc = mg_lookup_path(s_parse_module_id, tpath.segs, tpath.lens,

                                     tpath.count, &tres, terr, sizeof(terr));

            if (trc > 0 && tres.kind == RS_MG_ITEM_TRAIT) {

                trait_name = tres.mangled;

                trait_len = tres.mlen;

            }

        } else if (qkind == RS_TY_STRUCT && qsid >= 0 &&

                   (size_t)qsid < p->mod->struct_count) {

            trait_name = p->mod->structs[qsid].name;

            trait_len = p->mod->structs[qsid].name_len;

        } else if (qkind == RS_TY_ENUM && qsid >= 0 &&

                   (size_t)qsid < p->mod->enum_count) {

            trait_name = p->mod->enums[qsid].name;

            trait_len = p->mod->enums[qsid].name_len;

        } else if (qkind == RS_TY_DYN && qtext) {

            trait_name = qtext;

            trait_len = qtext_len;

        } else if (qkind != RS_TY_INFER && qkind != RS_TY_UNKNOWN &&

                   qkind != RS_TY_VOID) {

            trait_name = rs_type_name(qkind);

            trait_len = strlen(trait_name);

        } else {

            trait_name = "__cf_qualified_type";

            trait_len = 19;

        }

        if (cur(p)->kind == RS_TOK_LT) {

            int depth = 1;

            advance(p);

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LT) depth++;

                else if (cur(p)->kind == RS_TOK_GT) depth--;

                else if (cur(p)->kind == RS_TOK_SHR) {

                    if (depth >= 2) depth -= 2;

                    else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; depth = 0; break; }

                }

                advance(p);

            }

        }

        if (cur(p)->kind == RS_TOK_SHR) {

            p->lex.cur.kind = RS_TOK_GT;

            p->lex.cur.text_len = 1;

        } else {

            expect(p, RS_TOK_GT);

        }

        expect(p, RS_TOK_COLONCOLON);

        RsTok member = expect(p, RS_TOK_ID);

        const char *qual_trait0 = has_as ? trait_name : NULL;

        size_t qual_trait0_len = has_as ? trait_len : 0;

        const char *qual_assoc0 = member.text;

        size_t qual_assoc0_len = member.text_len;

        RsTypeKind qual_targs[8];

        int qual_tsids[8];

        size_t qual_tcount = 0;

        while (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            split_shl_to_lt(p);

            if (cur(p)->kind == RS_TOK_LT) {

                RsTypeKind mtargs[8];

                int msids[8];

                size_t mcargs[8] = {0};

                size_t mtac = parse_type_arg_list(p, mtargs, msids, mcargs);

                if (!qual_tcount) {

                    qual_tcount = mtac < 8 ? mtac : 8;

                    for (size_t ti3 = 0; ti3 < qual_tcount; ti3++) {

                        qual_targs[ti3] = mtargs[ti3];

                        qual_tsids[ti3] = msids[ti3];

                    }

                }

                continue;

            }

            if (cur(p)->kind == RS_TOK_ID) {

                trait_name = "__cf_qualified_type";

                trait_len = 19;

                member = *cur(p);

                advance(p);

                continue;

            }

            break;

        }

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, tok.span);

        e->struct_id = -1;

        e->qual_self_type = qkind;

        e->qual_self_sid = qsid;

        e->qual_trait_name = qual_trait0;

        e->qual_trait_len = qual_trait0_len;

        e->qual_assoc_name = qual_assoc0;

        e->qual_assoc_len = qual_assoc0_len;

        if (qual_tcount) {

            e->explicit_type_count = qual_tcount;

            for (size_t ti3 = 0; ti3 < qual_tcount; ti3++) {

                e->explicit_types[ti3] = qual_targs[ti3];

                e->explicit_sids[ti3] = qual_tsids[ti3];

            }

        }

        e->u.path.type_name = trait_name;

        e->u.path.type_len = trait_len;

        e->u.path.member = member.text;

        e->u.path.member_len = member.text_len;

        if (qkind == RS_TY_ARRAY) {

            e->explicit_type_count = 1;

            e->explicit_types[0] = qkind;

            e->explicit_sids[0] = qsid;

            e->elem_type = qety;

            e->elem_struct_id = qesid;

            e->array_len = qlen;

            e->array_inner_len = qinner;

        }

        if (cur(p)->kind == RS_TOK_LPAREN) {

            advance(p);

            e->u.path.is_call = true;

            parse_call_args_list(p, &e->u.path.args);

        }

        return e;

    }

    if (tok.kind == RS_TOK_MUT ||

        (tok.kind == RS_TOK_ID && tok.text_len == 3 &&

         memcmp(tok.text, "ref", 3) == 0)) {

        bool bind_ref = (tok.kind != RS_TOK_MUT);

        bool bind_mut = (tok.kind == RS_TOK_MUT);

        advance(p);

        if (match(p, RS_TOK_MUT)) bind_mut = true;

        RsExpr *inner = parse_primary(p);

        if (inner && bind_ref) inner->binding_ref = true;

        if (bind_mut && inner) inner->binding_mut = true;

        return inner;

    }

    bool is_move_closure = false;

    if (tok.kind == RS_TOK_ID && tok.text_len == 4 &&

        memcmp(tok.text, "move", 4) == 0) {

        RsLexer lx = p->lex;

        rs_lex_next(&lx);

        is_move_closure = (lx.cur.kind == RS_TOK_OROR || lx.cur.kind == RS_TOK_PIPE);

    }

    if (tok.kind == RS_TOK_OROR || tok.kind == RS_TOK_PIPE || is_move_closure) {

        if (is_move_closure) advance(p);

        if (s_active_tps && !s_active_subst) {

            if (!match(p, RS_TOK_OROR)) {

                expect(p, RS_TOK_PIPE);

                while (cur(p)->kind != RS_TOK_PIPE && cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_PIPE);

            }

            if (match(p, RS_TOK_ARROW)) (void)parse_type(p, NULL);

            if (cur(p)->kind == RS_TOK_LBRACE) skip_parser_braces(p);

            else (void)parse_expr(p);

            RsExpr *ce = cp_unit(&p->mod->arena, tok.span);

            ce->type = RS_TY_INFER;

            return ce;

        }

        RsParam tmp[16];

        size_t pcount = 0;

        bool have_destr = false;

        const char *destr_names[16];

        size_t destr_lens[16];

        bool destr_mut[16];

        bool destr_is_field[16];

        const char *destr_fields[16];

        size_t destr_field_lens[16];

        size_t destr_count = 0;

        const char *destr_synth = NULL;

        size_t destr_synth_len = 0;


        if (!match(p, RS_TOK_OROR)) {

            expect(p, RS_TOK_PIPE);

            if (cur(p)->kind != RS_TOK_PIPE) {

                for (;;) {

                    if (pcount >= 16) {

                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                               "too many closure parameters (max 16)");

                    }

                    split_andand_to_amp(p);

                    (void)match(p, RS_TOK_AMP);

                    bool is_mut = match(p, RS_TOK_MUT);

                    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&
                        memcmp(cur(p)->text, "ref", 3) == 0) {

                        advance(p);

                        if (match(p, RS_TOK_MUT)) is_mut = true;

                    }

                    if (match(p, RS_TOK_LPAREN)) {

                        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

                            bool emut = match(p, RS_TOK_MUT);

                            (void)match(p, RS_TOK_AMP);

                            RsTok ename = expect(p, RS_TOK_ID);

                            if (pcount < 16) {

                                tmp[pcount++] = (RsParam){

                                    .name = ename.text,

                                    .name_len = ename.text_len,

                                    .is_mut = emut,

                                    .type = rs_type_unknown(p->mod, ename.span,

                                                            RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                            "untyped closure parameter"),

                                    .struct_id = -1,

                                    .span = ename.span

                                };

                            }

                            if (!match(p, RS_TOK_COMMA)) break;

                        }

                        expect(p, RS_TOK_RPAREN);

                        if (match(p, RS_TOK_COLON)) (void)parse_type(p, NULL);

                        if (!match(p, RS_TOK_COMMA)) break;

                        if (cur(p)->kind == RS_TOK_PIPE) break;

                        continue;

                    }

                    {
                        RsLexer slx = p->lex;
                        rs_lex_next(&slx);
                        if (cur(p)->kind == RS_TOK_ID &&
                            slx.cur.kind == RS_TOK_LBRACE && !have_destr) {
                            /* Struct pattern parameter, as in
                             * parse_closure_let. */
                            RsSpan sspan = cur(p)->span;
                            advance(p);
                            advance(p);
                            const char *fnames[16];
                            size_t flens[16];
                            const char *snames[16];
                            size_t slens[16];
                            size_t fcount = 0;
                            while (cur(p)->kind != RS_TOK_RBRACE &&
                                   cur(p)->kind != RS_TOK_EOF) {
                                if (match(p, RS_TOK_DOTDOT)) {
                                    if (!match(p, RS_TOK_COMMA)) break;
                                    continue;
                                }
                                RsTok ft = expect(p, RS_TOK_ID);
                                RsTok st = ft;
                                if (match(p, RS_TOK_COLON)) {
                                    (void)match(p, RS_TOK_AMP);
                                    (void)match(p, RS_TOK_MUT);
                                    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 && memcmp(cur(p)->text, "ref", 3) == 0) { advance(p); (void)match(p, RS_TOK_MUT); }
                                    st = expect(p, RS_TOK_ID);
                                }
                                if (fcount < 16) {
                                    fnames[fcount] = ft.text;
                                    flens[fcount] = ft.text_len;
                                    snames[fcount] = st.text;
                                    slens[fcount] = st.text_len;
                                    fcount++;
                                }
                                if (!match(p, RS_TOK_COMMA)) break;
                            }
                            expect(p, RS_TOK_RBRACE);
                            int dsid = -1;
                            RsTypeKind dty = RS_TY_INFER;
                            if (match(p, RS_TOK_COLON)) dty = parse_type(p, &dsid);
                            have_destr = true;
                            destr_count = fcount;
                            for (size_t di = 0; di < fcount; di++) {
                                destr_names[di] = snames[di];
                                destr_lens[di] = slens[di];
                                destr_mut[di] = false;
                                destr_is_field[di] = true;
                                destr_fields[di] = fnames[di];
                                destr_field_lens[di] = flens[di];
                            }
                            {
                                char *pn = (char *)rs_alloc(&p->mod->arena, 32);
                                int pnl = snprintf(pn, 32, "_rs_dp_%zu", ++s_closure_seq);
                                destr_synth = pn;
                                destr_synth_len = (size_t)pnl;
                                if (pcount < 16) {
                                    tmp[pcount++] = (RsParam){
                                        .name = pn,
                                        .name_len = (size_t)pnl,
                                        .type = dty,
                                        .struct_id = dsid,
                                        .span = sspan
                                    };
                                }
                            }
                            if (!match(p, RS_TOK_COMMA)) break;
                            if (cur(p)->kind == RS_TOK_PIPE) break;
                            continue;
                        }
                    }

                    if (cur(p)->kind == RS_TOK_ID) {

                        RsLexer lx = p->lex;

                        rs_lex_next(&lx);

                        if (lx.cur.kind == RS_TOK_LPAREN) {

                            advance(p); /* pattern constructor */

                            advance(p); /* ( */

                            while (cur(p)->kind != RS_TOK_RPAREN &&

                                   cur(p)->kind != RS_TOK_EOF) {

                                (void)match(p, RS_TOK_AMP);

                                if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                                    memcmp(cur(p)->text, "ref", 3) == 0)

                                    advance(p);

                                bool emut = match(p, RS_TOK_MUT);

                                RsTok ename = expect(p, RS_TOK_ID);

                                if (pcount < 16) {

                                    tmp[pcount++] = (RsParam){

                                        .name = ename.text,

                                        .name_len = ename.text_len,

                                        .is_mut = emut,

                                        .type = rs_type_unknown(p->mod, ename.span,

                                                                RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                                "untyped closure parameter"),

                                        .struct_id = -1,

                                        .span = ename.span

                                    };

                                }

                                if (!match(p, RS_TOK_COMMA)) break;

                            }

                            expect(p, RS_TOK_RPAREN);

                            if (match(p, RS_TOK_COLON)) (void)parse_type(p, NULL);

                            if (!match(p, RS_TOK_COMMA)) break;

                            if (cur(p)->kind == RS_TOK_PIPE) break;

                            continue;

                        }

                    }

                    RsTok pname = expect(p, RS_TOK_ID);

                    int psid = -1;

                    RsTypeKind pty = rs_type_unknown(p->mod, pname.span,

                                                      RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                                      "untyped closure parameter");

                    if (match(p, RS_TOK_COLON)) {

                        pty = parse_type(p, &psid);

                    }

                    tmp[pcount++] = (RsParam){

                        .name = pname.text,

                        .name_len = pname.text_len,

                        .is_mut = is_mut,

                        .type = pty,

                        .struct_id = psid,

                        .span = pname.span

                    };

                    if (!match(p, RS_TOK_COMMA)) break;

                    if (cur(p)->kind == RS_TOK_PIPE) break;

                }

            }

            expect(p, RS_TOK_PIPE);

        }

        RsTypeKind ret_ty = rs_type_unknown(p->mod, tok.span,

                                             RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                             "closure return type inferred later");

        int ret_sid = -1;

        bool inferred_ret = true;

        if (match(p, RS_TOK_ARROW)) {

            ret_ty = parse_type(p, &ret_sid);

            inferred_ret = false;

        }

        RsFn fn;

        memset(&fn, 0, sizeof(fn));

        char *mangled = (char *)rs_alloc(&p->mod->arena, 40);

        size_t mlen = (size_t)snprintf(mangled, 40, "_rs_closure_%zu", ++s_closure_seq);

        fn.name = mangled;

        fn.name_len = mlen;

        fn.ret_type = ret_ty;

        fn.ret_struct_id = ret_sid;

        fn.inferred_ret = inferred_ret;

        fn.param_count = pcount;

        if (pcount > 0) {

            fn.params = (RsParam *)rs_alloc(&p->mod->arena, pcount * sizeof(RsParam));

            memcpy(fn.params, tmp, pcount * sizeof(RsParam));

        }

        fn.span = tok.span;

        size_t saved_locals = s_parse_local_count;

        for (size_t i = 0; i < pcount && s_parse_local_count < 128; i++) {

            s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                fn.params[i].name, fn.params[i].name_len,

                fn.params[i].type, fn.params[i].struct_id, RS_TY_INFER, -1, false

            };

        }

        if (cur(p)->kind == RS_TOK_LBRACE) {

            parse_block(p, &fn.body);

        } else {

            fn.body.tail = parse_expr(p);

        }

        if (have_destr) {
            RsStmt **nitems = (RsStmt **)rs_alloc(
                &p->mod->arena, (destr_count + fn.body.count) * sizeof(RsStmt *));
            for (size_t di = 0; di < destr_count; di++) {
                RsExpr *pref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                pref->u.var.name = destr_synth;
                pref->u.var.len = destr_synth_len;
                pref->struct_id = -1;
                RsExpr *idxe;
                if (destr_is_field[di]) {
                    idxe = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, tok.span);
                    idxe->u.field.base = pref;
                    idxe->u.field.name = destr_fields[di];
                    idxe->u.field.name_len = destr_field_lens[di];
                } else {
                    idxe = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, tok.span);
                    idxe->u.tuple_index.base = pref;
                    idxe->u.tuple_index.index = di;
                    idxe->u.tuple_index.implicit_for = true;
                }
                idxe->struct_id = -1;
                RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                bs->u.let_s.is_mut = destr_mut[di];
                bs->u.let_s.name = destr_names[di];
                bs->u.let_s.name_len = destr_lens[di];
                bs->u.let_s.type = RS_TY_INFER;
                bs->u.let_s.struct_id = -1;
                bs->u.let_s.init = idxe;
                nitems[di] = bs;
            }
            for (size_t bi = 0; bi < fn.body.count; bi++)
                nitems[destr_count + bi] = fn.body.items[bi];
            fn.body.items = nitems;
            fn.body.count += destr_count;
            fn.body.cap = fn.body.count;
        }

        const char *cap_names[16] = {0};

        size_t cap_lens[16] = {0};

        RsTypeKind cap_types[16] = {0};

        int cap_sids[16] = {0};

        size_t cap_count = 0;

        memset(s_capture_muts, 0, sizeof(s_capture_muts));

        collect_captures_block(&fn.body, tmp, pcount, cap_names, cap_lens,

                               cap_types, cap_sids, &cap_count);

                for (size_t ci = 0; ci < cap_count && pcount < 16; ci++) {

            tmp[pcount++] = (RsParam){

                .name = cap_names[ci],

                .name_len = cap_lens[ci],

                .is_mut = s_capture_muts[ci],

            .is_ref = s_capture_muts[ci],

                .type = (cap_types[ci] == RS_TY_INFER &&

                         rs_type_param_sid_index(cap_sids[ci]) < 0)

                            ? rs_type_unknown(p->mod, tok.span,

                                              RS_SHIM_PARSER_GENERIC_UNKNOWN,

                                              "closure capture type unknown")

                            : cap_types[ci],

                .struct_id = cap_sids[ci],

                .span = tok.span

            };

        }

        fn.param_count = pcount;

        fn.closure_cap_count = cap_count;

        fn.from_generic_template = (s_active_fn_tp_count > 0);

        fn.module_id = s_parse_module_id;

        if (s_parse_module_id >= 0 && s_parse_module_id < s_mg.module_count) {

            fn.source_path = s_mg.modules[s_parse_module_id].path;

            fn.source = s_mg.modules[s_parse_module_id].source;

        }

        if (pcount > 0) {

            fn.params = (RsParam *)rs_alloc(&p->mod->arena, pcount * sizeof(RsParam));

            memcpy(fn.params, tmp, pcount * sizeof(RsParam));

        }

        s_parse_local_count = saved_locals;

        push_fn(p->mod, fn);

        RsExpr *ref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

        ref->u.var.name = mangled;

        ref->u.var.len = mlen;

        ref->type = RS_TY_PTR;

        ref->struct_id = -1;

        return ref;

    }

    if (tok.kind == RS_TOK_DOTDOT) {

        advance(p);

        return cp_unit(&p->mod->arena, tok.span);

    }

    if (tok.kind == RS_TOK_LBRACE) {

        RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

        blk->type = RS_TY_INFER;

        parse_block(p, &blk->u.if_expr.then_blk);

        /* A block consisting solely of a closure literal is just the

         * closure (2015 style `{|i| ...}` closures). */

        if (blk->u.if_expr.then_blk.count == 0 &&

            blk->u.if_expr.then_blk.tail &&

            blk->u.if_expr.then_blk.tail->kind == RS_EXPR_VAR &&

            blk->u.if_expr.then_blk.tail->u.var.len >= 12 &&

            memcmp(blk->u.if_expr.then_blk.tail->u.var.name, "_rs_closure_", 12) == 0)

            return blk->u.if_expr.then_blk.tail;

        return blk;

    }

    if (tok.kind == RS_TOK_CONST) {

        RsLexer clx = p->lex;

        rs_lex_next(&clx);

        if (clx.cur.kind == RS_TOK_LBRACE) {

            advance(p);

            RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

            blk->type = RS_TY_INFER;

            parse_block(p, &blk->u.if_expr.then_blk);

            return blk;

        }

    }

    if (tok.kind == RS_TOK_LABEL) {

        advance(p);

        if (match(p, RS_TOK_COLON) && cur(p)->kind == RS_TOK_LBRACE) {

            RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

            blk->type = RS_TY_INFER;

            blk->label = tok.text;

            blk->label_len = tok.text_len;

            parse_block(p, &blk->u.if_expr.then_blk);

            return blk;

        }

        cf_micro_diag_error_at(tok.span.line, tok.span.col,

                               "expected '{' after label");

    }

    if (tok.kind == RS_TOK_RETURN || tok.kind == RS_TOK_BREAK ||

        tok.kind == RS_TOK_CONTINUE) {

        advance(p);

        RsStmt *rs;

        if (tok.kind == RS_TOK_RETURN) {

            rs = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, tok.span);

        } else if (tok.kind == RS_TOK_BREAK) {

            rs = rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span);

        } else {

            rs = rs_new_stmt(&p->mod->arena, RS_STMT_CONTINUE, tok.span);

        }

        if (tok.kind != RS_TOK_RETURN && cur(p)->kind == RS_TOK_LABEL) {

            rs->label = cur(p)->text;

            rs->label_len = cur(p)->text_len;

            advance(p);

        }

        if (cur(p)->kind != RS_TOK_COMMA &&

            cur(p)->kind != RS_TOK_RBRACE &&

            cur(p)->kind != RS_TOK_SEMI &&

            cur(p)->kind != RS_TOK_RPAREN &&

            /* In a condition (`if break {}`), the brace starts the
             * body, not a block value for break/return/continue. */
            !(s_no_struct_lit && cur(p)->kind == RS_TOK_LBRACE) &&

            cur(p)->kind != RS_TOK_EOF) {

            rs->u.ret_expr = parse_expr(p);

        }

        RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

        blk->type = RS_TY_INFER;

        rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, rs);

        return blk;

    }

    if (tok.kind == RS_TOK_INT) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);

        e->u.int_lit.val = tok.int_val;

        e->u.int_lit.suffix = tok.suffix_type;

        e->type = tok.suffix_type;

        return e;

    }

    if (tok.kind == RS_TOK_FLOAT) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_FLOAT, tok.span);

        e->u.float_lit.val = tok.float_val;

        e->u.float_lit.suffix = tok.suffix_type ? tok.suffix_type : RS_TY_F64;

        e->type = e->u.float_lit.suffix;

        return e;

    }

    if (tok.kind == RS_TOK_TRUE || tok.kind == RS_TOK_FALSE) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

        e->u.bool_val = (tok.kind == RS_TOK_TRUE);

        e->type = RS_TY_BOOL;

        return e;

    }

    if (tok.kind == RS_TOK_BSTR) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BSTR, tok.span);

        e->u.bstr_lit.ptr = tok.text;

        e->u.bstr_lit.len = tok.text_len;

        e->u.bstr_lit.byte_len = (size_t)tok.int_val;

        e->u.bstr_lit.is_raw = tok.is_raw;

        e->type = RS_TY_SLICE;

        e->elem_type = RS_TY_U8;

        e->elem_struct_id = -1;

        e->struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);

        return e;

    }

    if (tok.kind == RS_TOK_STR) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);

        e->u.str_lit.ptr = tok.text;

        e->u.str_lit.len = tok.text_len;

        e->u.str_lit.is_raw = tok.is_raw;

        return e;

    }

    if (tok.kind == RS_TOK_LBRACKET) {

        advance(p);

        int first_enabled = 1;

        (void)parse_attrs(p, &first_enabled);

        if (cur(p)->kind == RS_TOK_RBRACKET) {

            advance(p);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);

            e->type = RS_TY_ARRAY;

            return e;

        }

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);

        e->type = RS_TY_ARRAY;

        bool first_elem = true;

        for (;;) {

            int elem_enabled = first_elem ? first_enabled : 1;

            if (!first_elem) (void)parse_attrs(p, &elem_enabled);

            first_elem = false;

            if (cur(p)->kind == RS_TOK_RBRACKET) break;

            if (!elem_enabled) {

                int edepth = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    RsTokKind ek = cur(p)->kind;

                    if (edepth == 0 && (ek == RS_TOK_COMMA || ek == RS_TOK_RBRACKET))

                        break;

                    if (ek == RS_TOK_LPAREN || ek == RS_TOK_LBRACKET ||

                        ek == RS_TOK_LBRACE) edepth++;

                    else if ((ek == RS_TOK_RPAREN || ek == RS_TOK_RBRACKET ||

                              ek == RS_TOK_RBRACE) && edepth > 0)

                        edepth--;

                    advance(p);

                }

            } else {

                RsExpr *elem = parse_expr(p);

                if (e->u.array_lit.elems.count == 0 && match(p, RS_TOK_SEMI)) {

                    size_t rep_count = 0;

                    if (!parse_array_len_value(p, &rep_count)) {

                        (void)parse_expr(p);

                        rep_count = 1;

                    }

                    expect(p, RS_TOK_RBRACKET);

                    RsExpr *re = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_REPEAT, tok.span);

                    re->type = RS_TY_ARRAY;

                    re->array_len = rep_count;

                    re->u.array_repeat.val = elem;

                    re->u.array_repeat.count = rep_count;

                    return re;

                }

                rs_expr_list_push(&p->mod->arena, &e->u.array_lit.elems, elem);

            }

            if (!match(p, RS_TOK_COMMA)) break;

            if (cur(p)->kind == RS_TOK_RBRACKET) break;

        }

        e->array_len = e->u.array_lit.elems.count;

        expect(p, RS_TOK_RBRACKET);

        return e;

    }

    if (tok.kind == RS_TOK_MATCH) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, tok.span);

        {
            bool saved_nsl = s_no_struct_lit;
            s_no_struct_lit = true;
            e->u.match_expr.subject = parse_expr(p);
            s_no_struct_lit = saved_nsl;
        }

        expect(p, RS_TOK_LBRACE);

        RsMatchArm tmp_arms[64];

        size_t arm_count = 0;

        while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

            int arm_enabled = 1;

            (void)parse_attrs(p, &arm_enabled);

            if (arm_count >= 64) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "too many match arms (max 64)");

            }

            RsSpan aspan = cur(p)->span;

            RsMatchPat tmp_pats[256];

            size_t pat_count = 0;

            for (;;) {

                if (pat_count >= 256) {

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "too many patterns in match arm (max 256)");

                }

                RsMatchPat pat;

                memset(&pat, 0, sizeof(pat));

                if (cur(p)->kind == RS_TOK_ID &&

                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {

                    advance(p);

                    pat.is_wildcard = true;

                } else {

                    bool saved_pp = s_parsing_pattern;

                    s_parsing_pattern = true;

                    split_andand_to_amp(p);

                    int ref_depth = 0;

                    bool leading_ref = false;

                    bool leading_mut = false;

                    for (;;) {

                        if (match(p, RS_TOK_AMP)) {

                            if (match(p, RS_TOK_MUT)) leading_mut = true;

                            ref_depth++;

                            continue;

                        }

                        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                            memcmp(cur(p)->text, "ref", 3) == 0) {

                            advance(p);

                            leading_ref = true;

                            if (match(p, RS_TOK_MUT)) leading_mut = true;

                            continue;

                        }

                        if (match(p, RS_TOK_MUT)) {

                            leading_mut = true;

                            continue;

                        }

                        break;

                    }

                    pat.lo = parse_primary(p);

                    if (pat.lo->kind == RS_EXPR_CALL &&

                        pat.lo->u.call.args.count == 1 &&

                        ((pat.lo->u.call.name_len == 4 &&

                          memcmp(pat.lo->u.call.name, "Some", 4) == 0) ||

                         (pat.lo->u.call.name_len == 2 &&

                          memcmp(pat.lo->u.call.name, "Ok", 2) == 0) ||

                         (pat.lo->u.call.name_len == 3 &&

                          memcmp(pat.lo->u.call.name, "Err", 3) == 0))) {

                        bool is_opt = (pat.lo->u.call.name_len == 4);

                        const char *member = pat.lo->u.call.name;

                        size_t member_len = pat.lo->u.call.name_len;

                        RsExprList args = pat.lo->u.call.args;

                        RsExpr *ne = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, pat.lo->span);

                        ne->struct_id = -1;

                        ne->u.path.type_name = is_opt ? "Option" : "Result";

                        ne->u.path.type_len = 6;

                        ne->u.path.member = member;

                        ne->u.path.member_len = member_len;

                        ne->u.path.args = args;

                        ne->u.path.is_call = true;

                        pat.lo = ne;

                    }

                    if (match(p, RS_TOK_AT)) {

                        RsExpr *rhs = parse_primary(p);

                        if (pat.lo->kind == RS_EXPR_VAR) {

                            RsExpr *ap = rs_new_expr(&p->mod->arena,

                                                     RS_EXPR_AT_PATTERN,

                                                     pat.lo->span);

                            ap->struct_id = -1;

                            ap->u.at_pattern.name = pat.lo->u.var.name;

                            ap->u.at_pattern.name_len = pat.lo->u.var.len;

                            ap->u.at_pattern.subpat = rhs;

                            ap->u.at_pattern.is_mut = false;

                            pat.lo = ap;

                        } else {

                            RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, pat.lo->span);

                            t->type = RS_TY_TUPLE;

                            t->struct_id = -1;

                            rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, pat.lo);

                            rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, rhs);

                            pat.lo = t;

                        }

                    } else if (pat.lo->kind == RS_EXPR_PATH && pat.lo->u.path.is_call &&

                        pat.lo->u.path.args.count == 1 &&

                        pat.lo->u.path.args.items[0]->kind == RS_EXPR_VAR) {

                        pat.bind_name = pat.lo->u.path.args.items[0]->u.var.name;

                        pat.bind_len = pat.lo->u.path.args.items[0]->u.var.len;

                        pat.bind_mut = pat.lo->u.path.args.items[0]->binding_mut;

                        pat.bind_ref = pat.lo->u.path.args.items[0]->binding_ref;

                    } else if (match(p, RS_TOK_DOTDOTEQ)) {

                        pat.is_range = true;

                        pat.range_inclusive = true;

                        pat.hi = parse_primary(p);

                    } else if (match(p, RS_TOK_DOTDOT)) {

                        pat.is_range = true;

                        pat.range_inclusive = false;

                        pat.hi = parse_primary(p);

                    }

                    if (pat.lo) {

                        if (leading_ref) pat.lo->binding_ref = true;

                        if (leading_mut) pat.lo->binding_mut = true;

                        for (int ri = 0; ri < ref_depth; ri++) {

                            RsExpr *br = rs_new_expr(&p->mod->arena,

                                                     RS_EXPR_BORROW, aspan);

                            br->struct_id = -1;

                            br->u.borrow.expr = pat.lo;

                            pat.lo = br;

                        }

                    }

                    s_parsing_pattern = saved_pp;

                }

                tmp_pats[pat_count++] = pat;

                if (!match(p, RS_TOK_PIPE)) break;

            }

            size_t saved_arm_locals = s_parse_local_count;

            for (size_t pi = 0; pi < pat_count; pi++) {

                if (tmp_pats[pi].is_wildcard || !tmp_pats[pi].lo) continue;

                const char *bnames[32];

                size_t blens[32];

                size_t bcount = 0;

                collect_pattern_bindings(tmp_pats[pi].lo, bnames, blens, NULL, &bcount);

                for (size_t bi = 0; bi < bcount && s_parse_local_count < 128; bi++) {

                    if ((blens[bi] == 4 && memcmp(bnames[bi], "None", 4) == 0) ||

                        (blens[bi] == 4 && memcmp(bnames[bi], "Some", 4) == 0) ||

                        (blens[bi] == 2 && memcmp(bnames[bi], "Ok", 2) == 0) ||

                        (blens[bi] == 3 && memcmp(bnames[bi], "Err", 3) == 0))

                        continue;

                    s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                        bnames[bi], blens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1, false

                    };

                }

            }

            RsExpr *guard = NULL;

            if (match(p, RS_TOK_IF)) {

                guard = parse_expr(p);

            }

            expect(p, RS_TOK_FATARROW);

            RsExpr *body = parse_expr(p);

            s_parse_local_count = saved_arm_locals;

            RsMatchArm arm;

            memset(&arm, 0, sizeof(arm));

            arm.span = aspan;

            arm.pat_count = pat_count;

            arm.pats = (RsMatchPat *)rs_alloc(&p->mod->arena, pat_count * sizeof(RsMatchPat));

            memcpy(arm.pats, tmp_pats, pat_count * sizeof(RsMatchPat));

            arm.guard = guard;

            arm.body = body;

            if (arm_enabled) tmp_arms[arm_count++] = arm;

            if (!match(p, RS_TOK_COMMA) && body->kind != RS_EXPR_IF) break;

        }

        expect(p, RS_TOK_RBRACE);

        e->u.match_expr.arm_count = arm_count;

        if (arm_count > 0) {

            e->u.match_expr.arms = (RsMatchArm *)rs_alloc(

                &p->mod->arena, arm_count * sizeof(RsMatchArm));

            memcpy(e->u.match_expr.arms, tmp_arms, arm_count * sizeof(RsMatchArm));

        }

        return e;

    }

    if (tok.kind == RS_TOK_LPAREN) {

        advance(p);

        /* Parentheses re-enable struct literals (scrutinee rule). */
        bool saved_nsl = s_no_struct_lit;

        s_no_struct_lit = false;

        if (match(p, RS_TOK_RPAREN)) {

            RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, tok.span);

            t->type = RS_TY_VOID;

            t->struct_id = -1;

            s_no_struct_lit = saved_nsl;

            return t;

        }

        RsExpr *first = parse_expr(p);

        if (match(p, RS_TOK_COMMA)) {

            RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, tok.span);

            t->type = RS_TY_TUPLE;

            t->struct_id = -1;

            rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, first);

            if (cur(p)->kind != RS_TOK_RPAREN) {

                for (;;) {

                    rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, parse_expr(p));

                    if (!match(p, RS_TOK_COMMA)) break;

                    if (cur(p)->kind == RS_TOK_RPAREN) break;

                }

            }

            expect(p, RS_TOK_RPAREN);

            s_no_struct_lit = saved_nsl;

            return t;

        }

        expect(p, RS_TOK_RPAREN);

        s_no_struct_lit = saved_nsl;

        return first;

    }

    if (tok.kind == RS_TOK_LOOP) {

        advance(p);

        char *tmp = (char *)rs_alloc(&p->mod->arena, 32);

        size_t tmplen = (size_t)snprintf(tmp, 32, "_rs_le_%zu", ++s_closure_seq);

        RsBlock body;

        parse_block(p, &body);

        rewrite_loop_breaks(&p->mod->arena, &body, tmp, tmplen);

        RsStmt *init = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

        init->u.let_s.name = tmp;

        init->u.let_s.name_len = tmplen;

        init->u.let_s.type = RS_TY_INFER;

        init->u.let_s.struct_id = -1;

        RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);

        zero->type = RS_TY_I64;

        zero->u.int_lit.val = 0;

        init->u.let_s.init = zero;

        RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);

        ls->u.loop_s.body = body;

        RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

        blk->type = RS_TY_INFER;

        rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, init);

        rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, ls);

        blk->u.if_expr.then_blk.tail = cp_var_expr(&p->mod->arena, tmp, tok.span);

        return blk;

    }

    if (tok.kind == RS_TOK_WHILE) {

        advance(p);

        RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

        blk->type = RS_TY_INFER;

        if (match(p, RS_TOK_LET)) {

            RsExpr *pat_expr = parse_pattern_expr_ext(p);

            expect(p, RS_TOK_EQ);

            RsExpr *subj_expr = parse_expr(p);

            size_t saved_pat_locals = s_parse_local_count;

            parse_push_pattern_locals(p, pat_expr, subj_expr);

            RsBlock then_blk;

            parse_block(p, &then_blk);

            s_parse_local_count = saved_pat_locals;

            rs_block_push(&p->mod->arena, &then_blk,

                          rs_new_stmt(&p->mod->arena, RS_STMT_CONTINUE, tok.span));

            RsBlock else_blk;

            memset(&else_blk, 0, sizeof(else_blk));

            rs_block_push(&p->mod->arena, &else_blk,

                          rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span));

            RsExpr *me = make_if_let_match(p, pat_expr, subj_expr, then_blk,

                                           else_blk, true, tok.span);

            RsStmt *se = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

            se->u.expr = me;

            RsStmt *loop_s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);

            rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, se);

            rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, loop_s);

        } else {

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_WHILE, tok.span);

            {

                bool saved_nsl = s_no_struct_lit;

                s_no_struct_lit = true;

            s->u.while_s.cond = parse_expr(p);

                s_no_struct_lit = saved_nsl;

            }

            parse_block(p, &s->u.while_s.body);

            rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, s);

        }

        return blk;

    }

    if (tok.kind == RS_TOK_IF) {

        advance(p);

        if (match(p, RS_TOK_LET)) {

            RsExpr *pat_expr = parse_pattern_expr_ext(p);

            expect(p, RS_TOK_EQ);

            RsExpr *subj_expr = parse_expr(p);

            size_t saved_pat_locals = s_parse_local_count;

            parse_push_pattern_locals(p, pat_expr, subj_expr);

            RsBlock then_blk;

            parse_block(p, &then_blk);

            s_parse_local_count = saved_pat_locals;

            RsBlock else_blk;

            memset(&else_blk, 0, sizeof(else_blk));

            bool has_else = false;

            if (match(p, RS_TOK_ELSE)) {

                has_else = true;

                if (cur(p)->kind == RS_TOK_IF) {

                    RsExpr *nested = parse_primary(p);

                    else_blk.tail = nested;

                } else {

                    parse_block(p, &else_blk);

                }

            }

            return make_if_let_match(p, pat_expr, subj_expr, then_blk,

                                     else_blk, has_else, tok.span);

        }

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);

        {

            bool saved_nsl = s_no_struct_lit;

            s_no_struct_lit = true;

        e->u.if_expr.cond = parse_expr(p);

            s_no_struct_lit = saved_nsl;

        }

        parse_block(p, &e->u.if_expr.then_blk);

        if (match(p, RS_TOK_ELSE)) {

            e->u.if_expr.has_else = true;

            if (cur(p)->kind == RS_TOK_IF) {

                RsExpr *nested = parse_primary(p);

                e->u.if_expr.else_blk.tail = nested;

            } else {

                parse_block(p, &e->u.if_expr.else_blk);

            }

        }

        return e;

    }

    if (tok.kind == RS_TOK_ID) {

        advance(p);

        const char *last_seg = tok.text;

        size_t last_len = tok.text_len;

        const char *segs[4] = { tok.text };

        size_t seg_lens[4] = { tok.text_len };

        size_t seg_count = 1;

        if (cur(p)->kind == RS_TOK_COLONCOLON) {

            RsLexer mlx = p->lex;

            bool path_macro = false;

            while (mlx.cur.kind == RS_TOK_COLONCOLON) {

                rs_lex_next(&mlx);

                if (mlx.cur.kind != RS_TOK_ID) break;

                last_seg = mlx.cur.text;

                last_len = mlx.cur.text_len;

                if (seg_count < 4) {

                    segs[seg_count] = mlx.cur.text;

                    seg_lens[seg_count] = mlx.cur.text_len;

                }

                seg_count++;

                rs_lex_next(&mlx);

                if (mlx.cur.kind == RS_TOK_BANG) { path_macro = true; break; }

            }

            if (path_macro) {

                /* Built-in core macros are expanded by the prelude parser

                 * instead of being skipped as unknown macro invocations. */

                bool core_path = seg_count >= 2 &&

                    ((seg_lens[0] == 4 && memcmp(segs[0], "core", 4) == 0) ||

                     (seg_lens[0] == 3 && memcmp(segs[0], "std", 3) == 0));

                if (core_path) {

                    bool mem_mod = seg_lens[1] == 3 && memcmp(segs[1], "mem", 3) == 0;

                    bool ptr_mod = seg_lens[1] == 3 && memcmp(segs[1], "ptr", 3) == 0;

                    bool want = (mem_mod &&

                                 ((last_len == 9 && !memcmp(last_seg, "offset_of", 9)) ||

                                  (last_len == 11 && !memcmp(last_seg, "size_of_val", 11)) ||

                                  (last_len == 12 && !memcmp(last_seg, "align_of_val", 12)))) ||

                                (ptr_mod &&

                                 ((last_len == 7 && !memcmp(last_seg, "addr_of", 7)) ||

                                  (last_len == 11 && !memcmp(last_seg, "addr_of_mut", 11))));

                    if (want) return try_parse_core_prelude(p, tok);

                }

                while (cur(p)->kind == RS_TOK_COLONCOLON) {

                    advance(p);

                    if (cur(p)->kind == RS_TOK_ID) advance(p);

                }

                expect(p, RS_TOK_BANG);

                bool is_vec = last_len == 3 && memcmp(last_seg, "vec", 3) == 0;

                if (is_vec) {

                    RsTokKind close = RS_TOK_RBRACKET;

                    if (match(p, RS_TOK_LBRACKET)) close = RS_TOK_RBRACKET;

                    else if (match(p, RS_TOK_LPAREN)) close = RS_TOK_RPAREN;

                    else

                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                               "expected '[' or '(' after vec!");

                    RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VEC_LIT, tok.span);

                    ve->type = RS_TY_STRUCT;

                    ve->struct_id = -1;

                    if (cur(p)->kind != close) {

                        RsExpr *first = parse_expr(p);

                        if (match(p, RS_TOK_SEMI)) {

                            ve->u.vec_lit.is_repeat = true;

                            ve->u.vec_lit.repeat_val = first;

                            ve->u.vec_lit.repeat_count = parse_expr(p);

                        } else {

                            rs_expr_list_push(&p->mod->arena, &ve->u.vec_lit.elems, first);

                            while (match(p, RS_TOK_COMMA)) {

                                if (cur(p)->kind == close) break;

                                rs_expr_list_push(&p->mod->arena, &ve->u.vec_lit.elems,

                                                  parse_expr(p));

                            }

                        }

                    }

                    if (close == RS_TOK_RBRACKET) expect(p, RS_TOK_RBRACKET);

                    else expect(p, RS_TOK_RPAREN);

                    return ve;

                }

                if (cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_LBRACKET ||

                    cur(p)->kind == RS_TOK_LBRACE) {

                    int mdepth = 0;

                    do {

                        if (cur(p)->kind == RS_TOK_LPAREN ||

                            cur(p)->kind == RS_TOK_LBRACKET ||

                            cur(p)->kind == RS_TOK_LBRACE) mdepth++;

                        else if (cur(p)->kind == RS_TOK_RPAREN ||

                                 cur(p)->kind == RS_TOK_RBRACKET ||

                                 cur(p)->kind == RS_TOK_RBRACE) mdepth--;

                        advance(p);

                    } while (mdepth > 0 && cur(p)->kind != RS_TOK_EOF);

                }

                RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

                blk->type = RS_TY_INFER;

                return blk;

            }

        }

        if (tok.text_len == 6 && memcmp(tok.text, "unsafe", 6) == 0 &&

            cur(p)->kind == RS_TOK_LBRACE) {

            RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

            blk->type = RS_TY_INFER;

            parse_block(p, &blk->u.if_expr.then_blk);

            return blk;

        }

        if (tok.text_len == 4 && memcmp(tok.text, "core", 4) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            return try_parse_core_prelude(p, tok);

        }

        if (tok.text_len == 3 && memcmp(tok.text, "std", 3) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            return try_parse_core_prelude(p, tok);

        }

        if (((tok.text_len == 3 && (memcmp(tok.text, "mem", 3) == 0 ||

                                    memcmp(tok.text, "ptr", 3) == 0 ||

                                    memcmp(tok.text, "str", 3) == 0 ||

                                    memcmp(tok.text, "cmp", 3) == 0)) ||

             (tok.text_len == 6 && memcmp(tok.text, "marker", 6) == 0)) &&

            cur(p)->kind == RS_TOK_COLONCOLON &&

            !parse_local_shadowed(tok.text, tok.text_len)) {

            return try_parse_core_prelude(p, tok);

        }

        if (tok.text_len == 5 && memcmp(tok.text, "alloc", 5) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_ID && lx.cur.text_len == 5 &&

                memcmp(lx.cur.text, "alloc", 5) == 0)

                return try_parse_alloc_prelude(p, tok);

        }

        if (tok.text_len == 7 && memcmp(tok.text, "size_of", 7) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            expect(p, RS_TOK_LT);

            int tsid = -1;

            RsTypeKind tety = RS_TY_INFER;

            int tesid = -1;

            size_t talen = 0;

            RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);

            expect(p, RS_TOK_GT);

            expect(p, RS_TOK_LPAREN);

            expect(p, RS_TOK_RPAREN);

            RsExpr *sz = rs_new_expr(&p->mod->arena, RS_EXPR_SIZEOF, tok.span);

            sz->type = RS_TY_USIZE;

            sz->struct_id = tsid;

            sz->u.sizeof_elem = tety;

            sz->elem_type = tty;

            sz->elem_struct_id = tesid;

            sz->array_len = talen;

            if (tty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)

                sz->array_len_param1 = (size_t)s_last_array_len_param_idx + 1;

            return sz;

        }

        if (tok.text_len == 8 && memcmp(tok.text, "align_of", 8) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            expect(p, RS_TOK_LT);

            int tsid = -1, tesid = -1;

            RsTypeKind tety = RS_TY_INFER;

            size_t talen = 0;

            RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);

            expect(p, RS_TOK_GT);

            expect(p, RS_TOK_LPAREN);

            expect(p, RS_TOK_RPAREN);

            RsExpr *al = rs_new_expr(&p->mod->arena, RS_EXPR_ALIGNOF, tok.span);

            al->type = RS_TY_USIZE;

            al->struct_id = tsid;

            al->u.sizeof_elem = tety;

            al->elem_type = tty;

            al->elem_struct_id = tesid;

            al->array_len = talen;

            if (tty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)

                al->array_len_param1 = (size_t)s_last_array_len_param_idx + 1;

            return al;

        }

        if (tok.text_len == 10 && memcmp(tok.text, "needs_drop", 10) == 0 &&

            cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            expect(p, RS_TOK_LT);

            int tsid = -1, tesid = -1;

            RsTypeKind tety = RS_TY_INFER;

            size_t talen = 0;

            RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);

            expect(p, RS_TOK_GT);

            expect(p, RS_TOK_LPAREN);

            expect(p, RS_TOK_RPAREN);

            RsExpr *nd = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

            nd->type = RS_TY_BOOL;

            nd->u.bool_val = false;

            if (tty == RS_TY_STRUCT && tsid >= 0) {

                const RsStructDef *sd = &p->mod->structs[tsid];

                char dname[160];

                snprintf(dname, sizeof(dname), "%.*s__drop", (int)sd->name_len, sd->name);

                size_t dlen = strlen(dname);

                for (size_t i = 0; i < p->mod->fn_count; i++) {

                    const RsFn *f = &p->mod->fns[i];

                    if (f->name_len == dlen && !memcmp(f->name, dname, dlen)) {

                        nd->u.bool_val = true;

                        break;

                    }

                }

            }

            return nd;

        }

        if (tok.text_len == 7 && memcmp(tok.text, "replace", 7) == 0 &&

            cur(p)->kind == RS_TOK_LPAREN) {

            RsArena *arena = &p->mod->arena;

            advance(p);

            RsExpr *a = parse_expr(p);

            expect(p, RS_TOK_COMMA);

            RsExpr *b = parse_expr(p);

            (void)match(p, RS_TOK_COMMA);

            expect(p, RS_TOK_RPAREN);

            RsExpr *dst = cp_unwrap_borrow(a);

            const char *old_name = cp_temp_name(arena, "old");

            RsExpr *blk = cp_unit(arena, tok.span);

            blk->type = RS_TY_INFER;

            rs_block_push(arena, &blk->u.if_expr.then_blk,

                          cp_let_stmt(arena, old_name, dst, tok.span));

            rs_block_push(arena, &blk->u.if_expr.then_blk,

                          cp_assign_from_expr(arena, dst, b, tok.span));

            RsExpr *old_ref = cp_var_expr(arena, old_name, tok.span);

            blk->u.if_expr.then_blk.tail = old_ref;

            blk->u.if_expr.has_else = true;

            blk->u.if_expr.else_blk.tail = b;

            return blk;

        }

        bool user_swap_fn = false;

        if (tok.text_len == 4 && memcmp(tok.text, "swap", 4) == 0) {
            for (size_t fi9 = 0; fi9 < p->mod->fn_count; fi9++)
                if (p->mod->fns[fi9].name_len == 4 &&
                    memcmp(p->mod->fns[fi9].name, "swap", 4) == 0)
                    user_swap_fn = true;
        }

        if (tok.text_len == 4 && memcmp(tok.text, "swap", 4) == 0 &&
            cur(p)->kind == RS_TOK_LPAREN && !user_swap_fn &&
            !parse_local_shadowed(tok.text, tok.text_len)) {

            /* Bare std::mem::swap (via use/glob import): desugar to
             * tmp = *a; *a = *b; *b = tmp. */
            RsArena *arena = &p->mod->arena;

            advance(p);

            RsExpr *a = parse_expr(p);

            expect(p, RS_TOK_COMMA);

            RsExpr *b = parse_expr(p);

            (void)match(p, RS_TOK_COMMA);

            expect(p, RS_TOK_RPAREN);

            RsExpr *da = cp_unwrap_borrow(a);

            RsExpr *db = cp_unwrap_borrow(b);

            const char *tmp_name = cp_temp_name(arena, "swap_tmp");

            RsExpr *blk = cp_unit(arena, tok.span);

            blk->type = RS_TY_INFER;

            rs_block_push(arena, &blk->u.if_expr.then_blk,
                          cp_let_stmt(arena, tmp_name, da, tok.span));

            rs_block_push(arena, &blk->u.if_expr.then_blk,
                          cp_assign_from_expr(arena, da, db, tok.span));

            rs_block_push(arena, &blk->u.if_expr.then_blk,
                          cp_assign_from_expr(arena, db,
                                              cp_var_expr(arena, tmp_name, tok.span),
                                              tok.span));

            blk->u.if_expr.has_else = true;

            blk->u.if_expr.then_blk.tail = cp_unit(arena, tok.span);

            return blk;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 9 && memcmp(tok.text, "array_vec", 9) == 0) {

            RsArena *arena = &p->mod->arena;

            advance(p);

            RsTokKind close = (cur(p)->kind == RS_TOK_LBRACKET) ? RS_TOK_RBRACKET : RS_TOK_RPAREN;

            if (close == RS_TOK_RBRACKET) advance(p);

            else expect(p, RS_TOK_LPAREN);

            int av_sid = -1, av_esid = -1;

            RsTypeKind av_ety = RS_TY_INFER;

            size_t av_alen = 0;

            RsTypeKind av_ty = parse_type_full(p, &av_sid, &av_ety, &av_esid, &av_alen);

            const char *av_tmp = cp_temp_name(arena, "av");

            RsExpr *blk = cp_unit(arena, tok.span);

            blk->type = RS_TY_INFER;

            /* Resolve ArrayVec<[T; N]>::new() */

            int tpl_sid = rs_find_struct(p->mod, "ArrayVec", 8);

            if (tpl_sid < 0) {

                RsMgResolved r;

                char err[192];

                const char *segs[1] = { "ArrayVec" };

                size_t lens[1] = { 8 };

                if (mg_lookup_path(s_parse_module_id, segs, lens, 1, &r, err, sizeof(err)) > 0 &&

                    r.kind == RS_MG_ITEM_STRUCT)

                    tpl_sid = rs_find_struct(p->mod, r.mangled, r.mlen);

            }

            int inst_sid = tpl_sid;

            if (tpl_sid >= 0 && p->mod->structs[tpl_sid].type_param_count == 1) {

                RsTypeKind a0[1] = { av_ty };

                int s0[1] = { av_sid };

                size_t c0[1] = { 0 };

                s_last_arg_arr_lens[0] = av_alen;

                s_last_arg_elem_types[0] = av_ety;

                s_last_arg_elem_sids[0] = av_esid;

                inst_sid = instantiate_generic_struct(p->mod, tpl_sid, a0, s0, c0, 1, tok.span);

            }

            RsExpr *new_call = rs_new_expr(arena, RS_EXPR_PATH, tok.span);

            new_call->u.path.type_name = (inst_sid >= 0) ? p->mod->structs[inst_sid].name : "ArrayVec";

            new_call->u.path.type_len = (inst_sid >= 0) ? p->mod->structs[inst_sid].name_len : 8;

            new_call->u.path.member = "new";

            new_call->u.path.member_len = 3;

            new_call->u.path.is_call = true;

            new_call->struct_id = -1;

            RsStmt *let_s = cp_let_stmt(arena, av_tmp, new_call, tok.span);

            let_s->u.let_s.is_mut = true;

            if (inst_sid >= 0) {

                let_s->u.let_s.type = RS_TY_STRUCT;

                let_s->u.let_s.struct_id = inst_sid;

            }

            rs_block_push(arena, &blk->u.if_expr.then_blk, let_s);

            if (match(p, RS_TOK_FATARROW)) {

                while (cur(p)->kind != close && cur(p)->kind != RS_TOK_EOF) {

                    RsExpr *elem = parse_expr(p);

                    RsExpr *pc = rs_new_expr(arena, RS_EXPR_METHOD_CALL, tok.span);

                    pc->u.method_call.receiver = cp_var_expr(arena, av_tmp, tok.span);

                    pc->u.method_call.name = "push";

                    pc->u.method_call.name_len = 4;

                    pc->u.method_call.recv_struct_id = -1;

                    rs_expr_list_push(arena, &pc->u.method_call.args, elem);

                    RsStmt *ps = rs_new_stmt(arena, RS_STMT_EXPR, tok.span);

                    ps->u.expr = pc;

                    rs_block_push(arena, &blk->u.if_expr.then_blk, ps);

                    if (!match(p, RS_TOK_COMMA)) break;

                }

            }

            expect(p, close);

            blk->u.if_expr.then_blk.tail = cp_var_expr(arena, av_tmp, tok.span);

            return blk;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 3 && memcmp(tok.text, "env", 3) == 0) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsTok key_tok = expect(p, RS_TOK_STR);

            (void)match(p, RS_TOK_COMMA);

            expect(p, RS_TOK_RPAREN);

            char key[256];

            if (key_tok.text_len >= sizeof(key)) {

                cf_micro_diag_error_at(key_tok.span.line, key_tok.span.col,

                                       "environment variable name is too long");

                key[0] = '\0';

            } else {

                memcpy(key, key_tok.text, key_tok.text_len);

                key[key_tok.text_len] = '\0';

            }

            const char *env_val = key[0] ? getenv(key) : NULL;

            if (!env_val) {

                cf_micro_diag_error_at(key_tok.span.line, key_tok.span.col,

                                       "environment variable '%s' is not defined",

                                       key);

                env_val = "";

            }

            size_t vlen = strlen(env_val);

            char *escaped = (char *)rs_alloc(&p->mod->arena, vlen * 4 + 1);

            size_t elen = 0;

            for (size_t i = 0; i < vlen; i++) {

                unsigned char c = (unsigned char)env_val[i];

                if (c == '\\' || c == '"') {

                    escaped[elen++] = '\\';

                    escaped[elen++] = (char)c;

                } else if (c == '\n') {

                    escaped[elen++] = '\\'; escaped[elen++] = 'n';

                } else if (c == '\r') {

                    escaped[elen++] = '\\'; escaped[elen++] = 'r';

                } else if (c == '\t') {

                    escaped[elen++] = '\\'; escaped[elen++] = 't';

                } else if (c < 0x20 || c == 0x7f) {

                    elen += (size_t)snprintf(escaped + elen, 5, "\\%03o", c);

                } else {

                    escaped[elen++] = (char)c;

                }

            }

            escaped[elen] = '\0';

            RsExpr *ev = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);

            ev->u.str_lit.ptr = escaped;

            ev->u.str_lit.len = elen;

            return ev;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 10 && memcmp(tok.text, "option_env", 10) == 0) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsTok key_tok = expect(p, RS_TOK_STR);

            (void)match(p, RS_TOK_COMMA);

            expect(p, RS_TOK_RPAREN);

            char key[256];

            key[0] = '\0';

            if (key_tok.text_len < sizeof(key)) {

                memcpy(key, key_tok.text, key_tok.text_len);

                key[key_tok.text_len] = '\0';

            }

            const char *env_val = key[0] ? getenv(key) : NULL;

            RsExpr *oe = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, tok.span);

            oe->struct_id = -1;

            oe->u.path.type_name = "Option";

            oe->u.path.type_len = 6;

            if (!env_val) {

                oe->u.path.member = "None";

                oe->u.path.member_len = 4;

                oe->u.path.is_call = false;

                return oe;

            }

            oe->u.path.member = "Some";

            oe->u.path.member_len = 4;

            oe->u.path.is_call = true;

            RsExpr *sv = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);

            sv->u.str_lit.ptr = env_val;

            sv->u.str_lit.len = strlen(env_val);

            rs_expr_list_push(&p->mod->arena, &oe->u.path.args, sv);

            return oe;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 5 && memcmp(tok.text, "write", 5) == 0) ||

             (tok.text_len == 7 && memcmp(tok.text, "writeln", 7) == 0))) {

            /* Desugar to __cf_write_fmt(writer, "fmt", args...);
             * lowering formats via print_expr and appends to the
             * writer (Formatter buffer or String). */
            bool is_writeln = tok.text_len == 7;

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, tok.span);

            ce->u.call.name = "__cf_write_fmt";

            ce->u.call.name_len = 14;

            ce->struct_id = -1;

            rs_expr_list_push(&p->mod->arena, &ce->u.call.args, parse_expr(p));

            expect(p, RS_TOK_COMMA);

            RsTok fmt_tok = expect(p, RS_TOK_STR);

            RsExpr *sv = rs_new_expr(&p->mod->arena, RS_EXPR_STR, fmt_tok.span);

            if (is_writeln) {

                char *copy = (char *)rs_alloc(&p->mod->arena, fmt_tok.text_len + 2);

                memcpy(copy, fmt_tok.text, fmt_tok.text_len);

                copy[fmt_tok.text_len] = '\n';

                copy[fmt_tok.text_len + 1] = '\0';

                sv->u.str_lit.ptr = copy;

                sv->u.str_lit.len = fmt_tok.text_len + 1;

            } else {

                sv->u.str_lit.ptr = fmt_tok.text;

                sv->u.str_lit.len = fmt_tok.text_len;

            }

            rs_expr_list_push(&p->mod->arena, &ce->u.call.args, sv);

            while (match(p, RS_TOK_COMMA)) {

                if (cur(p)->kind == RS_TOK_RPAREN) break;

                if (cur(p)->kind == RS_TOK_ID) {

                    RsLexer plx = p->lex;

                    rs_lex_next(&plx);

                    if (plx.cur.kind == RS_TOK_EQ) {

                        advance(p);

                        advance(p);

                    }

                }

                rs_expr_list_push(&p->mod->arena, &ce->u.call.args, parse_expr(p));

            }

            expect(p, RS_TOK_RPAREN);

            return ce;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 7 && memcmp(tok.text, "println", 7) == 0) ||

             (tok.text_len == 5 && memcmp(tok.text, "print", 5) == 0) ||

             (tok.text_len == 6 && memcmp(tok.text, "format", 6) == 0))) {

            bool is_format = tok.text_len == 6;

            bool no_nl = (tok.text_len == 5) || is_format;

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PRINTLN, tok.span);

            e->type = RS_TY_VOID;

            RsTok fmt = expect(p, RS_TOK_STR);

            e->u.println.fmt = fmt.text;

            e->u.println.fmt_len = fmt.text_len;

            e->u.println.no_newline = no_nl;

            e->u.println.is_format = is_format;

            while (match(p, RS_TOK_COMMA)) {

                if (cur(p)->kind == RS_TOK_RPAREN) break;

                if (cur(p)->kind == RS_TOK_ID) {

                    RsLexer plx = p->lex;

                    rs_lex_next(&plx);

                    if (plx.cur.kind == RS_TOK_EQ) {

                        if (e->u.println.named_count < 8) {
                            size_t ni = e->u.println.named_count++;
                            e->u.println.named_names[ni] = cur(p)->text;
                            e->u.println.named_lens[ni] = cur(p)->text_len;
                            e->u.println.named_index[ni] =
                                (int)e->u.println.args.count;
                        }

                        advance(p);

                        advance(p);

                    }

                }

                rs_expr_list_push(&p->mod->arena, &e->u.println.args, parse_expr(p));

            }

            /* Implicit captured arguments: `{name}` with no explicit
             * named argument refers to the in-scope local `name`. */
            {
                const char *fs = e->u.println.fmt;
                size_t fl = e->u.println.fmt_len;
                for (size_t fi = 0; fi < fl; fi++) {
                    if (fs[fi] == '{' && fi + 1 < fl && fs[fi + 1] == '{') {
                        fi++;
                        continue;
                    }
                    if (fs[fi] != '{') continue;
                    size_t sj = fi + 1;
                    if (sj >= fl ||
                        !(isalpha((unsigned char)fs[sj]) || fs[sj] == '_'))
                        continue;
                    size_t ns = sj;
                    while (sj < fl &&
                           (isalnum((unsigned char)fs[sj]) || fs[sj] == '_'))
                        sj++;
                    size_t nl = sj - ns;
                    bool have_named = false;
                    for (size_t ni = 0; ni < e->u.println.named_count; ni++)
                        if (e->u.println.named_lens[ni] == nl &&
                            memcmp(e->u.println.named_names[ni], fs + ns, nl) == 0)
                            have_named = true;
                    if (have_named) continue;
                    bool is_local = false;
                    for (size_t li = 0; li < s_parse_local_count; li++)
                        if (s_parse_locals[li].len == nl &&
                            memcmp(s_parse_locals[li].name, fs + ns, nl) == 0)
                            is_local = true;
                    if (!is_local) continue;
                    if (e->u.println.named_count >= 8) continue;
                    RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                    ve->u.var.name = fs + ns;
                    ve->u.var.len = nl;
                    ve->struct_id = -1;
                    size_t ni = e->u.println.named_count++;
                    e->u.println.named_names[ni] = fs + ns;
                    e->u.println.named_lens[ni] = nl;
                    e->u.println.named_index[ni] = (int)e->u.println.args.count;
                    rs_expr_list_push(&p->mod->arena, &e->u.println.args, ve);
                }
            }

            expect(p, RS_TOK_RPAREN);

            return e;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 7 && memcmp(tok.text, "matches", 7) == 0) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *subj = parse_expr(p);

            expect(p, RS_TOK_COMMA);

            RsMatchPat pats[256];

            size_t pc = 0;

            for (;;) {

                if (pc >= 256) {

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "too many patterns in matches! (max 256)");

                }

                (void)match(p, RS_TOK_PIPE);

                if (cur(p)->kind == RS_TOK_ID &&

                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {

                    advance(p);

                    pats[pc++] = (RsMatchPat){ .is_wildcard = true };

                } else {

                    s_no_pipe_binary++;

                    bool saved_pp = s_parsing_pattern;

                    s_parsing_pattern = true;

                    RsExpr *lo = parse_bin(p, 1);

                    s_parsing_pattern = saved_pp;

                    if (lo->kind == RS_EXPR_CALL &&

                        ((lo->u.call.name_len == 4 &&

                          memcmp(lo->u.call.name, "Some", 4) == 0) ||

                         (lo->u.call.name_len == 2 &&

                          memcmp(lo->u.call.name, "Ok", 2) == 0) ||

                         (lo->u.call.name_len == 3 &&

                          memcmp(lo->u.call.name, "Err", 3) == 0))) {

                        RS_SHIM(RS_SHIM_PARSER_PATTERN_BARE_VARIANT, lo->span);

                        bool is_opt = lo->u.call.name_len == 4;

                        const char *member = lo->u.call.name;

                        size_t member_len = lo->u.call.name_len;

                        RsExprList args = lo->u.call.args;

                        RsExpr *ne = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, lo->span);

                        ne->struct_id = -1;

                        ne->u.path.type_name = is_opt ? "Option" : "Result";

                        ne->u.path.type_len = 6;

                        ne->u.path.member = member;

                        ne->u.path.member_len = member_len;

                        ne->u.path.args = args;

                        ne->u.path.is_call = true;

                        lo = ne;

                    }

                    RsMatchPat rp;

                    memset(&rp, 0, sizeof(rp));

                    if (lo->kind == RS_EXPR_PATH && lo->u.path.is_call &&

                        lo->u.path.args.count == 1 &&

                        lo->u.path.args.items[0]->kind == RS_EXPR_VAR) {

                        rp.bind_name = lo->u.path.args.items[0]->u.var.name;

                        rp.bind_len = lo->u.path.args.items[0]->u.var.len;

                        rp.bind_mut = lo->u.path.args.items[0]->binding_mut;

                        rp.bind_ref = lo->u.path.args.items[0]->binding_ref;

                    }

                    if (match(p, RS_TOK_DOTDOTEQ)) {

                        RsExpr *hi = parse_bin(p, 1);

                        s_no_pipe_binary--;

                        rp.is_range = true;

                        rp.lo = lo;

                        rp.hi = hi;

                        pats[pc++] = rp;

                    } else {

                        s_no_pipe_binary--;

                        rp.lo = lo;

                        pats[pc++] = rp;

                    }

                }

                if (!match(p, RS_TOK_PIPE)) break;

            }

            RsExpr *mguard = NULL;

            if (match(p, RS_TOK_IF)) mguard = parse_expr(p);

            (void)match(p, RS_TOK_COMMA);

            expect(p, RS_TOK_RPAREN);

            RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, tok.span);

            me->type = RS_TY_BOOL;

            me->struct_id = -1;

            me->u.match_expr.subject = subj;

            me->u.match_expr.arm_count = 2;

            me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));

            RsMatchPat *ap = (RsMatchPat *)rs_alloc(&p->mod->arena, pc * sizeof(RsMatchPat));

            memcpy(ap, pats, pc * sizeof(RsMatchPat));

            RsExpr *tv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

            tv->type = RS_TY_BOOL; tv->u.bool_val = true;

            RsExpr *fv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

            fv->type = RS_TY_BOOL; fv->u.bool_val = false;

            RsMatchPat *wp = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));

            *wp = (RsMatchPat){ .is_wildcard = true };

            me->u.match_expr.arms[0] = (RsMatchArm){ .pats = ap, .pat_count = pc, .guard = mguard, .body = tv, .span = tok.span };

            me->u.match_expr.arms[1] = (RsMatchArm){ .pats = wp, .pat_count = 1, .body = fv, .span = tok.span };

            return me;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 6 && memcmp(tok.text, "assert", 6) == 0) ||

             (tok.text_len == 12 && memcmp(tok.text, "debug_assert", 12) == 0))) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *cond = parse_expr(p);

            if (match(p, RS_TOK_COMMA)) {

                int depth = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    if (depth == 0 && cur(p)->kind == RS_TOK_RPAREN) break;

                    if (cur(p)->kind == RS_TOK_LPAREN ||

                        cur(p)->kind == RS_TOK_LBRACKET ||

                        cur(p)->kind == RS_TOK_LBRACE) depth++;

                    else if ((cur(p)->kind == RS_TOK_RPAREN ||

                              cur(p)->kind == RS_TOK_RBRACKET ||

                              cur(p)->kind == RS_TOK_RBRACE) && depth > 0) depth--;

                    advance(p);

                }

            }

            expect(p, RS_TOK_RPAREN);

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);

            e->type = RS_TY_VOID;

            e->u.assert_expr.cond = cond;

            return e;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 9 && memcmp(tok.text, "assert_eq", 9) == 0) ||

             (tok.text_len == 15 && memcmp(tok.text, "debug_assert_eq", 15) == 0))) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *lhs = parse_expr(p);

            expect(p, RS_TOK_COMMA);

            RsExpr *rhs = parse_expr(p);

            if (match(p, RS_TOK_COMMA)) {

                int depth = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    if (depth == 0 && cur(p)->kind == RS_TOK_RPAREN) break;

                    if (cur(p)->kind == RS_TOK_LPAREN ||

                        cur(p)->kind == RS_TOK_LBRACKET ||

                        cur(p)->kind == RS_TOK_LBRACE) depth++;

                    else if ((cur(p)->kind == RS_TOK_RPAREN ||

                              cur(p)->kind == RS_TOK_RBRACKET ||

                              cur(p)->kind == RS_TOK_RBRACE) && depth > 0) depth--;

                    advance(p);

                }

            }

            expect(p, RS_TOK_RPAREN);

            RsExpr *eq = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, tok.span);

            eq->u.binary.op = RS_BIN_EQ;

            eq->u.binary.lhs = lhs;

            eq->u.binary.rhs = rhs;

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);

            e->type = RS_TY_VOID;

            e->u.assert_expr.cond = eq;

            return e;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 9 && memcmp(tok.text, "assert_ne", 9) == 0) ||

             (tok.text_len == 15 && memcmp(tok.text, "debug_assert_ne", 15) == 0))) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            RsExpr *lhs = parse_expr(p);

            expect(p, RS_TOK_COMMA);

            RsExpr *rhs = parse_expr(p);

            if (match(p, RS_TOK_COMMA)) {

                int depth = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    if (depth == 0 && cur(p)->kind == RS_TOK_RPAREN) break;

                    if (cur(p)->kind == RS_TOK_LPAREN ||

                        cur(p)->kind == RS_TOK_LBRACKET ||

                        cur(p)->kind == RS_TOK_LBRACE) depth++;

                    else if ((cur(p)->kind == RS_TOK_RPAREN ||

                              cur(p)->kind == RS_TOK_RBRACKET ||

                              cur(p)->kind == RS_TOK_RBRACE) && depth > 0) depth--;

                    advance(p);

                }

            }

            expect(p, RS_TOK_RPAREN);

            RsExpr *ne = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, tok.span);

            ne->u.binary.op = RS_BIN_NEQ;

            ne->u.binary.lhs = lhs;

            ne->u.binary.rhs = rhs;

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);

            e->type = RS_TY_VOID;

            e->u.assert_expr.cond = ne;

            return e;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            ((tok.text_len == 5 && memcmp(tok.text, "panic", 5) == 0) ||

             (tok.text_len == 4 && memcmp(tok.text, "todo", 4) == 0) ||

             (tok.text_len == 13 && memcmp(tok.text, "unimplemented", 13) == 0))) {

            advance(p);

            expect(p, RS_TOK_LPAREN);

            int pdepth = 1;

            while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                advance(p);

            }

            RsExpr *f = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

            f->type = RS_TY_BOOL;

            f->u.bool_val = false;

            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);

            e->type = RS_TY_VOID;

            e->u.assert_expr.cond = f;

            return e;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 3 && memcmp(tok.text, "vec", 3) == 0) {

            advance(p); /* ! */

            RsTokKind close = RS_TOK_RBRACKET;

            if (match(p, RS_TOK_LBRACKET)) close = RS_TOK_RBRACKET;

            else if (match(p, RS_TOK_LPAREN)) close = RS_TOK_RPAREN;

            else {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected '[' or '(' after vec!");

            }

            RsExpr *ve = rs_new_expr(&p->mod->arena, RS_EXPR_VEC_LIT, tok.span);

            ve->type = RS_TY_STRUCT;

            ve->struct_id = -1;

            if (cur(p)->kind != close) {

                RsExpr *first = parse_expr(p);

                if (match(p, RS_TOK_SEMI)) {

                    ve->u.vec_lit.is_repeat = true;

                    ve->u.vec_lit.repeat_val = first;

                    ve->u.vec_lit.repeat_count = parse_expr(p);

                } else {

                    rs_expr_list_push(&p->mod->arena, &ve->u.vec_lit.elems, first);

                    while (match(p, RS_TOK_COMMA)) {

                        if (cur(p)->kind == close) break;

                        rs_expr_list_push(&p->mod->arena, &ve->u.vec_lit.elems,

                                          parse_expr(p));

                    }

                }

            }

            if (close == RS_TOK_RBRACKET) expect(p, RS_TOK_RBRACKET);

            else expect(p, RS_TOK_RPAREN);

            return ve;

        }

        if (cur(p)->kind == RS_TOK_BANG &&

            tok.text_len == 3 && memcmp(tok.text, "cfg", 3) == 0) {

            advance(p);

            RsTok toks[128];

            size_t count = 0;

            int depth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTok t = *cur(p);

                if (count < sizeof(toks) / sizeof(toks[0]))

                    toks[count++] = t;

                if (t.kind == RS_TOK_LPAREN) depth++;

                else if (t.kind == RS_TOK_RPAREN) depth--;

                advance(p);

                if (depth <= 0) break;

            }

            bool enabled = rs_cfg_eval_tokens(toks, count) != 0;

            RsExpr *be = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

            be->type = RS_TY_BOOL;

            be->u.bool_val = enabled;

            return be;

        }

        if (cur(p)->kind == RS_TOK_BANG) {

            RS_SHIM(RS_SHIM_PARSER_UNKNOWN_MACRO_DROP, tok.span);

            advance(p);

            if (cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_LBRACKET ||

                cur(p)->kind == RS_TOK_LBRACE) {

                int mdepth = 0;

                do {

                    if (cur(p)->kind == RS_TOK_LPAREN ||

                        cur(p)->kind == RS_TOK_LBRACKET ||

                        cur(p)->kind == RS_TOK_LBRACE) mdepth++;

                    else if (cur(p)->kind == RS_TOK_RPAREN ||

                             cur(p)->kind == RS_TOK_RBRACKET ||

                             cur(p)->kind == RS_TOK_RBRACE) mdepth--;

                    advance(p);

                } while (mdepth > 0 && cur(p)->kind != RS_TOK_EOF);

            }

            RsExpr *blk = cp_unit(&p->mod->arena, tok.span);

            blk->type = RS_TY_INFER;

            return blk;

        }

        if (cur(p)->kind == RS_TOK_LPAREN) {

            const RsClosureAlias *ca = find_closure_alias(tok.text, tok.text_len);

            if (ca && !parse_local_shadowed(tok.text, tok.text_len)) {

                advance(p); /* '(' */

                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, tok.span);

                e->u.call.name = ca->fn_name;

                e->u.call.name_len = ca->fn_len;

                parse_call_args_list(p, &e->u.call.args);

                for (size_t ci = 0; ci < ca->cap_count; ci++) {

                    RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                    ce->u.var.name = ca->cap_names[ci];

                    ce->u.var.len = ca->cap_lens[ci];

                    ce->struct_id = -1;

                    rs_expr_list_push(&p->mod->arena, &e->u.call.args, ce);

                }

                return e;

            }

        }

        MgPath path;

        memset(&path, 0, sizeof(path));

        path.segs[0] = tok.text;

        path.lens[0] = tok.text_len;

        path.count = 1;

        while (cur(p)->kind == RS_TOK_COLONCOLON) {

            advance(p);

            split_shl_to_lt(p);

            if (cur(p)->kind == RS_TOK_LT)

                return finish_turbofish_path(p, &path, tok.span);

            if (cur(p)->kind != RS_TOK_ID)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected identifier after '::'");

            if (path.count >= RS_MG_MAX_PATH)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "path is too long (max %d segments)",

                                       RS_MG_MAX_PATH);

            path.segs[path.count] = cur(p)->text;

            path.lens[path.count] = cur(p)->text_len;

            path.count++;

            advance(p);

        }

        return finish_path_expr(p, &path, tok.span);

    }



    cf_micro_diag_error_at(tok.span.line, tok.span.col,

                           "expected expression, got %s", rs_tok_name(tok.kind));

    return rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, tok.span);

}



static RsExpr *parse_postfix(RsParser *p) {

    RsExpr *e = parse_primary(p);

    for (;;) {

        if (cur(p)->kind == RS_TOK_LPAREN &&

            e->kind != RS_EXPR_IF && e->kind != RS_EXPR_MATCH &&

            e->kind != RS_EXPR_STRUCT_LIT && e->kind != RS_EXPR_ARRAY_LIT &&

            e->kind != RS_EXPR_TUPLE_LIT) {

            advance(p);

            RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, e->span);

            ce->u.call.name = "";

            ce->u.call.name_len = 0;

            ce->u.call.callee_expr = e;

            parse_call_args_list(p, &ce->u.call.args);

            ce->struct_id = -1;

            e = ce;

            continue;

        }

        if (match(p, RS_TOK_DOT)) {

            if (cur(p)->kind == RS_TOK_INT) {

                RsTok idx = *cur(p);

                advance(p);

                RsExpr *ti = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, idx.span);

                ti->u.tuple_index.base = e;

                ti->u.tuple_index.index = (size_t)idx.int_val;

                ti->struct_id = -1;

                e = ti;

                continue;

            }

            RsTok fname = expect(p, RS_TOK_ID);

            RsTypeKind mtargs[8];

            int msids[8];

            size_t mtac = 0;

            if (cur(p)->kind == RS_TOK_COLONCOLON) {

                advance(p);

                split_shl_to_lt(p);

                if (cur(p)->kind == RS_TOK_LT)

                    mtac = parse_type_arg_list(p, mtargs, msids, NULL);

            }

            if (fname.text_len == 5 && memcmp(fname.text, "await", 5) == 0 &&

                cur(p)->kind != RS_TOK_LPAREN) {

                RsExpr *ae = rs_new_expr(&p->mod->arena, RS_EXPR_AWAIT, fname.span);

                ae->u.await_expr.expr = e;

                ae->struct_id = -1;

                e = ae;

                continue;

            }

            if (match(p, RS_TOK_LPAREN)) {

                RsExpr *mc = rs_new_expr(&p->mod->arena, RS_EXPR_METHOD_CALL, fname.span);

                mc->u.method_call.receiver = e;

                mc->u.method_call.name = fname.text;

                mc->u.method_call.name_len = fname.text_len;

                mc->u.method_call.recv_struct_id = -1;

                mc->struct_id = -1;

                mc->explicit_type_count = mtac;

                for (size_t mi = 0; mi < mtac && mi < 8; mi++) {

                    mc->explicit_types[mi] = mtargs[mi];

                    mc->explicit_sids[mi] = msids[mi];

                }

                parse_call_args_list(p, &mc->u.method_call.args);

                e = mc;

            } else {

                RsExpr *f = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, fname.span);

                f->u.field.base = e;

                f->u.field.name = fname.text;

                f->u.field.name_len = fname.text_len;

                f->struct_id = -1;

                e = f;

            }

        } else if (match(p, RS_TOK_LBRACKET)) {

            RsSpan ispan = cur(p)->span;

            RsExpr *lo = NULL, *hi = NULL;

            bool is_range = false;

            bool is_inclusive_range = false;

            if (cur(p)->kind == RS_TOK_DOTDOT || cur(p)->kind == RS_TOK_DOTDOTEQ) {

                is_range = true;

                is_inclusive_range = (cur(p)->kind == RS_TOK_DOTDOTEQ);

                advance(p);

                if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_bin(p, 1);

            } else {

                lo = parse_bin(p, 1);

                if (cur(p)->kind == RS_TOK_DOTDOT || cur(p)->kind == RS_TOK_DOTDOTEQ) {

                    is_range = true;

                    is_inclusive_range = (cur(p)->kind == RS_TOK_DOTDOTEQ);

                    advance(p);

                    if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_bin(p, 1);

                }

            }

            if (is_inclusive_range && hi) {

                RsExpr *one = rs_new_expr(&p->mod->arena, RS_EXPR_INT, hi->span);

                one->type = RS_TY_I64;

                one->u.int_lit.val = 1;

                RsExpr *plus = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, hi->span);

                plus->u.binary.op = RS_BIN_ADD;

                plus->u.binary.lhs = hi;

                plus->u.binary.rhs = one;

                hi = plus;

            }

            expect(p, RS_TOK_RBRACKET);

            RsExpr *ie = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, ispan);

            ie->u.index.base = e;

            ie->u.index.index = lo;

            ie->u.index.hi = hi;

            ie->u.index.is_range = is_range;

            ie->struct_id = -1;

            e = ie;

        } else if (match(p, RS_TOK_QUESTION)) {

            RsExpr *te = rs_new_expr(&p->mod->arena, RS_EXPR_TRY, cur(p)->span);

            te->u.try_expr.expr = e;

            te->u.try_expr.ok_variant = -1;

            te->struct_id = -1;

            e = te;

        } else {

            break;

        }

    }

    return e;

}



static RsExpr *parse_unary_base(RsParser *p) {

    split_andand_to_amp(p);

    RsTok tok = *cur(p);

    if (tok.kind == RS_TOK_AMP) {

        advance(p);

        bool is_raw = false;

        /* `&raw const place` / `&raw mut place` (raw references). */

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

            memcmp(cur(p)->text, "raw", 3) == 0) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_CONST || lx.cur.kind == RS_TOK_MUT) {

                advance(p);

                is_raw = true;

            }

        }

        bool is_mut;

        if (is_raw) {

            is_mut = match(p, RS_TOK_MUT);

            if (!is_mut) (void)match(p, RS_TOK_CONST);

        } else {

            is_mut = match(p, RS_TOK_MUT);

        }

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);

        e->struct_id = -1;

        e->u.borrow.is_mut = is_mut;

        e->u.borrow.is_raw = is_raw;

        e->u.borrow.expr = parse_unary_base(p);

        return e;

    }

    if (tok.kind == RS_TOK_STAR) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);

        e->u.unary.op = RS_UN_DEREF;

        e->u.unary.operand = parse_unary_base(p);

        e->struct_id = -1;

        return e;

    }

    if (tok.kind == RS_TOK_MINUS || tok.kind == RS_TOK_BANG || tok.kind == RS_TOK_TILDE) {

        advance(p);

        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);

        e->u.unary.op = (tok.kind == RS_TOK_MINUS) ? RS_UN_NEG :

                        (tok.kind == RS_TOK_BANG)  ? RS_UN_NOT : RS_UN_BITNOT;

        e->u.unary.operand = parse_unary_base(p);

        return e;

    }

    return parse_postfix(p);

}



static RsExpr *parse_unary(RsParser *p) {

    RsExpr *e = parse_unary_base(p);

    while (cur(p)->kind == RS_TOK_AS) {

        RsSpan span = cur(p)->span;

        advance(p);

        RsExpr *cast = rs_new_expr(&p->mod->arena, RS_EXPR_CAST, span);

        cast->u.cast.expr = e;

        int tsid = -1;

        cast->u.cast.target = parse_type(p, &tsid);

        cast->u.cast.target_struct_id = tsid;

        cast->type = cast->u.cast.target;

        cast->struct_id = tsid;

        e = cast;

    }

    return e;

}



static int bin_prec(RsTokKind kind, RsBinaryOp *out_op) {

    switch (kind) {

    case RS_TOK_OROR:    *out_op = RS_BIN_OR;     return 1;

    case RS_TOK_ANDAND:  *out_op = RS_BIN_AND;    return 2;

    case RS_TOK_EQEQ:    *out_op = RS_BIN_EQ;     return 3;

    case RS_TOK_NEQ:     *out_op = RS_BIN_NEQ;    return 3;

    case RS_TOK_LT:      *out_op = RS_BIN_LT;     return 3;

    case RS_TOK_LE:      *out_op = RS_BIN_LE;     return 3;

    case RS_TOK_GT:      *out_op = RS_BIN_GT;     return 3;

    case RS_TOK_GE:      *out_op = RS_BIN_GE;     return 3;

    case RS_TOK_PIPE:    *out_op = RS_BIN_BITOR;  return 4;

    case RS_TOK_CARET:   *out_op = RS_BIN_BITXOR; return 5;

    case RS_TOK_AMP:     *out_op = RS_BIN_BITAND; return 6;

    case RS_TOK_SHL:     *out_op = RS_BIN_SHL;    return 7;

    case RS_TOK_SHR:     *out_op = RS_BIN_SHR;    return 7;

    case RS_TOK_PLUS:    *out_op = RS_BIN_ADD;    return 8;

    case RS_TOK_MINUS:   *out_op = RS_BIN_SUB;    return 8;

    case RS_TOK_STAR:    *out_op = RS_BIN_MUL;    return 9;

    case RS_TOK_SLASH:   *out_op = RS_BIN_DIV;    return 9;

    case RS_TOK_PERCENT: *out_op = RS_BIN_MOD;    return 9;

    default: return -1;

    }

}



static RsExpr *parse_bin(RsParser *p, int min_prec) {

    RsExpr *lhs = parse_unary(p);

    for (;;) {

        if (s_no_pipe_binary && cur(p)->kind == RS_TOK_PIPE) break;

        RsBinaryOp op;

        int prec = bin_prec(cur(p)->kind, &op);

        if (prec < min_prec) break;

        RsSpan span = cur(p)->span;

        advance(p);

        RsExpr *rhs = parse_bin(p, prec + 1);

        RsExpr *bin = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, span);

        bin->u.binary.op = op;

        bin->u.binary.lhs = lhs;

        bin->u.binary.rhs = rhs;

        lhs = bin;

    }

    return lhs;

}



static bool tok_to_assign_op(RsTokKind kind, RsAssignOp *out);



static RsExpr *parse_range_after_lhs(RsParser *p, RsExpr *lhs) {

    if (cur(p)->kind == RS_TOK_DOTDOT || cur(p)->kind == RS_TOK_DOTDOTEQ) {

        bool inc = (cur(p)->kind == RS_TOK_DOTDOTEQ);

        RsSpan rspan = cur(p)->span;

        advance(p);

        RsExpr *hi = NULL;

        if (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_COMMA &&

            cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_RBRACE &&

            cur(p)->kind != RS_TOK_RBRACKET && cur(p)->kind != RS_TOK_LBRACE &&

            cur(p)->kind != RS_TOK_EOF)

            hi = parse_bin(p, 1);

        RsExpr *re = rs_new_expr(&p->mod->arena, RS_EXPR_RANGE, rspan);

        re->struct_id = -1;

        re->u.range_expr.lo = lhs;

        re->u.range_expr.hi = hi;

        re->u.range_expr.inclusive = inc;

        return re;

    }

    return lhs;

}



static RsExpr *parse_expr(RsParser *p) {

    RsExpr *lhs = NULL;

    if (cur(p)->kind == RS_TOK_DOTDOT || cur(p)->kind == RS_TOK_DOTDOTEQ) {

        bool inc = (cur(p)->kind == RS_TOK_DOTDOTEQ);

        RsSpan rspan = cur(p)->span;

        advance(p);

        RsExpr *hi = NULL;

        if (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_COMMA &&

            cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_RBRACE &&

            cur(p)->kind != RS_TOK_RBRACKET && cur(p)->kind != RS_TOK_LBRACE &&

            cur(p)->kind != RS_TOK_EOF)

            hi = parse_bin(p, 1);

        RsExpr *re = rs_new_expr(&p->mod->arena, RS_EXPR_RANGE, rspan);

        re->struct_id = -1;

        re->u.range_expr.lo = NULL;

        re->u.range_expr.hi = hi;

        re->u.range_expr.inclusive = inc;

        lhs = re;

    } else {

        lhs = parse_bin(p, 1);

    }

    if (match(p, RS_TOK_AT)) {

        RsExpr *rhs = parse_bin(p, 1);

        if (lhs->kind == RS_EXPR_VAR) {

            RsExpr *ap = rs_new_expr(&p->mod->arena, RS_EXPR_AT_PATTERN, lhs->span);

            ap->struct_id = -1;

            ap->u.at_pattern.name = lhs->u.var.name;

            ap->u.at_pattern.name_len = lhs->u.var.len;

            ap->u.at_pattern.subpat = rhs;

            ap->u.at_pattern.is_mut = false;

            return ap;

        }

        RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, lhs->span);

        t->type = RS_TY_TUPLE;

        t->struct_id = -1;

        rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, lhs);

        rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, rhs);

        return t;

    }

    lhs = parse_range_after_lhs(p, lhs);

    RsAssignOp aop;

    if (tok_to_assign_op(cur(p)->kind, &aop)) {

        RsSpan span = cur(p)->span;

        advance(p);

        RsExpr *rhs = parse_expr(p);

        RsExpr *blk = cp_unit(&p->mod->arena, span);

        blk->type = RS_TY_VOID;

        RsStmt *st = cp_assign_from_expr(&p->mod->arena, lhs, rhs, span);

        st->u.assign_s.op = aop;

        rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, st);

        return blk;

    }

    return lhs;

}



static bool tok_to_assign_op(RsTokKind kind, RsAssignOp *out) {

    switch (kind) {

    case RS_TOK_EQ:        *out = RS_ASSIGN_EQ;     return true;

    case RS_TOK_PLUSEQ:    *out = RS_ASSIGN_ADD;    return true;

    case RS_TOK_MINUSEQ:   *out = RS_ASSIGN_SUB;    return true;

    case RS_TOK_STAREQ:    *out = RS_ASSIGN_MUL;    return true;

    case RS_TOK_SLASHEQ:   *out = RS_ASSIGN_DIV;    return true;

    case RS_TOK_PERCENTEQ: *out = RS_ASSIGN_MOD;    return true;

    case RS_TOK_AMPEQ:     *out = RS_ASSIGN_BITAND; return true;

    case RS_TOK_PIPEEQ:    *out = RS_ASSIGN_BITOR;  return true;

    case RS_TOK_CARETEQ:   *out = RS_ASSIGN_BITXOR; return true;

    case RS_TOK_SHLEQ:     *out = RS_ASSIGN_SHL;    return true;

    case RS_TOK_SHREQ:     *out = RS_ASSIGN_SHR;    return true;

    default: return false;

    }

}



__attribute__((unused))

static void prepend_stmt(RsArena *arena, RsBlock *blk, RsStmt *s) {

    RsBlock nb;

    memset(&nb, 0, sizeof(nb));

    rs_block_push(arena, &nb, s);

    for (size_t i = 0; i < blk->count; i++) rs_block_push(arena, &nb, blk->items[i]);

    nb.tail = blk->tail;

    *blk = nb;

}



static RsExpr *parse_pattern_expr(RsParser *p) {

    bool saved_pp = s_parsing_pattern;

    s_parsing_pattern = true;

    RsExpr *pat = parse_primary(p);

    s_parsing_pattern = saved_pp;

    if (!pat) return pat;

    if (pat->kind == RS_EXPR_CALL &&

        ((pat->u.call.name_len == 4 && memcmp(pat->u.call.name, "Some", 4) == 0) ||

         (pat->u.call.name_len == 2 && memcmp(pat->u.call.name, "Ok", 2) == 0) ||

         (pat->u.call.name_len == 3 && memcmp(pat->u.call.name, "Err", 3) == 0))) {

        RS_SHIM(RS_SHIM_PARSER_PATTERN_BARE_VARIANT, pat->span);

        bool is_opt = pat->u.call.name_len == 4;

        const char *member = pat->u.call.name;

        size_t member_len = pat->u.call.name_len;

        RsExprList args = pat->u.call.args;

        RsExpr *ne = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, pat->span);

        ne->struct_id = -1;

        ne->u.path.type_name = is_opt ? "Option" : "Result";

        ne->u.path.type_len = is_opt ? 6 : 6;

        ne->u.path.member = member;

        ne->u.path.member_len = member_len;

        ne->u.path.args = args;

        ne->u.path.is_call = true;

        pat = ne;

    } else if (pat->kind == RS_EXPR_VAR && pat->u.var.len == 4 &&

               memcmp(pat->u.var.name, "None", 4) == 0) {

        RS_SHIM(RS_SHIM_PARSER_PATTERN_BARE_VARIANT, pat->span);

        pat->kind = RS_EXPR_PATH;

        pat->u.path.type_name = "Option";

        pat->u.path.type_len = 6;

        pat->u.path.member = "None";

        pat->u.path.member_len = 4;

        pat->u.path.is_call = false;

    }

    return pat;

}



static RsExpr *parse_pattern_expr_ext(RsParser *p) {

    split_andand_to_amp(p);

    int ref_depth = 0;

    bool leading_ref = false;

    bool leading_mut = false;

    for (;;) {

        split_andand_to_amp(p);

        if (match(p, RS_TOK_AMP)) {

            if (match(p, RS_TOK_MUT)) leading_mut = true;

            ref_depth++;

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

            memcmp(cur(p)->text, "ref", 3) == 0) {

            advance(p);

            leading_ref = true;

            if (match(p, RS_TOK_MUT)) leading_mut = true;

            continue;

        }

        if (match(p, RS_TOK_MUT)) {

            leading_mut = true;

            continue;

        }

        break;

    }

    {
        RsLexer alx = p->lex;
        rs_lex_next(&alx);
        if (cur(p)->kind == RS_TOK_ID && alx.cur.kind == RS_TOK_AT) {
            /* `name @ subpattern` binding. */
            RsTok anm = *cur(p);
            advance(p);
            advance(p); /* @ */
            RsExpr *sub = parse_pattern_expr_ext(p);
            RsExpr *ap = rs_new_expr(&p->mod->arena, RS_EXPR_AT_PATTERN, anm.span);
            ap->struct_id = -1;
            ap->u.at_pattern.name = anm.text;
            ap->u.at_pattern.name_len = anm.text_len;
            ap->u.at_pattern.subpat = sub;
            ap->u.at_pattern.is_mut = leading_mut;
            if (leading_ref) ap->binding_ref = true;
            if (leading_mut) ap->binding_mut = true;
            RsExpr *wp = ap;
            for (int ri = 0; ri < ref_depth; ri++) {
                RsExpr *br = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, anm.span);
                br->struct_id = -1;
                br->u.borrow.expr = wp;
                wp = br;
            }
            return wp;
        }
    }

    RsSpan sp = cur(p)->span;

    RsExpr *pat = parse_pattern_expr(p);

    pat = parse_range_after_lhs(p, pat);

    if (pat && leading_ref) pat->binding_ref = true;

    if (pat && leading_mut) pat->binding_mut = true;

    for (int ri = 0; ri < ref_depth; ri++) {

        RsExpr *br = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, sp);

        br->struct_id = -1;

        br->u.borrow.expr = pat;

        pat = br;

    }

    return pat;

}



static RsExpr *make_block_expr(RsArena *arena, RsBlock blk, RsSpan span) {

    RsExpr *e = rs_new_expr(arena, RS_EXPR_IF, span);

    RsExpr *cond = rs_new_expr(arena, RS_EXPR_BOOL, span);

    cond->type = RS_TY_BOOL;

    cond->u.bool_val = true;

    e->type = RS_TY_INFER;

    e->u.if_expr.cond = cond;

    e->u.if_expr.has_else = false;

    e->u.if_expr.then_blk = blk;

    return e;

}



static RsMatchPat *make_pattern_pat(RsArena *arena, RsExpr *pat_expr, RsSpan span) {

    RsMatchPat *p = (RsMatchPat *)rs_alloc(arena, sizeof(RsMatchPat));

    memset(p, 0, sizeof(*p));

    p->lo = pat_expr;

    (void)span;

    if (pat_expr && pat_expr->kind == RS_EXPR_PATH &&

        pat_expr->u.path.is_call && pat_expr->u.path.args.count == 1 &&

        pat_expr->u.path.args.items[0]->kind == RS_EXPR_VAR) {

        p->bind_name = pat_expr->u.path.args.items[0]->u.var.name;

        p->bind_len = pat_expr->u.path.args.items[0]->u.var.len;

        p->bind_mut = pat_expr->u.path.args.items[0]->binding_mut;

        p->bind_ref = pat_expr->u.path.args.items[0]->binding_ref;

    }

    return p;

}



static RsExpr *make_if_let_match(RsParser *p, RsExpr *pat_expr, RsExpr *subject,

                                 RsBlock then_blk, RsBlock else_blk,

                                 bool has_else, RsSpan span) {

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);

    me->u.match_expr.subject = subject;

    me->u.match_expr.arm_count = 2;

    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(

        &p->mod->arena, 2 * sizeof(RsMatchArm));

    RsMatchPat *p0 = make_pattern_pat(&p->mod->arena, pat_expr, span);

    RsExpr *then_expr = make_block_expr(&p->mod->arena, then_blk, span);

    me->u.match_expr.arms[0] = (RsMatchArm){

        .pats = p0, .pat_count = 1, .body = then_expr, .span = span

    };

    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));

    memset(p1, 0, sizeof(*p1));

    p1->is_wildcard = true;

    RsBlock eb = else_blk;

    if (!has_else) memset(&eb, 0, sizeof(eb));

    RsExpr *else_expr = make_block_expr(&p->mod->arena, eb, span);

    me->u.match_expr.arms[1] = (RsMatchArm){

        .pats = p1, .pat_count = 1, .body = else_expr, .span = span

    };

    return me;

}



static void collect_pattern_bindings_rec(const RsExpr *e, const char **names,

                                         size_t *lens, bool *muts, bool bind_mut,

                                         size_t *count) {

    if (!e || *count >= 32) return;

    if (e->kind == RS_EXPR_VAR) {

        if (!(e->u.var.len == 1 && e->u.var.name[0] == '_')) {

            names[*count] = e->u.var.name;

            lens[*count] = e->u.var.len;

            if (muts) muts[*count] = bind_mut || e->binding_mut;

            (*count)++;

        }

        return;

    }

    if (e->kind == RS_EXPR_AT_PATTERN) {

        const char *nm = e->u.at_pattern.name;

        size_t nl = e->u.at_pattern.name_len;

        bool am = bind_mut || e->u.at_pattern.is_mut;

        if (!(nl == 1 && nm[0] == '_')) {

            names[*count] = nm;

            lens[*count] = nl;

            if (muts) muts[*count] = am;

            (*count)++;

        }

        collect_pattern_bindings_rec(e->u.at_pattern.subpat, names, lens, muts,

                                     am, count);

        return;

    }

    if (e->kind == RS_EXPR_PATH) {

        if (e->u.path.is_struct_lit) {

            for (size_t i = 0; i < e->u.path.field_count; i++)

                collect_pattern_bindings_rec(e->u.path.fields[i].value, names, lens,

                                             muts, bind_mut, count);

        } else if (e->u.path.is_call) {

            for (size_t i = 0; i < e->u.path.args.count; i++)

                collect_pattern_bindings_rec(e->u.path.args.items[i], names, lens,

                                             muts, bind_mut, count);

        }

        return;

    }

    if (e->kind == RS_EXPR_CALL) {

        for (size_t i = 0; i < e->u.call.args.count; i++)

            collect_pattern_bindings_rec(e->u.call.args.items[i], names, lens,

                                         muts, bind_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_STRUCT_LIT) {

        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)

            collect_pattern_bindings_rec(e->u.struct_lit.fields[i].value, names, lens,

                                         muts, bind_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_TUPLE_LIT) {

        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)

            collect_pattern_bindings_rec(e->u.tuple_lit.elems.items[i], names, lens,

                                         muts, bind_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_ARRAY_LIT) {

        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)

            collect_pattern_bindings_rec(e->u.array_lit.elems.items[i], names, lens,

                                         muts, bind_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_VEC_LIT) {

        if (e->u.vec_lit.is_repeat) {

            collect_pattern_bindings_rec(e->u.vec_lit.repeat_val, names, lens,

                                         muts, bind_mut, count);

            collect_pattern_bindings_rec(e->u.vec_lit.repeat_count, names, lens,

                                         muts, bind_mut, count);

        } else {

            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)

                collect_pattern_bindings_rec(e->u.vec_lit.elems.items[i], names, lens,

                                             muts, bind_mut, count);

        }

        return;

    }

    if (e->kind == RS_EXPR_BORROW) {

        collect_pattern_bindings_rec(e->u.borrow.expr, names, lens, muts,

                                     bind_mut || e->u.borrow.is_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_BINARY) {

        collect_pattern_bindings_rec(e->u.binary.lhs, names, lens, muts, bind_mut, count);

        collect_pattern_bindings_rec(e->u.binary.rhs, names, lens, muts, bind_mut, count);

        return;

    }

    if (e->kind == RS_EXPR_UNARY) {

        collect_pattern_bindings_rec(e->u.unary.operand, names, lens, muts, bind_mut, count);

        return;

    }

}



static void collect_pattern_bindings(const RsExpr *e, const char **names,

                                     size_t *lens, bool *muts, size_t *count) {

    collect_pattern_bindings_rec(e, names, lens, muts, false, count);

}



static RsExpr *make_pattern_match_expr(RsParser *p, RsExpr *pat_expr,

                                       const char *subj_name, size_t subj_len,

                                       RsExpr *on_match, RsExpr *on_miss,

                                       RsSpan span) {

    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);

    subj->u.var.name = subj_name;

    subj->u.var.len = subj_len;

    subj->struct_id = -1;

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);

    me->u.match_expr.subject = subj;

    me->u.match_expr.arm_count = 2;

    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(

        &p->mod->arena, 2 * sizeof(RsMatchArm));

    RsMatchPat *p0 = make_pattern_pat(&p->mod->arena, pat_expr, span);

    me->u.match_expr.arms[0] = (RsMatchArm){

        .pats = p0, .pat_count = 1, .body = on_match, .span = span

    };

    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));

    memset(p1, 0, sizeof(*p1));

    p1->is_wildcard = true;

    me->u.match_expr.arms[1] = (RsMatchArm){

        .pats = p1, .pat_count = 1, .body = on_miss, .span = span

    };

    return me;

}



static bool at_pattern_let(RsParser *p) {

    if (cur(p)->kind != RS_TOK_ID) return false;

    RsTok tok = *cur(p);

    if (tok.text_len == 3 && memcmp(tok.text, "mut", 3) == 0) return false;

    RsLexer lx = p->lex;

    rs_lex_next(&lx);

    RsTokKind nk = lx.cur.kind;

    if (nk == RS_TOK_LBRACE || nk == RS_TOK_COLONCOLON || nk == RS_TOK_LPAREN ||
        nk == RS_TOK_AT)

        return true;

    if (nk == RS_TOK_EQ &&

        ((tok.text_len == 4 && (memcmp(tok.text, "Some", 4) == 0 ||

                                memcmp(tok.text, "None", 4) == 0)) ||

         (tok.text_len == 2 && memcmp(tok.text, "Ok", 2) == 0) ||

         (tok.text_len == 3 && memcmp(tok.text, "Err", 3) == 0)))

        return true;

    return false;

}

/* Lookahead for the fast tuple-let path: every element must be a
 * simple binding (&* ref? mut? IDENT), otherwise the general
 * pattern path handles nested/unit/literal/rest elements. */
static bool let_tuple_pattern_is_simple(RsParser *p) {
    if (cur(p)->kind != RS_TOK_LPAREN) return false;
    RsLexer lx = p->lex;
    rs_lex_next(&lx);
    for (;;) {
        if (lx.cur.kind == RS_TOK_RPAREN) return true;
        if (lx.cur.kind == RS_TOK_EOF) return false;
        while (lx.cur.kind == RS_TOK_AMP || lx.cur.kind == RS_TOK_ANDAND)
            rs_lex_next(&lx);
        for (;;) {
            if (lx.cur.kind == RS_TOK_ID &&
                ((lx.cur.text_len == 3 && memcmp(lx.cur.text, "ref", 3) == 0) ||
                 (lx.cur.text_len == 3 && memcmp(lx.cur.text, "mut", 3) == 0)))
                rs_lex_next(&lx);
            else break;
        }
        if (lx.cur.kind != RS_TOK_ID) return false;
        rs_lex_next(&lx);
        if (lx.cur.kind == RS_TOK_COMMA) {
            rs_lex_next(&lx);
            continue;
        }
        return lx.cur.kind == RS_TOK_RPAREN;
    }
}

static void rewrite_loop_breaks(RsArena *arena, RsBlock *blk,

                                const char *var_name, size_t var_len) {

    RsBlock nb;

    memset(&nb, 0, sizeof(nb));

    for (size_t i = 0; i < blk->count; i++) {

        RsStmt *st = blk->items[i];

        if (st->kind == RS_STMT_BREAK && st->u.ret_expr) {

            RsStmt *as = rs_new_stmt(arena, RS_STMT_ASSIGN, st->span);

            as->u.assign_s.name = var_name;

            as->u.assign_s.name_len = var_len;

            as->u.assign_s.op = RS_ASSIGN_EQ;

            as->u.assign_s.value = st->u.ret_expr;

            rs_block_push(arena, &nb, as);

            st->u.ret_expr = NULL;

            rs_block_push(arena, &nb, st);

        } else {

            if (st->kind == RS_STMT_IF) {

                rewrite_loop_breaks(arena, &st->u.if_s.then_blk, var_name, var_len);

                if (st->u.if_s.has_else)

                    rewrite_loop_breaks(arena, &st->u.if_s.else_blk, var_name, var_len);

            } else if (st->kind == RS_STMT_BLOCK) {

                rewrite_loop_breaks(arena, &st->u.block_s, var_name, var_len);

            } else if (st->kind == RS_STMT_WHILE) {

                rewrite_loop_breaks(arena, &st->u.while_s.body, var_name, var_len);

            } else if (st->kind == RS_STMT_FOR) {

                rewrite_loop_breaks(arena, &st->u.for_s.body, var_name, var_len);

            }

            rs_block_push(arena, &nb, st);

        }

    }

    nb.tail = blk->tail;

    *blk = nb;

}



static RsAttr *parse_attrs(RsParser *p, int *out_enabled);



static void skip_parser_braces(RsParser *p) {

    expect(p, RS_TOK_LBRACE);

    int depth = 1;

    while (depth > 0) {

        if (cur(p)->kind == RS_TOK_EOF)

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "unterminated block");

        if (cur(p)->kind == RS_TOK_LBRACE) depth++;

        else if (cur(p)->kind == RS_TOK_RBRACE) depth--;

        advance(p);

    }

}



static void skip_parser_item_tail(RsParser *p) {

    int paren = 0, bracket = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (paren == 0 && bracket == 0 && k == RS_TOK_LBRACE) {

            skip_parser_braces(p);

            return;

        }

        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {

            advance(p);

            return;

        }

        if (k == RS_TOK_LPAREN) paren++;

        else if (k == RS_TOK_RPAREN) paren--;

        else if (k == RS_TOK_LBRACKET) bracket++;

        else if (k == RS_TOK_RBRACKET) bracket--;

        advance(p);

    }

    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                           "unterminated item");

}



static void skip_parser_until_semi(RsParser *p) {

    int paren = 0, bracket = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {

            advance(p);

            return;

        }

        if (paren == 0 && bracket == 0 && k == RS_TOK_LBRACE) {

            skip_parser_braces(p);

            continue;

        }

        if (k == RS_TOK_LPAREN) paren++;

        else if (k == RS_TOK_RPAREN) paren--;

        else if (k == RS_TOK_LBRACKET) bracket++;

        else if (k == RS_TOK_RBRACKET) bracket--;

        advance(p);

    }

    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                           "unterminated statement");

}



static void skip_parser_if_stmt(RsParser *p);



static void skip_parser_condition_block(RsParser *p) {

    while (cur(p)->kind != RS_TOK_EOF && cur(p)->kind != RS_TOK_LBRACE) {

        if (cur(p)->kind == RS_TOK_LPAREN) {

            int depth = 1;

            advance(p);

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LPAREN) depth++;

                else if (cur(p)->kind == RS_TOK_RPAREN) depth--;

                advance(p);

            }

            continue;

        }

        advance(p);

    }

    if (cur(p)->kind == RS_TOK_LBRACE) skip_parser_braces(p);

}



static void skip_parser_if_stmt(RsParser *p) {

    advance(p); /* if */

    skip_parser_condition_block(p);

    if (match(p, RS_TOK_ELSE)) {

        if (cur(p)->kind == RS_TOK_IF) skip_parser_if_stmt(p);

        else if (cur(p)->kind == RS_TOK_LBRACE) skip_parser_braces(p);

    }

}



static void skip_disabled_top_item(RsParser *p) {

    RsTokKind kind = cur(p)->kind;

    if (kind == RS_TOK_MOD) {

        advance(p);

        (void)expect(p, RS_TOK_ID);

        if (match(p, RS_TOK_SEMI)) return;

        if (cur(p)->kind == RS_TOK_LBRACE) {

            skip_parser_braces(p);

            return;

        }

        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                               "expected ';' or '{' after module name");

    }

    if (kind == RS_TOK_USE) {

        advance(p);

        skip_parser_until_semi(p);

        return;

    }

    if (kind == RS_TOK_FN || kind == RS_TOK_STRUCT || kind == RS_TOK_ENUM ||

        kind == RS_TOK_TRAIT || kind == RS_TOK_IMPL) {

        advance(p);

        skip_parser_item_tail(p);

        return;

    }

    if (kind == RS_TOK_CONST) {

        advance(p);

        if (cur(p)->kind == RS_TOK_FN) {

            advance(p);

            skip_parser_item_tail(p);

        } else {

            skip_parser_until_semi(p);

        }

        return;

    }

    if (kind == RS_TOK_ID &&

        ((cur(p)->text_len == 6 && memcmp(cur(p)->text, "static", 6) == 0) ||

         (cur(p)->text_len == 4 && memcmp(cur(p)->text, "type", 4) == 0))) {

        advance(p);

        skip_parser_until_semi(p);

        return;

    }

    if (kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "extern", 6) == 0) {

        advance(p);

        if (cur(p)->kind == RS_TOK_STR) advance(p);

        if (cur(p)->kind == RS_TOK_LBRACE) skip_parser_braces(p);

        else skip_parser_until_semi(p);

        return;

    }

    if (kind == RS_TOK_ID && cur(p)->text_len == 11 &&

        memcmp(cur(p)->text, "macro_rules", 11) == 0) {

        advance(p);

        if (cur(p)->kind == RS_TOK_BANG) advance(p);

        skip_parser_item_tail(p);

        return;

    }

    if (kind == RS_TOK_ID && cur(p)->text_len == 5 &&

        memcmp(cur(p)->text, "union", 5) == 0) {

        advance(p);

        skip_parser_item_tail(p);

        return;

    }

    if (kind == RS_TOK_ID &&

        ((cur(p)->text_len == 6 && memcmp(cur(p)->text, "unsafe", 6) == 0) ||

         (cur(p)->text_len == 5 && memcmp(cur(p)->text, "async", 5) == 0) ||

         (cur(p)->text_len == 7 && memcmp(cur(p)->text, "default", 7) == 0))) {

        advance(p);

        if (cur(p)->kind != RS_TOK_EOF)

            skip_disabled_top_item(p);

        return;

    }

    if (kind == RS_TOK_ID) {

        /* A disabled macro invocation item, e.g. compile_error!(...). */

        RsTok name = *cur(p);

        advance(p);

        while (match(p, RS_TOK_COLONCOLON)) {

            if (cur(p)->kind != RS_TOK_ID) break;

            advance(p);

        }

        if (match(p, RS_TOK_BANG)) {

            skip_parser_item_tail(p);

            return;

        }

        cf_micro_diag_error_at(name.span.line, name.span.col,

                               "unexpected token identifier at item scope");

    }

    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                           "unexpected token %s at item scope",

                           rs_tok_name(kind));

}



static void skip_disabled_statement(RsParser *p) {

    RsTokKind kind = cur(p)->kind;

    if (kind == RS_TOK_FN || kind == RS_TOK_STRUCT || kind == RS_TOK_ENUM ||

        kind == RS_TOK_TRAIT || kind == RS_TOK_IMPL) {

        skip_disabled_top_item(p);

        return;

    }

    if (kind == RS_TOK_IF) {

        skip_parser_if_stmt(p);

        return;

    }

    if (kind == RS_TOK_WHILE || kind == RS_TOK_FOR || kind == RS_TOK_LOOP) {

        advance(p);

        skip_parser_condition_block(p);

        return;

    }

    if (kind == RS_TOK_LBRACE) {

        skip_parser_braces(p);

        return;

    }

    if (kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "unsafe", 6) == 0) {

        advance(p);

        if (cur(p)->kind == RS_TOK_LBRACE) skip_parser_braces(p);

        return;

    }

    skip_parser_until_semi(p);

}



static void parse_struct(RsParser *p, RsAttr *attrs);

static void parse_enum(RsParser *p, RsAttr *attrs);

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,

                                 const char *prefix, size_t prefix_len);



static bool is_lvalue_expr(const RsExpr *e) {

    if (!e) return false;

    switch (e->kind) {

    case RS_EXPR_VAR: return true;

    case RS_EXPR_UNARY: return e->u.unary.op == RS_UN_DEREF;

    case RS_EXPR_FIELD:

        return is_lvalue_expr(e->u.field.base) ||

               e->u.field.base->kind == RS_EXPR_METHOD_CALL ||

               e->u.field.base->kind == RS_EXPR_CALL ||

               e->u.field.base->kind == RS_EXPR_PATH;

    case RS_EXPR_TUPLE_INDEX:

        return is_lvalue_expr(e->u.tuple_index.base) ||

               e->u.tuple_index.base->kind == RS_EXPR_METHOD_CALL ||

               e->u.tuple_index.base->kind == RS_EXPR_CALL;

    case RS_EXPR_INDEX:

        return is_lvalue_expr(e->u.index.base) ||

               e->u.index.base->kind == RS_EXPR_METHOD_CALL ||

               e->u.index.base->kind == RS_EXPR_CALL ||

               e->u.index.base->kind == RS_EXPR_PATH;

    default: return false;

    }

}



static bool is_legacy_assign_target(const RsExpr *e) {

    if (!e) return false;

    if (e->kind == RS_EXPR_VAR) return true;

    if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_DEREF) return true;

    if (e->kind == RS_EXPR_FIELD) return e->u.field.base->kind == RS_EXPR_VAR;

    if (e->kind == RS_EXPR_TUPLE_INDEX)

        return e->u.tuple_index.base->kind == RS_EXPR_VAR;

    if (e->kind == RS_EXPR_INDEX) {

        if (e->u.index.base->kind == RS_EXPR_VAR) return true;

        if (e->u.index.base->kind == RS_EXPR_FIELD &&

            e->u.index.base->u.field.base->kind == RS_EXPR_VAR) return true;

    }

    return false;

}



static const RsExpr *assign_root_var(const RsExpr *e) {

    while (e) {

        if (e->kind == RS_EXPR_VAR) return e;

        if (e->kind == RS_EXPR_FIELD) e = e->u.field.base;

        else if (e->kind == RS_EXPR_TUPLE_INDEX) e = e->u.tuple_index.base;

        else if (e->kind == RS_EXPR_INDEX) e = e->u.index.base;

        else if (e->kind == RS_EXPR_UNARY && e->u.unary.op == RS_UN_DEREF)

            e = e->u.unary.operand;

        else break;

    }

    return NULL;

}



static RsExpr *for_pat_clone(RsArena *arena, const RsExpr *e) {

    if (!e) return NULL;

    RsExpr *c = (RsExpr *)rs_alloc(arena, sizeof(RsExpr));

    *c = *e;

    switch (e->kind) {

    case RS_EXPR_TUPLE_INDEX:

        c->u.tuple_index.base = for_pat_clone(arena, e->u.tuple_index.base);

        break;

    case RS_EXPR_FIELD:

        c->u.field.base = for_pat_clone(arena, e->u.field.base);

        break;

    case RS_EXPR_INDEX:

        c->u.index.base = for_pat_clone(arena, e->u.index.base);

        c->u.index.index = for_pat_clone(arena, e->u.index.index);

        c->u.index.hi = for_pat_clone(arena, e->u.index.hi);

        break;

    case RS_EXPR_UNARY:

        c->u.unary.operand = for_pat_clone(arena, e->u.unary.operand);

        break;

    case RS_EXPR_BORROW:

        c->u.borrow.expr = for_pat_clone(arena, e->u.borrow.expr);

        break;

    default:

        break;

    }

    return c;

}



static void emit_for_pat_bindings(RsArena *arena, const RsExpr *pat,

                                  const RsExpr *subject, RsBlock *out,

                                  RsSpan span) {

    if (!pat) return;

    if (pat->kind == RS_EXPR_BORROW || pat->kind == RS_EXPR_UNARY) {

        RsExpr *d = rs_new_expr(arena, RS_EXPR_UNARY, span);

        d->u.unary.op = RS_UN_DEREF;

        d->u.unary.operand = for_pat_clone(arena, subject);

        d->struct_id = -1;

        const RsExpr *inner = pat->kind == RS_EXPR_BORROW

                                  ? pat->u.borrow.expr : pat->u.unary.operand;

        emit_for_pat_bindings(arena, inner, d, out, span);

        return;

    }

    if (pat->kind == RS_EXPR_VAR) {

        if (pat->u.var.len == 1 && pat->u.var.name[0] == '_') return;

        RsStmt *ls = rs_new_stmt(arena, RS_STMT_LET, span);

        ls->u.let_s.name = pat->u.var.name;

        ls->u.let_s.name_len = pat->u.var.len;

        ls->u.let_s.is_mut = pat->binding_mut;

        ls->u.let_s.type = RS_TY_INFER;

        ls->u.let_s.struct_id = -1;

        ls->u.let_s.elem_type = RS_TY_INFER;

        ls->u.let_s.elem_struct_id = -1;

        ls->u.let_s.init = for_pat_clone(arena, subject);

        rs_block_push(arena, out, ls);

        return;

    }

    if (pat->kind == RS_EXPR_TUPLE_LIT) {

        for (size_t i = 0; i < pat->u.tuple_lit.elems.count; i++) {

            RsExpr *ti = rs_new_expr(arena, RS_EXPR_TUPLE_INDEX, span);

            ti->u.tuple_index.base = for_pat_clone(arena, subject);

            ti->u.tuple_index.index = i;

            ti->u.tuple_index.implicit_for = true;

            ti->struct_id = -1;

            emit_for_pat_bindings(arena, pat->u.tuple_lit.elems.items[i],

                                  ti, out, span);

        }

        return;

    }

    if (pat->kind == RS_EXPR_ARRAY_LIT) {

        for (size_t i = 0; i < pat->u.array_lit.elems.count; i++) {

            RsExpr *idx = rs_new_expr(arena, RS_EXPR_INT, span);

            idx->type = RS_TY_USIZE;

            idx->u.int_lit.val = (int64_t)i;

            RsExpr *ie = rs_new_expr(arena, RS_EXPR_INDEX, span);

            ie->u.index.base = for_pat_clone(arena, subject);

            ie->u.index.index = idx;

            ie->struct_id = -1;

            emit_for_pat_bindings(arena, pat->u.array_lit.elems.items[i],

                                  ie, out, span);

        }

        return;

    }

}



static void parse_local_use_add(RsParser *p, const MgPath *path,

                                const char *alias, size_t alias_len) {

    if (path->count == 0) return;

    if (p->mod->local_import_count == p->mod->local_import_cap) {

        size_t ncap = p->mod->local_import_cap ? p->mod->local_import_cap * 2 : 8;

        p->mod->local_imports = (RsLocalImport *)realloc(

            p->mod->local_imports, ncap * sizeof(RsLocalImport));

        p->mod->local_import_cap = ncap;

    }

    RsLocalImport imp;

    memset(&imp, 0, sizeof(imp));

    imp.alias = alias;

    imp.alias_len = alias_len;

    imp.variant = path->segs[path->count - 1];

    imp.variant_len = path->lens[path->count - 1];

    if (path->count >= 2) {

        imp.enum_hint = path->segs[path->count - 2];

        imp.enum_hint_len = path->lens[path->count - 2];

    } else {

        imp.enum_hint = path->segs[path->count - 1];

        imp.enum_hint_len = path->lens[path->count - 1];

    }

    imp.module = s_parse_module_id;

    imp.scope = s_parse_import_scope;

    for (size_t si = 0; si < path->count && imp.path_count < 16; si++) {

        imp.path_segs[imp.path_count] = path->segs[si];

        imp.path_lens[imp.path_count] = path->lens[si];

        imp.path_count++;

    }

    p->mod->local_imports[p->mod->local_import_count++] = imp;

}



static void parse_local_use_tree(RsParser *p, const MgPath *prefix,

                                 const char *prefix_hint, size_t prefix_hint_len);



static void parse_local_use_group(RsParser *p, const MgPath *prefix,

                                  const char *prefix_hint,

                                  size_t prefix_hint_len) {

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        if (match(p, RS_TOK_COMMA)) continue;

        parse_local_use_tree(p, prefix, prefix_hint, prefix_hint_len);

        if (!match(p, RS_TOK_COMMA)) break;

    }

    expect(p, RS_TOK_RBRACE);

}



static void parse_local_use_tree(RsParser *p, const MgPath *prefix,

                                 const char *prefix_hint, size_t prefix_hint_len) {

    (void)match(p, RS_TOK_COLONCOLON);

    if (match(p, RS_TOK_LBRACE)) {

        parse_local_use_group(p, prefix, prefix_hint, prefix_hint_len);

        return;

    }

    if (match(p, RS_TOK_STAR)) {

        parse_local_use_add(p, prefix, "*", 1);

        return;

    }

    if (cur(p)->kind != RS_TOK_ID) {

        advance(p);

        return;

    }

    MgPath path = *prefix;

    const char *hint = prefix_hint;

    size_t hint_len = prefix_hint_len;

    bool is_self = false;

    for (;;) {

        if (cur(p)->kind != RS_TOK_ID) break;

        RsTok seg = *cur(p);

        advance(p);

        bool seg_self = path.count == prefix->count &&

                        seg.text_len == 4 && memcmp(seg.text, "self", 4) == 0;

        if (seg_self) {

            is_self = true;

        } else {

            is_self = false;

            if (path.count < 16) {

                path.segs[path.count] = seg.text;

                path.lens[path.count] = seg.text_len;

                path.count++;

            }

        }

        hint = seg.text;

        hint_len = seg.text_len;

        if (!match(p, RS_TOK_COLONCOLON)) break;

        if (cur(p)->kind == RS_TOK_LBRACE) {

            MgPath group_base = *prefix;

            if (is_self) {

                group_base = path;

            } else {

                group_base = path;

            }

            advance(p);

            parse_local_use_group(p, &group_base,

                                  is_self ? prefix_hint : hint,

                                  is_self ? prefix_hint_len : hint_len);

            return;

        }

        if (match(p, RS_TOK_STAR)) {

            parse_local_use_add(p, &path, "*", 1);

            return;

        }

    }

    const char *alias = hint;

    size_t alias_len = hint_len;

    if (match(p, RS_TOK_AS)) {

        RsTok at = expect(p, RS_TOK_ID);

        alias = at.text;

        alias_len = at.text_len;

    }

    if (is_self) {

        alias = prefix_hint ? prefix_hint : "self";

        alias_len = prefix_hint ? prefix_hint_len : 4;

        parse_local_use_add(p, prefix, alias, alias_len);

    } else {

        parse_local_use_add(p, &path, alias, alias_len);

    }

}



static void parse_push_pattern_locals_rec(RsParser *p, const RsExpr *pat,

                                           RsTypeKind ty, int sid) {

    if (!pat) return;

    if (pat->kind == RS_EXPR_BORROW) {

        parse_push_pattern_locals_rec(p, pat->u.borrow.expr, ty, sid);

        return;

    }

    if (pat->kind == RS_EXPR_VAR) {

        if (!(pat->u.var.len == 1 && pat->u.var.name[0] == '_') &&

            s_parse_local_count < 128)

            s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                pat->u.var.name, pat->u.var.len, ty, sid,

                RS_TY_INFER, -1, pat->binding_mut

            };

        return;

    }

    if (pat->kind == RS_EXPR_PATH && pat->u.path.is_call &&

        ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < p->mod->enum_count) {

        const RsEnumDef *ed = &p->mod->enums[sid];

        int vid = rs_find_enum_variant(ed, pat->u.path.member,

                                       pat->u.path.member_len);

        if (vid >= 0) {

            const RsEnumVariant *ev = &ed->variants[vid];

            for (size_t i = 0; i < pat->u.path.args.count; i++)

                parse_push_pattern_locals_rec(p, pat->u.path.args.items[i],

                                               ev->payload_type,

                                               ev->payload_struct_id);

            return;

        }

    }

    if (pat->kind == RS_EXPR_TUPLE_LIT &&

        ty == RS_TY_TUPLE && sid >= 0 && (size_t)sid < p->mod->tuple_count) {

        const RsTupleDef *td = &p->mod->tuples[sid];

        for (size_t i = 0; i < pat->u.tuple_lit.elems.count && i < td->count; i++)

            parse_push_pattern_locals_rec(p, pat->u.tuple_lit.elems.items[i],

                                           td->types[i], td->struct_ids[i]);

        return;

    }

    if ((pat->kind == RS_EXPR_STRUCT_LIT && ty == RS_TY_STRUCT && sid >= 0 &&

         (size_t)sid < p->mod->struct_count) ||

        (pat->kind == RS_EXPR_PATH && pat->u.path.is_struct_lit &&

         ty == RS_TY_ENUM && sid >= 0 && (size_t)sid < p->mod->enum_count)) {

        const RsFieldInit *fields = pat->kind == RS_EXPR_STRUCT_LIT

                                        ? pat->u.struct_lit.fields

                                        : pat->u.path.fields;

        size_t count = pat->kind == RS_EXPR_STRUCT_LIT

                           ? pat->u.struct_lit.field_count

                           : pat->u.path.field_count;

        if (pat->kind == RS_EXPR_PATH) {

            const RsEnumDef *ed = &p->mod->enums[sid];

            int vid = rs_find_enum_variant(ed, pat->u.path.member,

                                           pat->u.path.member_len);

            if (vid < 0) return;

            int psid = ed->variants[vid].payload_struct_id;

            if (psid < 0 || (size_t)psid >= p->mod->struct_count) return;

            sid = psid;

        }

        const RsStructDef *sd = &p->mod->structs[sid];

        for (size_t i = 0; i < count; i++) {

            int fid = -1;

            for (size_t k = 0; k < sd->field_count; k++) {

                if (sd->fields[k].name_len == fields[i].name_len &&

                    memcmp(sd->fields[k].name, fields[i].name,

                           fields[i].name_len) == 0) {

                    fid = (int)k;

                    break;

                }

            }

            if (fid >= 0)

                parse_push_pattern_locals_rec(p, fields[i].value,

                                               sd->fields[fid].type,

                                               sd->fields[fid].struct_id);

        }

        return;

    }

    const char *names[32];

    size_t lens[32];

    bool muts[32];

    size_t count = 0;

    collect_pattern_bindings(pat, names, lens, muts, &count);

    for (size_t i = 0; i < count && s_parse_local_count < 128; i++)

        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

            names[i], lens[i], RS_TY_INFER, -1, RS_TY_INFER, -1, muts[i]

        };

}



static void parse_push_pattern_locals(RsParser *p, const RsExpr *pat,

                                      const RsExpr *subject) {

    RsTypeKind ty = RS_TY_INFER;

    int sid = -1;

    if (subject && subject->kind == RS_EXPR_VAR) {

        const RsParseLocal *pl = find_parse_local(subject->u.var.name,

                                                  subject->u.var.len);

        if (pl) {

            ty = pl->type;

            sid = pl->struct_id;

        } else {

            for (size_t fi = s_fn_param_count; fi > 0; fi--) {

                if (s_fn_params[fi - 1].len == subject->u.var.len &&

                    memcmp(s_fn_params[fi - 1].name, subject->u.var.name,

                           subject->u.var.len) == 0) {

                    ty = s_fn_params[fi - 1].type;

                    sid = s_fn_params[fi - 1].struct_id;

                    break;

                }

            }

        }

    }

    parse_push_pattern_locals_rec(p, pat, ty, sid);

}



static void predeclare_local_block_types(RsParser *p) {

  for (int pass = 0; pass < 2; pass++) {

    RsLexer lx = p->lex;

    int depth = 0;

    while (lx.cur.kind != RS_TOK_EOF) {

        RsTokKind k = lx.cur.kind;

        if (k == RS_TOK_RBRACE) {

            if (depth == 0) break;

            depth--;

            rs_lex_next(&lx);

            continue;

        }

        if (k == RS_TOK_LBRACE) {

            depth++;

            rs_lex_next(&lx);

            continue;

        }

        if (k == RS_TOK_HASH) {

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_BANG) rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_LBRACKET) {

                int d = 1;

                rs_lex_next(&lx);

                while (d > 0 && lx.cur.kind != RS_TOK_EOF) {

                    if (lx.cur.kind == RS_TOK_LBRACKET) d++;

                    else if (lx.cur.kind == RS_TOK_RBRACKET) d--;

                    rs_lex_next(&lx);

                }

            }

            continue;

        }

        bool is_enum = (k == RS_TOK_ENUM);

        bool is_struct = (k == RS_TOK_STRUCT);

        bool is_union = false;

        if (k == RS_TOK_ID && lx.cur.text_len == 5 &&

            memcmp(lx.cur.text, "union", 5) == 0) {

            RsLexer peek = lx;

            rs_lex_next(&peek);

            is_union = (peek.cur.kind == RS_TOK_ID);

        }

        if (is_struct || is_enum || is_union) {

            RsLexer peek = lx;

            rs_lex_next(&peek);

            if (peek.cur.kind == RS_TOK_ID) {

                const char *nm = peek.cur.text;

                size_t nl = peek.cur.text_len;

                int lkind = is_enum ? RS_MG_ITEM_ENUM : RS_MG_ITEM_STRUCT;

                size_t mlen = 0;

                const char *mangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                     nm, nl, &mlen);

                int existing_sid = is_enum ? rs_find_enum(p->mod, mangled, mlen)

                                           : rs_find_struct(p->mod, mangled, mlen);

                bool parsed = existing_sid >= 0 &&

                    !(is_enum ? p->mod->enums[existing_sid].placeholder

                              : p->mod->structs[existing_sid].placeholder);

                if (!parsed) {

                    bool already = false;

                    for (int li = 0; li < s_mg.item_count; li++) {

                        RsMgItem *it = &s_mg.items[li];

                        if (it->home_module == s_parse_module_id &&

                            it->origin == 0 && it->len == nl &&

                            memcmp(it->name, nm, nl) == 0 && it->kind == lkind)

                            already = true;

                    }

                    if (!already)

                        mg_add_decl(p->mod, s_parse_module_id, nm, nl, lkind, 0,

                                    peek.cur.span.line, peek.cur.span.col, -1);

                    if (pass == 0) {

                        /* Register a placeholder so later-declared sibling

                         * types resolve by name regardless of order; the

                         * second pass fills the real definition in place. */

                        if (existing_sid < 0) {

                            if (is_enum) {

                                RsEnumDef ped;

                                memset(&ped, 0, sizeof(ped));

                                ped.name = mangled;

                                ped.name_len = mlen;

                                ped.placeholder = true;

                                push_enum(p->mod, ped);

                            } else {

                                RsStructDef psd;

                                memset(&psd, 0, sizeof(psd));

                                psd.name = mangled;

                                psd.name_len = mlen;

                                psd.placeholder = true;

                                push_struct(p->mod, psd);

                            }

                        }

                        rs_lex_next(&lx);

                        continue;

                    }

                    RsParser sp = *p;

                    sp.lex = lx;

                    bool saved_pub = s_parse_item_is_public;

                    s_parse_item_is_public = false;

                    if (is_enum) parse_enum(&sp, NULL);

                    else parse_struct(&sp, NULL);

                    s_parse_item_is_public = saved_pub;

                }

            }

        }

        rs_lex_next(&lx);

    }

  }

}



static void predeclare_nested_fns(RsParser *p) {

    RsLexer lx = p->lex;

    int depth = 0;

    bool skip_fn = false;

    while (lx.cur.kind != RS_TOK_EOF) {

        RsTokKind k = lx.cur.kind;

        if (k == RS_TOK_RBRACE) {

            if (depth == 0) break;

            depth--;

            rs_lex_next(&lx);

            continue;

        }

        if (k == RS_TOK_LBRACE) {

            depth++;

            rs_lex_next(&lx);

            continue;

        }

        if (k == RS_TOK_FN && depth == 0) {

            bool skip = skip_fn;

            skip_fn = false;

            rs_lex_next(&lx);

            if (skip) continue;

            if (lx.cur.kind == RS_TOK_ID) {

                RsTok name = lx.cur;

                char pbuf[40];

                size_t plen = (size_t)snprintf(pbuf, sizeof(pbuf),

                                               "_rs_nf_%zu", ++s_closure_seq);

                char *prefix = (char *)rs_alloc(&p->mod->arena, plen + 1);

                memcpy(prefix, pbuf, plen + 1);

                size_t flen = plen + 2 + name.text_len;

                char *full = (char *)rs_alloc(&p->mod->arena, flen + 1);

                memcpy(full, prefix, plen);

                full[plen] = '_';

                full[plen + 1] = '_';

                memcpy(full + plen + 2, name.text, name.text_len);

                full[flen] = '\0';

                RsClosureAlias *ca = push_closure_alias();

                ca->local_name = name.text;

                ca->local_len = name.text_len;

                ca->fn_name = full;

                ca->fn_len = flen;

                ca->nested_prefix = prefix;

                ca->nested_prefix_len = plen;

                ca->nested_predeclared = true;

                ca->nested_bound = false;

            }

            continue;

        }

        skip_fn = (k == RS_TOK_CONST ||

                   (k == RS_TOK_ID &&

                    ((lx.cur.text_len == 6 &&

                      memcmp(lx.cur.text, "unsafe", 6) == 0) ||

                     (lx.cur.text_len == 5 &&

                      memcmp(lx.cur.text, "async", 5) == 0) ||

                     (lx.cur.text_len == 6 &&

                      memcmp(lx.cur.text, "extern", 6) == 0))));

        rs_lex_next(&lx);

    }

}



static void parse_module_tree(RsModule *mod, int module_id);

static void parse_block(RsParser *p, RsBlock *blk) {

    size_t saved_locals = s_parse_local_count;

    size_t saved_statics = s_parse_fn_static_count;

    expect(p, RS_TOK_LBRACE);

    memset(blk, 0, sizeof(*blk));

    predeclare_local_block_types(p);

    predeclare_nested_fns(p);



    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_HASH) {

            int stmt_enabled = 1;

            (void)parse_attrs(p, &stmt_enabled);

            if (!stmt_enabled) {

                skip_disabled_statement(p);

                continue;

            }

            /* Inner attributes (#![...]) may be the last thing in a
             * block; loop back to re-check for the closing brace. */
            if (cur(p)->kind == RS_TOK_RBRACE || cur(p)->kind == RS_TOK_EOF)
                continue;

        }

        if (match(p, RS_TOK_SEMI)) continue;

        if (cur(p)->kind == RS_TOK_MOD) {

            /* Item module inside a block (e.g. from macro expansion). */
            advance(p);

            RsTok mname = expect(p, RS_TOK_ID);

            int child = mg_find_child_module(s_parse_module_id, mname.text,
                                             mname.text_len);

            if (child < 0) {

                cf_micro_diag_error_at(mname.span.line, mname.span.col,

                                       "internal error: module '%.*s' was not loaded",

                                       (int)mname.text_len, mname.text);

            }

            if (match(p, RS_TOK_SEMI)) {

                parse_module_tree(p->mod, child);

                continue;

            }

            if (cur(p)->kind == RS_TOK_LBRACE) {

                advance(p);

                int depth = 1;

                while (depth > 0) {

                    if (cur(p)->kind == RS_TOK_EOF)

                        cf_micro_diag_error_at(mname.span.line, mname.span.col,

                                               "unterminated module '%.*s'",

                                               (int)mname.text_len, mname.text);

                    if (cur(p)->kind == RS_TOK_LBRACE) depth++;

                    else if (cur(p)->kind == RS_TOK_RBRACE) depth--;

                    advance(p);

                }

                parse_module_tree(p->mod, child);

                continue;

            }

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "expected ';' or '{' after module name");

        }

        RsTok tok = *cur(p);

        if (tok.kind == RS_TOK_PUB) {

            RsLexer plx = p->lex;

            rs_lex_next(&plx);

            bool item_kw = plx.cur.kind == RS_TOK_USE ||

                           plx.cur.kind == RS_TOK_FN ||

                           plx.cur.kind == RS_TOK_STRUCT ||

                           plx.cur.kind == RS_TOK_ENUM ||

                           plx.cur.kind == RS_TOK_TRAIT ||

                           plx.cur.kind == RS_TOK_IMPL ||

                           plx.cur.kind == RS_TOK_CONST ||

                           plx.cur.kind == RS_TOK_MOD ||

                           plx.cur.kind == RS_TOK_LPAREN ||

                           (plx.cur.kind == RS_TOK_ID &&

                            plx.cur.text_len == 5 &&

                            memcmp(plx.cur.text, "union", 5) == 0);

            if (item_kw) {

                advance(p);

                if (cur(p)->kind == RS_TOK_LPAREN) {

                    int pdepth = 0;

                    do {

                        if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                        else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                        advance(p);

                    } while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF);

                }

                tok = *cur(p);

            }

        }

        if (tok.kind == RS_TOK_ID && tok.text_len == 6 &&

            memcmp(tok.text, "unsafe", 6) == 0) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_IMPL || lx.cur.kind == RS_TOK_TRAIT ||

                lx.cur.kind == RS_TOK_FN) {

                advance(p);

                if (cur(p)->kind == RS_TOK_FN) {

                    parse_fn_with_prefix(p, NULL, false, NULL, 0);

                } else {

                    skip_parser_item_tail(p);

                }

                continue;

            }

        }

        if (tok.kind == RS_TOK_TRAIT || tok.kind == RS_TOK_IMPL) {

            /* Local trait/impl items (often compile-time assertions inside

             * generic functions) do not affect the emitted IR subset. */

            advance(p);

            skip_parser_item_tail(p);

            continue;

        }

        if (tok.kind == RS_TOK_FN) {

            RsLexer lfx = p->lex;

            rs_lex_next(&lfx);

            const char *lfn_name = NULL;

            size_t lfn_len = 0;

            if (lfx.cur.kind == RS_TOK_ID) {

                lfn_name = lfx.cur.text;

                lfn_len = lfx.cur.text_len;

            }

            size_t before_fns = p->mod->fn_count;

            size_t alias_slot = s_closure_count;

            const char *pre_name = NULL;

            size_t pre_len = 0;

            const char *nested_prefix = NULL;

            size_t nested_prefix_len = 0;

            if (lfn_name) {

                int pre_idx = -1;

                for (size_t ci = s_closure_count; ci > 0; ci--) {

                    RsClosureAlias *ca = &s_closures[ci - 1];

                    if (ca->nested_predeclared && !ca->nested_bound &&

                        ca->local_len == lfn_len &&

                        memcmp(ca->local_name, lfn_name, lfn_len) == 0) {

                        pre_idx = (int)(ci - 1);

                        break;

                    }

                }

                if (pre_idx >= 0) {

                    alias_slot = (size_t)pre_idx;

                    s_closures[pre_idx].nested_bound = true;

                    nested_prefix = s_closures[pre_idx].nested_prefix;

                    nested_prefix_len = s_closures[pre_idx].nested_prefix_len;

                    pre_name = s_closures[pre_idx].fn_name;

                    pre_len = s_closures[pre_idx].fn_len;

                } else {

                    char pbuf[40];

                    nested_prefix_len = (size_t)snprintf(pbuf, sizeof(pbuf),

                                                         "_rs_nf_%zu", ++s_closure_seq);

                    nested_prefix = (const char *)rs_alloc(&p->mod->arena, nested_prefix_len + 1);

                    memcpy((void *)nested_prefix, pbuf, nested_prefix_len + 1);

                    pre_len = nested_prefix_len + 2 + lfn_len;

                    char *pn = (char *)rs_alloc(&p->mod->arena, pre_len + 1);

                    memcpy(pn, nested_prefix, nested_prefix_len);

                    pn[nested_prefix_len] = '_';

                    pn[nested_prefix_len + 1] = '_';

                    memcpy(pn + nested_prefix_len + 2, lfn_name, lfn_len);

                    pn[pre_len] = '\0';

                    pre_name = pn;

                    alias_slot = s_closure_count;

                    RsClosureAlias *ca = push_closure_alias();

                    ca->local_name = lfn_name;

                    ca->local_len = lfn_len;

                    ca->fn_name = pre_name;

                    ca->fn_len = pre_len;

                    ca->cap_count = 0;

                }

            }

            parse_fn_with_prefix(p, NULL, false, nested_prefix, nested_prefix_len);

            RS_SHIM(RS_SHIM_PARSER_NESTED_FN_ALIAS, tok.span);

            if (lfn_name && p->mod->fn_count > before_fns &&

                alias_slot < s_closure_count) {

                const RsFn *lfn = &p->mod->fns[p->mod->fn_count - 1];

                s_closures[alias_slot].fn_name = lfn->name;

                s_closures[alias_slot].fn_len = lfn->name_len;

            }

            continue;

        }

        bool local_union_decl = false;

        if (tok.kind == RS_TOK_ID && tok.text_len == 5 &&

            memcmp(tok.text, "union", 5) == 0) {

            RsLexer ulx = p->lex;

            rs_lex_next(&ulx);

            local_union_decl = (ulx.cur.kind == RS_TOK_ID);

        }

        if (tok.kind == RS_TOK_STRUCT || tok.kind == RS_TOK_ENUM ||

            local_union_decl) {

            RsParser peek = *p;

            advance(&peek);

            RsTok lname = expect(&peek, RS_TOK_ID);

            int lkind = (tok.kind == RS_TOK_ENUM) ? RS_MG_ITEM_ENUM : RS_MG_ITEM_STRUCT;

            bool already = false;

            for (int li = 0; li < s_mg.item_count; li++) {

                RsMgItem *it = &s_mg.items[li];

                if (it->home_module == s_parse_module_id && it->origin == 0 &&

                    it->len == lname.text_len &&

                    memcmp(it->name, lname.text, lname.text_len) == 0 &&

                    it->kind == lkind)

                    already = true;

            }

            size_t pre_mlen = 0;

            const char *pre_mangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                     lname.text, lname.text_len,

                                                     &pre_mlen);

            bool pre_parsed = tok.kind == RS_TOK_ENUM

                                  ? rs_find_enum(p->mod, pre_mangled, pre_mlen) >= 0

                                  : rs_find_struct(p->mod, pre_mangled, pre_mlen) >= 0;

            if (pre_parsed) {

                skip_parser_item_tail(p);

                continue;

            }

            if (!already)

                mg_add_decl(p->mod, s_parse_module_id, lname.text, lname.text_len,

                            lkind, 0, lname.span.line, lname.span.col, -1);

            bool saved_pub = s_parse_item_is_public;

            s_parse_item_is_public = false;

            if (tok.kind == RS_TOK_ENUM) parse_enum(p, NULL);

            else parse_struct(p, NULL);

            s_parse_item_is_public = saved_pub;

            continue;

        }

        if (tok.kind == RS_TOK_ID && tok.text_len == 6 &&

            memcmp(tok.text, "static", 6) == 0) {

            advance(p);

            (void)match(p, RS_TOK_MUT);

            RsTok sname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            RsStmt *ss = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

            ss->u.let_s.name = sname.text;

            ss->u.let_s.name_len = sname.text_len;

            ss->u.let_s.is_mut = false;

            ss->u.let_s.type = parse_type_full(p, &ss->u.let_s.struct_id,

                                               &ss->u.let_s.elem_type,

                                               &ss->u.let_s.elem_struct_id,

                                               &ss->u.let_s.array_len);

            expect(p, RS_TOK_EQ);

            ss->u.let_s.init = parse_expr(p);

            expect(p, RS_TOK_SEMI);

            if (rs_expr_refs_fn_local(ss->u.let_s.init))

                cf_micro_diag_error_at(sname.span.line, sname.span.col,

                                       "static initializer must be a constant expression");

            if (s_parse_fn_static_count <

                sizeof(s_parse_fn_statics) / sizeof(s_parse_fn_statics[0])) {

                s_parse_fn_statics[s_parse_fn_static_count] = sname.text;

                s_parse_fn_static_lens[s_parse_fn_static_count++] =

                    sname.text_len;

            }

            rs_block_push(&p->mod->arena, blk, ss);

            if (s_parse_local_count < 128) {

                s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                    ss->u.let_s.name, ss->u.let_s.name_len,

                    ss->u.let_s.type, ss->u.let_s.struct_id, RS_TY_INFER, -1, false

                };

            }

            continue;

        }

        if (tok.kind == RS_TOK_ID) {

            /* Recognize std/core::thread_local! { static NAME: T = expr; }

             * and lower each local static as a mutable let binding. */

            RsLexer tlx = p->lex;

            bool is_tl = false;

            while (tlx.cur.kind == RS_TOK_ID) {

                if (tlx.cur.text_len == 12 &&

                    memcmp(tlx.cur.text, "thread_local", 12) == 0) {

                    is_tl = true;

                    rs_lex_next(&tlx);

                    break;

                }

                rs_lex_next(&tlx);

                if (tlx.cur.kind == RS_TOK_COLONCOLON) {

                    rs_lex_next(&tlx);

                    continue;

                }

                break;

            }

            if (is_tl && tlx.cur.kind == RS_TOK_BANG) {

                RS_SHIM(RS_SHIM_PARSER_THREAD_LOCAL, tok.span);

                while (cur(p)->kind != RS_TOK_BANG && cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_BANG);

                RsTokKind open = cur(p)->kind;

                if (open == RS_TOK_LBRACE) expect(p, RS_TOK_LBRACE);

                else if (open == RS_TOK_LPAREN) expect(p, RS_TOK_LPAREN);

                RsTokKind close = open == RS_TOK_LPAREN ? RS_TOK_RPAREN : RS_TOK_RBRACE;

                while (cur(p)->kind != close && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

                        memcmp(cur(p)->text, "static", 6) == 0) {

                        advance(p);

                        (void)match(p, RS_TOK_MUT);

                        RsTok tlsn = expect(p, RS_TOK_ID);

                        int tlsdepth = 0;

                        while (cur(p)->kind != RS_TOK_EOF) {

                            RsTokKind tk = cur(p)->kind;

                            if (tk == RS_TOK_LPAREN || tk == RS_TOK_LBRACKET ||

                                tk == RS_TOK_LBRACE || tk == RS_TOK_LT)

                                tlsdepth++;

                            else if (tk == RS_TOK_RPAREN || tk == RS_TOK_RBRACKET ||

                                     tk == RS_TOK_RBRACE || tk == RS_TOK_GT) {

                                if (tlsdepth > 0) tlsdepth--;

                            } else if (tk == RS_TOK_SHR && tlsdepth > 0) {

                                tlsdepth = tlsdepth >= 2 ? tlsdepth - 2 : 0;

                            } else if (tk == RS_TOK_EQ && tlsdepth == 0) {

                                break;

                            }

                            advance(p);

                        }

                        expect(p, RS_TOK_EQ);

                        RsStmt *tls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                        tls->u.let_s.name = tlsn.text;

                        tls->u.let_s.name_len = tlsn.text_len;

                        tls->u.let_s.is_mut = true;

                        tls->u.let_s.type = RS_TY_INFER;

                        tls->u.let_s.struct_id = -1;

                        tls->u.let_s.elem_type = RS_TY_INFER;

                        tls->u.let_s.elem_struct_id = -1;

                        tls->u.let_s.is_thread_local = true;

                        tls->u.let_s.init = parse_expr(p);

                        if (close == RS_TOK_RBRACE) expect(p, RS_TOK_SEMI);

                        rs_block_push(&p->mod->arena, blk, tls);

                        if (s_parse_local_count < 128) {

                            s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                                tls->u.let_s.name, tls->u.let_s.name_len,

                                RS_TY_INFER, -1, RS_TY_INFER, -1, false

                            };

                        }

                    } else {

                        advance(p);

                    }

                }

                expect(p, close);

                continue;

            }

        }

        if (tok.kind == RS_TOK_ID && tok.text_len == 11 &&

            memcmp(tok.text, "macro_rules", 11) == 0) {

            advance(p);

            if (match(p, RS_TOK_BANG)) {

                if (cur(p)->kind == RS_TOK_ID) advance(p);

            }

            skip_parser_item_tail(p);

            continue;

        }

        if (tok.kind == RS_TOK_USE) {

            advance(p);

            MgPath empty;

            memset(&empty, 0, sizeof(empty));

            parse_local_use_tree(p, &empty, NULL, 0);

            (void)match(p, RS_TOK_SEMI);

            continue;

        }

        if (tok.kind == RS_TOK_CONST) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_FN) {

                advance(p);

                parse_fn_with_prefix(p, NULL, false, NULL, 0);

                continue;

            }

            advance(p);

            RsTok cname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            int csid = -1, cesid = -1;

            RsTypeKind cety = RS_TY_INFER;

            size_t calen = 0;

            RsTypeKind cty = parse_type_full(p, &csid, &cety, &cesid, &calen);

            expect(p, RS_TOK_EQ);

            RsExpr *cval = parse_expr(p);

            expect(p, RS_TOK_SEMI);

            RsStmt *cs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

            cs->u.let_s.name = cname.text;

            cs->u.let_s.name_len = cname.text_len;

            cs->u.let_s.is_mut = false;

            cs->u.let_s.type = cty;

            cs->u.let_s.struct_id = csid;

            cs->u.let_s.elem_type = cety;

            cs->u.let_s.elem_struct_id = cesid;

            cs->u.let_s.array_len = calen;

            cs->u.let_s.init = cval;

            rs_block_push(&p->mod->arena, blk, cs);

            if (s_parse_local_count < 128)

                s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                    cname.text, cname.text_len, cty, csid, cety, cesid, false

                };

            continue;

        }

        if (tok.kind == RS_TOK_LET) {

            advance(p);

            split_andand_to_amp(p);

            if (let_tuple_pattern_is_simple(p) && match(p, RS_TOK_LPAREN)) {

                const char *bnames[32];

                size_t blens[32];

                bool bmut[32];

                bool bref[32];

                unsigned bamp[32];

                size_t bcount = 0;

                while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

                    if (bcount >= 32) {

                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                               "too many tuple bindings (max 32)");

                    }

                    split_andand_to_amp(p);

                    bamp[bcount] = 0;

                    while (match(p, RS_TOK_AMP)) bamp[bcount]++;

                    bref[bcount] =

                        cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                        memcmp(cur(p)->text, "ref", 3) == 0;

                    if (bref[bcount]) advance(p);

                    bmut[bcount] = match(p, RS_TOK_MUT);

                    RsTok btok = expect(p, RS_TOK_ID);

                    bnames[bcount] = btok.text;

                    blens[bcount] = btok.text_len;

                    bcount++;

                    if (!match(p, RS_TOK_COMMA)) break;

                }

                expect(p, RS_TOK_RPAREN);

                RsTypeKind annot_ty = RS_TY_INFER;

                int annot_sid = -1, annot_esid = -1;

                RsTypeKind annot_ety = RS_TY_INFER;

                size_t annot_alen = 0;

                if (match(p, RS_TOK_COLON))

                    annot_ty = parse_type_full(p, &annot_sid, &annot_ety,

                                                &annot_esid, &annot_alen);

                if (!match(p, RS_TOK_EQ)) {

                    expect(p, RS_TOK_SEMI);

                    for (size_t bi = 0; bi < bcount; bi++) {

                        if (blens[bi] == 1 && bnames[bi][0] == '_') continue;

                        RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                        bs->u.let_s.is_mut = bmut[bi];

                        bs->u.let_s.name = bnames[bi];

                        bs->u.let_s.name_len = blens[bi];

                        bs->u.let_s.type = RS_TY_INFER;

                        bs->u.let_s.struct_id = -1;

                        rs_block_push(&p->mod->arena, blk, bs);

                        if (s_parse_local_count < 128) {

                            s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                                bnames[bi], blens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1, false

                            };

                        }

                    }

                    continue;

                }

                RsExpr *init = parse_expr(p);

                expect(p, RS_TOK_SEMI);

                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);

                int tlen = snprintf(tbuf, 32, "_rs_tup_%zu", ++s_closure_seq);

                RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                ts->u.let_s.name = tbuf;

                ts->u.let_s.name_len = (size_t)tlen;

                ts->u.let_s.type = annot_ty;

                ts->u.let_s.struct_id = annot_sid;

                ts->u.let_s.elem_type = annot_ety;

                ts->u.let_s.elem_struct_id = annot_esid;

                ts->u.let_s.array_len = annot_alen;

                ts->u.let_s.init = init;

                rs_block_push(&p->mod->arena, blk, ts);

                for (size_t bi = 0; bi < bcount; bi++) {

                    if (blens[bi] == 1 && bnames[bi][0] == '_') continue;

                    RsExpr *tref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                    tref->u.var.name = tbuf;

                    tref->u.var.len = (size_t)tlen;

                    tref->struct_id = -1;

                    RsExpr *idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, tok.span);

                    idx->u.tuple_index.base = tref;

                    idx->u.tuple_index.index = bi;

                    idx->u.tuple_index.implicit_for = true;

                    idx->struct_id = -1;

                    if (bamp[bi] > 0) {

                        for (unsigned k = 0; k < bamp[bi]; k++) {

                            RsExpr *d = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);

                            d->u.unary.op = RS_UN_DEREF;

                            d->u.unary.operand = idx;

                            d->struct_id = -1;

                            idx = d;

                        }

                    } else if (bref[bi]) {

                        RsExpr *br = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);

                        br->u.borrow.expr = idx;

                        br->u.borrow.is_mut = bmut[bi];

                        br->struct_id = -1;

                        idx = br;

                    }

                    RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                    bs->u.let_s.is_mut = bmut[bi];

                    bs->u.let_s.name = bnames[bi];

                    bs->u.let_s.name_len = blens[bi];

                    bs->u.let_s.type = RS_TY_INFER;

                    bs->u.let_s.struct_id = -1;

                    if (annot_ty == RS_TY_TUPLE && annot_sid >= 0 &&

                        (size_t)annot_sid < p->mod->tuple_count &&

                        bi < p->mod->tuples[annot_sid].count) {

                        const RsTupleDef *atd = &p->mod->tuples[annot_sid];

                        bs->u.let_s.type = atd->types[bi];

                        bs->u.let_s.struct_id = atd->struct_ids[bi];

                        bs->u.let_s.elem_type = atd->elem_types[bi];

                        bs->u.let_s.elem_struct_id = atd->elem_struct_ids[bi];

                        bs->u.let_s.array_len = atd->array_lens[bi];

                    }

                    bs->u.let_s.init = idx;

                    rs_block_push(&p->mod->arena, blk, bs);

                    if (s_parse_local_count < 128) {

                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                            bnames[bi], blens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1, false

                        };

                    }

                }

                continue;

            }

            if (at_pattern_let(p) || cur(p)->kind == RS_TOK_LPAREN ||
                cur(p)->kind == RS_TOK_AMP ||

                (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                 memcmp(cur(p)->text, "ref", 3) == 0)) {

                RsParser saved = *p;

                RsExpr *pat_expr = parse_pattern_expr_ext(p);

                RsTypeKind pannot_ty = RS_TY_INFER;

                int pannot_sid = -1, pannot_esid = -1;

                RsTypeKind pannot_ety = RS_TY_INFER;

                size_t pannot_alen = 0;

                if (cur(p)->kind == RS_TOK_COLON) {

                    advance(p);

                    pannot_ty = parse_type_full(p, &pannot_sid, &pannot_ety,
                                                &pannot_esid, &pannot_alen);

                }

                if (match(p, RS_TOK_EQ)) {

                    RsExpr *init = parse_expr(p);

                    bool has_else = false;

                    RsBlock else_blk;

                    memset(&else_blk, 0, sizeof(else_blk));

                    if (match(p, RS_TOK_ELSE)) {

                        has_else = true;

                        parse_block(p, &else_blk);

                    }

                    expect(p, RS_TOK_SEMI);

                    char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);

                    int tlen = snprintf(tbuf, 32, "_rs_lp_%zu", ++s_closure_seq);

                    RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                    ts->u.let_s.name = tbuf;

                    ts->u.let_s.name_len = (size_t)tlen;

                    ts->u.let_s.type = pannot_ty;

                    ts->u.let_s.struct_id = pannot_sid;

                    ts->u.let_s.elem_type = pannot_ety;

                    ts->u.let_s.elem_struct_id = pannot_esid;

                    ts->u.let_s.array_len = pannot_alen;

                    ts->u.let_s.init = init;

                    rs_block_push(&p->mod->arena, blk, ts);

                    if (has_else) {

                        RsExpr *tv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

                        tv->type = RS_TY_BOOL;

                        tv->u.bool_val = true;

                        RsExpr *fv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

                        fv->type = RS_TY_BOOL;

                        fv->u.bool_val = false;

                        RsExpr *test = make_pattern_match_expr(

                            p, pat_expr, tbuf, (size_t)tlen, tv, fv, tok.span);

                        RsExpr *cond = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);

                        cond->u.unary.op = RS_UN_NOT;

                        cond->u.unary.operand = test;

                        RsStmt *ifs = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);

                        ifs->u.if_s.cond = cond;

                        ifs->u.if_s.then_blk = else_blk;

                        ifs->u.if_s.has_else = false;

                        rs_block_push(&p->mod->arena, blk, ifs);

                    }

                    const char *names[32];

                    size_t lens[32];

                    bool muts[32];

                    size_t bcount = 0;

                    collect_pattern_bindings(pat_expr, names, lens, muts, &bcount);

                    for (size_t bi = 0; bi < bcount; bi++) {

                        RsExpr *var = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                        var->u.var.name = names[bi];

                        var->u.var.len = lens[bi];

                        var->struct_id = -1;

                        RsExpr *dflt = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, tok.span);

                        dflt->struct_id = -1;

                        RsExpr *extract = make_pattern_match_expr(

                            p, pat_expr, tbuf, (size_t)tlen, var, dflt, tok.span);

                        RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                        bs->u.let_s.is_mut = muts[bi];

                        bs->u.let_s.name = names[bi];

                        bs->u.let_s.name_len = lens[bi];

                        bs->u.let_s.type = RS_TY_INFER;

                        bs->u.let_s.struct_id = -1;

                        bs->u.let_s.init = extract;

                        rs_block_push(&p->mod->arena, blk, bs);

                        if (s_parse_local_count < 128) {

                            s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                                names[bi], lens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1, muts[bi]

                            };

                        }

                    }

                    continue;

                }

                *p = saved;

            }

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

            s->u.let_s.is_mut = match(p, RS_TOK_MUT);

            RsTok name = expect(p, RS_TOK_ID);

            s->u.let_s.name = name.text;

            s->u.let_s.name_len = name.text_len;

            s->u.let_s.type = RS_TY_INFER;

            s->u.let_s.struct_id = -1;

            s->u.let_s.elem_type = RS_TY_INFER;

            s->u.let_s.elem_struct_id = -1;

            if (match(p, RS_TOK_COLON)) {

                s->u.let_s.type = parse_type_full(p, &s->u.let_s.struct_id,

                                                  &s->u.let_s.elem_type,

                                                  &s->u.let_s.elem_struct_id,

                                                  &s->u.let_s.array_len);

            }

            if (match(p, RS_TOK_EQ)) {

                if (cur(p)->kind == RS_TOK_PIPE || cur(p)->kind == RS_TOK_OROR) {

                    parse_closure_let(p, blk, tok, name.text, name.text_len);

                    continue;

                }

                if (match(p, RS_TOK_LOOP)) {

                    RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);

                    parse_block(p, &ls->u.loop_s.body);

                    expect(p, RS_TOK_SEMI);

                    rewrite_loop_breaks(&p->mod->arena, &ls->u.loop_s.body,

                                        name.text, name.text_len);

                    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, tok.span);

                    if (s->u.let_s.type == RS_TY_INFER) {

                        zero->type = RS_TY_UNKNOWN;

                        zero->struct_id = -1;

                    } else {

                        zero->type = s->u.let_s.type;

                        zero->struct_id = s->u.let_s.struct_id;

                        zero->elem_type = s->u.let_s.elem_type;

                        zero->elem_struct_id = s->u.let_s.elem_struct_id;

                        zero->array_len = s->u.let_s.array_len;

                    }

                    s->u.let_s.is_mut = true;

                    s->u.let_s.init = zero;

                    rs_block_push(&p->mod->arena, blk, s);

                    rs_block_push(&p->mod->arena, blk, ls);

                    if (s_parse_local_count < 128) {

                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                            s->u.let_s.name, s->u.let_s.name_len,

                            s->u.let_s.type, s->u.let_s.struct_id, RS_TY_INFER, -1, false

                        };

                    }

                    continue;

                }

                s->u.let_s.init = parse_expr(p);

            }

            expect(p, RS_TOK_SEMI);

            if (s_parse_local_count < 128) {

                RsTypeKind let_ety = s->u.let_s.elem_type;

                int let_esid = s->u.let_s.elem_struct_id;

                if (let_ety == RS_TY_INFER && s->u.let_s.init &&

                    s->u.let_s.init->kind == RS_EXPR_ARRAY_LIT &&

                    s->u.let_s.init->u.array_lit.elems.count > 0) {

                    const RsExpr *e0 = s->u.let_s.init->u.array_lit.elems.items[0];

                    let_ety = (e0->kind == RS_EXPR_INT) ? RS_TY_I64 : e0->type;

                    let_esid = e0->struct_id;

                }

                s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                    s->u.let_s.name, s->u.let_s.name_len,

                    s->u.let_s.type, s->u.let_s.struct_id,

                    let_ety, let_esid, s->u.let_s.is_mut

                };

            }

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (tok.kind == RS_TOK_RETURN) {

            advance(p);

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, tok.span);

            if (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_RBRACE) {

                s->u.ret_expr = parse_expr(p);

            }

            if (!match(p, RS_TOK_SEMI) && cur(p)->kind != RS_TOK_RBRACE) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected ';' after return");

            }

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        const char *stmt_label = NULL;

        size_t stmt_label_len = 0;

        if (tok.kind == RS_TOK_LABEL) {

            stmt_label = tok.text;

            stmt_label_len = tok.text_len;

            advance(p);

            expect(p, RS_TOK_COLON);

            tok = *cur(p);

        }

        if (tok.kind == RS_TOK_BREAK) {

            advance(p);

            RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span);

            if (cur(p)->kind == RS_TOK_LABEL) {

                bs->label = cur(p)->text;

                bs->label_len = cur(p)->text_len;

                advance(p);

            }

            if (cur(p)->kind != RS_TOK_SEMI &&
                cur(p)->kind != RS_TOK_RBRACE &&
                cur(p)->kind != RS_TOK_RPAREN &&
                cur(p)->kind != RS_TOK_COMMA &&
                cur(p)->kind != RS_TOK_EOF) {

                bs->u.ret_expr = parse_expr(p);

            }

            if (!match(p, RS_TOK_SEMI) && cur(p)->kind != RS_TOK_RBRACE) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected ';' after break");

            }

            rs_block_push(&p->mod->arena, blk, bs);

            continue;

        }

        if (tok.kind == RS_TOK_CONTINUE) {

            advance(p);

            RsStmt *cs = rs_new_stmt(&p->mod->arena, RS_STMT_CONTINUE, tok.span);

            if (cur(p)->kind == RS_TOK_LABEL) {

                cs->label = cur(p)->text;

                cs->label_len = cur(p)->text_len;

                advance(p);

            }

            if (!match(p, RS_TOK_SEMI) && cur(p)->kind != RS_TOK_RBRACE) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected ';' after continue");

            }

            rs_block_push(&p->mod->arena, blk, cs);

            continue;

        }

        if (tok.kind == RS_TOK_WHILE) {

            advance(p);

            if (match(p, RS_TOK_LET)) {

                RsExpr *pat_expr = parse_pattern_expr_ext(p);

                expect(p, RS_TOK_EQ);

                RsExpr *subj_expr = parse_expr(p);

                size_t saved_pat_locals = s_parse_local_count;

                parse_push_pattern_locals(p, pat_expr, subj_expr);

                RsBlock then_blk;

                parse_block(p, &then_blk);

                s_parse_local_count = saved_pat_locals;

                rs_block_push(&p->mod->arena, &then_blk,

                              rs_new_stmt(&p->mod->arena, RS_STMT_CONTINUE, tok.span));

                RsBlock else_blk;

                memset(&else_blk, 0, sizeof(else_blk));

                rs_block_push(&p->mod->arena, &else_blk,

                              rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span));

                RsExpr *me = make_if_let_match(p, pat_expr, subj_expr, then_blk,

                                               else_blk, true, tok.span);

                RsStmt *se = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

                se->u.expr = me;

                RsStmt *loop_s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);

                loop_s->label = stmt_label;

                loop_s->label_len = stmt_label_len;

                rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, se);

                rs_block_push(&p->mod->arena, blk, loop_s);

                continue;

            }

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_WHILE, tok.span);

            s->label = stmt_label;

            s->label_len = stmt_label_len;

            {

                bool saved_nsl = s_no_struct_lit;

                s_no_struct_lit = true;

            s->u.while_s.cond = parse_expr(p);

                s_no_struct_lit = saved_nsl;

            }

            parse_block(p, &s->u.while_s.body);

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (tok.kind == RS_TOK_LOOP) {

            advance(p);

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);

            s->label = stmt_label;

            s->label_len = stmt_label_len;

            parse_block(p, &s->u.loop_s.body);

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (tok.kind == RS_TOK_FOR) {

            advance(p);

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_FOR, tok.span);

            s->label = stmt_label;

            s->label_len = stmt_label_len;

            bool simple_var = false;

            RsTok var;

            RsExpr *for_pat = NULL;

            if (cur(p)->kind == RS_TOK_ID) {

                RsLexer lx = p->lex;

                rs_lex_next(&lx);

                if (lx.cur.kind == RS_TOK_IN) simple_var = true;

            }

            if (simple_var) {

                var = expect(p, RS_TOK_ID);

            } else {

                int ref_depth = 0;

                for (;;) {

                    /* `for &&x in ...`: && lexes as one token but
                     * is two reference patterns here. */
                    split_andand_to_amp(p);

                    if (!match(p, RS_TOK_AMP)) break;

                    (void)match(p, RS_TOK_MUT);

                    ref_depth++;

                }

                for_pat = parse_pattern_expr(p);

                for (int ri = 0; ri < ref_depth; ri++) {

                    RsExpr *br = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);

                    br->struct_id = -1;

                    br->u.borrow.expr = for_pat;

                    for_pat = br;

                }

            }

            expect(p, RS_TOK_IN);

            RsExpr *start_e = parse_expr(p);

            const char *pat_tmp = NULL;

            size_t pat_tmp_len = 0;

            if (!simple_var) {

                char *pt = (char *)rs_alloc(&p->mod->arena, 32);

                pat_tmp_len = (size_t)snprintf(pt, 32, "_rs_fp_%zu", ++s_closure_seq);

                pat_tmp = pt;

            }

            if (start_e->kind == RS_EXPR_RANGE && cur(p)->kind == RS_TOK_LBRACE) {

                if (!simple_var)

                    cf_micro_diag_error_at(tok.span.line, tok.span.col,

                                           "unsupported pattern in range for loop");

                s->u.for_s.var = var.text;

                s->u.for_s.var_len = var.text_len;

                s->u.for_s.inclusive = start_e->u.range_expr.inclusive;

                if (start_e->u.range_expr.lo) {

                    s->u.for_s.start = start_e->u.range_expr.lo;

                } else {

                    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);

                    zero->type = RS_TY_USIZE;

                    zero->u.int_lit.val = 0;

                    s->u.for_s.start = zero;

                }

                if (!start_e->u.range_expr.hi)

                    cf_micro_diag_error_at(tok.span.line, tok.span.col,

                                           "open-ended range for loop is not supported");

                s->u.for_s.end = start_e->u.range_expr.hi;

                size_t saved_for_locals = s_parse_local_count;

                if (s_parse_local_count < 128)

                    s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                        var.text, var.text_len, RS_TY_INFER, -1, RS_TY_INFER, -1,

                        false

                    };

                parse_block(p, &s->u.for_s.body);

                s_parse_local_count = saved_for_locals;

                rs_block_push(&p->mod->arena, blk, s);

                continue;

            }

            if (cur(p)->kind == RS_TOK_LBRACE) {

                /* For-loop bindings over a mutable iterator are mutable

                 * references even without `mut` on the pattern. */

                bool iter_item_mut = false;

                if (start_e) {

                    if (start_e->kind == RS_EXPR_BORROW && start_e->u.borrow.is_mut)

                        iter_item_mut = true;

                    else if (start_e->kind == RS_EXPR_METHOD_CALL) {

                        const char *imn = start_e->u.method_call.name;

                        size_t iml = start_e->u.method_call.name_len;

                        if ((iml >= 4 && memcmp(imn + iml - 4, "_mut", 4) == 0) ||

                            (iml == 5 && memcmp(imn, "drain", 5) == 0))

                            iter_item_mut = true;

                    }

                }

                char *sbuf = (char *)rs_alloc(&p->mod->arena, 32);

                int slen = snprintf(sbuf, 32, "_rs_fs_%zu", ++s_closure_seq);

                RsExpr *src_var = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                src_var->u.var.name = sbuf;

                src_var->u.var.len = (size_t)slen;

                src_var->struct_id = -1;

                RsStmt *src_let = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                src_let->u.let_s.name = sbuf;

                src_let->u.let_s.name_len = (size_t)slen;

                src_let->u.let_s.type = RS_TY_INFER;

                src_let->u.let_s.struct_id = -1;

                src_let->u.let_s.elem_type = RS_TY_INFER;

                src_let->u.let_s.elem_struct_id = -1;

                src_let->u.let_s.init = start_e;

                rs_block_push(&p->mod->arena, blk, src_let);

                char *ibuf = (char *)rs_alloc(&p->mod->arena, 32);

                int ilen = snprintf(ibuf, 32, "_rs_fi_%zu", ++s_closure_seq);

                s->u.for_s.var = ibuf;

                s->u.for_s.var_len = (size_t)ilen;

                s->u.for_s.inclusive = false;

                RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);

                zero->type = RS_TY_USIZE;

                zero->u.int_lit.val = 0;

                s->u.for_s.start = zero;

                RsExpr *len_call = rs_new_expr(&p->mod->arena, RS_EXPR_METHOD_CALL, tok.span);

                RsExpr *src_for_len = for_pat_clone(&p->mod->arena, src_var);

                len_call->u.method_call.receiver = src_for_len;

                len_call->u.method_call.name = "len";

                len_call->u.method_call.name_len = 3;

                len_call->u.method_call.recv_struct_id = -1;

                s->u.for_s.end = len_call;

                size_t saved_for_locals = s_parse_local_count;

                if (simple_var) {

                    if (s_parse_local_count < 128)

                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                            var.text, var.text_len, RS_TY_INFER, -1, RS_TY_INFER, -1,

                            iter_item_mut

                        };

                } else if (for_pat) {

                    const char *pb_names[32];

                    size_t pb_lens[32];

                    bool pb_muts[32];

                    size_t pb_count = 0;

                    collect_pattern_bindings(for_pat, pb_names, pb_lens, pb_muts, &pb_count);

                    for (size_t pi = 0; pi < pb_count && s_parse_local_count < 128; pi++)

                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                            pb_names[pi], pb_lens[pi], RS_TY_INFER, -1, RS_TY_INFER, -1,

                            pb_muts[pi]

                        };

                }

                RsBlock parsed_body;

                parse_block(p, &parsed_body);

                s_parse_local_count = saved_for_locals;

                RsExpr *iref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                iref->u.var.name = ibuf;

                iref->u.var.len = (size_t)ilen;

                iref->struct_id = -1;

                RsExpr *idx_e = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, tok.span);

                idx_e->u.index.base = for_pat_clone(&p->mod->arena, src_var);

                idx_e->u.index.index = iref;

                idx_e->u.index.implicit_for = true;

                idx_e->u.index.implicit_copied =

                    start_e && start_e->kind == RS_EXPR_METHOD_CALL &&

                    start_e->u.method_call.name_len == 6 &&

                    (memcmp(start_e->u.method_call.name, "copied", 6) == 0 ||

                     memcmp(start_e->u.method_call.name, "cloned", 6) == 0);

                idx_e->struct_id = -1;

                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);

                if (simple_var) {

                    ls->u.let_s.name = var.text;

                    ls->u.let_s.name_len = var.text_len;

                } else {

                    ls->u.let_s.name = pat_tmp;

                    ls->u.let_s.name_len = pat_tmp_len;

                }

                ls->u.let_s.type = RS_TY_INFER;

                ls->u.let_s.struct_id = -1;

                if (simple_var) ls->u.let_s.is_mut = iter_item_mut;

                ls->u.let_s.init = idx_e;

                RsBlock nb;

                memset(&nb, 0, sizeof(nb));

                rs_block_push(&p->mod->arena, &nb, ls);

                if (for_pat) {

                    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);

                    subj->u.var.name = pat_tmp;

                    subj->u.var.len = pat_tmp_len;

                    subj->struct_id = -1;

                    emit_for_pat_bindings(&p->mod->arena, for_pat, subj,

                                          &nb, tok.span);

                }

                for (size_t bi = 0; bi < parsed_body.count; bi++)

                    rs_block_push(&p->mod->arena, &nb, parsed_body.items[bi]);

                nb.tail = parsed_body.tail;

                s->u.for_s.body = nb;

                rs_block_push(&p->mod->arena, blk, s);

                continue;

            }

            if (!simple_var)

                cf_micro_diag_error_at(tok.span.line, tok.span.col,

                                       "unsupported pattern in range for loop");

            s->u.for_s.var = var.text;

            s->u.for_s.var_len = var.text_len;

            s->u.for_s.start = start_e;

            if (match(p, RS_TOK_DOTDOTEQ)) {

                s->u.for_s.inclusive = true;

            } else {

                expect(p, RS_TOK_DOTDOT);

                s->u.for_s.inclusive = false;

            }

            s->u.for_s.end = parse_expr(p);

            size_t saved_for_locals = s_parse_local_count;

            if (s_parse_local_count < 128)

                s_parse_locals[s_parse_local_count++] = (RsParseLocal){

                    var.text, var.text_len, RS_TY_INFER, -1, RS_TY_INFER, -1, false

                };

            parse_block(p, &s->u.for_s.body);

            s_parse_local_count = saved_for_locals;

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (tok.kind == RS_TOK_LBRACE) {

            RsBlock sub;

            parse_block(p, &sub);

            if (cur(p)->kind == RS_TOK_RBRACE && sub.tail != NULL) {

                RsExpr *be = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);

                RsExpr *cond = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);

                cond->type = RS_TY_BOOL;

                cond->u.bool_val = true;

                be->type = RS_TY_INFER;

                be->u.if_expr.cond = cond;

                be->u.if_expr.has_else = false;

                be->u.if_expr.then_blk = sub;

                blk->tail = be;

                break;

            }

            (void)match(p, RS_TOK_SEMI);

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_BLOCK, tok.span);

            s->u.block_s = sub;

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (tok.kind == RS_TOK_IF) {

            advance(p);

            if (match(p, RS_TOK_LET)) {

                RsExpr *pat_expr = parse_pattern_expr_ext(p);

                expect(p, RS_TOK_EQ);

                RsExpr *subj_expr = parse_expr(p);

                size_t saved_pat_locals = s_parse_local_count;

                parse_push_pattern_locals(p, pat_expr, subj_expr);

                RsBlock then_blk;

                parse_block(p, &then_blk);

                s_parse_local_count = saved_pat_locals;

                RsBlock else_blk;

                memset(&else_blk, 0, sizeof(else_blk));

                bool has_else = false;

                if (match(p, RS_TOK_ELSE)) {

                    has_else = true;

                    if (cur(p)->kind == RS_TOK_IF) {

                        RsExpr *nested = parse_primary(p);

                        else_blk.tail = nested;

                    } else {

                        parse_block(p, &else_blk);

                    }

                }

                RsExpr *me = make_if_let_match(p, pat_expr, subj_expr, then_blk,

                                               else_blk, has_else, tok.span);

                bool had_semi = match(p, RS_TOK_SEMI);

                if (!had_semi && cur(p)->kind == RS_TOK_RBRACE) {

                    blk->tail = me;

                    break;

                }

                RsStmt *se = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

                se->u.expr = me;

                rs_block_push(&p->mod->arena, blk, se);

                continue;

            }

            RsExpr *cond;

            {

                bool saved_nsl = s_no_struct_lit;

                s_no_struct_lit = true;

            cond = parse_expr(p);

                s_no_struct_lit = saved_nsl;

            }

            RsExpr *ife = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);

            ife->u.if_expr.cond = cond;

            parse_block(p, &ife->u.if_expr.then_blk);

            if (match(p, RS_TOK_ELSE)) {

                ife->u.if_expr.has_else = true;

                if (cur(p)->kind == RS_TOK_IF) {

                    RsExpr *nested = parse_primary(p);

                    ife->u.if_expr.else_blk.tail = nested;

                } else {

                    parse_block(p, &ife->u.if_expr.else_blk);

                }

            }

            if (match(p, RS_TOK_SEMI)) {

                RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

                s->u.expr = ife;

                rs_block_push(&p->mod->arena, blk, s);

            } else if (cur(p)->kind == RS_TOK_RBRACE && ife->u.if_expr.has_else) {

                blk->tail = ife;

                break;

            } else {

                RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);

                s->u.if_s.cond = ife->u.if_expr.cond;

                s->u.if_s.then_blk = ife->u.if_expr.then_blk;

                s->u.if_s.else_blk = ife->u.if_expr.else_blk;

                s->u.if_s.has_else = ife->u.if_expr.has_else;

                rs_block_push(&p->mod->arena, blk, s);

            }

            continue;

        }



        /* Assignment or expression statement / tail expression. Keep a

         * plain assignment as a statement here so the borrow checker updates

         * initialization state directly; nested assignments still use the

         * assignment-expression desugaring in parse_expr(). */

        RsExpr *expr = parse_bin(p, 1);

        expr = parse_range_after_lhs(p, expr);

        RsAssignOp aop;

        if (expr->kind == RS_EXPR_TUPLE_LIT &&

            tok_to_assign_op(cur(p)->kind, &aop) && aop == RS_ASSIGN_EQ) {

            RsSpan tspan = cur(p)->span;

            advance(p);

            RsExpr *rhs = parse_expr(p);

            bool tail_assign = false;

            if (!match(p, RS_TOK_SEMI)) {

                if (cur(p)->kind == RS_TOK_RBRACE) tail_assign = true;

                else cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                            "expected ';' after tuple assignment");

            }

            char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);

            int tlen = snprintf(tbuf, 32, "_rs_ta_%zu", ++s_closure_seq);

            RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tspan);

            ts->u.let_s.name = tbuf;

            ts->u.let_s.name_len = (size_t)tlen;

            ts->u.let_s.type = RS_TY_INFER;

            ts->u.let_s.struct_id = -1;

            ts->u.let_s.init = rhs;

            if (!tail_assign) rs_block_push(&p->mod->arena, blk, ts);

            RsExpr *wrap = NULL;

            if (tail_assign) {

                wrap = cp_unit(&p->mod->arena, tspan);

                wrap->type = RS_TY_INFER;

                rs_block_push(&p->mod->arena, &wrap->u.if_expr.then_blk, ts);

            }

            for (size_t ei = 0; ei < expr->u.tuple_lit.elems.count; ei++) {

                RsExpr *tref = cp_var_expr(&p->mod->arena, tbuf, tspan);

                RsExpr *ti = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, tspan);

                ti->u.tuple_index.base = tref;

                ti->u.tuple_index.index = ei;

                ti->u.tuple_index.implicit_for = true;

                ti->struct_id = -1;

                RsStmt *as = cp_assign_from_expr(&p->mod->arena,

                                                 expr->u.tuple_lit.elems.items[ei],

                                                 ti, tspan);

                as->u.assign_s.op = RS_ASSIGN_EQ;

                if (tail_assign)

                    rs_block_push(&p->mod->arena, &wrap->u.if_expr.then_blk, as);

                else

                    rs_block_push(&p->mod->arena, blk, as);

            }

            if (tail_assign) { blk->tail = wrap; break; }

            continue;

        }

        if (is_lvalue_expr(expr) &&

            tok_to_assign_op(cur(p)->kind, &aop)) {

            RsSpan aspan = cur(p)->span;

            advance(p);

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_ASSIGN, aspan);

            if (!is_legacy_assign_target(expr)) {

                s->u.assign_s.generic_target = true;

                s->u.assign_s.target = expr;

                const RsExpr *rv = assign_root_var(expr);

                if (rv) {

                    s->u.assign_s.name = rv->u.var.name;

                    s->u.assign_s.name_len = rv->u.var.len;

                }

            } else if (expr->kind == RS_EXPR_UNARY && expr->u.unary.op == RS_UN_DEREF) {

                s->u.assign_s.is_deref = true;

                s->u.assign_s.deref_target = expr->u.unary.operand;

            } else if (expr->kind == RS_EXPR_VAR) {

                s->u.assign_s.name = expr->u.var.name;

                s->u.assign_s.name_len = expr->u.var.len;

            } else if (expr->kind == RS_EXPR_FIELD) {

                s->u.assign_s.name = expr->u.field.base->u.var.name;

                s->u.assign_s.name_len = expr->u.field.base->u.var.len;

                s->u.assign_s.field = expr->u.field.name;

                s->u.assign_s.field_len = expr->u.field.name_len;

            } else if (expr->kind == RS_EXPR_TUPLE_INDEX) {

                s->u.assign_s.name = expr->u.tuple_index.base->u.var.name;

                s->u.assign_s.name_len = expr->u.tuple_index.base->u.var.len;

                char *fname = (char *)rs_alloc(&p->mod->arena, 16);

                snprintf(fname, 16, "_%zu", expr->u.tuple_index.index);

                s->u.assign_s.field = fname;

                s->u.assign_s.field_len = strlen(fname);

            } else if (expr->u.index.base->kind == RS_EXPR_VAR) {

                s->u.assign_s.name = expr->u.index.base->u.var.name;

                s->u.assign_s.name_len = expr->u.index.base->u.var.len;

                s->u.assign_s.index = expr->u.index.index;

            } else {

                s->u.assign_s.name = expr->u.index.base->u.field.base->u.var.name;

                s->u.assign_s.name_len = expr->u.index.base->u.field.base->u.var.len;

                s->u.assign_s.field = expr->u.index.base->u.field.name;

                s->u.assign_s.field_len = expr->u.index.base->u.field.name_len;

                s->u.assign_s.index = expr->u.index.index;

            }

            s->u.assign_s.op = aop;

            s->u.assign_s.value = parse_expr(p);

            if (!match(p, RS_TOK_SEMI)) {

                if (cur(p)->kind == RS_TOK_RBRACE) {

                    RsExpr *be = cp_unit(&p->mod->arena, aspan);

                    be->type = RS_TY_INFER;

                    rs_block_push(&p->mod->arena, &be->u.if_expr.then_blk, s);

                    blk->tail = be;

                    break;

                }

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "expected ';' after assignment");

            }

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (expr->kind == RS_EXPR_MATCH || expr->kind == RS_EXPR_IF) {

            if (match(p, RS_TOK_SEMI)) {

                RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

                s->u.expr = expr;

                rs_block_push(&p->mod->arena, blk, s);

                continue;

            }

            if (cur(p)->kind == RS_TOK_RBRACE) {

                blk->tail = expr;

                break;

            }

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

            s->u.expr = expr;

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (match(p, RS_TOK_SEMI)) {

            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);

            s->u.expr = expr;

            rs_block_push(&p->mod->arena, blk, s);

            continue;

        }

        if (cur(p)->kind == RS_TOK_RBRACE) {

            blk->tail = expr;

            break;

        }

        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                               "expected ';' or '}', got %s", rs_tok_name(cur(p)->kind));

    }



    expect(p, RS_TOK_RBRACE);

    s_parse_local_count = saved_locals;

    s_parse_fn_static_count = saved_statics;

}



/* Evaluate a cfg predicate given as tokens, without the surrounding

 * parentheses (the form used inside cfg_attr). */

static int rs_cfg_eval_pred_tokens(const RsTok *toks, size_t count) {

    RsCfgEval eval;

    memset(&eval, 0, sizeof(eval));

    eval.toks = toks;

    eval.count = count;

    int value = cfg_eval_expr(&eval);

    if (eval.failed) return 0;

    if (eval.pos != eval.count) {

        cfg_fail_at(&eval, cfg_peek(&eval), "unexpected trailing tokens");

        return 0;

    }

    return value;

}



static RsAttr *append_attr(RsModule *mod, RsAttr ***tail, RsAttrKind kind) {

    RsAttr *attr = (RsAttr *)rs_alloc(&mod->arena, sizeof(RsAttr));

    memset(attr, 0, sizeof(*attr));

    attr->kind = kind;

    **tail = attr;

    *tail = &attr->next;

    return attr;

}



/* Collect the argument tokens of a nested attribute inside cfg_attr:

 * `(...)` including the parentheses, or `= value`. Leaves the cursor after

 * the arguments. */

static size_t collect_attr_args(RsParser *p, RsTok *args, size_t cap) {

    size_t count = 0;

    if (cur(p)->kind == RS_TOK_LPAREN) {

        int depth = 0;

        do {

            RsTok t = *cur(p);

            if (t.kind == RS_TOK_LPAREN) depth++;

            else if (t.kind == RS_TOK_RPAREN) depth--;

            if (count < cap) args[count++] = t;

            advance(p);

        } while (depth > 0 && cur(p)->kind != RS_TOK_EOF);

    } else if (cur(p)->kind == RS_TOK_EQ) {

        if (count < cap) args[count++] = *cur(p);

        advance(p);

        if (cur(p)->kind != RS_TOK_EOF && count < cap) args[count++] = *cur(p);

        advance(p);

    }

    return count;

}



static RsAttr *parse_attrs(RsParser *p, int *out_enabled) {

    if (out_enabled) *out_enabled = 1;

    RsAttr *head = NULL;

    RsAttr **tail = &head;

    while (match(p, RS_TOK_HASH)) {

        bool is_inner = match(p, RS_TOK_BANG);

        (void)is_inner;

        expect(p, RS_TOK_LBRACKET);

        RsTok id = expect(p, RS_TOK_ID);

        if (id.text_len == 3 && memcmp(id.text, "cfg", 3) == 0) {

            RsTok toks[64];

            size_t count = 0;

            int depth_b = 1;

            while (depth_b > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LBRACKET) depth_b++;

                else if (cur(p)->kind == RS_TOK_RBRACKET) {

                    depth_b--;

                    if (depth_b == 0) break;

                }

                if (count < sizeof(toks) / sizeof(toks[0]))

                    toks[count++] = *cur(p);

                advance(p);

            }

            expect(p, RS_TOK_RBRACKET);

            if (!rs_cfg_eval_tokens(toks, count) && out_enabled)

                *out_enabled = 0;

            continue;

        }

        if (id.text_len == 6 && memcmp(id.text, "derive", 6) == 0) {

            int db = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTok t = *cur(p);

                if (t.kind == RS_TOK_LBRACKET) db++;

                else if (t.kind == RS_TOK_RBRACKET) {

                    if (db == 0) break;

                    db--;

                } else if (t.kind == RS_TOK_ID) {

                    RsAttrKind ak;

                    bool make = false;

                    if (t.text_len == 5 && memcmp(t.text, "Props", 5) == 0) {

                        ak = RS_ATTR_DERIVE_PROPS;

                        make = true;

                    } else if (t.text_len == 7 && memcmp(t.text, "Default", 7) == 0) {

                        ak = RS_ATTR_DERIVE_DEFAULT;

                        make = true;

                    } else if (t.text_len == 5 && memcmp(t.text, "Clone", 5) == 0) {

                        ak = RS_ATTR_DERIVE_CLONE;

                        make = true;

                    } else if (t.text_len == 4 && memcmp(t.text, "Copy", 4) == 0) {

                        ak = RS_ATTR_DERIVE_COPY;

                        make = true;

                    } else if (t.text_len == 5 && memcmp(t.text, "Debug", 5) == 0) {

                        ak = RS_ATTR_DERIVE_DEBUG;

                        make = true;

                    }

                    if (make) {

                        RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

                        memset(attr, 0, sizeof(*attr));

                        attr->kind = ak;

                        *tail = attr;

                        tail = &attr->next;

                    }

                }

                advance(p);

            }

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        if (id.text_len == 9 && memcmp(id.text, "component", 9) == 0) {

            expect(p, RS_TOK_RBRACKET);

            RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

            memset(attr, 0, sizeof(*attr));

            attr->kind = RS_ATTR_COMPONENT;

            *tail = attr;

            tail = &attr->next;

            continue;

        }

        if (id.text_len == 23 && memcmp(id.text, "with_layout_style_props", 23) == 0) {

            expect(p, RS_TOK_RBRACKET);

            RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

            memset(attr, 0, sizeof(*attr));

            attr->kind = RS_ATTR_WITH_LAYOUT_STYLE_PROPS;

            *tail = attr;

            tail = &attr->next;

            continue;

        }

        if ((id.text_len == 14 && memcmp(id.text, "non_exhaustive", 14) == 0)) {

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        if (id.text_len == 7 && memcmp(id.text, "default", 7) == 0) {

            expect(p, RS_TOK_RBRACKET);

            RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

            memset(attr, 0, sizeof(*attr));

            attr->kind = RS_ATTR_DEFAULT;

            *tail = attr;

            tail = &attr->next;

            continue;

        }

        if (id.text_len == 7 && memcmp(id.text, "iocraft", 7) == 0) {

            if (match(p, RS_TOK_LPAREN)) {

                int depth_p = 1;

                while (depth_p > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LPAREN) depth_p++;

                    else if (cur(p)->kind == RS_TOK_RPAREN) depth_p--;

                    advance(p);

                }

            }

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        if (id.text_len == 4 && memcmp(id.text, "repr", 4) == 0) {

            RsAttr *attr = append_attr(p->mod, &tail, RS_ATTR_REPR);

            if (match(p, RS_TOK_LPAREN)) {

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF) {

                    RsTok r = expect(p, RS_TOK_ID);

                    if (r.text_len == 1 && memcmp(r.text, "C", 1) == 0) {

                        attr->repr_flags |= RS_REPR_C;

                    } else if (r.text_len == 11 &&

                               memcmp(r.text, "transparent", 11) == 0) {

                        attr->repr_flags |= RS_REPR_TRANSPARENT;

                    } else if (r.text_len == 6 &&

                               memcmp(r.text, "packed", 6) == 0) {

                        attr->repr_flags |= RS_REPR_PACKED;

                    } else if (r.text_len == 5 &&

                               memcmp(r.text, "align", 5) == 0) {

                        attr->repr_flags |= RS_REPR_ALIGN;

                        if (match(p, RS_TOK_LPAREN)) {

                            RsTok n = expect(p, RS_TOK_INT);

                            attr->repr_align = (unsigned)n.int_val;

                            expect(p, RS_TOK_RPAREN);

                        }

                    } else {

                        RsTypeKind rtk = rs_parse_type_name(r.text, r.text_len);

                        if (rtk != RS_TY_INFER) {

                            attr->repr_flags |= RS_REPR_INT;

                            attr->repr_int_type = rtk;

                        }

                        if (match(p, RS_TOK_LPAREN)) {

                            int rd = 1;

                            while (rd > 0 && cur(p)->kind != RS_TOK_EOF) {

                                if (cur(p)->kind == RS_TOK_LPAREN) rd++;

                                else if (cur(p)->kind == RS_TOK_RPAREN) rd--;

                                advance(p);

                            }

                        }

                    }

                    if (!match(p, RS_TOK_COMMA)) break;

                }

                expect(p, RS_TOK_RPAREN);

            }

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        if (id.text_len == 8 && memcmp(id.text, "cfg_attr", 8) == 0) {

            expect(p, RS_TOK_LPAREN);

            RsTok pred[64];

            size_t pred_count = 0;

            int depth_b = 1;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTokKind k = cur(p)->kind;

                if (k == RS_TOK_LPAREN) depth_b++;

                else if (k == RS_TOK_RPAREN) {

                    depth_b--;

                    if (depth_b == 0) break;

                } else if (k == RS_TOK_COMMA && depth_b == 1) {

                    break;

                }

                if (pred_count < sizeof(pred) / sizeof(pred[0]))

                    pred[pred_count++] = *cur(p);

                advance(p);

            }

            int pred_true = rs_cfg_eval_pred_tokens(pred, pred_count);

            int active = (!out_enabled || *out_enabled) && pred_true;

            if (match(p, RS_TOK_COMMA)) {

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF) {

                    RsTok nid = expect(p, RS_TOK_ID);

                    RsTok args[64];

                    size_t arg_count = collect_attr_args(p, args,

                                                        sizeof(args) / sizeof(args[0]));

                    if (active) {

                        if (nid.text_len == 4 && memcmp(nid.text, "test", 4) == 0)

                            append_attr(p->mod, &tail, RS_ATTR_TEST);

                        else if (nid.text_len == 12 &&

                                 memcmp(nid.text, "should_panic", 12) == 0)

                            append_attr(p->mod, &tail, RS_ATTR_SHOULD_PANIC);

                        else if (nid.text_len == 3 &&

                                 memcmp(nid.text, "cfg", 3) == 0) {

                            if (!rs_cfg_eval_tokens(args, arg_count) && out_enabled)

                                *out_enabled = 0;

                        }

                    }

                    if (!match(p, RS_TOK_COMMA)) break;

                }

            }

            expect(p, RS_TOK_RPAREN);

            /* Anything else in this attribute group is still a no-op. */

            while (cur(p)->kind != RS_TOK_RBRACKET && cur(p)->kind != RS_TOK_EOF)

                advance(p);

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        int skip_attr = (out_enabled && !*out_enabled) ||

            cur(p)->kind == RS_TOK_COLONCOLON ||

            (id.text_len == 10 && memcmp(id.text, "crate_name", 10) == 0) ||

            (id.text_len == 10 && memcmp(id.text, "crate_type", 10) == 0) ||

            (id.text_len == 15 && memcmp(id.text, "recursion_limit", 15) == 0) ||

            (id.text_len == 17 && memcmp(id.text, "type_length_limit", 17) == 0) ||

            (id.text_len == 11 && memcmp(id.text, "no_builtins", 11) == 0) ||

            (id.text_len == 19 && memcmp(id.text, "no_implicit_prelude", 19) == 0) ||

            (id.text_len == 13 && memcmp(id.text, "register_tool", 13) == 0) ||

            (id.text_len == 13 && memcmp(id.text, "register_attr", 13) == 0) ||

            (id.text_len == 17 && memcmp(id.text, "collapse_debuginfo", 17) == 0) ||

            (id.text_len == 3 && memcmp(id.text, "doc", 3) == 0) ||

            (id.text_len == 6 && memcmp(id.text, "inline", 6) == 0) ||

            (id.text_len == 5 && memcmp(id.text, "allow", 5) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||

            (id.text_len == 6 && memcmp(id.text, "forbid", 6) == 0) ||

            (id.text_len == 8 && memcmp(id.text, "must_use", 8) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "cold", 4) == 0) ||

            (id.text_len == 12 && memcmp(id.text, "track_caller", 12) == 0) ||

            (id.text_len == 10 && memcmp(id.text, "deprecated", 10) == 0) ||

            (id.text_len == 12 && memcmp(id.text, "macro_export", 12) == 0) ||

            (id.text_len == 9 && memcmp(id.text, "macro_use", 9) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "link", 4) == 0) ||

            (id.text_len == 9 && memcmp(id.text, "link_name", 9) == 0) ||

            (id.text_len == 12 && memcmp(id.text, "link_ordinal", 12) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "used", 4) == 0) ||

            (id.text_len == 5 && memcmp(id.text, "naked", 5) == 0) ||

            (id.text_len == 13 && memcmp(id.text, "panic_handler", 13) == 0) ||

            (id.text_len == 7 && memcmp(id.text, "rustfmt", 7) == 0) ||

            (id.text_len == 6 && memcmp(id.text, "clippy", 6) == 0) ||

            (id.text_len == 11 && memcmp(id.text, "project_ref", 11) == 0) ||

            (id.text_len == 7 && memcmp(id.text, "tracing", 7) == 0) ||

            (id.text_len == 10 && memcmp(id.text, "instrument", 10) == 0) ||

            (id.text_len == 4 && memcmp(id.text, "path", 4) == 0) ||

            (id.text_len == 6 && memcmp(id.text, "no_std", 6) == 0) ||

            (id.text_len == 7 && memcmp(id.text, "no_main", 7) == 0) ||

            (id.text_len == 7 && memcmp(id.text, "no_core", 7) == 0) ||

            (id.text_len == 7 && memcmp(id.text, "feature", 7) == 0) ||

            (id.text_len == 8 && memcmp(id.text, "no_mangle", 9) == 0) ||

            (id.text_len == 9 && memcmp(id.text, "no_mangle", 9) == 0) ||

            (id.text_len == 11 && memcmp(id.text, "export_name", 11) == 0) ||

            (id.text_len == 12 && memcmp(id.text, "link_section", 12) == 0) ||

            (id.text_len == 16 && memcmp(id.text, "global_allocator", 16) == 0) ||

            (id.text_len == 14 && memcmp(id.text, "target_feature", 14) == 0) ||

            (id.text_len == 17 && memcmp(id.text, "windows_subsystem", 17) == 0);

        if (skip_attr) {

            int depth_b = 1;

            while (depth_b > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LBRACKET) depth_b++;

                else if (cur(p)->kind == RS_TOK_RBRACKET) {

                    depth_b--;

                    if (depth_b == 0) break;

                }

                advance(p);

            }

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        if (id.text_len == 4 && memcmp(id.text, "test", 4) == 0) {

            if (cur(p)->kind != RS_TOK_RBRACKET)

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "test attribute takes no arguments");

            expect(p, RS_TOK_RBRACKET);

            RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

            memset(attr, 0, sizeof(*attr));

            attr->kind = RS_ATTR_TEST;

            *tail = attr;

            tail = &attr->next;

            continue;

        }

        if (s_impl_self_name && id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {

            id.text = s_impl_self_name;

            id.text_len = s_impl_self_len;

        }

        RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));

        if (id.text_len == 2 && memcmp(id.text, "hw", 2) == 0) attr->kind = RS_ATTR_HW;

        else if (id.text_len == 8 && memcmp(id.text, "pipeline", 8) == 0) attr->kind = RS_ATTR_PIPELINE;

        else if (id.text_len == 6 && memcmp(id.text, "unroll", 6) == 0) attr->kind = RS_ATTR_UNROLL;

        else if (id.text_len == 6 && memcmp(id.text, "stream", 6) == 0) attr->kind = RS_ATTR_STREAM;

        else if (id.text_len == 12 && memcmp(id.text, "should_panic", 12) == 0) {

            attr->kind = RS_ATTR_SHOULD_PANIC;

            int depth_b = 1;

            while (depth_b > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LBRACKET) depth_b++;

                else if (cur(p)->kind == RS_TOK_RBRACKET) depth_b--;

                if (depth_b > 0) advance(p);

            }

            expect(p, RS_TOK_RBRACKET);

            attr->next = NULL;

            *tail = attr;

            tail = &attr->next;

            continue;

        }

        else if ((id.text_len == 5 && memcmp(id.text, "allow", 5) == 0) ||

                 (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||

                 (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||

                 (id.text_len == 6 && memcmp(id.text, "inline", 6) == 0) ||

                 (id.text_len == 4 && memcmp(id.text, "cold", 4) == 0) ||

                 (id.text_len == 8 && memcmp(id.text, "must_use", 8) == 0) ||

                 (id.text_len == 6 && memcmp(id.text, "ignore", 6) == 0)) {

            int depth_b = 1;

            while (depth_b > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LBRACKET) depth_b++;

                else if (cur(p)->kind == RS_TOK_RBRACKET) depth_b--;

                if (depth_b > 0) advance(p);

            }

            expect(p, RS_TOK_RBRACKET);

            continue;

        }

        else {

            cf_micro_diag_error_at(id.span.line, id.span.col,

                                   "unknown attribute '#[%.*s]'",

                                   (int)id.text_len, id.text);

        }

        if (match(p, RS_TOK_LPAREN)) {

            RsTok arg = expect(p, RS_TOK_INT);

            attr->has_arg = true;

            attr->arg = (int)arg.int_val;

            expect(p, RS_TOK_RPAREN);

        } else if (match(p, RS_TOK_EQ)) {

            RsTok arg = expect(p, RS_TOK_INT);

            attr->has_arg = true;

            attr->arg = (int)arg.int_val;

        }

        expect(p, RS_TOK_RBRACKET);

        *tail = attr;

        tail = &attr->next;

    }

    return head;

}



static void push_struct(RsModule *mod, RsStructDef sd) {

    if (mod->struct_count == mod->struct_cap) {

        size_t ncap = mod->struct_cap ? mod->struct_cap * 2 : 4;

        mod->structs = (RsStructDef *)realloc(mod->structs, ncap * sizeof(RsStructDef));

        mod->struct_cap = ncap;

    }

    mod->structs[mod->struct_count++] = sd;

}



static void skip_generic_param_rest(RsParser *p) {

    int adepth = 0, pdepth = 0, bdepth = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (adepth == 0 && pdepth == 0 && bdepth == 0 &&

            (k == RS_TOK_COMMA || k == RS_TOK_EQ || k == RS_TOK_GT ||

             k == RS_TOK_SHR || k == RS_TOK_LBRACE || k == RS_TOK_SEMI))

            break;

        if (k == RS_TOK_LT) adepth++;

        else if (k == RS_TOK_GT && adepth > 0) adepth--;

        else if (k == RS_TOK_SHR && adepth > 0) {

            if (adepth >= 2) adepth -= 2;

            else {

                p->lex.cur.kind = RS_TOK_GT;

                p->lex.cur.text_len = 1;

                break;

            }

        } else if (k == RS_TOK_LPAREN) pdepth++;

        else if (k == RS_TOK_RPAREN && pdepth > 0) pdepth--;

        else if (k == RS_TOK_LBRACKET) bdepth++;

        else if (k == RS_TOK_RBRACKET && bdepth > 0) bdepth--;

        advance(p);

    }

}



static void parse_trait_bound_args(RsParser *p, RsTypeParam *tp) {

    if (cur(p)->kind != RS_TOK_LT) return;

    bool saved_pba = s_parsing_bound_args;

    s_parsing_bound_args = true;

    split_shl_to_lt(p);

    advance(p);

    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&

           cur(p)->kind != RS_TOK_GE && cur(p)->kind != RS_TOK_SHREQ &&

           cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_LABEL) {

            advance(p);

            if (!match(p, RS_TOK_COMMA)) break;

            continue;

        }

        bool assoc = false;

        if (cur(p)->kind == RS_TOK_ID) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_EQ) assoc = true;

        }

        if (assoc) {

            RsTok an = *cur(p);

            advance(p);

            expect(p, RS_TOK_EQ);

            int sid = -1;

            RsTypeKind ty = parse_type_full_ex(p, &sid, NULL, NULL, NULL, NULL);

            if (an.text_len == 6 && memcmp(an.text, "Output", 6) == 0) {

                tp->bound_has_output = true;

                tp->bound_output_type = ty;

                tp->bound_output_sid = sid;

            } else if (tp->bound_assoc_count < 2) {

                size_t ai = tp->bound_assoc_count++;

                tp->bound_assoc_names[ai] = an.text;

                tp->bound_assoc_lens[ai] = an.text_len;

                tp->bound_assoc_types[ai] = ty;

                tp->bound_assoc_sids[ai] = sid;

            }

        } else {

            int sid = -1;

            RsTypeKind ty = parse_type_full_ex(p, &sid, NULL, NULL, NULL, NULL);

            if (tp->bound_arg_count < 4) {

                tp->bound_arg_types[tp->bound_arg_count] = ty;

                tp->bound_arg_sids[tp->bound_arg_count] = sid;

                tp->bound_arg_count++;

            }

        }

        if (!match(p, RS_TOK_COMMA)) break;

    }

    if (cur(p)->kind == RS_TOK_SHR) {

        p->lex.cur.kind = RS_TOK_GT;

        p->lex.cur.text_len = 1;

    } else {

        expect(p, RS_TOK_GT);

    }

    s_parsing_bound_args = saved_pba;

}



static size_t parse_trait_header_args(RsParser *p, RsTypeKind out_types[4],

                                      int out_sids[4]) {

    size_t count = 0;

    if (cur(p)->kind != RS_TOK_LT) return 0;

    split_shl_to_lt(p);

    advance(p);

    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&

           cur(p)->kind != RS_TOK_GE && cur(p)->kind != RS_TOK_SHREQ &&

           cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_LABEL) {

            advance(p);

            if (!match(p, RS_TOK_COMMA)) break;

            continue;

        }

        bool assoc = false;

        if (cur(p)->kind == RS_TOK_ID) {

            RsLexer lx = p->lex;

            rs_lex_next(&lx);

            if (lx.cur.kind == RS_TOK_EQ) assoc = true;

        }

        if (assoc) {

            advance(p);

            expect(p, RS_TOK_EQ);

            int sid = -1;

            (void)parse_type_full_ex(p, &sid, NULL, NULL, NULL, NULL);

        } else {

            int sid = -1;

            RsTypeKind ty = parse_type_full_ex(p, &sid, NULL, NULL, NULL, NULL);

            if (count < 4) {

                out_types[count] = ty;

                out_sids[count] = sid;

                count++;

            }

        }

        if (!match(p, RS_TOK_COMMA)) break;

    }

    if (cur(p)->kind == RS_TOK_SHR) {

        p->lex.cur.kind = RS_TOK_GT;

        p->lex.cur.text_len = 1;

    } else {

        expect(p, RS_TOK_GT);

    }

    return count;

}



static void parse_generic_param_bounds(RsParser *p, RsTypeParam *tp) {

    int adepth = 0, pdepth = 0, bdepth = 0;

    bool after_q = false;

    bool after_cc = false;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (adepth == 0 && pdepth == 0 && bdepth == 0 &&

            (k == RS_TOK_COMMA || k == RS_TOK_EQ || k == RS_TOK_GT ||

             k == RS_TOK_SHR || k == RS_TOK_LBRACE || k == RS_TOK_SEMI))

            break;

        if (adepth == 0 && pdepth == 0 && bdepth == 0 &&

            k == RS_TOK_QUESTION) {

            after_q = true;

            advance(p);

            continue;

        }

        if (adepth == 0 && pdepth == 0 && bdepth == 0 &&

            k == RS_TOK_COLONCOLON) {

            /* Qualified bound path (`std::fmt::Debug`): the trait
             * name is the LAST segment, handled on the next ident. */
            after_cc = true;

            advance(p);

            continue;

        }

        if (adepth == 0 && pdepth == 0 && bdepth == 0 &&

            k == RS_TOK_ID && !after_q && (after_cc || !tp->trait_bound) &&

            !(cur(p)->text_len == 5 &&

              memcmp(cur(p)->text, "Sized", 5) == 0) &&

            !(cur(p)->text_len == 3 &&

              memcmp(cur(p)->text, "for", 3) == 0)) {

            tp->trait_bound = cur(p)->text;

            tp->trait_bound_len = cur(p)->text_len;

            bool is_fn = (cur(p)->text_len == 2 &&

                          memcmp(cur(p)->text, "Fn", 2) == 0) ||

                         (cur(p)->text_len == 5 &&

                          memcmp(cur(p)->text, "FnMut", 5) == 0) ||

                         (cur(p)->text_len == 6 &&

                          memcmp(cur(p)->text, "FnOnce", 6) == 0);

            advance(p);

            if (is_fn && cur(p)->kind == RS_TOK_LPAREN) {

                advance(p);

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LABEL) {

                        advance(p);

                        if (!match(p, RS_TOK_COMMA)) break;

                        continue;

                    }

                    int sid = -1;

                    bool saved_fn_sig = s_in_fn_bound_sig;

                    s_in_fn_bound_sig = true;

                    RsTypeKind ty = parse_type_full(p, &sid, NULL, NULL, NULL);

                    s_in_fn_bound_sig = saved_fn_sig;

                    if (tp->fn_arg_count < 4) {

                        tp->fn_arg_types[tp->fn_arg_count] = ty;

                        tp->fn_arg_sids[tp->fn_arg_count] = sid;

                        tp->fn_arg_count++;

                    }

                    if (!match(p, RS_TOK_COMMA)) break;

                }

                expect(p, RS_TOK_RPAREN);

                tp->has_fn_sig = true;

                tp->fn_ret_type = RS_TY_VOID;

                tp->fn_ret_sid = -1;

                if (match(p, RS_TOK_ARROW)) {

                    bool saved_fn_sig = s_in_fn_bound_sig;

                    s_in_fn_bound_sig = true;

                    tp->fn_ret_type = parse_type_full(p, &tp->fn_ret_sid,

                                                      NULL, NULL, NULL);

                    s_in_fn_bound_sig = saved_fn_sig;

                }

            }

            if (!is_fn && cur(p)->kind == RS_TOK_LT)

                parse_trait_bound_args(p, tp);

            after_q = false;

            after_cc = false;

            continue;

        }

        after_cc = false;

        after_q = false;

        if (k == RS_TOK_LT) adepth++;

        else if (k == RS_TOK_GT && adepth > 0) adepth--;

        else if (k == RS_TOK_SHR && adepth > 0) {

            if (adepth >= 2) adepth -= 2;

            else {

                p->lex.cur.kind = RS_TOK_GT;

                p->lex.cur.text_len = 1;

                adepth = 0;

                break;

            }

        } else if (k == RS_TOK_LPAREN) pdepth++;

        else if (k == RS_TOK_RPAREN && pdepth > 0) pdepth--;

        else if (k == RS_TOK_LBRACKET) bdepth++;

        else if (k == RS_TOK_RBRACKET && bdepth > 0) bdepth--;

        advance(p);

    }

}



static size_t parse_type_param_list(RsParser *p, RsTypeParam out[8]) {

    size_t count = 0;

    if (!match(p, RS_TOK_LT)) return 0;

    /* Pre-scan parameter names so bounds of an early parameter can

     * reference later ones (`K: Trait<Value=Option<V>>, V: Clone`):

     * symbolic sids in bound types need the full name table up front. */

    size_t prescan_count = 0;

    {

        RsLexer lx = p->lex;

        int depth = 1;

        bool seg_start = true;

        bool seg_const = false;

        while (depth > 0 && lx.cur.kind != RS_TOK_EOF) {

            if (depth == 1 && seg_start) {

                if (lx.cur.kind == RS_TOK_LABEL) {

                    seg_start = false;

                } else if (lx.cur.kind == RS_TOK_CONST) {

                    seg_const = true;

                } else if (lx.cur.kind == RS_TOK_ID && prescan_count < 8) {

                    out[prescan_count].name = lx.cur.text;

                    out[prescan_count].len = lx.cur.text_len;

                    out[prescan_count].is_const = seg_const;

                    prescan_count++;

                    seg_start = false;

                    seg_const = false;

                } else {

                    seg_start = false;

                }

            }

            RsTokKind k = lx.cur.kind;

            rs_lex_next(&lx);

            if (k == RS_TOK_LT) depth++;

            else if (k == RS_TOK_GT) depth--;

            else if (k == RS_TOK_SHR) { depth -= 2; if (depth < 0) depth = 0; }

            else if (k == RS_TOK_COMMA && depth == 1) {

                seg_start = true;

                seg_const = false;

            }

        }

    }

    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&

           cur(p)->kind != RS_TOK_GE && cur(p)->kind != RS_TOK_SHREQ &&

           cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_HASH) {

            int pen = 1;

            (void)parse_attrs(p, &pen);

            if (cur(p)->kind == RS_TOK_COMMA) { advance(p); continue; }

            if (cur(p)->kind == RS_TOK_GT || cur(p)->kind == RS_TOK_SHR) break;

        }

        if (match(p, RS_TOK_LABEL)) {

            if (match(p, RS_TOK_COLON)) {

                skip_generic_param_rest(p);

            }

            if (!match(p, RS_TOK_COMMA)) break;

            continue;

        }

        if (count >= 8) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many generic type parameters (max 8)");

        }

        memset(&out[count], 0, sizeof(out[count]));

        const RsTypeParam *saved_ptps = s_active_tps;

        size_t saved_ptpc = s_active_tp_count;

        bool saved_psubst = s_active_subst;

        if (prescan_count > 0) {

            s_active_tps = out;

            s_active_tp_count = prescan_count;

            s_active_subst = false;

        } else if (count > 0) {

            s_active_tps = out;

            s_active_tp_count = count;

            s_active_subst = false;

        }

        if (match(p, RS_TOK_CONST)) {

            RsTok np = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            (void)parse_type(p, NULL);

            out[count].name = np.text;

            out[count].len = np.text_len;

            out[count].is_const = true;

        } else {

            RsTok tp = expect(p, RS_TOK_ID);

            out[count].name = tp.text;

            out[count].len = tp.text_len;

            if (match(p, RS_TOK_COLON)) {

                parse_generic_param_bounds(p, &out[count]);

            }

            if (match(p, RS_TOK_EQ)) {

                int dsid = -1;

                out[count].default_type = parse_type(p, &dsid);

                out[count].default_sid = dsid;

                out[count].has_default = true;

            }

        }

        s_active_tps = saved_ptps;

        s_active_tp_count = saved_ptpc;

        s_active_subst = saved_psubst;

        count++;

        if (!match(p, RS_TOK_COMMA)) break;

    }

    if (cur(p)->kind == RS_TOK_SHR) {

        p->lex.cur.kind = RS_TOK_GT;

        p->lex.cur.text_len = 1;

    } else {

        expect(p, RS_TOK_GT);

    }

    return count;

}



static bool is_const_param_name(const RsTypeParam *tps, size_t tp_count,

                                const char *name, size_t len) {

    for (size_t i = 0; i < tp_count; i++) {

        if (tps[i].is_const && tps[i].len == len && memcmp(tps[i].name, name, len) == 0)

            return true;

    }

    return false;

}



static bool is_type_param_name(const RsTypeParam *tps, size_t tp_count,

                               const char *name, size_t len) {

    for (size_t i = 0; i < tp_count; i++) {

        if (!tps[i].is_const && tps[i].len == len && memcmp(tps[i].name, name, len) == 0)

            return true;

    }

    return false;

}



static bool attrs_have_kind(const RsAttr *attrs, RsAttrKind kind) {

    for (; attrs; attrs = attrs->next)

        if (attrs->kind == kind) return true;

    return false;

}



static void repr_of_attrs(const RsAttr *attrs, unsigned *flags,

                          unsigned *align, RsTypeKind *int_type) {

    *flags = 0;

    *align = 0;

    if (int_type) *int_type = RS_TY_INFER;

    for (; attrs; attrs = attrs->next) {

        if (attrs->kind != RS_ATTR_REPR) continue;

        *flags |= attrs->repr_flags;

        if (int_type && attrs->repr_int_type != RS_TY_INFER)
            *int_type = attrs->repr_int_type;

        if (attrs->repr_align > *align) *align = attrs->repr_align;

    }

}



/* Conservative zero-sized-type test used for #[repr(transparent)]

 * validation before lowering. */

static bool rs_type_is_zst(const RsModule *mod, RsTypeKind ty, int sid,

                           RsTypeKind ety, int esid, size_t alen,

                           int depth) {

    if (depth > 32) return false;

    switch (ty) {

    case RS_TY_VOID:

        return true;

    case RS_TY_ARRAY:

        if (alen == 0) return true;

        return rs_type_is_zst(mod, ety, esid, RS_TY_INFER, -1, 0, depth + 1);

    case RS_TY_TUPLE:

        if (sid < 0 || (size_t)sid >= mod->tuple_count) return false;

        for (size_t i = 0; i < mod->tuples[sid].count; i++) {

            const RsTupleDef *td = &mod->tuples[sid];

            if (!rs_type_is_zst(mod, td->types[i], td->struct_ids[i],

                                td->elem_types[i], td->elem_struct_ids[i],

                                td->array_lens[i], depth + 1))

                return false;

        }

        return true;

    case RS_TY_STRUCT:

        if (sid < 0 || (size_t)sid >= mod->struct_count) return false;

        if (mod->structs[sid].is_union) return false;

        for (size_t i = 0; i < mod->structs[sid].field_count; i++) {

            const RsStructField *f = &mod->structs[sid].fields[i];

            if (!rs_type_is_zst(mod, f->type, f->struct_id, f->elem_type,

                                f->elem_struct_id, f->array_len, depth + 1))

                return false;

        }

        return true;

    default:

        return false;

    }

}



static void validate_repr_transparent(unsigned flags, unsigned align,

                                      size_t non_zst_fields,

                                      size_t variant_count,

                                      RsSpan span);



static void set_struct_repr(RsParser *p, RsStructDef *sd,

                            const RsAttr *attrs, RsSpan span) {

    repr_of_attrs(attrs, &sd->repr_flags, &sd->repr_align, NULL);

    if (!(sd->repr_flags & RS_REPR_TRANSPARENT)) return;

    size_t non_zst = 0;

    for (size_t i = 0; i < sd->field_count; i++) {

        const RsStructField *f = &sd->fields[i];

        if (!rs_type_is_zst(p->mod, f->type, f->struct_id, f->elem_type,

                            f->elem_struct_id, f->array_len, 0))

            non_zst++;

    }

    validate_repr_transparent(sd->repr_flags, sd->repr_align, non_zst,

                              (size_t)-1, span);

}



static void validate_repr_transparent(unsigned flags, unsigned align,

                                      size_t non_zst_fields,

                                      size_t variant_count,

                                      RsSpan span) {

    if (!(flags & RS_REPR_TRANSPARENT)) return;

    if ((flags & (RS_REPR_C | RS_REPR_INT | RS_REPR_PACKED)) || align) {

        cf_micro_diag_error_at(span.line, span.col,

                               "transparent is mutually exclusive with other repr hints");

        return;

    }

    if (variant_count != (size_t)-1 && variant_count != 1) {

        cf_micro_diag_error_at(span.line, span.col,

                               "transparent enum must have exactly one variant");

        return;

    }

    if (non_zst_fields > 1)

        cf_micro_diag_error_at(span.line, span.col,

                               "transparent aggregate must have at most one non-zero-sized field");

}



static int store_or_replace_struct(RsModule *mod, RsStructDef sd) {

    int existing = rs_find_struct(mod, sd.name, sd.name_len);

    if (existing >= 0 && (mod->structs[existing].placeholder ||

                          mod->structs[existing].is_prelude)) {

        mod->structs[existing] = sd;

        mod->structs[existing].placeholder = false;

        for (size_t i = 0; i < mod->struct_count; i++) {

            if (!mod->structs[i].is_instance || !mod->structs[i].from_placeholder ||

                mod->structs[i].template_sid != existing)

                continue;

            RsTypeKind a[8];

            int as[8];

            size_t ac[8] = {0};

            size_t an = mod->structs[i].template_arg_count;

            for (size_t k = 0; k < an && k < 8; k++) {

                a[k] = mod->structs[i].template_args[k];

                as[k] = mod->structs[i].template_arg_sids[k];

                ac[k] = mod->structs[i].template_const_args[k];

            }

            RsSpan sp = mod->structs[i].span;

            (void)instantiate_generic_struct(mod, existing, a, as, ac, an, sp);

        }

        return existing;

    }

    int idx = (int)mod->struct_count;

    push_struct(mod, sd);

    return idx;

}



static int store_or_replace_enum(RsModule *mod, RsEnumDef ed) {

    int existing = rs_find_enum(mod, ed.name, ed.name_len);

    if (existing >= 0 && (mod->enums[existing].placeholder ||

                          mod->enums[existing].is_prelude)) {

        mod->enums[existing] = ed;

        mod->enums[existing].placeholder = false;

        for (size_t i = 0; i < mod->enum_count; i++) {

            if (!mod->enums[i].is_instance || !mod->enums[i].from_placeholder ||

                mod->enums[i].template_eid != existing)

                continue;

            RsTypeKind a[8];

            int as[8];

            size_t an = mod->enums[i].template_arg_count;

            for (size_t k = 0; k < an && k < 8; k++) {

                a[k] = mod->enums[i].template_args[k];

                as[k] = mod->enums[i].template_arg_sids[k];

            }

            RsSpan sp = mod->enums[i].span;

            (void)instantiate_generic_enum(mod, existing, a, as, an, sp);

        }

        return existing;

    }

    int idx = (int)mod->enum_count;

    push_enum(mod, ed);

    return idx;

}



static void skip_where_clause(RsParser *p) {

    if (!(cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

          memcmp(cur(p)->text, "where", 5) == 0))

        return;

    advance(p);

    int ang = 0, par = 0, brk = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (ang == 0 && par == 0 && brk == 0 &&

            (k == RS_TOK_LBRACE || k == RS_TOK_SEMI))

            break;

        if (k == RS_TOK_LT) ang++;

        else if (k == RS_TOK_GT && ang > 0) ang--;

        else if (k == RS_TOK_SHR && ang > 0) ang = ang >= 2 ? ang - 2 : 0;

        else if (k == RS_TOK_LPAREN) par++;

        else if (k == RS_TOK_RPAREN && par > 0) par--;

        else if (k == RS_TOK_LBRACKET) brk++;

        else if (k == RS_TOK_RBRACKET && brk > 0) brk--;

        advance(p);

    }

}



static void skip_where_predicate(RsParser *p) {

    int ang = 0, par = 0, brk = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (ang == 0 && par == 0 && brk == 0 &&

            (k == RS_TOK_COMMA || k == RS_TOK_LBRACE || k == RS_TOK_SEMI ||

             k == RS_TOK_EQ))

            break;

        if (k == RS_TOK_LT) ang++;

        else if (k == RS_TOK_GT && ang > 0) ang--;

        else if (k == RS_TOK_SHR && ang > 0) ang = ang >= 2 ? ang - 2 : 0;

        else if (k == RS_TOK_LPAREN) par++;

        else if (k == RS_TOK_RPAREN && par > 0) par--;

        else if (k == RS_TOK_LBRACKET) brk++;

        else if (k == RS_TOK_RBRACKET && brk > 0) brk--;

        advance(p);

    }

}



static void parse_where_clause_bounds(RsParser *p, RsTypeParam *tps,

                                      size_t tp_count) {

    if (!(cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

          memcmp(cur(p)->text, "where", 5) == 0))

        return;

    advance(p);

    const RsTypeParam *saved_tps = s_active_tps;

    size_t saved_tpc = s_active_tp_count;

    bool saved_subst = s_active_subst;

    s_active_tps = tps;

    s_active_tp_count = tp_count;

    s_active_subst = false;

    while (cur(p)->kind != RS_TOK_EOF &&

           cur(p)->kind != RS_TOK_LBRACE &&

           cur(p)->kind != RS_TOK_EQ &&

           cur(p)->kind != RS_TOK_SEMI) {

        if (cur(p)->kind == RS_TOK_COMMA) { advance(p); continue; }

        int idx = -1;

        if (cur(p)->kind == RS_TOK_ID) {

            for (size_t i = 0; i < tp_count && i < 8; i++) {

                if (tps[i].len == cur(p)->text_len &&

                    memcmp(tps[i].name, cur(p)->text, cur(p)->text_len) == 0) {

                    idx = (int)i;

                    break;

                }

            }

        }

        if (idx >= 0) {

            advance(p);

            if (match(p, RS_TOK_COLON))

                parse_generic_param_bounds(p, &tps[idx]);

            else

                skip_where_predicate(p);

        } else {

            skip_where_predicate(p);

        }

        (void)match(p, RS_TOK_COMMA);

    }

    s_active_tps = saved_tps;

    s_active_tp_count = saved_tpc;

    s_active_subst = saved_subst;

}



static bool layout_style_resolve_type(RsParser *p, const char *name, size_t len,

                                      RsSpan span, RsTypeKind *out_ty, int *out_sid) {

    MgPath path;

    memset(&path, 0, sizeof(path));

    path.segs[0] = name;

    path.lens[0] = len;

    path.count = 1;

    const char *tn = NULL;

    size_t tl = 0;

    RsTypeKind ty = RS_TY_INFER;

    int sid = -1;

    if (resolve_type_prefix(p, &path, span, &tn, &tl, &ty, &sid)) {

        *out_ty = ty;

        *out_sid = sid;

        return true;

    }

    memset(&path, 0, sizeof(path));

    path.segs[0] = "iocraft";

    path.lens[0] = 7;

    path.segs[1] = name;

    path.lens[1] = len;

    path.count = 2;

    if (resolve_type_prefix(p, &path, span, &tn, &tl, &ty, &sid)) {

        *out_ty = ty;

        *out_sid = sid;

        return true;

    }

    return false;

}



static void layout_style_add_fields(RsParser *p, RsStructField *fields,

                                    size_t *count, RsSpan span) {

    static const struct { const char *name; const char *type; bool option; bool f32; } defs[] = {

        { "display", "Display", false, false },

        { "width", "Size", false, false },

        { "height", "Size", false, false },

        { "min_width", "Size", false, false },

        { "min_height", "Size", false, false },

        { "max_width", "Size", false, false },

        { "max_height", "Size", false, false },

        { "gap", "Gap", false, false },

        { "column_gap", "Gap", false, false },

        { "row_gap", "Gap", false, false },

        { "padding", "Padding", false, false },

        { "padding_top", "Padding", false, false },

        { "padding_right", "Padding", false, false },

        { "padding_bottom", "Padding", false, false },

        { "padding_left", "Padding", false, false },

        { "position", "Position", false, false },

        { "inset", "Inset", false, false },

        { "top", "Inset", false, false },

        { "right", "Inset", false, false },

        { "bottom", "Inset", false, false },

        { "left", "Inset", false, false },

        { "margin", "Margin", false, false },

        { "margin_top", "Margin", false, false },

        { "margin_right", "Margin", false, false },

        { "margin_bottom", "Margin", false, false },

        { "margin_left", "Margin", false, false },

        { "flex_direction", "FlexDirection", false, false },

        { "flex_wrap", "FlexWrap", false, false },

        { "flex_basis", "FlexBasis", false, false },

        { "flex_grow", "f32", false, true },

        { "flex_shrink", "f32", true, true },

        { "align_items", "AlignItems", true, false },

        { "align_content", "AlignContent", true, false },

        { "justify_content", "JustifyContent", true, false },

        { "overflow", "Overflow", true, false },

        { "overflow_x", "Overflow", true, false },

        { "overflow_y", "Overflow", true, false },

    };

    RS_SHIM(RS_SHIM_PARSER_LAYOUT_STYLE_PROPS, span);

    int option_eid = rs_find_enum(p->mod, "Option", 6);

    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {

        const char *name = defs[i].name;

        size_t nlen = strlen(name);

        bool exists = false;

        for (size_t k = 0; k < *count; k++) {

            if (fields[k].name_len == nlen &&

                memcmp(fields[k].name, name, nlen) == 0) {

                exists = true;

                break;

            }

        }

        if (exists || *count >= 64) continue;

        RsTypeKind ty = RS_TY_UNKNOWN;

        int sid = -1;

        if (defs[i].f32) {

            ty = RS_TY_F32;

            sid = -1;

        } else if (!layout_style_resolve_type(p, defs[i].type,

                                              strlen(defs[i].type), span,

                                              &ty, &sid)) {

            ty = RS_TY_UNKNOWN;

            sid = -1;

        }

        if (defs[i].option) {

            if (option_eid >= 0 && ty != RS_TY_UNKNOWN) {

                int inst = instantiate_generic_enum(p->mod, option_eid, &ty,

                                                    &sid, 1, span);

                if (inst >= 0) {

                    ty = RS_TY_ENUM;

                    sid = inst;

                }

            } else {

                ty = RS_TY_UNKNOWN;

                sid = -1;

            }

        }

        char *fname = (char *)rs_alloc(&p->mod->arena, nlen + 1);

        memcpy(fname, name, nlen + 1);

        fields[*count] = (RsStructField){

            .name = fname,

            .name_len = nlen,

            .type = ty,

            .struct_id = sid,

            .elem_type = RS_TY_INFER,

            .elem_struct_id = -1,

            .span = span

        };

        (*count)++;

    }

}



static void parse_struct(RsParser *p, RsAttr *attrs) {

    RsTok stok = *cur(p);

    bool is_union_decl = false;

    if (stok.kind == RS_TOK_STRUCT) {

        advance(p);

    } else if (stok.kind == RS_TOK_ID && stok.text_len == 5 &&

               memcmp(stok.text, "union", 5) == 0) {

        is_union_decl = true;

        advance(p);

    } else {

        (void)expect(p, RS_TOK_STRUCT);

    }

    RsTok name = expect(p, RS_TOK_ID);

    RsTypeParam tps[8];

    size_t tp_count = parse_type_param_list(p, tps);

    skip_where_clause(p);

    size_t struct_name_len = 0;

    const char *struct_name = mg_mangle_decl(p->mod, s_parse_module_id,

                                              name.text, name.text_len,

                                              &struct_name_len);

    const char *saved_self_name = s_impl_self_name;

    size_t saved_self_len = s_impl_self_len;

    s_impl_self_name = struct_name;

    s_impl_self_len = struct_name_len;



    RsStructField tmp[64];

    size_t count = 0;

    const RsTypeParam *saved_tps = s_active_tps;

    size_t saved_tp_count = s_active_tp_count;

    s_active_tps = tp_count > 0 ? tps : NULL;

    s_active_tp_count = tp_count;

    if (match(p, RS_TOK_SEMI)) {

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tp_count;

        s_impl_self_name = saved_self_name;

        s_impl_self_len = saved_self_len;

        RsStructDef sd;

        memset(&sd, 0, sizeof(sd));

        sd.name = struct_name;

        sd.name_len = struct_name_len;

        memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));

        sd.type_param_count = tp_count;

        sd.field_count = 0;

        sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);

        sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);

        sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);

        sd.derive_copy = attrs_have_kind(attrs, RS_ATTR_DERIVE_COPY);

        sd.derive_debug = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEBUG);

        sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);

        sd.span = stok.span;

        sd.is_public = s_parse_item_is_public;

        set_struct_repr(p, &sd, attrs, stok.span);

    (void)store_or_replace_struct(p->mod, sd);

        return;

    }

    if (match(p, RS_TOK_LPAREN)) {

        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

            int tfield_enabled = 1;

            (void)parse_attrs(p, &tfield_enabled);

            if (!tfield_enabled) {

                int td = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    RsTokKind tk = cur(p)->kind;

                    if (td == 0 && (tk == RS_TOK_COMMA || tk == RS_TOK_RPAREN))

                        break;

                    if (tk == RS_TOK_LPAREN || tk == RS_TOK_LBRACKET ||

                        tk == RS_TOK_LBRACE) td++;

                    else if ((tk == RS_TOK_RPAREN || tk == RS_TOK_RBRACKET ||

                              tk == RS_TOK_RBRACE) && td > 0)

                        td--;

                    advance(p);

                }

                if (!match(p, RS_TOK_COMMA)) break;

                continue;

            }

            if (count >= 64) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "too many struct fields (max 64)");

            }

            if (match(p, RS_TOK_PUB)) {

                if (match(p, RS_TOK_LPAREN)) {

                    (void)expect(p, RS_TOK_ID);

                    while (cur(p)->kind != RS_TOK_RPAREN &&

                           cur(p)->kind != RS_TOK_EOF)

                        advance(p);

                    expect(p, RS_TOK_RPAREN);

                }

            }

            int fsid = -1, fesid = -1;

            RsTypeKind fety = RS_TY_INFER;

            size_t falen = 0, fainner = 0;

            RsTypeKind fty = parse_type_full_ex(p, &fsid, &fety, &fesid,

                                                &falen, &fainner);

            char *fname = (char *)rs_alloc(&p->mod->arena, 16);

            snprintf(fname, 16, "_%zu", count);

            tmp[count++] = (RsStructField){

                .name = fname,

                .name_len = strlen(fname),

                .type = fty,

                .struct_id = fsid,

                .elem_type = fety,

                .elem_struct_id = fesid,

                .array_len = falen,

                .array_inner_len = fainner,

            };

            if (!match(p, RS_TOK_COMMA)) break;

        }

        expect(p, RS_TOK_RPAREN);

        skip_where_clause(p);

        expect(p, RS_TOK_SEMI);

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tp_count;

        s_impl_self_name = saved_self_name;

        s_impl_self_len = saved_self_len;

        RsStructDef sd;

        memset(&sd, 0, sizeof(sd));

        sd.name = struct_name;

        sd.name_len = struct_name_len;

        sd.type_param_count = tp_count;

        if (tp_count > 0) memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));

        sd.field_count = count;

        sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);

        sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);

        sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);

        sd.derive_copy = attrs_have_kind(attrs, RS_ATTR_DERIVE_COPY);

        sd.derive_debug = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEBUG);

        sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);

        sd.span = stok.span;

        if (count > 0) {

            sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));

            memcpy(sd.fields, tmp, count * sizeof(RsStructField));

        }

        sd.is_public = s_parse_item_is_public;

        set_struct_repr(p, &sd, attrs, stok.span);

    (void)store_or_replace_struct(p->mod, sd);

        return;

    }

    expect(p, RS_TOK_LBRACE);

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        int var_enabled = 1;

        (void)parse_attrs(p, &var_enabled);

        if (!var_enabled) {

            int sdepth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTokKind sk = cur(p)->kind;

                if (sdepth == 0 && (sk == RS_TOK_COMMA || sk == RS_TOK_RBRACE))

                    break;

                if (sk == RS_TOK_LPAREN || sk == RS_TOK_LBRACKET ||

                    sk == RS_TOK_LBRACE || sk == RS_TOK_LT) sdepth++;

                else if (sk == RS_TOK_RPAREN || sk == RS_TOK_RBRACKET ||

                         sk == RS_TOK_RBRACE) { if (sdepth > 0) sdepth--; }

                else if (sk == RS_TOK_GT && sdepth > 0) sdepth--;

                else if (sk == RS_TOK_SHR && sdepth > 0)

                    sdepth = sdepth >= 2 ? sdepth - 2 : 0;

                advance(p);

            }

            (void)match(p, RS_TOK_COMMA);

            continue;

        }

        if (count >= 64) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many struct fields (max 64)");

        }

        if (match(p, RS_TOK_PUB)) {

            if (match(p, RS_TOK_LPAREN)) {

                (void)expect(p, RS_TOK_ID);

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_RPAREN);

            }

        }

        RsTok fname = expect(p, RS_TOK_ID);

        expect(p, RS_TOK_COLON);

        int fsid = -1;

        RsTypeKind fety = RS_TY_INFER;

        int fesid = -1;

        size_t falen = 0, fainner = 0;

        const char *ftp = NULL;

        size_t ftp_len = 0;

        const char *fetp = NULL;

        size_t fetp_len = 0;

        const char *falp = NULL;

        size_t falp_len = 0;

        RsTypeKind fty = RS_TY_INFER;

        if (cur(p)->kind == RS_TOK_AMP && tp_count > 0) {

            RsLexer save = p->lex;

            advance(p);

            (void)match(p, RS_TOK_LABEL);

            bool is_mut_sl = match(p, RS_TOK_MUT);

            if (cur(p)->kind == RS_TOK_LBRACKET) {

                advance(p);

                if (cur(p)->kind == RS_TOK_ID &&

                    is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

                    fetp = cur(p)->text;

                    fetp_len = cur(p)->text_len;

                    advance(p);

                    expect(p, RS_TOK_RBRACKET);

                    fty = RS_TY_SLICE;

                    fsid = rs_intern_slice(p->mod, RS_TY_INFER, -1, is_mut_sl);

                } else {

                    p->lex = save;

                    fty = parse_type_full_ex(p, &fsid, &fety, &fesid, &falen, &fainner);

                }

            } else {

                p->lex = save;

                fty = parse_type_full_ex(p, &fsid, &fety, &fesid, &falen, &fainner);

            }

        } else if (cur(p)->kind == RS_TOK_STAR && tp_count > 0) {

            RsLexer save = p->lex;

            advance(p);

            bool is_mut_pt = match(p, RS_TOK_MUT);

            if (!is_mut_pt && !match(p, RS_TOK_CONST)) {

                p->lex = save;

                fty = parse_type_full_ex(p, &fsid, &fety, &fesid, &falen, &fainner);

            } else if (cur(p)->kind == RS_TOK_ID &&

                       is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

                fetp = cur(p)->text;

                fetp_len = cur(p)->text_len;

                advance(p);

                fty = RS_TY_PTR;

                fsid = rs_intern_ptr(p->mod, RS_TY_INFER, -1, is_mut_pt);

            } else {

                p->lex = save;

                fty = parse_type_full_ex(p, &fsid, &fety, &fesid, &falen, &fainner);

            }

        } else if (cur(p)->kind == RS_TOK_LBRACKET && tp_count > 0) {

            advance(p);

            fty = RS_TY_ARRAY;

            if (cur(p)->kind == RS_TOK_ID &&

                is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

                fetp = cur(p)->text;

                fetp_len = cur(p)->text_len;

                advance(p);

            } else {

                fety = parse_type(p, &fesid);

            }

            expect(p, RS_TOK_SEMI);

            if (cur(p)->kind == RS_TOK_ID &&

                is_const_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

                falp = cur(p)->text;

                falp_len = cur(p)->text_len;

                advance(p);

            } else if (!parse_array_len_value(p, &falen)) {

                RsTok len_tok = expect(p, RS_TOK_INT);

                falen = (size_t)len_tok.int_val;

            }

            expect(p, RS_TOK_RBRACKET);

        } else if (cur(p)->kind == RS_TOK_ID &&

                   is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len) &&

                   (p->lex.cur.kind != RS_TOK_ID ? 0 :

                    (rs_lex_peek_is_coloncolon(p) == 0))) {

            ftp = cur(p)->text;

            ftp_len = cur(p)->text_len;

            advance(p);

        } else {

            fty = parse_type_full_ex(p, &fsid, &fety, &fesid, &falen, &fainner);

        }

        tmp[count++] = (RsStructField){

            .name = fname.text,

            .name_len = fname.text_len,

            .type = fty,

            .struct_id = fsid,

            .elem_type = fety,

            .elem_struct_id = fesid,

            .array_len = falen,

            .array_inner_len = fainner,

            .array_len_param = falp,

            .array_len_param_len = falp_len,

            .elem_type_param = fetp,

            .elem_type_param_len = fetp_len,

            .type_param = ftp,

            .type_param_len = ftp_len,

            .span = fname.span

        };

        if (!match(p, RS_TOK_COMMA)) break;

    }

    expect(p, RS_TOK_RBRACE);

    if (attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS))

        layout_style_add_fields(p, tmp, &count, stok.span);

    s_active_tps = saved_tps;

    s_active_tp_count = saved_tp_count;

    s_impl_self_name = saved_self_name;

    s_impl_self_len = saved_self_len;



    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    sd.name = struct_name;

    sd.name_len = struct_name_len;

    memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));

    sd.type_param_count = tp_count;

    sd.field_count = count;

    sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);

    sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);

    sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);

    sd.is_union = is_union_decl;

    sd.derive_copy = attrs_have_kind(attrs, RS_ATTR_DERIVE_COPY);

        sd.derive_debug = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEBUG);

    sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);

    sd.span = stok.span;

    if (count > 0) {

        sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));

        memcpy(sd.fields, tmp, count * sizeof(RsStructField));

    }

    sd.is_public = s_parse_item_is_public;

    set_struct_repr(p, &sd, attrs, stok.span);

    (void)store_or_replace_struct(p->mod, sd);

}



static void push_const(RsModule *mod, RsConstDef cd) {

    cd.module_id = s_parse_module_id;

    if (!cd.source_path && s_parse_module_id >= 0 &&

        s_parse_module_id < s_mg.module_count) {

        cd.source_path = s_mg.modules[s_parse_module_id].path;

        cd.source = s_mg.modules[s_parse_module_id].source;

    }

    for (size_t i = 0; i < mod->const_count; i++) {

        if (mod->consts[i].name_len == cd.name_len &&

            memcmp(mod->consts[i].name, cd.name, cd.name_len) == 0) {

            mod->consts[i] = cd;

            return;

        }

    }

    if (mod->const_count == mod->const_cap) {

        size_t ncap = mod->const_cap ? mod->const_cap * 2 : 8;

        mod->consts = (RsConstDef *)realloc(mod->consts, ncap * sizeof(RsConstDef));

        mod->const_cap = ncap;

    }

    mod->consts[mod->const_count++] = cd;

}



static void push_enum(RsModule *mod, RsEnumDef ed) {

    if (mod->enum_count == mod->enum_cap) {

        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 4;

        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));

        mod->enum_cap = ncap;

    }

    mod->enums[mod->enum_count++] = ed;

}



static int push_enum_variant_struct(RsParser *p, const RsTypeParam *tps,

                                    size_t tp_count, const char *ename,

                                    size_t elen, const char *vname,

                                    size_t vlen, const RsStructField *fields,

                                    size_t count, RsSpan span) {

    char buf[256];

    int n = snprintf(buf, sizeof(buf), "%.*s__var_%.*s",

                     (int)elen, ename, (int)vlen, vname);

    if (n < 0) n = 0;

    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;

    size_t mlen = 0;

    const char *mangled = mg_mangle_decl(p->mod, s_parse_module_id, buf,

                                         (size_t)n, &mlen);

    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    sd.name = mangled;

    sd.name_len = mlen;

    if (tp_count > 0) memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));

    sd.type_param_count = tp_count;

    sd.field_count = count;

    sd.span = span;

    if (count > 0) {

        sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));

        memcpy(sd.fields, fields, count * sizeof(RsStructField));

    }

    int sid = (int)p->mod->struct_count;

    push_struct(p->mod, sd);

    return sid;

}



static RsTypeKind parse_variant_field_type(RsParser *p, const RsTypeParam *tps,

                                           size_t tp_count, int *out_sid,

                                           RsTypeKind *out_elem_type,

                                           int *out_elem_sid, size_t *out_arr_len,

                                           const char **out_type_param,

                                           size_t *out_type_param_len,

                                           const char **out_elem_type_param,

                                           size_t *out_elem_type_param_len) {

    if (out_sid) *out_sid = -1;

    if (out_elem_type) *out_elem_type = RS_TY_INFER;

    if (out_elem_sid) *out_elem_sid = -1;

    if (out_arr_len) *out_arr_len = 0;

    if (out_type_param) *out_type_param = NULL;

    if (out_type_param_len) *out_type_param_len = 0;

    if (out_elem_type_param) *out_elem_type_param = NULL;

    if (out_elem_type_param_len) *out_elem_type_param_len = 0;

    if (cur(p)->kind == RS_TOK_ID &&

        is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

        const char *pname450 = cur(p)->text;

        size_t plen450 = cur(p)->text_len;

        int pidx450 = -1;

        for (size_t tpi = 0; tpi < tp_count; tpi++)

            if (tps[tpi].len == plen450 &&
                memcmp(tps[tpi].name, pname450, plen450) == 0)
                pidx450 = (int)tpi;

        if (out_type_param) *out_type_param = cur(p)->text;

        if (out_type_param_len) *out_type_param_len = cur(p)->text_len;

        advance(p);

        const char *aname450 = NULL;

        size_t alen450 = 0;

        while (match(p, RS_TOK_COLONCOLON)) {

            if (cur(p)->kind == RS_TOK_ID) {

                if (!aname450) {
                    aname450 = cur(p)->text;
                    alen450 = cur(p)->text_len;
                }

                advance(p);
            }

            if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (adepth >= 2) adepth -= 2;

                        else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; }

                    }

                    advance(p);

                }

            }

        }

        if (aname450 && pidx450 >= 0) {

            /* `K::Value` payload: keep an assoc placeholder sid instead of
             * the bare parameter so substitution resolves the associated
             * type for the concrete K. */
            if (out_sid)
                *out_sid = register_assoc_placeholder((size_t)pidx450,
                                                      aname450, alen450);
            if (out_type_param) *out_type_param = NULL;
            if (out_type_param_len) *out_type_param_len = 0;
        }

        return RS_TY_INFER;

    }

    if (cur(p)->kind == RS_TOK_AMP && tp_count > 0) {

        RsLexer save = p->lex;

        advance(p);

        (void)match(p, RS_TOK_LABEL);

        bool is_mut = match(p, RS_TOK_MUT);

        if (cur(p)->kind == RS_TOK_ID &&

            is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {

            if (out_elem_type_param) *out_elem_type_param = cur(p)->text;

            if (out_elem_type_param_len) *out_elem_type_param_len = cur(p)->text_len;

            advance(p);

            if (out_sid) *out_sid = rs_intern_ptr(p->mod, RS_TY_INFER, -1, is_mut);

            return RS_TY_PTR;

        }

        p->lex = save;

    }

    return parse_type_full(p, out_sid, out_elem_type, out_elem_sid, out_arr_len);

}



static void parse_enum(RsParser *p, RsAttr *attrs) {

    RsTok etok = expect(p, RS_TOK_ENUM);

    RsTok name = expect(p, RS_TOK_ID);

    RsTypeParam tps[8];

    size_t tp_count = parse_type_param_list(p, tps);

    skip_where_clause(p);

    expect(p, RS_TOK_LBRACE);



    RsEnumVariant tmp[64];

    size_t count = 0;

    const RsTypeParam *saved_tps = s_active_tps;

    size_t saved_tp_count = s_active_tp_count;

    s_active_tps = tp_count > 0 ? tps : NULL;

    s_active_tp_count = tp_count;

    bool has_any_payload = false;

    int default_variant_seen = 0;

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        int var_enabled = 1;

        RsAttr *vattrs = parse_attrs(p, &var_enabled);

        if (!var_enabled) {

            int vdepth = 0;

            while (cur(p)->kind != RS_TOK_EOF) {

                RsTokKind vk = cur(p)->kind;

                if (vdepth == 0 && (vk == RS_TOK_COMMA || vk == RS_TOK_RBRACE))

                    break;

                if (vk == RS_TOK_LPAREN || vk == RS_TOK_LBRACKET ||

                    vk == RS_TOK_LBRACE || vk == RS_TOK_LT) vdepth++;

                else if (vk == RS_TOK_RPAREN || vk == RS_TOK_RBRACKET ||

                         vk == RS_TOK_RBRACE) { if (vdepth > 0) vdepth--; }

                else if (vk == RS_TOK_GT && vdepth > 0) vdepth--;

                else if (vk == RS_TOK_SHR && vdepth > 0)

                    vdepth = vdepth >= 2 ? vdepth - 2 : 0;

                advance(p);

            }

            (void)match(p, RS_TOK_COMMA);

            continue;

        }

        if (count >= 64) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many enum variants (max 64)");

        }

        if (attrs_have_kind(vattrs, RS_ATTR_DEFAULT)) default_variant_seen = (int)count;

        RsTok vname = expect(p, RS_TOK_ID);

        bool has_payload = false;

        bool is_struct_variant = false;

        RsStructField vfields[64];

        size_t vfield_count = 0;

        RsTypeKind pty = RS_TY_INFER;

        int psid = -1;

        const char *ptp = NULL;

        size_t ptp_len = 0;

        size_t pelen = 0;

        RsTypeKind pety = RS_TY_INFER;

        int pesid = -1;

        if (match(p, RS_TOK_LPAREN)) {

            has_payload = true;

            has_any_payload = true;

            while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

                if (vfield_count >= 64) {

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "too many enum variant fields (max 64)");

                }

                int fsid = -1, fesid = -1;

                size_t falen = 0;

                RsTypeKind fety = RS_TY_INFER;

                const char *ftp = NULL, *fetp = NULL;

                size_t ftp_len = 0, fetp_len = 0;

                RsTypeKind fty = parse_variant_field_type(

                    p, tps, tp_count, &fsid, &fety, &fesid, &falen,

                    &ftp, &ftp_len, &fetp, &fetp_len);

                char *fname = (char *)rs_alloc(&p->mod->arena, 24);

                snprintf(fname, 24, "_%zu", vfield_count);

                vfields[vfield_count++] = (RsStructField){

                    .name = fname,

                    .name_len = strlen(fname),

                    .type = fty,

                    .struct_id = fsid,

                    .elem_type = fety,

                    .elem_struct_id = fesid,

                    .array_len = falen,

                    .elem_type_param = fetp,

                    .elem_type_param_len = fetp_len,

                    .type_param = ftp,

                    .type_param_len = ftp_len,

                    .span = vname.span

                };

                if (!match(p, RS_TOK_COMMA)) break;

            }

            expect(p, RS_TOK_RPAREN);

        } else if (match(p, RS_TOK_LBRACE)) {

            has_payload = true;

            has_any_payload = true;

            is_struct_variant = true;

            while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

                int f_enabled = 1;

                (void)parse_attrs(p, &f_enabled);

                if (!f_enabled) {

                    int fvdepth = 0;

                    while (cur(p)->kind != RS_TOK_EOF) {

                        RsTokKind fk = cur(p)->kind;

                        if (fvdepth == 0 && (fk == RS_TOK_COMMA || fk == RS_TOK_RBRACE))

                            break;

                        if (fk == RS_TOK_LPAREN || fk == RS_TOK_LBRACKET ||

                            fk == RS_TOK_LBRACE || fk == RS_TOK_LT) fvdepth++;

                        else if (fk == RS_TOK_RPAREN || fk == RS_TOK_RBRACKET ||

                                 fk == RS_TOK_RBRACE) { if (fvdepth > 0) fvdepth--; }

                        else if (fk == RS_TOK_GT && fvdepth > 0) fvdepth--;

                        else if (fk == RS_TOK_SHR && fvdepth > 0)

                            fvdepth = fvdepth >= 2 ? fvdepth - 2 : 0;

                        advance(p);

                    }

                    (void)match(p, RS_TOK_COMMA);

                    continue;

                }

                if (match(p, RS_TOK_PUB)) {

                    if (match(p, RS_TOK_LPAREN)) {

                        (void)expect(p, RS_TOK_ID);

                        while (cur(p)->kind != RS_TOK_RPAREN &&

                               cur(p)->kind != RS_TOK_EOF)

                            advance(p);

                        expect(p, RS_TOK_RPAREN);

                    }

                }

                if (vfield_count >= 64) {

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "too many enum variant fields (max 64)");

                }

                RsTok fname = expect(p, RS_TOK_ID);

                expect(p, RS_TOK_COLON);

                int fsid = -1, fesid = -1;

                size_t falen = 0;

                RsTypeKind fety = RS_TY_INFER;

                const char *ftp = NULL, *fetp = NULL;

                size_t ftp_len = 0, fetp_len = 0;

                RsTypeKind fty = parse_variant_field_type(

                    p, tps, tp_count, &fsid, &fety, &fesid, &falen,

                    &ftp, &ftp_len, &fetp, &fetp_len);

                vfields[vfield_count++] = (RsStructField){

                    .name = fname.text,

                    .name_len = fname.text_len,

                    .type = fty,

                    .struct_id = fsid,

                    .elem_type = fety,

                    .elem_struct_id = fesid,

                    .array_len = falen,

                    .elem_type_param = fetp,

                    .elem_type_param_len = fetp_len,

                    .type_param = ftp,

                    .type_param_len = ftp_len,

                    .span = fname.span

                };

                if (!match(p, RS_TOK_COMMA)) break;

            }

            expect(p, RS_TOK_RBRACE);

        }

        if (has_payload && (is_struct_variant || vfield_count != 1)) {

            if (vfield_count == 0 && is_struct_variant) {

                /* Empty braced struct variant: still has a zero-field payload struct. */

            }

            psid = push_enum_variant_struct(p, tps, tp_count, name.text,

                                            name.text_len, vname.text,

                                            vname.text_len, vfields,

                                            vfield_count, vname.span);

            pty = RS_TY_STRUCT;

        } else if (has_payload && vfield_count == 1) {

            pty = vfields[0].type;

            psid = vfields[0].struct_id;

            ptp = vfields[0].type_param;

            ptp_len = vfields[0].type_param_len;

            pety = vfields[0].elem_type;

            pesid = vfields[0].elem_struct_id;

            pelen = vfields[0].array_len;

            if (!ptp && vfields[0].elem_type_param) {

                /* Single-field &mut T variant: keep the element type param. */

                ptp = vfields[0].elem_type_param;

                ptp_len = vfields[0].elem_type_param_len;

            }

        }

        int64_t discr = 0;

        bool has_discr = false;

        if (match(p, RS_TOK_EQ)) {

            RsExpr *de = parse_expr(p);

            uint64_t dv = 0;

            if (de && eval_const_usize_expr(p->mod, de, &dv, 0)) {

                discr = (int64_t)dv;

                has_discr = true;

            }

        }

        RsStructField *vfp = NULL;

        if (is_struct_variant || vfield_count > 1) {

            if (vfield_count > 0) {

                vfp = (RsStructField *)rs_alloc(&p->mod->arena,

                                                vfield_count * sizeof(RsStructField));

                memcpy(vfp, vfields, vfield_count * sizeof(RsStructField));

            }

        }

        tmp[count++] = (RsEnumVariant){

            .name = vname.text,

            .name_len = vname.text_len,

            .has_payload = has_payload,

            .payload_type = pty,

            .payload_struct_id = psid,

            .payload_elem_type = pety,

            .payload_elem_struct_id = pesid,

            .payload_array_len = pelen,

            .payload_type_param = ptp,

            .payload_type_param_len = ptp_len,

            .is_struct_variant = is_struct_variant,

            .fields = vfp,

            .field_count = (is_struct_variant || vfield_count > 1) ? vfield_count : 0,

            .discr = discr,

            .has_discr = has_discr,

            .span = vname.span

        };

        if (!match(p, RS_TOK_COMMA)) break;

    }

    expect(p, RS_TOK_RBRACE);

    s_active_tps = saved_tps;

    s_active_tp_count = saved_tp_count;



    RsEnumDef ed;

    memset(&ed, 0, sizeof(ed));

    ed.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,

                             &ed.name_len);

    memcpy(ed.type_params, tps, tp_count * sizeof(RsTypeParam));

    ed.type_param_count = tp_count;

    ed.variant_count = count;

    ed.has_any_payload = has_any_payload;

    {

        int64_t next = 0;

        for (size_t i = 0; i < count; i++) {

            if (tmp[i].has_discr) next = tmp[i].discr;

            tmp[i].discr = next;

            next++;

        }

    }

    ed.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);

    ed.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);

    ed.derive_copy = attrs_have_kind(attrs, RS_ATTR_DERIVE_COPY);

    ed.derive_debug = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEBUG);

    ed.default_variant = default_variant_seen;

    ed.span = etok.span;

    ed.is_public = s_parse_item_is_public;

    if (count > 0) {

        ed.variants = (RsEnumVariant *)rs_alloc(&p->mod->arena, count * sizeof(RsEnumVariant));

        memcpy(ed.variants, tmp, count * sizeof(RsEnumVariant));

    }

    repr_of_attrs(attrs, &ed.repr_flags, &ed.repr_align, &ed.repr_int_type);

    if (ed.repr_flags & RS_REPR_TRANSPARENT) {

        size_t non_zst = 0;

        if (count == 1) {

            const RsEnumVariant *v = &ed.variants[0];

            if (v->field_count == 0 && v->has_payload &&

                !rs_type_is_zst(p->mod, v->payload_type, v->payload_struct_id,

                                v->payload_elem_type, v->payload_elem_struct_id,

                                v->payload_array_len, 0))

                non_zst++;

            for (size_t fi = 0; fi < v->field_count; fi++) {

                const RsStructField *vf = &v->fields[fi];

                if (!rs_type_is_zst(p->mod, vf->type, vf->struct_id,

                                    vf->elem_type, vf->elem_struct_id,

                                    vf->array_len, 0))

                    non_zst++;

            }

        }

        validate_repr_transparent(ed.repr_flags, ed.repr_align, non_zst,

                                  count, etok.span);

    }

    (void)store_or_replace_enum(p->mod, ed);

}

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,

                                 const char *prefix, size_t prefix_len);



static void push_trait(RsModule *mod, RsTraitDef td) {

    if (mod->trait_count == mod->trait_cap) {

        size_t ncap = mod->trait_cap ? mod->trait_cap * 2 : 4;

        mod->traits = (RsTraitDef *)realloc(mod->traits, ncap * sizeof(RsTraitDef));

        mod->trait_cap = ncap;

    }

    mod->traits[mod->trait_count++] = td;

}



static void push_trait_impl(RsModule *mod, RsTraitImpl ti) {

    if (mod->trait_impl_count == mod->trait_impl_cap) {

        size_t ncap = mod->trait_impl_cap ? mod->trait_impl_cap * 2 : 8;

        mod->trait_impls = (RsTraitImpl *)realloc(mod->trait_impls, ncap * sizeof(RsTraitImpl));

        mod->trait_impl_cap = ncap;

    }

    mod->trait_impls[mod->trait_impl_count++] = ti;

}



static void parse_qualified_name(RsParser *p, MgPath *path);

static bool trait_names_match(const char *left, size_t left_len,

                              const char *right, size_t right_len);



static void parse_trait(RsParser *p) {

    RsTok ttok = expect(p, RS_TOK_TRAIT);

    RsTok name = expect(p, RS_TOK_ID);

    bool saved_in_trait = s_in_trait_body;

    s_in_trait_body = true;

    RsTypeParam trait_tps[8];

    size_t trait_tp_count = parse_type_param_list(p, trait_tps);

    const RsTypeParam *saved_trait_tps = s_active_tps;

    size_t saved_trait_tp_count = s_active_tp_count;

    if (trait_tp_count > 0) {

        s_active_tps = trait_tps;

        s_active_tp_count = trait_tp_count;

    }

    const char *super_names[8];

    size_t super_lens[8];

    size_t super_count = 0;

    if (match(p, RS_TOK_COLON)) {

        while (cur(p)->kind != RS_TOK_LBRACE && cur(p)->kind != RS_TOK_EOF) {

            if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

                memcmp(cur(p)->text, "where", 5) == 0)

                break;

            if (match(p, RS_TOK_PLUS) || match(p, RS_TOK_QUESTION) ||

                match(p, RS_TOK_LABEL) || match(p, RS_TOK_MUT))

                continue;

            if (cur(p)->kind != RS_TOK_ID) {

                advance(p);

                continue;

            }

            MgPath spath;

            parse_qualified_name(p, &spath);

            if (cur(p)->kind == RS_TOK_LT) {

                int sdepth = 1;

                advance(p);

                while (sdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) sdepth++;

                    else if (cur(p)->kind == RS_TOK_GT) sdepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (sdepth >= 2) sdepth -= 2;

                        else {

                            p->lex.cur.kind = RS_TOK_GT;

                            p->lex.cur.text_len = 1;

                            sdepth = 0;

                            break;

                        }

                    }

                    advance(p);

                }

            }

            if (cur(p)->kind == RS_TOK_LPAREN) {

                int pdepth = 1;

                advance(p);

                while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                    else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                    advance(p);

                }

                if (match(p, RS_TOK_ARROW)) {

                    while (cur(p)->kind != RS_TOK_PLUS &&

                           cur(p)->kind != RS_TOK_LBRACE &&

                           cur(p)->kind != RS_TOK_EOF)

                        advance(p);

                }

                continue;

            }

            const char *sn = spath.segs[spath.count - 1];

            size_t sl = spath.lens[spath.count - 1];

            RsMgResolved sr;

            char serr[192];

            serr[0] = '\0';

            int src2 = mg_lookup_path(s_parse_module_id, spath.segs, spath.lens,

                                      spath.count, &sr, serr, sizeof(serr));

            if (src2 > 0 && sr.kind == RS_MG_ITEM_TRAIT) {

                sn = sr.mangled;

                sl = sr.mlen;

            }

            bool dup_super = false;

            for (size_t si = 0; si < super_count; si++) {

                if (super_lens[si] == sl && memcmp(super_names[si], sn, sl) == 0) {

                    dup_super = true;

                    break;

                }

            }

            if (!dup_super && super_count < 8) {

                super_names[super_count] = sn;

                super_lens[super_count] = sl;

                super_count++;

            }

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

            memcmp(cur(p)->text, "where", 5) == 0) {

            while (cur(p)->kind != RS_TOK_LBRACE && cur(p)->kind != RS_TOK_EOF)

                advance(p);

        }

    } else if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

               memcmp(cur(p)->text, "where", 5) == 0) {

        while (cur(p)->kind != RS_TOK_LBRACE && cur(p)->kind != RS_TOK_EOF)

            advance(p);

    }

    expect(p, RS_TOK_LBRACE);



    RsTraitMethodSig tmp[256];

    size_t count = 0;

    RsParser default_starts[256];

    const char *default_names[256];

    size_t default_lens[256];

    size_t default_count = 0;

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        int attr_enabled = 1;

        (void)parse_attrs(p, &attr_enabled);

        if (!attr_enabled) {

            skip_disabled_top_item(p);

            continue;

        }

        if (match(p, RS_TOK_SEMI)) continue;

        if (match(p, RS_TOK_PUB)) {

            if (match(p, RS_TOK_LPAREN)) {

                (void)expect(p, RS_TOK_ID);

                while (cur(p)->kind != RS_TOK_RPAREN &&

                       cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_RPAREN);

            }

        }

        if (cur(p)->kind == RS_TOK_ID &&

            ((cur(p)->text_len == 6 && memcmp(cur(p)->text, "unsafe", 6) == 0) ||

             (cur(p)->text_len == 5 && memcmp(cur(p)->text, "async", 5) == 0))) {

            advance(p);

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

            memcmp(cur(p)->text, "type", 4) == 0) {

            advance(p);

            (void)expect(p, RS_TOK_ID);

            if (cur(p)->kind == RS_TOK_LT) {

                int adepth = 1;

                advance(p);

                while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) adepth++;

                    else if (cur(p)->kind == RS_TOK_GT) adepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) { if (adepth >= 2) adepth -= 2; else { p->lex.cur.kind = RS_TOK_GT; p->lex.cur.text_len = 1; adepth = 0; break; } }

                    advance(p);

                }

            }

            while (cur(p)->kind != RS_TOK_SEMI &&

                   cur(p)->kind != RS_TOK_EOF)

                advance(p);

            expect(p, RS_TOK_SEMI);

            continue;

        }

        if (cur(p)->kind == RS_TOK_CONST) {

            advance(p);

            (void)expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            (void)parse_type(p, NULL);

            expect(p, RS_TOK_SEMI);

            continue;

        }

        if (count >= 256) {

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "too many trait methods (max 256)");

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&
            memcmp(cur(p)->text, "extern", 6) == 0) {

            advance(p);

            if (cur(p)->kind == RS_TOK_STR) advance(p);

        }

        RsParser method_start = *p;

        RsTok fn_tok = expect(p, RS_TOK_FN);

        RsTok mname = expect(p, RS_TOK_ID);

        RsTypeParam mtps[8];

        size_t mtp_count = parse_type_param_list(p, mtps);

        const RsTypeParam *saved_tps = s_active_tps;

        size_t saved_tp_count = s_active_tp_count;

        RsTypeParam combined_tps[8];

        size_t combined_count = 0;

        for (size_t ci = 0; ci < mtp_count && combined_count < 8; ci++)

            combined_tps[combined_count++] = mtps[ci];

        for (size_t ci = 0; ci < trait_tp_count && combined_count < 8; ci++)

            combined_tps[combined_count++] = trait_tps[ci];

        if (combined_count > 0) {

            s_active_tps = combined_tps;

            s_active_tp_count = combined_count;

        }

        expect(p, RS_TOK_LPAREN);

        size_t pcount = 0;

        if (cur(p)->kind != RS_TOK_RPAREN) {

            for (;;) {

                int param_enabled = 1;

                (void)parse_attrs(p, &param_enabled);

                if (!param_enabled) {

                    int pd = 0, ad = 0;

                    while (cur(p)->kind != RS_TOK_EOF) {

                        RsTokKind pk = cur(p)->kind;

                        if (pd == 0 && ad == 0 &&

                            (pk == RS_TOK_COMMA || pk == RS_TOK_RPAREN))

                            break;

                        if (pk == RS_TOK_LPAREN) pd++;

                        else if (pk == RS_TOK_RPAREN && pd > 0) pd--;

                        else if (pk == RS_TOK_LT) ad++;

                        else if (pk == RS_TOK_GT && ad > 0) ad--;

                        else if (pk == RS_TOK_SHR && ad > 0)

                            ad = ad >= 2 ? ad - 2 : 0;

                        advance(p);

                    }

                    if (match(p, RS_TOK_COMMA)) {

                        if (cur(p)->kind == RS_TOK_RPAREN) break;

                        continue;

                    }

                    break;

                }

                (void)match(p, RS_TOK_AMP);

                (void)match(p, RS_TOK_LABEL);

                (void)match(p, RS_TOK_MUT);

                if (cur(p)->kind == RS_TOK_ID &&

                    !(cur(p)->text_len == 4 && memcmp(cur(p)->text, "self", 4) == 0)) {

                    RsLexer npx = p->lex;

                    rs_lex_next(&npx);

                    if (npx.cur.kind == RS_TOK_LT ||

                        npx.cur.kind == RS_TOK_COLONCOLON ||

                        npx.cur.kind == RS_TOK_LBRACKET ||

                        npx.cur.kind == RS_TOK_LPAREN ||

                        npx.cur.kind == RS_TOK_COMMA ||

                        npx.cur.kind == RS_TOK_RPAREN) {

                        /* Unnamed parameter: a bare type. */

                        (void)parse_type(p, NULL);

                        pcount++;

                        if (!match(p, RS_TOK_COMMA)) break;

                        if (cur(p)->kind == RS_TOK_RPAREN) break;

                        continue;

                    }

                }

                RsTok pname = expect(p, RS_TOK_ID);

                if (pcount == 0 && pname.text_len == 4 &&

                    memcmp(pname.text, "self", 4) == 0) {

                    if (match(p, RS_TOK_COLON))

                        (void)parse_type(p, NULL);

                } else {

                    expect(p, RS_TOK_COLON);

                    (void)parse_type(p, NULL);

                }

                pcount++;

                if (!match(p, RS_TOK_COMMA)) break;

                if (cur(p)->kind == RS_TOK_RPAREN) break;

            }

        }

        expect(p, RS_TOK_RPAREN);

        RsTypeKind rty = RS_TY_VOID;

        int rsid = -1;

        if (match(p, RS_TOK_ARROW)) rty = parse_type(p, &rsid);

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 5 && memcmp(cur(p)->text, "where", 5) == 0) {

            while (cur(p)->kind != RS_TOK_LBRACE &&

                   cur(p)->kind != RS_TOK_SEMI &&

                   cur(p)->kind != RS_TOK_EOF)

                advance(p);

        }

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tp_count;

        bool has_default_body = false;

        if (cur(p)->kind == RS_TOK_LBRACE) {

            has_default_body = true;

            int depth = 1;

            advance(p);

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LBRACE) depth++;

                else if (cur(p)->kind == RS_TOK_RBRACE) depth--;

                advance(p);

            }

        } else {

            expect(p, RS_TOK_SEMI);

        }

        if (has_default_body && default_count < 256) {

            default_starts[default_count] = method_start;

            default_names[default_count] = mname.text;

            default_lens[default_count] = mname.text_len;

            default_count++;

        }

        tmp[count++] = (RsTraitMethodSig){

            .name = mname.text,

            .name_len = mname.text_len,

            .param_count = pcount,

            .ret_type = rty,

            .ret_struct_id = rsid,

            .has_default_body = has_default_body,

            .span = fn_tok.span

        };

    }

    expect(p, RS_TOK_RBRACE);

    s_in_trait_body = saved_in_trait;

    s_active_tps = saved_trait_tps;

    s_active_tp_count = saved_trait_tp_count;



    RsTraitDef td;

    memset(&td, 0, sizeof(td));

    td.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,

                             &td.name_len);

    td.method_count = count;

    td.span = ttok.span;

    td.is_public = s_parse_item_is_public;

    td.supertrait_count = super_count;

    for (size_t si = 0; si < super_count; si++) {

        td.supertraits[si] = super_names[si];

        td.supertrait_lens[si] = super_lens[si];

    }

    if (count > 0) {

        td.methods = (RsTraitMethodSig *)rs_alloc(&p->mod->arena, count * sizeof(RsTraitMethodSig));

        memcpy(td.methods, tmp, count * sizeof(RsTraitMethodSig));

    }

    for (size_t di = 0; di < default_count; di++) {

        if (s_trait_default_count <

            sizeof(s_trait_defaults) / sizeof(s_trait_defaults[0])) {

            RsTraitDefaultTpl *tpl2 = &s_trait_defaults[s_trait_default_count++];

            memset(tpl2, 0, sizeof(*tpl2));

            tpl2->trait_name = td.name;

            tpl2->trait_len = td.name_len;

            tpl2->method_name = default_names[di];

            tpl2->method_len = default_lens[di];

            tpl2->start = default_starts[di];

            tpl2->module_id = s_parse_module_id;

            tpl2->tp_count = trait_tp_count;

            for (size_t ti9 = 0; ti9 < trait_tp_count && ti9 < 8; ti9++)

                tpl2->tps[ti9] = trait_tps[ti9];

        }

    }

    push_trait(p->mod, td);

}



static void parse_qualified_name(RsParser *p, MgPath *path) {

    memset(path, 0, sizeof(*path));

    while (cur(p)->kind == RS_TOK_COLONCOLON) advance(p);

    RsTok first = expect(p, RS_TOK_ID);

    path->segs[0] = first.text;

    path->lens[0] = first.text_len;

    path->count = 1;

    while (cur(p)->kind == RS_TOK_COLONCOLON) {

        advance(p);

        if (cur(p)->kind != RS_TOK_ID)

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "expected identifier after '::'");

        if (path->count >= RS_MG_MAX_PATH)

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "path is too long (max %d segments)",

                                   RS_MG_MAX_PATH);

        path->segs[path->count] = cur(p)->text;

        path->lens[path->count] = cur(p)->text_len;

        path->count++;

        advance(p);

    }

}



static bool is_builtin_trait_name(const char *name, size_t len) {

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



static bool builtin_trait_allows_generic_impl(const char *name, size_t len) {

    return mg_text_eq(name, len, "Default") ||

           mg_text_eq(name, len, "Deref") ||

           mg_text_eq(name, len, "DerefMut") ||

           mg_text_eq(name, len, "Index") ||

           mg_text_eq(name, len, "IndexMut") ||

           mg_text_eq(name, len, "Future");

}



static void instantiate_trait_default_methods(RsModule *mod,

                                               const char *trait_name,

                                               size_t trait_len,

                                               const char *inst_name,

                                               size_t inst_len,

                                               size_t fn_before) {

    if (!trait_name || !inst_name || trait_len == 0 || inst_len == 0) return;

    for (size_t ti = 0; ti < s_trait_default_count; ti++) {

        RsTraitDefaultTpl *tpl = &s_trait_defaults[ti];

        if (!trait_names_match(tpl->trait_name, tpl->trait_len,

                               trait_name, trait_len))

            continue;

        if (inst_len + 2 + tpl->method_len >= 1000) continue;

        char prefix[1024];

        size_t prefix_len = inst_len;

        memcpy(prefix, inst_name, inst_len);

        char fname[1200];

        memcpy(fname, inst_name, inst_len);

        fname[inst_len] = '_';

        fname[inst_len + 1] = '_';

        memcpy(fname + inst_len + 2, tpl->method_name, tpl->method_len);

        size_t fname_len = inst_len + 2 + tpl->method_len;

        if (rs_find_trait_default_fn(inst_name, inst_len, trait_name,

                                     trait_len, tpl->method_name,

                                     tpl->method_len, NULL))

            continue;

        bool exists = false;

        bool overridden = false;

        for (size_t fi = 0; fi < mod->fn_count; fi++) {

            if (mod->fns[fi].name_len == fname_len &&

                memcmp(mod->fns[fi].name, fname, fname_len) == 0) {

                exists = true;

                if (fi >= fn_before) overridden = true;

                break;

            }

        }

        /* The impl provides its own body for this method: the default must

         * not be instantiated. A pre-existing (inherent) method with the

         * same name is a real collision handled by qualifying the default. */

        if (overridden) continue;

        if (exists) {

            size_t tbase_len = 0;

            const char *tbase = text_last_segment(trait_name, trait_len,

                                                  &tbase_len);

            if (inst_len + 2 + tbase_len + 2 + tpl->method_len >= 1000)

                continue;

            memcpy(prefix, inst_name, inst_len);

            prefix[inst_len] = '_';

            prefix[inst_len + 1] = '_';

            memcpy(prefix + inst_len + 2, tbase, tbase_len);

            prefix_len = inst_len + 2 + tbase_len;

            size_t qlen = prefix_len + 2 + tpl->method_len;

            memcpy(fname, prefix, prefix_len);

            fname[prefix_len] = '_';

            fname[prefix_len + 1] = '_';

            memcpy(fname + prefix_len + 2, tpl->method_name, tpl->method_len);

            bool qexists = false;

            for (size_t fi = 0; fi < mod->fn_count; fi++) {

                if (mod->fns[fi].name_len == qlen &&

                    memcmp(mod->fns[fi].name, fname, qlen) == 0) {

                    qexists = true;

                    break;

                }

            }

            if (qexists) continue;

        }

        const char *saved_self = s_impl_self_name;

        size_t saved_self_len = s_impl_self_len;

        const char *saved_trait = s_impl_trait_name;

        size_t saved_trait_len = s_impl_trait_len;

        int saved_module = s_parse_module_id;

        bool saved_in_trait = s_in_trait_body;

        const RsTypeParam *saved_tps = s_active_tps;

        size_t saved_tpc = s_active_tp_count;

        size_t saved_locals = s_parse_local_count;

        RsParseLocal saved_entries[128];

        memcpy(saved_entries, s_parse_locals, sizeof(saved_entries));

        s_impl_self_name = inst_name;

        s_impl_self_len = inst_len;

        s_impl_trait_name = trait_name;

        s_impl_trait_len = trait_len;

        s_in_trait_body = false;

        s_parse_module_id = tpl->module_id;

        s_active_tps = tpl->tp_count ? tpl->tps : NULL;

        s_active_tp_count = tpl->tp_count;

        s_parse_local_count = 0;

        RsParser ip = tpl->start;

        ip.mod = mod;

        const char *saved_np = s_fn_name_prefix;

        size_t saved_npl = s_fn_name_prefix_len;

        if (prefix_len != inst_len)

            s_fn_name_prefix = prefix, s_fn_name_prefix_len = prefix_len;

        parse_fn_with_prefix(&ip, NULL, false, inst_name, inst_len);

        s_fn_name_prefix = saved_np;

        s_fn_name_prefix_len = saved_npl;

        record_trait_default_fn(inst_name, inst_len, trait_name, trait_len,

                                tpl->method_name, tpl->method_len,

                                prefix, prefix_len);

        memcpy(s_parse_locals, saved_entries, sizeof(saved_entries));

        s_parse_local_count = saved_locals;

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tpc;

        s_in_trait_body = saved_in_trait;

        s_parse_module_id = saved_module;

        s_impl_trait_name = saved_trait;

        s_impl_trait_len = saved_trait_len;

        s_impl_self_name = saved_self;

        s_impl_self_len = saved_self_len;

    }

}



int rs_instantiate_blanket_trait_default(RsModule *mod,

                                         const char *type_name,

                                         size_t type_len,

                                         const char *method_name,

                                         size_t method_len) {

    if (!mod || !type_name || !method_name || type_len == 0 ||

        method_len == 0)

        return 0;

    int instantiated = 0;

    for (size_t bi = 0; bi < s_blanket_impl_count; bi++) {

        const RsBlanketImplTpl *b = &s_blanket_impls[bi];

        int bound_impl = -1;

        for (size_t ti = 0; ti < mod->trait_impl_count; ti++) {

            const RsTraitImpl *impl = &mod->trait_impls[ti];

            if (impl->is_template) continue;

            if (impl->type_len != type_len ||

                memcmp(impl->type_name, type_name, type_len) != 0)

                continue;

            if (trait_names_match(b->bound_name, b->bound_len,

                                  impl->trait_name, impl->trait_len)) {

                bound_impl = (int)ti;

                break;

            }

        }

        if (bound_impl < 0) {

            /* Auto traits always hold; primitive types satisfy the usual

             * builtin traits without an explicit impl block. */

            const char *bn = b->bound_name;

            size_t bl = b->bound_len;

            bool auto_bound =

                (bl == 4 && memcmp(bn, "Send", 4) == 0) ||

                (bl == 4 && memcmp(bn, "Sync", 4) == 0) ||

                (bl == 5 && memcmp(bn, "Sized", 5) == 0) ||

                (bl == 5 && memcmp(bn, "Unpin", 5) == 0) ||

                (bl == 4 && memcmp(bn, "Copy", 4) == 0) ||

                (bl == 5 && memcmp(bn, "Clone", 5) == 0);

            bool prim_type = rs_parse_type_name(type_name, type_len) != RS_TY_INFER;

            if (!auto_bound && !prim_type) continue;

            if (!auto_bound && prim_type) {

                static const char *const prim_traits[] = {

                    "Copy", "Clone", "PartialEq", "Eq", "PartialOrd", "Ord",

                    "Hash", "Debug", "Display", "Default", "Send", "Sync",

                    "Unpin", "Sized"

                };

                bool ok = false;

                for (size_t pi = 0; pi < sizeof(prim_traits) / sizeof(prim_traits[0]); pi++)

                    if (strlen(prim_traits[pi]) == bl &&

                        memcmp(bn, prim_traits[pi], bl) == 0) { ok = true; break; }

                if (!ok) continue;

            }

        }

        bool has_default = false;

        for (size_t ti = 0; ti < mod->trait_count; ti++) {

            const RsTraitDef *td = &mod->traits[ti];

            if (!trait_names_match(b->trait_name, b->trait_len,

                                   td->name, td->name_len))

                continue;

            for (size_t mi = 0; mi < td->method_count; mi++) {

                const RsTraitMethodSig *ms = &td->methods[mi];

                if (ms->has_default_body && ms->name_len == method_len &&

                    memcmp(ms->name, method_name, method_len) == 0) {

                    has_default = true;

                    break;

                }

            }

            if (has_default) break;

        }

        if (!has_default) continue;

        instantiate_trait_default_methods(mod, b->trait_name, b->trait_len,

                                          type_name, type_len, 0);

        instantiated = 1;

    }

    return instantiated;

}



static void parse_impl(RsParser *p) {

    RsTok itok = expect(p, RS_TOK_IMPL);

    RsTypeParam impl_tps[8];

    size_t impl_tp_count = parse_type_param_list(p, impl_tps);

    (void)impl_tp_count;

    MgPath first_path;

    parse_qualified_name(p, &first_path);

    RsTypeKind trait_hdr_types[4];

    int trait_hdr_sids[4] = {-1, -1, -1, -1};

    size_t trait_hdr_count = 0;

    if (cur(p)->kind == RS_TOK_LT) {

        RsParser saved = *p;

        int adepth = 1;

        advance(p);

        while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

            if (cur(p)->kind == RS_TOK_LT) adepth++;

            else if (cur(p)->kind == RS_TOK_GT) adepth--;

            else if (cur(p)->kind == RS_TOK_SHR) {

                if (adepth >= 2) adepth -= 2;

                else {

                    p->lex.cur.kind = RS_TOK_GT;

                    p->lex.cur.text_len = 1;

                    adepth = 0;

                    break;

                }

            }

            advance(p);

        }

        if (cur(p)->kind == RS_TOK_FOR) {

            RsParser hp = saved;

            const RsTypeParam *saved_htps = s_active_tps;

            size_t saved_htpc = s_active_tp_count;

            bool saved_hsubst = s_active_subst;

            if (impl_tp_count > 0) {

                s_active_tps = impl_tps;

                s_active_tp_count = impl_tp_count;

                s_active_subst = false;

            }

            trait_hdr_count = parse_trait_header_args(&hp, trait_hdr_types,

                                                      trait_hdr_sids);

            s_active_tps = saved_htps;

            s_active_tp_count = saved_htpc;

            s_active_subst = saved_hsubst;

        }

        if (cur(p)->kind != RS_TOK_FOR) {

            if (impl_tp_count > 0) {

                /* Store inherent generic impl (e.g. impl<T> Pair<T> { ... }) for on-demand instantiation. */

                RsTypeKind targs[8];

                int tsids[8];

                size_t tconsts[8] = {0};

                const RsTypeParam *saved_btps = s_active_tps;

                size_t saved_btpc = s_active_tp_count;

                bool saved_bsubst = s_active_subst;

                RsParser qp = saved;

                s_active_tps = impl_tps;

                s_active_tp_count = impl_tp_count;

                s_active_subst = false;

                size_t tac = parse_type_arg_list(&qp, targs, tsids, tconsts);

                s_active_tps = saved_btps;

                s_active_tp_count = saved_btpc;

                s_active_subst = saved_bsubst;

                parse_where_clause_bounds(p, impl_tps, impl_tp_count);

                if (cur(p)->kind == RS_TOK_LBRACE &&

                    s_generic_impl_count < sizeof(s_generic_impls) / sizeof(s_generic_impls[0])) {

                    RsMgResolved target;

                    char err[192];

                    err[0] = '\0';

                    int trc = mg_lookup_path(s_parse_module_id, first_path.segs,

                                             first_path.lens, first_path.count,

                                             &target, err, sizeof(err));

                    if (trc > 0 && target.kind == RS_MG_ITEM_STRUCT) {

                        int gsid = rs_find_struct(p->mod, target.mangled, target.mlen);

                        if (gsid >= 0 &&

                            p->mod->structs[gsid].type_param_count == tac &&

                            tac > 0) {

                            size_t map[8] = {0};

                            bool map_ok = true;

                            for (size_t k = 0; k < tac && k < 8; k++) {

                                int pi = -1;

                                if (targs[k] == RS_TY_INFER ||

                                    (targs[k] == RS_TY_USIZE &&

                                     rs_type_param_sid_index(tsids[k]) >= 0))

                                    pi = rs_type_param_sid_index(tsids[k]);

                                if (pi >= 0 && (size_t)pi < impl_tp_count)

                                    map[k] = (size_t)pi;

                                else

                                    map[k] = 0;

                            }

                            if (map_ok) {

                                RsGenericImplTpl *tpl = &s_generic_impls[s_generic_impl_count++];

                                memset(tpl, 0, sizeof(*tpl));

                                tpl->struct_id = gsid;

                                tpl->trait_name = NULL;

                                tpl->trait_len = 0;

                                memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));

                                tpl->tp_count = impl_tp_count;

                                tpl->target_arg_count = tac;

                                tpl->has_target_arg_types = true;

                                for (size_t k = 0; k < tac && k < 8; k++) {

                                    tpl->target_arg_to_tp[k] = map[k];

                                    tpl->target_arg_types[k] = targs[k];

                                    tpl->target_arg_sids[k] = tsids[k];

                                }

                                tpl->body_start = *p;

                                tpl->module_id = s_parse_module_id;

                                tpl->active = false;

                                instantiate_generic_impls_for_existing(p->mod, gsid);

                            }

                        }

                    }

                }

                skip_parser_item_tail(p);

                return;

            }

            /* Inherent concrete generic impl like `impl Box<i32> { ... }`: restore <...>. */

            *p = saved;

        }

    }

    MgPath target_path;

    bool is_trait_impl = false;

    bool external_trait_impl = false;

    const char *trait_name = NULL;

    size_t trait_len = 0;

    if (match(p, RS_TOK_FOR)) {

        if (cur(p)->kind == RS_TOK_LPAREN) {
            /* Tuple/unit trait impl: store the template for on-demand
             * instantiation by concrete receiver tuple type. */
            const char *ttrait = NULL;
            size_t ttrait_len = 0;
            {
                RsMgResolved tr9;
                char terr9[192];
                terr9[0] = '\0';
                int trc9 = mg_lookup_path(s_parse_module_id, first_path.segs,
                                          first_path.lens, first_path.count,
                                          &tr9, terr9, sizeof(terr9));
                if (trc9 > 0 && tr9.kind == RS_MG_ITEM_TRAIT) {
                    ttrait = tr9.mangled;
                    ttrait_len = tr9.mlen;
                } else if (is_builtin_trait_name(first_path.segs[first_path.count - 1],
                                                 first_path.lens[first_path.count - 1])) {
                    ttrait = first_path.segs[first_path.count - 1];
                    ttrait_len = first_path.lens[first_path.count - 1];
                }
            }
            if (!ttrait) {
                skip_parser_item_tail(p);
                return;
            }
            const RsTypeParam *saved_atps = s_active_tps;
            size_t saved_atpc = s_active_tp_count;
            bool saved_asubst = s_active_subst;
            if (impl_tp_count > 0) {
                s_active_tps = impl_tps;
                s_active_tp_count = impl_tp_count;
                s_active_subst = false;
            }
            advance(p); /* '(' */
            RsTypeKind ttys9[8];
            int tsids9[8];
            size_t tcount9 = 0;
            if (cur(p)->kind != RS_TOK_RPAREN) {
                for (;;) {
                    int tsid9 = -1;
                    RsTypeKind tty9 = parse_type_full(p, &tsid9, NULL, NULL, NULL);
                    if (tcount9 < 8) {
                        ttys9[tcount9] = tty9;
                        tsids9[tcount9] = tsid9;
                    }
                    tcount9++;
                    if (!match(p, RS_TOK_COMMA)) break;
                    if (cur(p)->kind == RS_TOK_RPAREN) break;
                }
            }
            expect(p, RS_TOK_RPAREN);
            s_active_tps = saved_atps;
            s_active_tp_count = saved_atpc;
            s_active_subst = saved_asubst;
            parse_where_clause_bounds(p, impl_tps, impl_tp_count);
            if (cur(p)->kind == RS_TOK_LBRACE && tcount9 <= 8 &&
                s_tuple_impl_count < sizeof(s_tuple_impls) / sizeof(s_tuple_impls[0])) {
                RsGenericImplTpl *tpl = &s_tuple_impls[s_tuple_impl_count++];
                memset(tpl, 0, sizeof(*tpl));
                tpl->is_enum = false;
                tpl->struct_id = -1;
                tpl->trait_name = ttrait;
                tpl->trait_len = ttrait_len;
                memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));
                tpl->tp_count = impl_tp_count;
                tpl->target_arg_count = tcount9;
                tpl->has_target_arg_types = true;
                for (size_t k = 0; k < tcount9 && k < 8; k++) {
                    tpl->target_arg_types[k] = ttys9[k];
                    tpl->target_arg_sids[k] = tsids9[k];
                }
                tpl->body_start = *p;
                tpl->module_id = s_parse_module_id;
                tpl->active = false;
            }
            skip_parser_item_tail(p);
            return;
        }

        if (cur(p)->kind == RS_TOK_LBRACKET ||

            cur(p)->kind == RS_TOK_AMP ||

            cur(p)->kind == RS_TOK_STAR) {

            /* Generic array, reference, or star trait impl. */

            skip_parser_item_tail(p);

            return;

        }

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 3 && memcmp(cur(p)->text, "dyn", 3) == 0) {

            skip_parser_item_tail(p);

            return;

        }

        is_trait_impl = true;

        char raw_trait[256];

        rs_join_path(raw_trait, sizeof(raw_trait), first_path.segs,

                     first_path.lens, first_path.count);

        RsMgResolved trait_res;

        char terr[192];

        terr[0] = '\0';

        int trc = mg_lookup_path(s_parse_module_id, first_path.segs,

                                 first_path.lens, first_path.count, &trait_res,

                                 terr, sizeof(terr));

        if (trc < 0)

            cf_micro_diag_error_at(itok.span.line, itok.span.col, "%s",

                                   terr[0] ? terr : "invalid trait");

        const char *last_trait = first_path.segs[first_path.count - 1];

        size_t last_trait_len = first_path.lens[first_path.count - 1];

        if (trc > 0 && trait_res.kind == RS_MG_ITEM_TRAIT) {

            trait_name = trait_res.mangled;

            trait_len = trait_res.mlen;

        } else if (first_path.count > 1 && is_builtin_trait_name(last_trait, last_trait_len)) {

            trait_name = last_trait;

            trait_len = last_trait_len;

            if (impl_tp_count > 0 &&

                !builtin_trait_allows_generic_impl(trait_name, trait_len)) {

                skip_parser_item_tail(p);

                return;

            }

        } else if (trc > 0 && trait_res.kind == RS_MG_ITEM_BUILTIN) {

            trait_name = last_trait;

            trait_len = last_trait_len;

            external_trait_impl = true;

            if (impl_tp_count > 0) {

                skip_parser_item_tail(p);

                return;

            }

        } else if (first_path.count > 1 &&

                   (mg_text_eq(first_path.segs[0], first_path.lens[0], "core") ||

                    (mg_text_eq(first_path.segs[0], first_path.lens[0], "alloc") &&

                     !(g_cf.cli_flags & CLI_VERILOG)))) {

            skip_parser_item_tail(p);

            return;

        } else if (first_path.count == 1 &&

                   is_builtin_trait_name(first_path.segs[0], first_path.lens[0])) {

            trait_name = first_path.segs[0];

            trait_len = first_path.lens[0];

            if (impl_tp_count > 0 &&

                !builtin_trait_allows_generic_impl(trait_name, trait_len)) {

                skip_parser_item_tail(p);

                return;

            }

        } else if (trc == 0) {

            cf_micro_diag_error_at(itok.span.line, itok.span.col,

                                   "unknown trait '%s'", raw_trait);

        } else {

            cf_micro_diag_error_at(itok.span.line, itok.span.col,

                                   "'%s' is not a trait", raw_trait);

        }

        {

            bool target_parsed = false;

            if (cur(p)->kind == RS_TOK_LT || cur(p)->kind == RS_TOK_FOR ||

                (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                 memcmp(cur(p)->text, "for", 3) == 0)) {

                int tsid2 = -1;

                RsTypeKind tty = parse_type_full(p, &tsid2, NULL, NULL, NULL);

                const char *tn2 = NULL;

                if (tty == RS_TY_STRUCT && tsid2 >= 0 &&

                    (size_t)tsid2 < p->mod->struct_count)

                    tn2 = p->mod->structs[tsid2].name;

                else if (tty == RS_TY_ENUM && tsid2 >= 0 &&

                         (size_t)tsid2 < p->mod->enum_count)

                    tn2 = p->mod->enums[tsid2].name;

                else if (!rs_type_is_unresolved(tty) && tty != RS_TY_VOID)

                    tn2 = rs_type_name(tty);

                memset(&target_path, 0, sizeof(target_path));

                if (tn2) {

                    target_path.segs[0] = tn2;

                    target_path.lens[0] = strlen(tn2);

                    target_path.count = 1;

                    target_parsed = true;

                } else {

                    skip_parser_item_tail(p);

                    return;

                }

            }

            if (!target_parsed) parse_qualified_name(p, &target_path);

        }

        if (impl_tp_count > 0 && cur(p)->kind == RS_TOK_LT) {

            /* Generic user-defined trait impl: impl<T> MyTrait for Pair<T> { ... } */

            RsTypeKind targs[8];

            int tsids[8];

            size_t tconsts[8] = {0};

            const RsTypeParam *saved_btps = s_active_tps;

            size_t saved_btpc = s_active_tp_count;

            bool saved_bsubst = s_active_subst;

            s_active_tps = impl_tps;

            s_active_tp_count = impl_tp_count;

            s_active_subst = false;

            size_t tac = parse_type_arg_list(p, targs, tsids, tconsts);

            s_active_tps = saved_btps;

            s_active_tp_count = saved_btpc;

            s_active_subst = saved_bsubst;

            parse_where_clause_bounds(p, impl_tps, impl_tp_count);

            if (cur(p)->kind == RS_TOK_LBRACE &&

                s_generic_impl_count < sizeof(s_generic_impls) / sizeof(s_generic_impls[0])) {

                RsMgResolved target;

                char err[192];

                err[0] = '\0';

                int gtrc = mg_lookup_path(s_parse_module_id, target_path.segs,

                                          target_path.lens, target_path.count,

                                          &target, err, sizeof(err));

                bool target_is_enum = false;

                int target_id = -1;

                size_t target_tp_count = 0;

                const char *target_tn = NULL;

                size_t target_tnl = 0;

                if (gtrc > 0 && target.kind == RS_MG_ITEM_STRUCT) {

                    target_id = rs_find_struct(p->mod, target.mangled, target.mlen);

                    if (target_id >= 0 &&

                        (size_t)target_id < p->mod->struct_count) {

                        target_tp_count = p->mod->structs[target_id].type_param_count;

                        target_tn = p->mod->structs[target_id].name;

                        target_tnl = p->mod->structs[target_id].name_len;

                    }

                } else if (gtrc > 0 && target.kind == RS_MG_ITEM_ENUM) {

                    target_is_enum = true;

                    target_id = rs_find_enum(p->mod, target.mangled, target.mlen);

                    if (target_id >= 0 &&

                        (size_t)target_id < p->mod->enum_count) {

                        target_tp_count = p->mod->enums[target_id].type_param_count;

                        target_tn = p->mod->enums[target_id].name;

                        target_tnl = p->mod->enums[target_id].name_len;

                    }

                }

                if (target_id < 0 && target_path.count == 1) {

                    /* Builtin/prelude templates (Vec, Box, ...) may not be

                     * module-graph items; find them by name directly. */

                    const char *ls = target_path.segs[0];

                    size_t ll = target_path.lens[0];

                    int psid = rs_find_struct(p->mod, ls, ll);

                    if (psid >= 0 && (size_t)psid < p->mod->struct_count) {

                        target_id = psid;

                        target_tp_count = p->mod->structs[psid].type_param_count;

                        target_tn = p->mod->structs[psid].name;

                        target_tnl = p->mod->structs[psid].name_len;

                    }

                }

                if (target_id < 0 && gtrc == 0 && target_path.count == 1) {

                    const char *ls = target_path.segs[0];

                    size_t ll = target_path.lens[0];

                    int peid = rs_find_enum(p->mod, ls, ll);

                    if (peid >= 0 && (size_t)peid < p->mod->enum_count &&

                        p->mod->enums[peid].type_param_count > 0) {

                        target_is_enum = true;

                        target_id = peid;

                        target_tp_count = p->mod->enums[peid].type_param_count;

                        target_tn = p->mod->enums[peid].name;

                        target_tnl = p->mod->enums[peid].name_len;

                    }

                }

                if (target_id >= 0 && target_tp_count == tac) {

                    size_t map[8] = {0};

                    bool map_ok = true;

                    for (size_t k = 0; k < tac && k < 8; k++) {

                        int pi = -1;

                        if (targs[k] == RS_TY_INFER ||

                            (targs[k] == RS_TY_USIZE &&

                             rs_type_param_sid_index(tsids[k]) >= 0))

                            pi = rs_type_param_sid_index(tsids[k]);

                        if (pi >= 0 && (size_t)pi < impl_tp_count)

                            map[k] = (size_t)pi;

                        else

                            map[k] = 0;

                    }

                    if (map_ok) {

                        if (!target_is_enum && trait_name && trait_len == 4 &&

                            memcmp(trait_name, "Copy", 4) == 0) {

                            p->mod->structs[target_id].derive_copy = true;

                            for (size_t si = 0; si < p->mod->struct_count; si++) {

                                if (p->mod->structs[si].is_instance &&

                                    p->mod->structs[si].template_sid == target_id)

                                    p->mod->structs[si].derive_copy = true;

                            }

                        }

                        RsGenericImplTpl *tpl = &s_generic_impls[s_generic_impl_count++];

                        memset(tpl, 0, sizeof(*tpl));

                        tpl->is_enum = target_is_enum;

                        tpl->struct_id = target_id;

                        tpl->trait_name = trait_name;

                        tpl->trait_len = trait_len;

                        memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));

                        tpl->tp_count = impl_tp_count;

                        tpl->target_arg_count = tac;

                        tpl->has_target_arg_types = true;

                        for (size_t k = 0; k < tac && k < 8; k++) {

                            tpl->target_arg_to_tp[k] = map[k];

                            tpl->target_arg_types[k] = targs[k];

                            tpl->target_arg_sids[k] = tsids[k];

                        }

                        tpl->body_start = *p;

                        tpl->module_id = s_parse_module_id;

                        tpl->active = false;

                        if (trait_name && trait_len > 0 && target_tn) {

                            push_trait_impl(p->mod, (RsTraitImpl){

                                .trait_name = trait_name,

                                .trait_len = trait_len,

                                .type_name = target_tn,

                                .type_len = target_tnl,

                                .is_template = true,

                                .span = itok.span

                            });

                        }

                        if (target_is_enum)

                            instantiate_generic_impls_for_existing_enums(p->mod, target_id);

                        else

                            instantiate_generic_impls_for_existing(p->mod, target_id);

                    }

                }

            }

            skip_parser_item_tail(p);

            return;

        }

    } else {

        target_path = first_path;

    }

    if (is_trait_impl && impl_tp_count > 0)

        parse_where_clause_bounds(p, impl_tps, impl_tp_count);

    if (is_trait_impl && impl_tp_count > 0 && target_path.count == 1) {

        for (size_t i = 0; i < impl_tp_count; i++) {

            if (impl_tps[i].len == target_path.lens[0] &&

                memcmp(impl_tps[i].name, target_path.segs[0], target_path.lens[0]) == 0) {

                if (trait_name && trait_len > 0 &&

                    impl_tps[i].trait_bound && impl_tps[i].trait_bound_len > 0 &&

                    s_blanket_impl_count <

                        sizeof(s_blanket_impls) / sizeof(s_blanket_impls[0])) {

                    s_blanket_impls[s_blanket_impl_count++] = (RsBlanketImplTpl){

                        .trait_name = trait_name,

                        .trait_len = trait_len,

                        .bound_name = impl_tps[i].trait_bound,

                        .bound_len = impl_tps[i].trait_bound_len

                    };

                    if (p->mod->blanket_impl_count == p->mod->blanket_impl_cap) {

                        size_t ncap = p->mod->blanket_impl_cap

                                          ? p->mod->blanket_impl_cap * 2 : 16;

                        p->mod->blanket_impls = realloc(

                            p->mod->blanket_impls,

                            ncap * sizeof(*p->mod->blanket_impls));

                        p->mod->blanket_impl_cap = ncap;

                    }

                    p->mod->blanket_impls[p->mod->blanket_impl_count++] =

                        (struct RsBlanketImplRec){

                            .trait_name = trait_name,

                            .trait_len = trait_len,

                            .bound_name = impl_tps[i].trait_bound,

                            .bound_len = impl_tps[i].trait_bound_len

                        };

                }

                /* Parse the body into generic-impl fns named after the
                 * type parameter (`T__grab`), so method resolution can
                 * specialize them for concrete receivers. */
                {
                    const RsTypeParam *saved_tps2 = s_active_tps;
                    size_t saved_tpc2 = s_active_tp_count;
                    const char *saved_trait2 = s_impl_trait_name;
                    size_t saved_trait_len2 = s_impl_trait_len;
                    s_active_tps = impl_tps;
                    s_active_tp_count = impl_tp_count;
                    s_impl_trait_name = trait_name;
                    s_impl_trait_len = trait_len;
                    size_t fn_before2 = p->mod->fn_count;
                    parse_impl_body(p, target_path.segs[0],
                                    target_path.lens[0]);
                    for (size_t fi2 = fn_before2; fi2 < p->mod->fn_count; fi2++) {
                        p->mod->fns[fi2].generic_impl_body = true;
                        if (impl_tp_count > 0 && impl_tp_count <= 8 &&
                            p->mod->fns[fi2].type_param_count == 0) {
                            memcpy(p->mod->fns[fi2].type_params, impl_tps,
                                   impl_tp_count * sizeof(RsTypeParam));
                            p->mod->fns[fi2].type_param_count = impl_tp_count;
                        }
                    }
                    s_active_tps = saved_tps2;
                    s_active_tp_count = saved_tpc2;
                    s_impl_trait_name = saved_trait2;
                    s_impl_trait_len = saved_trait_len2;
                }

                return;

            }

        }

    }

    char raw_target[256];

    rs_join_path(raw_target, sizeof(raw_target), target_path.segs,

                 target_path.lens, target_path.count);

    RsMgResolved target;

    char err[192];

    err[0] = '\0';

    int trc = mg_lookup_path(s_parse_module_id, target_path.segs,

                             target_path.lens, target_path.count, &target, err,

                             sizeof(err));

    if (trc < 0)

        cf_micro_diag_error_at(itok.span.line, itok.span.col, "%s",

                               err[0] ? err : "invalid impl type");

    const char *tname_ptr = NULL;

    size_t tname_len = 0;

    {

        const char *ls = target_path.segs[target_path.count - 1];

        size_t ll = target_path.lens[target_path.count - 1];

        int sbytes = core_simd_type_bytes(ls, ll);

        if (sbytes > 0) {

            RS_SHIM(RS_SHIM_PARSER_CORE_SIMD_TYPES, itok.span);

            int sid = intern_core_simd_type(p->mod, ls, ll, sbytes);

            tname_ptr = p->mod->structs[sid].name;

            tname_len = p->mod->structs[sid].name_len;

        }

    }

    if (!tname_ptr && target_path.count >= 1) {

        const char *ls = target_path.segs[target_path.count - 1];

        size_t ll = target_path.lens[target_path.count - 1];

        const char *an = atomic_prim_type_name(ls, ll);

        if (an) {

            tname_ptr = an;

            tname_len = strlen(an);

        }

    }

    if (!tname_ptr) {

        bool raw_is_str = target_path.count == 1 &&

            target_path.lens[0] == 3 &&

            memcmp(target_path.segs[0], "str", 3) == 0;

        bool local_builtin_target = is_trait_impl && !external_trait_impl &&

            impl_tp_count == 0 &&

            !(trait_name && is_builtin_trait_name(trait_name, trait_len)) &&

            raw_is_str;

        RsTypeKind prim_target = RS_TY_INFER;

        if (target_path.count == 1)

            prim_target = rs_parse_type_name(target_path.segs[0],

                                             target_path.lens[0]);

        if (local_builtin_target) {

            tname_ptr = "str";

            tname_len = 3;

        } else if (prim_target != RS_TY_INFER) {

            tname_ptr = rs_type_name(prim_target);

            tname_len = strlen(tname_ptr);

        } else if (trc == 0 ||

            (target.kind != RS_MG_ITEM_STRUCT && target.kind != RS_MG_ITEM_ENUM)) {

            int pre_sid = target_path.count == 1

                ? rs_find_struct(p->mod, target_path.segs[0],

                                 target_path.lens[0])

                : -1;

            int pre_eid = (pre_sid < 0 && target_path.count == 1)

                ? rs_find_enum(p->mod, target_path.segs[0],

                               target_path.lens[0])

                : -1;

            if (pre_sid >= 0 && (size_t)pre_sid < p->mod->struct_count) {

                tname_ptr = p->mod->structs[pre_sid].name;

                tname_len = p->mod->structs[pre_sid].name_len;

            } else if (pre_eid >= 0 &&

                       (size_t)pre_eid < p->mod->enum_count) {

                tname_ptr = p->mod->enums[pre_eid].name;

                tname_len = p->mod->enums[pre_eid].name_len;

            } else if (trc > 0 && target.kind == RS_MG_ITEM_TRAIT) {

                /* Inherent impl on a trait type (`impl Trait { .. }`):
                 * register methods under the trait's mangled name. */
                tname_ptr = target.mangled;

                tname_len = target.mlen;

            } else {

                skip_parser_item_tail(p);

                return;

            }

        } else {

            tname_ptr = target.mangled;

            tname_len = target.mlen;

        }

    }

    if (cur(p)->kind == RS_TOK_LT) {

        int target_gsid = rs_find_struct(p->mod, tname_ptr, tname_len);

        RsTypeKind args[8];

        int arg_sids[8];

        size_t const_args[8] = {0};

        size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);

        if (is_trait_impl && !external_trait_impl && impl_tp_count > 0 &&

            target_gsid >= 0 &&

            (size_t)target_gsid < p->mod->struct_count &&

            p->mod->structs[target_gsid].type_param_count == impl_tp_count &&

            s_generic_impl_count < sizeof(s_generic_impls) / sizeof(s_generic_impls[0])) {

            parse_where_clause_bounds(p, impl_tps, impl_tp_count);

            if (cur(p)->kind == RS_TOK_LBRACE) {

                RsGenericImplTpl *tpl = &s_generic_impls[s_generic_impl_count++];

                memset(tpl, 0, sizeof(*tpl));

                tpl->struct_id = target_gsid;

                tpl->trait_name = trait_name;

                tpl->trait_len = trait_len;

                memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));

                tpl->tp_count = impl_tp_count;

                tpl->body_start = *p;

                tpl->module_id = s_parse_module_id;

                tpl->active = false;

                if (trait_name && trait_len > 0 &&

                    (size_t)target_gsid < p->mod->struct_count) {

                    push_trait_impl(p->mod, (RsTraitImpl){

                        .trait_name = trait_name,

                        .trait_len = trait_len,

                        .type_name = p->mod->structs[target_gsid].name,

                        .type_len = p->mod->structs[target_gsid].name_len,

                        .is_template = true,

                        .span = itok.span

                    });

                }

                instantiate_generic_impls_for_existing(p->mod, target_gsid);

            }

            skip_parser_item_tail(p);

            return;

        }

        if (ac > 0) {

            int gsid = target_gsid;

            int geid = rs_find_enum(p->mod, tname_ptr, tname_len);

            if (gsid >= 0 && p->mod->structs[gsid].type_param_count > 0) {

                int sid = instantiate_generic_struct(p->mod, gsid, args, arg_sids, const_args, ac, itok.span);

                tname_ptr = p->mod->structs[sid].name;

                tname_len = p->mod->structs[sid].name_len;

            } else if (geid >= 0 && p->mod->enums[geid].type_param_count > 0) {

                int eid = instantiate_generic_enum(p->mod, geid, args, arg_sids, ac, itok.span);

                tname_ptr = p->mod->enums[eid].name;

                tname_len = p->mod->enums[eid].name_len;

            } else {

                cf_micro_diag_error_at(itok.span.line, itok.span.col,

                                       "'%s' is not a generic struct or enum",

                                       raw_target);

            }

        }

    }

    if (is_trait_impl && trait_name && trait_len == 4 &&

        memcmp(trait_name, "Copy", 4) == 0) {

        int csid = rs_find_struct(p->mod, tname_ptr, tname_len);

        int ceid = rs_find_enum(p->mod, tname_ptr, tname_len);

        if (csid >= 0) {

            p->mod->structs[csid].derive_copy = true;

            int tsid = p->mod->structs[csid].template_sid;

            if (p->mod->structs[csid].is_instance && tsid >= 0 &&

                (size_t)tsid < p->mod->struct_count)

                p->mod->structs[tsid].derive_copy = true;

        } else if (ceid >= 0) {

            p->mod->enums[ceid].derive_copy = true;

            int teid = p->mod->enums[ceid].template_eid;

            if (p->mod->enums[ceid].is_instance && teid >= 0 &&

                (size_t)teid < p->mod->enum_count)

                p->mod->enums[teid].derive_copy = true;

        }

    }

    if (is_trait_impl && !external_trait_impl) {

        RsTraitImpl ti;

        memset(&ti, 0, sizeof(ti));

        ti.trait_name = trait_name;

        ti.trait_len = trait_len;

        ti.type_name = tname_ptr;

        ti.type_len = tname_len;

        ti.trait_arg_count = trait_hdr_count;

        for (size_t h = 0; h < trait_hdr_count && h < 4; h++) {

            ti.trait_arg_types[h] = trait_hdr_types[h];

            ti.trait_arg_sids[h] = trait_hdr_sids[h];

        }

        ti.span = itok.span;

        push_trait_impl(p->mod, ti);

    }

    parse_where_clause_bounds(p, impl_tps, impl_tp_count);

    if (is_trait_impl && impl_tp_count > 0 && target_path.count == 1) {

        /* Blanket impl whose bound comes from the where clause (parsed

         * just above): record it for bound checking. */

        for (size_t i = 0; i < impl_tp_count; i++) {

            if (impl_tps[i].len == target_path.lens[0] &&

                memcmp(impl_tps[i].name, target_path.segs[0], target_path.lens[0]) == 0 &&

                impl_tps[i].trait_bound && impl_tps[i].trait_bound_len > 0 &&

                s_blanket_impl_count <

                    sizeof(s_blanket_impls) / sizeof(s_blanket_impls[0])) {

                s_blanket_impls[s_blanket_impl_count++] = (RsBlanketImplTpl){

                    .trait_name = trait_name,

                    .trait_len = trait_len,

                    .bound_name = impl_tps[i].trait_bound,

                    .bound_len = impl_tps[i].trait_bound_len

                };

                if (p->mod->blanket_impl_count == p->mod->blanket_impl_cap) {

                    size_t ncap = p->mod->blanket_impl_cap

                                      ? p->mod->blanket_impl_cap * 2 : 16;

                    p->mod->blanket_impls = realloc(

                        p->mod->blanket_impls,

                        ncap * sizeof(*p->mod->blanket_impls));

                    p->mod->blanket_impl_cap = ncap;

                }

                p->mod->blanket_impls[p->mod->blanket_impl_count++] =

                    (struct RsBlanketImplRec){

                        .trait_name = trait_name,

                        .trait_len = trait_len,

                        .bound_name = impl_tps[i].trait_bound,

                        .bound_len = impl_tps[i].trait_bound_len

                    };

            }

        }

    }

    const RsTypeParam *saved_body_tps = s_active_tps;

    size_t saved_body_tp_count = s_active_tp_count;

    if (impl_tp_count > 0) {

        s_active_tps = impl_tps;

        s_active_tp_count = impl_tp_count;

    }

    const char *saved_impl_trait = s_impl_trait_name;

    size_t saved_impl_trait_len = s_impl_trait_len;

    s_impl_trait_name = is_trait_impl ? trait_name : NULL;

    s_impl_trait_len = is_trait_impl ? trait_len : 0;

    bool saved_subst = s_active_subst;

    RsTypeKind saved_stypes[8];

    int saved_ssids[8];

    size_t saved_sconsts[8];

    size_t saved_salens[8];

    RsTypeKind saved_setypes[8];

    int saved_sesids[8];

    memcpy(saved_stypes, s_active_subst_types, sizeof(saved_stypes));

    memcpy(saved_ssids, s_active_subst_sids, sizeof(saved_ssids));

    memcpy(saved_sconsts, s_active_subst_consts, sizeof(saved_sconsts));

    memcpy(saved_salens, s_active_subst_arr_lens, sizeof(saved_salens));

    memcpy(saved_setypes, s_active_subst_elem_types, sizeof(saved_setypes));

    memcpy(saved_sesids, s_active_subst_elem_sids, sizeof(saved_sesids));

    if (impl_tp_count > 0) {

        s_active_subst = true;

        for (size_t k = 0; k < impl_tp_count && k < 8; k++) {

            s_active_subst_types[k] = rs_type_unknown(

                p->mod, itok.span, RS_SHIM_PARSER_GENERIC_UNKNOWN,

                "generic impl argument not specialized");

            s_active_subst_sids[k] = -1;

            s_active_subst_consts[k] = 0;

            s_active_subst_arr_lens[k] = 0;

            s_active_subst_elem_types[k] = RS_TY_INFER;

            s_active_subst_elem_sids[k] = -1;

        }

    }

    size_t fn_before = p->mod->fn_count;

    parse_impl_body(p, tname_ptr, tname_len);

    if (impl_tp_count > 0) {

        for (size_t fi = fn_before; fi < p->mod->fn_count; fi++)

            p->mod->fns[fi].generic_impl_body = true;

    }

    if (is_trait_impl && !external_trait_impl) {

        instantiate_trait_default_methods(p->mod, trait_name, trait_len,

                                          tname_ptr, tname_len, fn_before);

    }

    memcpy(s_active_subst_elem_sids, saved_sesids, sizeof(saved_sesids));

    memcpy(s_active_subst_elem_types, saved_setypes, sizeof(saved_setypes));

    memcpy(s_active_subst_arr_lens, saved_salens, sizeof(saved_salens));

    memcpy(s_active_subst_consts, saved_sconsts, sizeof(saved_sconsts));

    memcpy(s_active_subst_sids, saved_ssids, sizeof(saved_ssids));

    memcpy(s_active_subst_types, saved_stypes, sizeof(saved_stypes));

    s_active_subst = saved_subst;

    s_impl_trait_name = saved_impl_trait;

    s_impl_trait_len = saved_impl_trait_len;

    s_active_tps = saved_body_tps;

    s_active_tp_count = saved_body_tp_count;

}



static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len) {

    const char *saved_self_name = s_impl_self_name;

    size_t saved_self_len = s_impl_self_len;

    s_impl_self_name = tname_ptr;

    s_impl_self_len = tname_len;

    expect(p, RS_TOK_LBRACE);

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        int attr_enabled = 1;

        RsAttr *attrs = parse_attrs(p, &attr_enabled);

        bool is_public = match(p, RS_TOK_PUB);

        if (is_public && match(p, RS_TOK_LPAREN)) {

            (void)expect(p, RS_TOK_ID);

            while (cur(p)->kind != RS_TOK_RPAREN &&

                   cur(p)->kind != RS_TOK_EOF)

                advance(p);

            expect(p, RS_TOK_RPAREN);

        }

        if (!attr_enabled) {

            skip_disabled_top_item(p);

            continue;

        }

        if (match(p, RS_TOK_SEMI)) {

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID) {

            RsLexer mlx = p->lex;

            bool impl_macro = false;

            for (;;) {

                rs_lex_next(&mlx);

                if (mlx.cur.kind == RS_TOK_BANG) { impl_macro = true; break; }

                if (mlx.cur.kind != RS_TOK_COLONCOLON) break;

                rs_lex_next(&mlx);

                if (mlx.cur.kind != RS_TOK_ID) break;

            }

            if (impl_macro) {

                advance(p);

                while (match(p, RS_TOK_COLONCOLON)) {

                    if (cur(p)->kind == RS_TOK_ID) advance(p);

                }

                (void)match(p, RS_TOK_BANG);

                if (cur(p)->kind == RS_TOK_LBRACE) {

                    skip_parser_braces(p);

                    (void)match(p, RS_TOK_SEMI);

                } else if (cur(p)->kind == RS_TOK_LPAREN ||

                           cur(p)->kind == RS_TOK_LBRACKET) {

                    RsTokKind open = cur(p)->kind;

                    RsTokKind close = open == RS_TOK_LPAREN

                                          ? RS_TOK_RPAREN : RS_TOK_RBRACKET;

                    int depth = 1;

                    advance(p);

                    while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == open) depth++;

                        else if (cur(p)->kind == close) depth--;

                        advance(p);

                    }

                    (void)match(p, RS_TOK_SEMI);

                } else {

                    skip_parser_until_semi(p);

                }

                continue;

            }

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

            memcmp(cur(p)->text, "type", 4) == 0) {

            advance(p);

            RsTok aname = expect(p, RS_TOK_ID);

            RsTypeParam gat_tps[8];

            size_t gat_count = parse_type_param_list(p, gat_tps);

            expect(p, RS_TOK_EQ);

            const RsTypeParam *saved_atps = s_active_tps;

            size_t saved_atpc = s_active_tp_count;

            RsTypeParam combined_atps[8];

            size_t combined_atpc = 0;

            for (size_t ci = 0; ci < saved_atpc && combined_atpc < 8; ci++)

                combined_atps[combined_atpc++] = saved_atps[ci];

            for (size_t ci = 0; ci < gat_count && combined_atpc < 8; ci++)

                combined_atps[combined_atpc++] = gat_tps[ci];

            if (combined_atpc > 0) {

                s_active_tps = combined_atps;

                s_active_tp_count = combined_atpc;

            }

            int asid = -1, aesid = -1;

            RsTypeKind aety = RS_TY_INFER;

            size_t aalen = 0;

            RsTypeKind aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);

            s_active_tps = saved_atps;

            s_active_tp_count = saved_atpc;

            skip_where_clause(p);

            expect(p, RS_TOK_SEMI);

            record_impl_assoc_type(tname_ptr, tname_len,

                                   s_impl_trait_name, s_impl_trait_len,

                                   aname.text, aname.text_len,

                                   aty, asid, aety, aesid, aalen);

            continue;

        }

            if (cur(p)->kind == RS_TOK_ID &&

                cur(p)->text_len == 5 && memcmp(cur(p)->text, "async", 5) == 0) {

                advance(p);

                s_next_fn_async = true;

                parse_fn_with_prefix(p, attrs, is_public, tname_ptr, tname_len);

                continue;

            }

            if (cur(p)->kind == RS_TOK_CONST) {

            RsTok ctok = *cur(p);

            advance(p);

            if (cur(p)->kind == RS_TOK_FN) {

                parse_fn_with_prefix(p, attrs, is_public, tname_ptr, tname_len);

                continue;

            }

            RsTok cname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            RsConstTypeShape csh = parse_const_type_shape(p);

            int csid = csh.sid;

            RsTypeKind cty = csh.kind;

            expect(p, RS_TOK_EQ);

            RsExpr *cval = parse_expr(p);

            expect(p, RS_TOK_SEMI);

            size_t mlen = tname_len + 2 + cname.text_len;

            char *mangled = (char *)rs_alloc(&p->mod->arena, mlen + 1);

            memcpy(mangled, tname_ptr, tname_len);

            mangled[tname_len] = '_';

            mangled[tname_len + 1] = '_';

            memcpy(mangled + tname_len + 2, cname.text, cname.text_len);

            mangled[mlen] = '\0';

            push_const(p->mod, (RsConstDef){

                .name = mangled,

                .name_len = mlen,

                .type = cty,

                .struct_id = csid,

                .elem_type = csh.elem_type,

                .elem_struct_id = csh.elem_sid,

                .array_len = csh.array_len,

                .array_inner_len = csh.array_inner_len,

                .value = cval,

                .span = ctok.span

            });

            continue;

        }

        parse_fn_with_prefix(p, attrs, is_public, tname_ptr, tname_len);

    }

    expect(p, RS_TOK_RBRACE);

    s_impl_self_name = saved_self_name;

    s_impl_self_len = saved_self_len;

}



static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len);

static bool trait_names_match(const char *left, size_t left_len,

                              const char *right, size_t right_len) {

    if (left_len == right_len && memcmp(left, right, left_len) == 0)

        return true;

    const char *ls = left;

    size_t ll = left_len;

    for (size_t i = 0; i + 2 <= left_len; i++) {

        if (left[i] == '_' && left[i + 1] == '_') {

            ls = left + i + 2;

            ll = left_len - i - 2;

        }

    }

    if (ll == right_len && memcmp(ls, right, ll) == 0) return true;

    const char *rs = right;

    size_t rl = right_len;

    for (size_t i = 0; i + 2 <= right_len; i++) {

        if (right[i] == '_' && right[i + 1] == '_') {

            rs = right + i + 2;

            rl = right_len - i - 2;

        }

    }

    return rl == left_len && memcmp(rs, left, rl) == 0;

}



static bool generic_impl_arg_allows_trait(RsModule *mod, RsTypeKind arg,

                                          int arg_sid,

                                          const char *trait_name,

                                          size_t trait_len) {

    if (arg == RS_TY_DYN) {

        if (arg_sid < 0 || (size_t)arg_sid >= mod->dyn_count) return false;

        const RsDynDef *dd = &mod->dyns[arg_sid];

        return trait_names_match(dd->trait_name, dd->trait_len,

                                 trait_name, trait_len);

    }

    if (arg == RS_TY_STRUCT || arg == RS_TY_ENUM || arg == RS_TY_PTR)

        return true;

    if (rs_type_is_unresolved(arg)) return false;

    if (!trait_name || trait_len == 0) return true;

    if (arg != RS_TY_ARRAY && arg != RS_TY_SLICE) return true;

    static const char *const array_safe[] = {

        "Clone", "Copy", "Default", "Debug", "Display", "PartialEq", "Eq",

        "PartialOrd", "Ord", "Hash", "From", "Into", "TryFrom", "TryInto",

        "AsRef", "AsMut", "Borrow", "BorrowMut", "Deref", "DerefMut",

        "Index", "IndexMut", "IntoIterator", "Iterator", "FromIterator",

        "Extend", "Write", "ToString", "FromStr"

    };

    for (size_t i = 0; i < sizeof(array_safe) / sizeof(array_safe[0]); i++) {

        if (strlen(array_safe[i]) == trait_len &&

            memcmp(array_safe[i], trait_name, trait_len) == 0)

            return true;

    }

    return false;

}



static bool trait_bound_is_auto_or_builtin(const char *tb, size_t tbl) {

    static const char *const names[] = {

        "Sized", "Send", "Sync", "Unpin", "Copy", "Clone", "Debug",

        "Display", "Default", "PartialEq", "Eq", "PartialOrd", "Ord",

        "Hash", "Any"

    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {

        if (strlen(names[i]) == tbl && memcmp(names[i], tb, tbl) == 0)

            return true;

    }

    return false;

}



static bool trait_bound_name_matches(const char *bound, size_t bl,

                                     const char *name, size_t nl) {

    if (bl == nl && memcmp(bound, name, bl) == 0) return true;

    return nl > bl + 2 && name[nl - bl - 2] == '_' &&

           name[nl - bl - 1] == '_' &&

           memcmp(name + nl - bl, bound, bl) == 0;

}



static bool trait_bound_is_operator_trait(const char *tb, size_t tbl) {

    static const char *const names[] = {

        "Add", "Sub", "Mul", "Div", "Rem", "Neg", "Not",

        "BitAnd", "BitOr", "BitXor", "Shl", "Shr",

        "AddAssign", "SubAssign", "MulAssign", "DivAssign", "RemAssign",

        "BitAndAssign", "BitOrAssign", "BitXorAssign", "ShlAssign", "ShrAssign",

        "Index", "IndexMut", "Deref", "DerefMut",

        "PartialEq", "Eq", "PartialOrd", "Ord",

        "From", "Into", "TryFrom", "TryInto",

        "AsRef", "AsMut", "Borrow", "BorrowMut"

    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {

        if (strlen(names[i]) == tbl && memcmp(names[i], tb, tbl) == 0)

            return true;

    }

    return false;

}



static bool generic_impl_bound_satisfied(RsModule *mod,

                                         const char *tb, size_t tbl,

                                         RsTypeKind arg, int arg_sid) {

    if (!tb || tbl == 0) return true;

    bool is_clone = tbl == 5 && memcmp(tb, "Clone", 5) == 0;

    bool is_copy = tbl == 4 && memcmp(tb, "Copy", 4) == 0;

    bool is_default = tbl == 7 && memcmp(tb, "Default", 7) == 0;

    if (is_clone || is_copy || is_default) {

        if (rs_type_is_unresolved(arg) || arg == RS_TY_VOID) return true;

        if (arg == RS_TY_STRUCT && arg_sid >= 0 &&

            (size_t)arg_sid < mod->struct_count) {

            const RsStructDef *sd = &mod->structs[arg_sid];

            if ((is_clone && sd->derive_clone) ||

                (is_copy && sd->derive_copy) ||

                (is_default && sd->derive_default))

                return true;

            const char *tn = sd->name;

            size_t tnl = sd->name_len;

            for (size_t i = 0; i < mod->trait_impl_count; i++) {

                const RsTraitImpl *ti = &mod->trait_impls[i];

                if (trait_bound_name_matches(tb, tbl, ti->trait_name, ti->trait_len) &&

                    ti->type_len == tnl && memcmp(ti->type_name, tn, tnl) == 0)

                    return true;

            }

            return false;

        }

        if (arg == RS_TY_ENUM && arg_sid >= 0 &&

            (size_t)arg_sid < mod->enum_count) {

            const RsEnumDef *ed = &mod->enums[arg_sid];

            if ((is_clone && ed->derive_clone) ||

                (is_copy && ed->derive_copy) ||

                (is_default && ed->derive_default))

                return true;

            const char *tn = ed->name;

            size_t tnl = ed->name_len;

            for (size_t i = 0; i < mod->trait_impl_count; i++) {

                const RsTraitImpl *ti = &mod->trait_impls[i];

                if (trait_bound_name_matches(tb, tbl, ti->trait_name, ti->trait_len) &&

                    ti->type_len == tnl && memcmp(ti->type_name, tn, tnl) == 0)

                    return true;

            }

            return false;

        }

        return true;

    }

    if (trait_bound_is_auto_or_builtin(tb, tbl)) return true;

    bool declared = false;

    for (size_t i = 0; i < mod->trait_count; i++) {

        const RsTraitDef *td = &mod->traits[i];

        if (trait_bound_name_matches(tb, tbl, td->name, td->name_len)) {

            declared = true;

            break;

        }

    }

    if (!declared) {

        if (trait_bound_is_operator_trait(tb, tbl)) {

            if (arg >= RS_TY_BOOL && arg <= RS_TY_F64)

                return true;

        } else {

            bool any_impl = false;

            for (size_t i = 0; i < mod->trait_impl_count; i++) {

                const RsTraitImpl *ti = &mod->trait_impls[i];

                if (trait_bound_name_matches(tb, tbl, ti->trait_name, ti->trait_len)) {

                    any_impl = true;

                    break;

                }

            }

            if (!any_impl) return true;

        }

    }

    if (rs_type_is_unresolved(arg)) return true;

    if (arg == RS_TY_VOID) {

        for (size_t i = 0; i < mod->trait_impl_count; i++) {

            const RsTraitImpl *ti = &mod->trait_impls[i];

            if (trait_bound_name_matches(tb, tbl, ti->trait_name, ti->trait_len) &&

                ti->type_len == 2 && memcmp(ti->type_name, "()", 2) == 0)

                return true;

        }

        return false;

    }

    const char *tn = NULL;

    size_t tnl = 0;

    if (arg == RS_TY_STRUCT && arg_sid >= 0 &&

        (size_t)arg_sid < mod->struct_count) {

        tn = mod->structs[arg_sid].name;

        tnl = mod->structs[arg_sid].name_len;

    } else if (arg == RS_TY_ENUM && arg_sid >= 0 &&

               (size_t)arg_sid < mod->enum_count) {

        tn = mod->enums[arg_sid].name;

        tnl = mod->enums[arg_sid].name_len;

    } else if ((arg >= RS_TY_BOOL && arg <= RS_TY_F64) ||

               arg == RS_TY_I128 || arg == RS_TY_U128) {

        tn = rs_type_name(arg);

        tnl = strlen(tn);

    } else {

        return true;

    }

    for (size_t i = 0; i < mod->trait_impl_count; i++) {

        const RsTraitImpl *ti = &mod->trait_impls[i];

        if (!trait_bound_name_matches(tb, tbl, ti->trait_name, ti->trait_len))

            continue;

        if (ti->type_len == tnl && memcmp(ti->type_name, tn, tnl) == 0)

            return true;

        /* Integer literals default to i64/u64 while user impls are
         * commonly written for isize/usize: treat the pairs as equal. */
        if ((tnl == 3 && ti->type_len == 5 &&
             memcmp(tn, "i64", 3) == 0 && memcmp(ti->type_name, "isize", 5) == 0) ||
            (tnl == 3 && ti->type_len == 5 &&
             memcmp(tn, "u64", 3) == 0 && memcmp(ti->type_name, "usize", 5) == 0) ||
            (tnl == 5 && ti->type_len == 3 &&
             memcmp(tn, "isize", 5) == 0 && memcmp(ti->type_name, "i64", 3) == 0) ||
            (tnl == 5 && ti->type_len == 3 &&
             memcmp(tn, "usize", 5) == 0 && memcmp(ti->type_name, "u64", 3) == 0))
            return true;

        /* The impl may be recorded for the generic template while `tn` is a

         * concrete instantiation (`Foo__Bar__u64`). The template's own bounds

         * are checked when that instantiation is activated. */

        if (ti->type_len > 0 && ti->type_len + 2 <= tnl &&

            memcmp(tn, ti->type_name, ti->type_len) == 0 &&

            tn[ti->type_len] == '_' && tn[ti->type_len + 1] == '_')

            return true;

    }

    return false;

}



static bool type_has_symbolic_params(const RsModule *mod, RsTypeKind ty,

                                     int sid, int depth) {

    if (depth > 8) return false;

    if (rs_type_is_unresolved(ty)) return true;

    if (ty == RS_TY_STRUCT && sid >= 0 &&

        (size_t)sid < mod->struct_count) {

        const RsStructDef *sd = &mod->structs[sid];

        for (size_t k = 0; k < sd->template_arg_count && k < 8; k++)

            if (type_has_symbolic_params(mod, sd->template_args[k],

                                         sd->template_arg_sids[k], depth + 1))

                return true;

    } else if (ty == RS_TY_ENUM && sid >= 0 &&

               (size_t)sid < mod->enum_count) {

        const RsEnumDef *ed = &mod->enums[sid];

        for (size_t k = 0; k < ed->template_arg_count && k < 8; k++)

            if (type_has_symbolic_params(mod, ed->template_args[k],

                                         ed->template_arg_sids[k], depth + 1))

                return true;

    } else if (ty == RS_TY_PTR && sid >= 0 &&

               (size_t)sid < mod->ptr_count) {

        const RsPtrDef *pd = &mod->ptrs[sid];

        if (!pd->is_fn)

            return type_has_symbolic_params(mod, pd->elem_type,

                                            pd->elem_struct_id, depth + 1);

    } else if (ty == RS_TY_SLICE && sid >= 0 &&

               (size_t)sid < mod->slice_count) {

        const RsSliceDef *sd = &mod->slices[sid];

        return type_has_symbolic_params(mod, sd->elem_type,

                                        sd->elem_struct_id, depth + 1);

    } else if (ty == RS_TY_TUPLE && sid >= 0 &&

               (size_t)sid < mod->tuple_count) {

        const RsTupleDef *td = &mod->tuples[sid];

        for (size_t k = 0; k < td->count && k < RS_MAX_TUPLE; k++)

            if (type_has_symbolic_params(mod, td->types[k],

                                         td->struct_ids[k], depth + 1))

                return true;

    } else if (ty == RS_TY_DYN && sid >= 0 &&

               (size_t)sid < mod->dyn_count) {

        const RsDynDef *dd = &mod->dyns[sid];

        for (size_t k = 0; k < dd->assoc_count; k++)

            if (type_has_symbolic_params(mod, dd->assoc_types[k],

                                         dd->assoc_sids[k], depth + 1))

                return true;

    }

    return false;

}



bool rs_subst_dyn_assoc_type(RsModule *mod, RsTypeKind *ty, int *sid,

                             RsTypeKind *elem_ty, int *elem_sid,

                             size_t *arr_len, size_t *arr_inner_len,

                             int dyn_id, int depth) {

    if (!ty || !sid || depth > 12) return false;

    if (*ty == RS_TY_INFER) {

        const RsAssocPlaceholder *aph = find_assoc_placeholder(*sid);

        if (aph && dyn_id >= 0 && (size_t)dyn_id < mod->dyn_count) {

            const RsDynDef *dd = &mod->dyns[dyn_id];

            for (size_t ai = 0; ai < dd->assoc_count; ai++) {

                if (dd->assoc_lens[ai] == aph->assoc_len &&

                    memcmp(dd->assoc_names[ai], aph->assoc_name,

                           aph->assoc_len) == 0) {

                    *ty = dd->assoc_types[ai];

                    *sid = dd->assoc_sids[ai];

                    if (elem_ty) *elem_ty = dd->assoc_elem_types[ai];

                    if (elem_sid) *elem_sid = dd->assoc_elem_sids[ai];

                    if (arr_len) *arr_len = dd->assoc_array_lens[ai];

                    if (arr_inner_len) *arr_inner_len = dd->assoc_array_inner_lens[ai];

                    return true;

                }

            }

        }

        return false;

    }

    if (*ty == RS_TY_STRUCT && *sid >= 0 &&

        (size_t)*sid < mod->struct_count) {

        const RsStructDef *sd = &mod->structs[*sid];

        if (!sd->is_instance || sd->template_sid < 0 ||

            sd->template_arg_count == 0)

            return false;

        size_t ac = sd->template_arg_count < 8 ? sd->template_arg_count : 8;

        RsTypeKind nargs[8];

        int nsids[8];

        size_t ncargs[8];

        RsTypeKind nelems[8];

        int nesids[8];

        size_t nlens[8];

        size_t ninners[8];

        for (size_t k = 0; k < ac; k++) {

            nargs[k] = sd->template_args[k];

            nsids[k] = sd->template_arg_sids[k];

            ncargs[k] = sd->template_const_args[k];

            nelems[k] = sd->template_arg_elem_types[k];

            nesids[k] = sd->template_arg_elem_sids[k];

            nlens[k] = sd->template_arg_array_lens[k];

            ninners[k] = sd->template_arg_array_inner_lens[k];

        }

        bool changed = false;

        for (size_t k = 0; k < ac; k++) {

            if (rs_subst_dyn_assoc_type(mod, &nargs[k], &nsids[k],

                                        &nelems[k], &nesids[k], &nlens[k],

                                        &ninners[k], dyn_id, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        set_last_arg_meta(nelems, nesids, nlens, ninners, ac);

        int nid = instantiate_generic_struct(mod, sd->template_sid, nargs,

                                             nsids, ncargs, ac, sd->span);

        if (nid < 0) return false;

        *sid = nid;

        return true;

    }

    if (*ty == RS_TY_ENUM && *sid >= 0 &&

        (size_t)*sid < mod->enum_count) {

        const RsEnumDef *ed = &mod->enums[*sid];

        if (!ed->is_instance || ed->template_eid < 0 ||

            ed->template_arg_count == 0)

            return false;

        size_t ac = ed->template_arg_count < 8 ? ed->template_arg_count : 8;

        RsTypeKind nargs[8];

        int nsids[8];

        RsTypeKind nelems[8];

        int nesids[8];

        size_t nlens[8];

        size_t ninners[8];

        for (size_t k = 0; k < ac; k++) {

            nargs[k] = ed->template_args[k];

            nsids[k] = ed->template_arg_sids[k];

            nelems[k] = ed->template_arg_elem_types[k];

            nesids[k] = ed->template_arg_elem_sids[k];

            nlens[k] = ed->template_arg_array_lens[k];

            ninners[k] = ed->template_arg_array_inner_lens[k];

        }

        bool changed = false;

        for (size_t k = 0; k < ac; k++) {

            if (rs_subst_dyn_assoc_type(mod, &nargs[k], &nsids[k],

                                        &nelems[k], &nesids[k], &nlens[k],

                                        &ninners[k], dyn_id, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        set_last_arg_meta(nelems, nesids, nlens, ninners, ac);

        int nid = instantiate_generic_enum(mod, ed->template_eid, nargs,

                                           nsids, ac, ed->span);

        if (nid < 0) return false;

        *sid = nid;

        return true;

    }

    if (*ty == RS_TY_PTR && *sid >= 0 &&

        (size_t)*sid < mod->ptr_count) {

        RsPtrDef pd = mod->ptrs[*sid];

        RsTypeKind ety = pd.elem_type;

        int esid = pd.elem_struct_id;

        if (rs_subst_dyn_assoc_type(mod, &ety, &esid, NULL, NULL, NULL, NULL,

                                    dyn_id, depth + 1)) {

            int nid = rs_intern_ptr(mod, ety, esid, pd.is_mut);

            if (nid >= 0) { *sid = nid; return true; }

        }

        return false;

    }

    if (*ty == RS_TY_SLICE && *sid >= 0 &&

        (size_t)*sid < mod->slice_count) {

        RsSliceDef sl = mod->slices[*sid];

        RsTypeKind ety = sl.elem_type;

        int esid = sl.elem_struct_id;

        if (rs_subst_dyn_assoc_type(mod, &ety, &esid, NULL, NULL, NULL, NULL,

                                    dyn_id, depth + 1)) {

            int nid = rs_intern_slice(mod, ety, esid, sl.is_mut);

            if (nid >= 0) { *sid = nid; return true; }

        }

        return false;

    }

    if (*ty == RS_TY_TUPLE && *sid >= 0 &&

        (size_t)*sid < mod->tuple_count) {

        RsTupleDef td = mod->tuples[*sid];

        bool changed = false;

        for (size_t k = 0; k < td.count && k < RS_MAX_TUPLE; k++) {

            if (rs_subst_dyn_assoc_type(mod, &td.types[k], &td.struct_ids[k],

                                        &td.elem_types[k], &td.elem_struct_ids[k],

                                        &td.array_lens[k], &td.array_inner_lens[k],

                                        dyn_id, depth + 1))

                changed = true;

        }

        if (!changed) return false;

        int nid = rs_intern_tuple_ex(mod, td.types, td.struct_ids, td.elem_types,

                                     td.elem_struct_ids, td.array_lens,

                                     td.array_inner_lens, td.count);

        if (nid < 0) return false;

        *sid = nid;

        return true;

    }

    return false;

}



static int s_active_emit_module = -1;



static int symbolic_param_index(RsTypeKind ty, int sid) {

    if (ty == RS_TY_INFER) {

        int pi = rs_type_param_sid_index(sid);

        if (pi >= 0) return pi;

    }

    if (ty == RS_TY_USIZE || ty == RS_TY_BOOL) {

        int pi = rs_type_param_sid_index(sid);

        if (pi >= 0) return pi;

    }

    return -1;

}



static bool bound_arg_matches_impl(RsModule *mod, RsTypeKind bt, int bsid,

                                   RsTypeKind it, int isid, int depth) {

    if (depth > 4) return true;

    if (rs_type_is_unresolved(bt) || rs_type_is_unresolved(it)) return true;

    if (bt != it) return false;

    if (bt == RS_TY_STRUCT || bt == RS_TY_ENUM || bt == RS_TY_PTR ||

        bt == RS_TY_SLICE || bt == RS_TY_TUPLE) {

        if (bsid < 0 || isid < 0) return true;

        if (bsid == isid) return true;

        if (bt == RS_TY_STRUCT && (size_t)bsid < mod->struct_count &&

            (size_t)isid < mod->struct_count) {

            const RsStructDef *a = &mod->structs[bsid];

            const RsStructDef *b = &mod->structs[isid];

            return a->name_len == b->name_len &&

                   memcmp(a->name, b->name, a->name_len) == 0;

        }

        if (bt == RS_TY_ENUM && (size_t)bsid < mod->enum_count &&

            (size_t)isid < mod->enum_count) {

            const RsEnumDef *a = &mod->enums[bsid];

            const RsEnumDef *b = &mod->enums[isid];

            return a->name_len == b->name_len &&

                   memcmp(a->name, b->name, a->name_len) == 0;

        }

        if (bt == RS_TY_PTR && (size_t)bsid < mod->ptr_count &&

            (size_t)isid < mod->ptr_count) {

            const RsPtrDef *a = &mod->ptrs[bsid];

            const RsPtrDef *b = &mod->ptrs[isid];

            return bound_arg_matches_impl(mod, a->elem_type, a->elem_struct_id,

                                          b->elem_type, b->elem_struct_id,

                                          depth + 1);

        }

        return false;

    }

    return true;

}



static bool match_target_pattern(RsModule *mod, RsTypeKind pty, int psid,

                                 RsTypeKind aty, int asid,

                                 RsTypeKind *fargs, int *fsids, bool *fmapped,

                                 size_t nfull, int depth) {

    if (depth > 8) return false;

    int pi = symbolic_param_index(pty, psid);

    if (pi >= 0) {

        if ((size_t)pi >= nfull) return false;

        if (fmapped[pi]) {

            return fargs[pi] == aty && fsids[pi] == asid;

        }

        fargs[pi] = aty;

        fsids[pi] = asid;

        fmapped[pi] = true;

        return true;

    }

    if (pty != aty) return false;

    if (pty == RS_TY_STRUCT && psid >= 0 && asid >= 0 &&

        (size_t)psid < mod->struct_count && (size_t)asid < mod->struct_count) {

        const RsStructDef *ps = &mod->structs[psid];

        const RsStructDef *as = &mod->structs[asid];

        if (ps->is_instance && as->is_instance &&

            ps->template_sid >= 0 && ps->template_sid == as->template_sid &&

            ps->template_arg_count == as->template_arg_count) {

            size_t ac = ps->template_arg_count < 8 ? ps->template_arg_count : 8;

            for (size_t k = 0; k < ac; k++) {

                if (!match_target_pattern(mod, ps->template_args[k],

                                          ps->template_arg_sids[k],

                                          as->template_args[k],

                                          as->template_arg_sids[k],

                                          fargs, fsids, fmapped, nfull,

                                          depth + 1))

                    return false;

            }

            return true;

        }

        if (psid == asid) return true;

        return ps->name_len == as->name_len &&

               memcmp(ps->name, as->name, ps->name_len) == 0;

    }

    if (pty == RS_TY_ENUM && psid >= 0 && asid >= 0 &&

        (size_t)psid < mod->enum_count && (size_t)asid < mod->enum_count) {

        const RsEnumDef *pe = &mod->enums[psid];

        const RsEnumDef *ae = &mod->enums[asid];

        if (pe->is_instance && ae->is_instance &&

            pe->template_eid >= 0 && pe->template_eid == ae->template_eid &&

            pe->template_arg_count == ae->template_arg_count) {

            size_t ac = pe->template_arg_count < 8 ? pe->template_arg_count : 8;

            for (size_t k = 0; k < ac; k++) {

                if (!match_target_pattern(mod, pe->template_args[k],

                                          pe->template_arg_sids[k],

                                          ae->template_args[k],

                                          ae->template_arg_sids[k],

                                          fargs, fsids, fmapped, nfull,

                                          depth + 1))

                    return false;

            }

            return true;

        }

        if (psid == asid) return true;

        return pe->name_len == ae->name_len &&

               memcmp(pe->name, ae->name, pe->name_len) == 0;

    }

    if (pty == RS_TY_PTR && psid >= 0 && asid >= 0 &&

        (size_t)psid < mod->ptr_count && (size_t)asid < mod->ptr_count) {

        const RsPtrDef *pp = &mod->ptrs[psid];

        const RsPtrDef *ap = &mod->ptrs[asid];

        return match_target_pattern(mod, pp->elem_type, pp->elem_struct_id,

                                    ap->elem_type, ap->elem_struct_id,

                                    fargs, fsids, fmapped, nfull, depth + 1);

    }

    if (pty == RS_TY_SLICE && psid >= 0 && asid >= 0 &&

        (size_t)psid < mod->slice_count && (size_t)asid < mod->slice_count) {

        const RsSliceDef *ps = &mod->slices[psid];

        const RsSliceDef *as = &mod->slices[asid];

        return match_target_pattern(mod, ps->elem_type, ps->elem_struct_id,

                                    as->elem_type, as->elem_struct_id,

                                    fargs, fsids, fmapped, nfull, depth + 1);

    }

    if (pty == RS_TY_STRUCT || pty == RS_TY_ENUM || pty == RS_TY_PTR ||

        pty == RS_TY_SLICE || pty == RS_TY_TUPLE)

        return psid == asid;

    return true;

}



/* Solve type parameters constrained only by an associated-type binding

 * (`K: Trait<Value=Option<V>>`): once K is known, unify Option<V> with the

 * impl's associated type to recover V. */

void rs_infer_assoc_bound_params(RsModule *mod, const RsTypeParam *tps,

                                 size_t n, RsTypeKind *types, int *sids) {

    if (!mod || !tps || !types || !sids || n == 0 || n > 8) return;

    /* Integer literals default to i64, but the bound may only be
     * implemented for one concrete integer type (e.g. usize): adapt
     * first so associated-type lookup below sees the real candidate. */
    for (size_t i = 0; i < n; i++) {

        if (!tps[i].is_const)

            adapt_int_arg_to_bound(mod, &tps[i], &types[i], &sids[i]);

    }

    RsTypeKind fargs[8];

    int fsids[8];

    bool fmapped[8];

    for (size_t i = 0; i < n; i++) {

        fargs[i] = types[i];

        fsids[i] = sids[i];

        fmapped[i] = !tps[i].is_const &&

                     !rs_type_is_unresolved(types[i]) &&

                     !type_has_symbolic_params(mod, types[i], sids[i], 0);

    }

    for (int guard = 0; guard < 4; guard++) {

        bool changed = false;

        for (size_t m = 0; m < n; m++) {

            if (!fmapped[m] || !tps[m].bound_assoc_count) continue;

            const char *selfn = NULL;

            size_t selfnl = 0;

            if (fargs[m] == RS_TY_STRUCT && fsids[m] >= 0 &&

                (size_t)fsids[m] < mod->struct_count) {

                selfn = mod->structs[fsids[m]].name;

                selfnl = mod->structs[fsids[m]].name_len;

            } else if (fargs[m] == RS_TY_ENUM && fsids[m] >= 0 &&

                       (size_t)fsids[m] < mod->enum_count) {

                selfn = mod->enums[fsids[m]].name;

                selfnl = mod->enums[fsids[m]].name_len;

            } else if (fargs[m] >= RS_TY_BOOL && fargs[m] <= RS_TY_F64) {

                selfn = rs_type_name(fargs[m]);

                selfnl = strlen(selfn);

            }

            if (!selfn) continue;

            for (size_t a = 0; a < tps[m].bound_assoc_count; a++) {

                const RsImplAssocType *assoc = find_impl_assoc_type(

                    selfn, selfnl, tps[m].bound_assoc_names[a],

                    tps[m].bound_assoc_lens[a]);

                if (!assoc) {

                    const char *base = selfn;

                    size_t bl = selfnl;

                    for (size_t z = 0; z + 2 < bl; z++) {

                        if (base[z] == '_' && base[z + 1] == '_') {

                            base = base + z + 2;

                            bl = bl - z - 2;

                            break;

                        }

                    }

                    if (bl != selfnl)

                        assoc = find_impl_assoc_type(base, bl,

                                                     tps[m].bound_assoc_names[a],

                                                     tps[m].bound_assoc_lens[a]);

                }

                if (!assoc) {

                    const char *alias4 = NULL;

                    if (selfnl == 3 && memcmp(selfn, "i64", 3) == 0) alias4 = "isize";

                    else if (selfnl == 5 && memcmp(selfn, "isize", 5) == 0) alias4 = "i64";

                    else if (selfnl == 3 && memcmp(selfn, "u64", 3) == 0) alias4 = "usize";

                    else if (selfnl == 5 && memcmp(selfn, "usize", 5) == 0) alias4 = "u64";

                    if (alias4)

                        assoc = find_impl_assoc_type(alias4, strlen(alias4),

                                                     tps[m].bound_assoc_names[a],

                                                     tps[m].bound_assoc_lens[a]);

                }

                if (!assoc) continue;

                bool before[8];

                for (size_t i = 0; i < n; i++) before[i] = fmapped[i];

                if (match_target_pattern(mod, tps[m].bound_assoc_types[a],

                                         tps[m].bound_assoc_sids[a],

                                         assoc->type, assoc->struct_id,

                                         fargs, fsids, fmapped, n, 0)) {

                    for (size_t i = 0; i < n; i++)

                        if (fmapped[i] && !before[i]) changed = true;

                }

            }

        }

        if (!changed) break;

    }

    for (size_t i = 0; i < n; i++)

        if (fmapped[i] && !rs_type_is_unresolved(fargs[i])) {

            types[i] = fargs[i];

            sids[i] = fsids[i];

        }

}



static void infer_extra_impl_params(RsModule *mod, const RsGenericImplTpl *tpl,

                                    size_t nfull, RsTypeKind *fargs,

                                    int *fsids, bool *fmapped) {

    for (int pass = 0; pass < 3; pass++) {

        bool changed = false;

        for (size_t m = 0; m < nfull; m++) {

            if (!fmapped[m] || tpl->tps[m].is_const) continue;

            const RsTypeParam *tp = &tpl->tps[m];

            if (!tp->trait_bound || tp->trait_bound_len == 0) continue;

            if (type_has_symbolic_params(mod, fargs[m], fsids[m], 0)) continue;

            bool is_arith =

                trait_names_match(tp->trait_bound, tp->trait_bound_len, "Add", 3) ||

                trait_names_match(tp->trait_bound, tp->trait_bound_len, "Sub", 3) ||

                trait_names_match(tp->trait_bound, tp->trait_bound_len, "Mul", 3) ||

                trait_names_match(tp->trait_bound, tp->trait_bound_len, "Div", 3) ||

                trait_names_match(tp->trait_bound, tp->trait_bound_len, "Rem", 3);

            bool scalar = fargs[m] >= RS_TY_BOOL && fargs[m] <= RS_TY_F64;

            if (is_arith && scalar) {

                if (tp->bound_arg_count >= 1) {

                    int j = symbolic_param_index(tp->bound_arg_types[0],

                                                 tp->bound_arg_sids[0]);

                    if (j >= 0 && (size_t)j < nfull && !fmapped[j]) {

                        fargs[j] = fargs[m];

                        fsids[j] = fsids[m];

                        fmapped[j] = true;

                        changed = true;

                    }

                }

                if (tp->bound_has_output) {

                    int j = symbolic_param_index(tp->bound_output_type,

                                                 tp->bound_output_sid);

                    if (j >= 0 && (size_t)j < nfull && !fmapped[j]) {

                        fargs[j] = fargs[m];

                        fsids[j] = fsids[m];

                        fmapped[j] = true;

                        changed = true;

                    }

                }

            }

            const char *mname = NULL;

            size_t mnlen = 0;

            if (fargs[m] == RS_TY_STRUCT && fsids[m] >= 0 &&

                (size_t)fsids[m] < mod->struct_count) {

                mname = mod->structs[fsids[m]].name;

                mnlen = mod->structs[fsids[m]].name_len;

            } else if (fargs[m] == RS_TY_ENUM && fsids[m] >= 0 &&

                       (size_t)fsids[m] < mod->enum_count) {

                mname = mod->enums[fsids[m]].name;

                mnlen = mod->enums[fsids[m]].name_len;

            }

            if (!mname) continue;

            for (size_t ti = 0; ti < mod->trait_impl_count; ti++) {

                const RsTraitImpl *impl = &mod->trait_impls[ti];

                if (!trait_names_match(tp->trait_bound, tp->trait_bound_len,

                                       impl->trait_name, impl->trait_len))

                    continue;

                bool type_match =

                    impl->type_len == mnlen &&

                    memcmp(impl->type_name, mname, mnlen) == 0;

                if (!type_match && impl->type_len > 0 &&

                    impl->type_len + 2 <= mnlen &&

                    memcmp(mname, impl->type_name, impl->type_len) == 0 &&

                    mname[impl->type_len] == '_' &&

                    mname[impl->type_len + 1] == '_')

                    type_match = true;

                if (!type_match)

                    continue;

                if (impl->trait_arg_count < tp->bound_arg_count) continue;

                bool ok = true;

                int inf_j[4];

                RsTypeKind inf_t[4];

                int inf_s[4];

                size_t infc = 0;

                for (size_t a = 0; a < tp->bound_arg_count; a++) {

                    RsTypeKind bt = tp->bound_arg_types[a];

                    int bsid = tp->bound_arg_sids[a];

                    int j = symbolic_param_index(bt, bsid);

                    if (j >= 0 && (size_t)j < nfull) {

                        if (fmapped[j]) {

                            if (!bound_arg_matches_impl(mod, fargs[j], fsids[j],

                                                        impl->trait_arg_types[a],

                                                        impl->trait_arg_sids[a], 0)) {

                                ok = false;

                                break;

                            }

                        } else if (infc < 4) {

                            inf_j[infc] = j;

                            inf_t[infc] = impl->trait_arg_types[a];

                            inf_s[infc] = impl->trait_arg_sids[a];

                            infc++;

                        }

                    } else if (!bound_arg_matches_impl(mod, bt, bsid,

                                                       impl->trait_arg_types[a],

                                                       impl->trait_arg_sids[a], 0)) {

                        ok = false;

                        break;

                    }

                }

                if (!ok || infc == 0) continue;

                for (size_t x = 0; x < infc; x++) {

                    if (type_has_symbolic_params(mod, inf_t[x], inf_s[x], 0))

                        continue;

                    if (!fmapped[inf_j[x]]) {

                        fargs[inf_j[x]] = inf_t[x];

                        fsids[inf_j[x]] = inf_s[x];

                        fmapped[inf_j[x]] = true;

                        changed = true;

                    }

                }

                break;

            }

        }

        if (!changed) break;

    }

}



static void instantiate_generic_impls(RsModule *mod, int tpl_sid, bool tpl_is_enum,

                                      const char *inst_name, size_t inst_len,

                                      const RsTypeKind *args,

                                      const int *arg_sids,

                                      const size_t *const_args,

                                      size_t arg_count) {

    RsTypeKind in_elem[8];

    int in_esid[8];

    size_t in_arr[8];

    size_t in_inner[8];

    memcpy(in_elem, s_last_arg_elem_types, sizeof(in_elem));

    memcpy(in_esid, s_last_arg_elem_sids, sizeof(in_esid));

    memcpy(in_arr, s_last_arg_arr_lens, sizeof(in_arr));

    memcpy(in_inner, s_last_arg_arr_inner_lens, sizeof(in_inner));

    size_t gcount = s_generic_impl_count;

    for (int tpass = 0; tpass < 2; tpass++)

    for (size_t i = 0; i < gcount; i++) {

        RsGenericImplTpl *tpl = &s_generic_impls[i];

        bool is_trait_tpl = tpl->trait_name && tpl->trait_len > 0;

        if ((tpass == 0) != is_trait_tpl) continue;

        if (tpl->struct_id != tpl_sid || tpl->is_enum != tpl_is_enum || tpl->active)

            continue;

        bool tpl_active = tpl->module_id < 0 ||

                          rs_module_crate_active(tpl->module_id);

        int caller_emit = s_active_emit_module;

        if (caller_emit < 0 && s_parse_module_id >= 0 &&

            rs_module_crate_active(s_parse_module_id))

            caller_emit = s_parse_module_id;

        if (tpl->module_id >= 0 && !tpl_active && caller_emit < 0)

            continue;

        int emit_module = (!tpl_active && caller_emit >= 0) ? caller_emit : -1;

        bool mapped = tpl->target_arg_count > 0;

        size_t nfull = tpl->tp_count;

        if (mapped) {

            if (arg_count != tpl->target_arg_count) continue;

        } else {

            if (nfull != arg_count) continue;

        }

        RsTypeKind fargs[8];

        int fsids[8];

        size_t fconsts[8] = {0};

        RsTypeKind felem[8];

        int felem_sids[8];

        size_t farr[8] = {0};

        size_t finner[8] = {0};

        bool fmapped[8] = {0};

        for (size_t k = 0; k < 8; k++) {

            fargs[k] = RS_TY_UNKNOWN;

            fsids[k] = -1;

            felem[k] = RS_TY_INFER;

            felem_sids[k] = -1;

        }

        if (mapped) {

            bool match_failed = false;

            for (size_t k = 0; k < arg_count && k < 8; k++) {

                if (tpl->has_target_arg_types) {

                    if (!match_target_pattern(mod, tpl->target_arg_types[k],

                                              tpl->target_arg_sids[k],

                                              args[k], arg_sids[k],

                                              fargs, fsids, fmapped, nfull, 0)) {

                        match_failed = true;

                        break;

                    }

                    int pi = symbolic_param_index(tpl->target_arg_types[k],

                                                  tpl->target_arg_sids[k]);

                    if (pi >= 0 && (size_t)pi < nfull) {

                        fconsts[pi] = const_args ? const_args[k] : 0;

                        felem[pi] = in_elem[k];

                        felem_sids[pi] = in_esid[k];

                        farr[pi] = in_arr[k];

                        finner[pi] = in_inner[k];

                    }

                } else {

                    size_t pi = tpl->target_arg_to_tp[k];

                    if (pi >= 8) continue;

                    fargs[pi] = args[k];

                    fsids[pi] = arg_sids[k];

                    fconsts[pi] = const_args ? const_args[k] : 0;

                    felem[pi] = in_elem[k];

                    felem_sids[pi] = in_esid[k];

                    farr[pi] = in_arr[k];

                    finner[pi] = in_inner[k];

                    fmapped[pi] = true;

                }

            }

            if (match_failed) continue;

        } else {

            for (size_t k = 0; k < nfull && k < 8; k++) {

                fargs[k] = args[k];

                fsids[k] = arg_sids[k];

                fconsts[k] = const_args ? const_args[k] : 0;

                felem[k] = in_elem[k];

                felem_sids[k] = in_esid[k];

                farr[k] = in_arr[k];

                finner[k] = in_inner[k];

                fmapped[k] = true;

            }

        }

        bool already_inst = false;

        for (size_t ki = 0; ki < s_impl_inst_key_count; ki++) {

            const RsImplInstKey *k = &s_impl_inst_keys[ki];

            if (k->tpl_index != i || k->arg_count != nfull) continue;

            bool same = true;

            for (size_t ai = 0; ai < nfull; ai++) {

                bool is_const = tpl->tps[ai].is_const;

                if (is_const) {

                    if (k->consts[ai] != fconsts[ai]) {

                        same = false;

                        break;

                    }

                } else if (k->types[ai] != fargs[ai] ||

                           k->sids[ai] != fsids[ai]) {

                    same = false;

                    break;

                }

            }

            if (same) {

                already_inst = true;

                break;

            }

        }

        if (already_inst) {

            continue;

        }

        infer_extra_impl_params(mod, tpl, nfull, fargs, fsids, fmapped);

        bool plausible = true;

        for (size_t k = 0; k < nfull; k++) {

            if (tpl->tps[k].is_const) continue;

            if (!fmapped[k]) continue;

            if (type_has_symbolic_params(mod, fargs[k], fsids[k], 0)) {

                plausible = false;

                break;

            }

            if (fargs[k] == RS_TY_ARRAY &&

                (rs_type_is_unresolved(felem[k]) ||

                 type_has_symbolic_params(mod, felem[k], felem_sids[k], 0))) {

                plausible = false;

                break;

            }

            bool allows = generic_impl_arg_allows_trait(mod, fargs[k], fsids[k],

                                               tpl->trait_name,

                                               tpl->trait_len);

            bool bsat = generic_impl_bound_satisfied(mod, tpl->tps[k].trait_bound,

                                              tpl->tps[k].trait_bound_len,

                                              fargs[k], fsids[k]);

            if (!allows || !bsat) {

                plausible = false;

                break;

            }

        }

        if (!plausible) continue;

        bool has_infer = false;

        for (size_t k = 0; k < nfull; k++) {

            if (!tpl->tps[k].is_const && fargs[k] == RS_TY_INFER) {

                has_infer = true;

                break;

            }

        }

        (void)has_infer;



        if (s_impl_inst_key_count < sizeof(s_impl_inst_keys) / sizeof(s_impl_inst_keys[0])) {

            RsImplInstKey *k = &s_impl_inst_keys[s_impl_inst_key_count++];

            memset(k, 0, sizeof(*k));

            k->tpl_index = i;

            k->arg_count = nfull;

            for (size_t ai = 0; ai < nfull && ai < 8; ai++) {

                k->types[ai] = fargs[ai];

                k->sids[ai] = fsids[ai];

                k->consts[ai] = fconsts[ai];

            }

        }

        tpl->active = true;

        const RsTypeParam *saved_tps = s_active_tps;

        size_t saved_tp_count = s_active_tp_count;

        bool saved_subst = s_active_subst;

        RsTypeKind saved_stypes[8];

        int saved_ssids[8];

        size_t saved_sconsts[8];

        size_t saved_salens[8];

        RsTypeKind saved_setypes[8];

        int saved_sesids[8];

        memcpy(saved_stypes, s_active_subst_types, sizeof(saved_stypes));

        memcpy(saved_ssids, s_active_subst_sids, sizeof(saved_ssids));

        memcpy(saved_sconsts, s_active_subst_consts, sizeof(saved_sconsts));

        memcpy(saved_salens, s_active_subst_arr_lens, sizeof(saved_salens));

        memcpy(saved_setypes, s_active_subst_elem_types, sizeof(saved_setypes));

        memcpy(saved_sesids, s_active_subst_elem_sids, sizeof(saved_sesids));

        int saved_module = s_parse_module_id;

        const char *prev_diag_path = s_mg_diag_path;

        const char *prev_diag_source = s_mg_diag_source;

        size_t saved_locals = s_parse_local_count;

        RsParseLocal saved_local_entries[128];

        memcpy(saved_local_entries, s_parse_locals, sizeof(saved_local_entries));



        s_active_tps = tpl->tps;

        s_active_tp_count = tpl->tp_count;

        s_active_subst = true;

        set_last_arg_meta(felem, felem_sids, farr, finner, nfull);

        for (size_t k = 0; k < nfull; k++) {

            bool infer = !tpl->tps[k].is_const && fargs[k] == RS_TY_INFER;

            if (infer || (mapped && !fmapped[k])) {

                RsSpan usp = tpl->body_start.lex.cur.span;

                s_active_subst_types[k] = rs_type_unknown(

                    mod, usp, RS_SHIM_PARSER_GENERIC_UNKNOWN,

                    "unresolved generic impl argument");

            } else {

                s_active_subst_types[k] = fargs[k];

            }

            s_active_subst_sids[k] = (infer || (mapped && !fmapped[k])) ? -1 : fsids[k];

            s_active_subst_consts[k] = fconsts[k];

            s_active_subst_arr_lens[k] = farr[k];

            s_active_subst_elem_types[k] = felem[k];

            s_active_subst_elem_sids[k] = felem_sids[k];

        }

        int saved_emit_module = s_active_emit_module;

        if (emit_module >= 0) s_active_emit_module = emit_module;

        s_parse_module_id = tpl->module_id;

        if (tpl->module_id >= 0 && tpl->module_id < s_mg.module_count) {

            RsMgModule *m = &s_mg.modules[tpl->module_id];

            if (m->path && m->source) {

                s_mg_diag_path = m->path;

                s_mg_diag_source = m->source;

                cf_micro_diag_set_source("rust", m->path, m->source);

            }

        }

        s_parse_local_count = 0;



        RsParser ip = tpl->body_start;

        ip.mod = mod;

        if (tpl->trait_name && tpl->trait_len > 0) {

            push_trait_impl(mod, (RsTraitImpl){

                .trait_name = tpl->trait_name,

                .trait_len = tpl->trait_len,

                .type_name = inst_name,

                .type_len = inst_len,

                .span = ip.lex.cur.span

            });

        }

        size_t fn_before = mod->fn_count;

        const char *saved_impl_trait = s_impl_trait_name;

        size_t saved_impl_trait_len = s_impl_trait_len;

        s_impl_trait_name = tpl->trait_name;

        s_impl_trait_len = tpl->trait_len;

        parse_impl_body(&ip, inst_name, inst_len);

        /* The reparse already substituted the concrete type arguments:
         * these are concrete fns, not templates, so name lookup must
         * find them (find_fn skips generic templates). */
        for (size_t fi3 = fn_before; fi3 < mod->fn_count; fi3++) {
            mod->fns[fi3].mono_instantiated = true;
            /* Only drop genericity that came from the impl's own type
             * parameters (already substituted by the reparse); a
             * method with its own type parameters stays generic. */
            {
                bool own_params = false;
                for (size_t k3 = 0; k3 < mod->fns[fi3].type_param_count; k3++) {
                    bool is_impl_param = false;
                    for (size_t j3 = 0; j3 < tpl->tp_count; j3++) {
                        if (mod->fns[fi3].type_params[k3].len == tpl->tps[j3].len &&
                            memcmp(mod->fns[fi3].type_params[k3].name,
                                   tpl->tps[j3].name,
                                   tpl->tps[j3].len) == 0)
                            is_impl_param = true;
                    }
                    if (!is_impl_param) own_params = true;
                }
                if (!own_params)
                    mod->fns[fi3].type_param_count = 0;
            }
        }

        if (tpl->trait_name && tpl->trait_len > 0)

            instantiate_trait_default_methods(mod, tpl->trait_name,

                                              tpl->trait_len,

                                              inst_name, inst_len, fn_before);

        s_impl_trait_name = saved_impl_trait;

        s_impl_trait_len = saved_impl_trait_len;

        /* Two different trait impls for the same generic type can produce the

         * same type__method name (for example FusedFuture and FusedStream for

         * Box<T>). Keep the first concrete definition so lowering never emits

         * duplicate symbols for one crate object. */

        for (size_t fi = fn_before; fi < mod->fn_count;) {

            bool duplicate = false;

            for (size_t k = 0; k < fi; k++) {

                if (mod->fns[k].name_len == mod->fns[fi].name_len &&

                    memcmp(mod->fns[k].name, mod->fns[fi].name,

                           mod->fns[fi].name_len) == 0) {

                    duplicate = true;

                    break;

                }

            }

            if (!duplicate) {

                fi++;

                continue;

            }

            memmove(&mod->fns[fi], &mod->fns[fi + 1],

                    (mod->fn_count - fi - 1) * sizeof(RsFn));

            mod->fn_count--;

        }



        for (size_t z = fn_before; z < mod->fn_count; z++) {

            if (emit_module >= 0) mod->fns[z].module_id = emit_module;

            mod->fns[z].is_public = false;

            mod->fns[z].export_symbol = false;

            mod->fns[z].emitted_generic_copy = true;

        }

        s_active_emit_module = saved_emit_module;

        memcpy(s_parse_locals, saved_local_entries, sizeof(saved_local_entries));

        s_parse_local_count = saved_locals;

        s_parse_module_id = saved_module;

        s_mg_diag_path = prev_diag_path;

        s_mg_diag_source = prev_diag_source;

        if (prev_diag_path && prev_diag_source)

            cf_micro_diag_set_source("rust", prev_diag_path, prev_diag_source);

        memcpy(s_active_subst_elem_sids, saved_sesids, sizeof(saved_sesids));

        memcpy(s_active_subst_elem_types, saved_setypes, sizeof(saved_setypes));

        memcpy(s_active_subst_arr_lens, saved_salens, sizeof(saved_salens));

        memcpy(s_active_subst_consts, saved_sconsts, sizeof(saved_sconsts));

        memcpy(s_active_subst_sids, saved_ssids, sizeof(saved_ssids));

        memcpy(s_active_subst_types, saved_stypes, sizeof(saved_stypes));

        s_active_subst = saved_subst;

        s_active_tp_count = saved_tp_count;

        s_active_tps = saved_tps;

        tpl->active = false;

    }

}




/* Instantiate a tuple/unit trait impl for a concrete receiver tuple type.
 * Returns the impl instance name (arena-owned), or NULL when no stored
 * template matches. Method fns are named `<inst>__<method>` like other
 * inherent/trait impls. */
const char *rs_tuple_impl_inst_name(RsModule *mod, RsTypeKind ty, int sid,
                                    size_t *out_len) {
    RsTypeKind etys[16];
    int esids[16];
    RsTypeKind eelems[16];
    int eesids[16];
    size_t earrs[16] = {0};
    size_t count = 0;
    if (ty == RS_TY_TUPLE) {
        if (sid < 0 || (size_t)sid >= mod->tuple_count) return NULL;
        const RsTupleDef *td = &mod->tuples[sid];
        count = td->count;
        for (size_t k = 0; k < count && k < 16; k++) {
            etys[k] = td->types[k];
            esids[k] = td->struct_ids[k];
            eelems[k] = td->elem_types[k];
            eesids[k] = td->elem_struct_ids[k];
            earrs[k] = td->array_lens[k];
        }
    } else if (ty == RS_TY_VOID) {
        count = 0;
    } else {
        return NULL;
    }
    if (count > 8) return NULL;
    for (size_t ti = 0; ti < s_tuple_impl_count; ti++) {
        RsGenericImplTpl *tpl = &s_tuple_impls[ti];
        if (tpl->target_arg_count != count) continue;
        RsTypeKind fargs[8];
        int fsids[8];
        bool fmapped[8] = {0};
        for (size_t k = 0; k < 8; k++) { fargs[k] = RS_TY_UNKNOWN; fsids[k] = -1; }
        bool ok = true;
        for (size_t k = 0; k < count; k++) {
            if (!match_target_pattern(mod, tpl->target_arg_types[k],
                                      tpl->target_arg_sids[k],
                                      etys[k], esids[k],
                                      fargs, fsids, fmapped, tpl->tp_count, 0)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        for (size_t k = 0; k < tpl->tp_count; k++) {
            if (!tpl->tps[k].is_const && !fmapped[k]) ok = false;
            if (rs_type_is_unresolved(fargs[k])) ok = false;
        }
        if (!ok) continue;
        char buf[1024];
        int n = snprintf(buf, sizeof(buf), "Tuple");
        for (size_t k = 0; k < count && n > 0 && (size_t)n < sizeof(buf) - 200; k++) {
            char suf[256];
            rs_stable_type_suffix(mod, suf, sizeof(suf), etys[k], esids[k],
                                  eelems[k], eesids[k], earrs[k], 0);
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%s", suf);
        }
        if (n <= 0 || (size_t)n >= sizeof(buf)) continue;
        char *iname = (char *)rs_alloc(&mod->arena, (size_t)n + 1);
        memcpy(iname, buf, (size_t)n + 1);
        bool seen = false;
        for (size_t ki = 0; ki < s_tuple_inst_key_count; ki++) {
            const RsTupleInstKey *key = &s_tuple_inst_keys[ki];
            if (key->tpl_index != (int)ti || key->count != tpl->tp_count) continue;
            bool same = true;
            for (size_t k = 0; k < tpl->tp_count; k++) {
                if (key->types[k] != fargs[k] || key->sids[k] != fsids[k]) { same = false; break; }
            }
            if (same) { seen = true; break; }
        }
        if (!seen) {
            if (s_tuple_inst_key_count < sizeof(s_tuple_inst_keys) / sizeof(s_tuple_inst_keys[0])) {
                RsTupleInstKey *key = &s_tuple_inst_keys[s_tuple_inst_key_count++];
                memset(key, 0, sizeof(*key));
                key->tpl_index = (int)ti;
                key->count = tpl->tp_count;
                for (size_t k = 0; k < tpl->tp_count && k < 8; k++) {
                    key->types[k] = fargs[k];
                    key->sids[k] = fsids[k];
                }
            }
            push_trait_impl(mod, (RsTraitImpl){
                .trait_name = tpl->trait_name,
                .trait_len = tpl->trait_len,
                .type_name = iname,
                .type_len = (size_t)n,
                .span = tpl->body_start.lex.cur.span
            });
            const RsTypeParam *saved_tps = s_active_tps;
            size_t saved_tp_count = s_active_tp_count;
            bool saved_subst = s_active_subst;
            RsTypeKind saved_stypes[8];
            int saved_ssids[8];
            size_t saved_sconsts[8];
            size_t saved_salens[8];
            RsTypeKind saved_setypes[8];
            int saved_sesids[8];
            memcpy(saved_stypes, s_active_subst_types, sizeof(saved_stypes));
            memcpy(saved_ssids, s_active_subst_sids, sizeof(saved_ssids));
            memcpy(saved_sconsts, s_active_subst_consts, sizeof(saved_sconsts));
            memcpy(saved_salens, s_active_subst_arr_lens, sizeof(saved_salens));
            memcpy(saved_setypes, s_active_subst_elem_types, sizeof(saved_setypes));
            memcpy(saved_sesids, s_active_subst_elem_sids, sizeof(saved_sesids));
            int saved_module = s_parse_module_id;
            const char *prev_diag_path = s_mg_diag_path;
            const char *prev_diag_source = s_mg_diag_source;
            size_t saved_locals = s_parse_local_count;
            RsParseLocal saved_local_entries[128];
            memcpy(saved_local_entries, s_parse_locals, sizeof(saved_local_entries));
            int saved_emit_module = s_active_emit_module;
            const char *saved_impl_trait = s_impl_trait_name;
            size_t saved_impl_trait_len = s_impl_trait_len;
            s_active_tps = tpl->tps;
            s_active_tp_count = tpl->tp_count;
            s_active_subst = true;
            {
                RsTypeKind felem[8];
                int fesid[8];
                size_t farr[8] = {0};
                size_t finner[8] = {0};
                for (size_t k = 0; k < 8; k++) { felem[k] = RS_TY_INFER; fesid[k] = -1; }
                set_last_arg_meta(felem, fesid, farr, finner, tpl->tp_count);
            }
            for (size_t k = 0; k < tpl->tp_count; k++) {
                s_active_subst_types[k] = fargs[k];
                s_active_subst_sids[k] = fsids[k];
                s_active_subst_consts[k] = 0;
                s_active_subst_arr_lens[k] = 0;
                s_active_subst_elem_types[k] = RS_TY_INFER;
                s_active_subst_elem_sids[k] = -1;
            }
            s_parse_module_id = tpl->module_id;
            if (tpl->module_id >= 0 && tpl->module_id < s_mg.module_count) {
                RsMgModule *m = &s_mg.modules[tpl->module_id];
                if (m->path && m->source) {
                    s_mg_diag_path = m->path;
                    s_mg_diag_source = m->source;
                    cf_micro_diag_set_source("rust", m->path, m->source);
                }
            }
            s_parse_local_count = 0;
            RsParser ip = tpl->body_start;
            ip.mod = mod;
            if (s_tuple_self_type_count < sizeof(s_tuple_self_types) / sizeof(s_tuple_self_types[0])) {
                RsTupleSelfType *se = &s_tuple_self_types[s_tuple_self_type_count++];
                se->name = iname;
                se->len = (size_t)n;
                se->ty = ty;
                se->sid = sid;
            }
            s_impl_trait_name = tpl->trait_name;
            s_impl_trait_len = tpl->trait_len;
            size_t fn_before = mod->fn_count;
            parse_impl_body(&ip, iname, (size_t)n);
            for (size_t fi = fn_before; fi < mod->fn_count; fi++) {
                mod->fns[fi].mono_instantiated = true;
                mod->fns[fi].type_param_count = 0;
                mod->fns[fi].emitted_generic_copy = true;
                if (mod->fns[fi].param_count > 0 &&
                    mod->fns[fi].params[0].name_len == 4 &&
                    memcmp(mod->fns[fi].params[0].name, "self", 4) == 0) {
                    mod->fns[fi].params[0].type = ty;
                    mod->fns[fi].params[0].struct_id = sid;
                    mod->fns[fi].params[0].elem_type = RS_TY_INFER;
                    mod->fns[fi].params[0].elem_struct_id = -1;
                }
            }
            s_impl_trait_name = saved_impl_trait;
            s_impl_trait_len = saved_impl_trait_len;
            s_active_emit_module = saved_emit_module;
            memcpy(s_parse_locals, saved_local_entries, sizeof(saved_local_entries));
            s_parse_local_count = saved_locals;
            s_parse_module_id = saved_module;
            s_mg_diag_path = prev_diag_path;
            s_mg_diag_source = prev_diag_source;
            if (prev_diag_path && prev_diag_source)
                cf_micro_diag_set_source("rust", prev_diag_path, prev_diag_source);
            memcpy(s_active_subst_elem_sids, saved_sesids, sizeof(saved_sesids));
            memcpy(s_active_subst_elem_types, saved_setypes, sizeof(saved_setypes));
            memcpy(s_active_subst_arr_lens, saved_salens, sizeof(saved_salens));
            memcpy(s_active_subst_consts, saved_sconsts, sizeof(saved_sconsts));
            memcpy(s_active_subst_sids, saved_ssids, sizeof(saved_ssids));
            memcpy(s_active_subst_types, saved_stypes, sizeof(saved_stypes));
            s_active_subst = saved_subst;
            s_active_tp_count = saved_tp_count;
            s_active_tps = saved_tps;
        }
        if (out_len) *out_len = (size_t)n;
        return iname;
    }
    return NULL;
}

static void instantiate_generic_impls_for_existing(RsModule *mod, int gsid) {

    size_t count = mod->struct_count;

    for (size_t i = 0; i < count; i++) {

        if (!mod->structs[i].is_instance || mod->structs[i].template_sid != gsid ||

            !mod->structs[i].active_used)

            continue;

        RsTypeKind a[8];

        int as[8];

        size_t ac[8] = {0};

        RsTypeKind ae[8];

        int aes[8];

        size_t al[8] = {0};

        size_t ai[8] = {0};

        size_t an = mod->structs[i].template_arg_count;

        for (size_t k = 0; k < an && k < 8; k++) {

            a[k] = mod->structs[i].template_args[k];

            as[k] = mod->structs[i].template_arg_sids[k];

            ac[k] = mod->structs[i].template_const_args[k];

            ae[k] = mod->structs[i].template_arg_elem_types[k];

            aes[k] = mod->structs[i].template_arg_elem_sids[k];

            al[k] = mod->structs[i].template_arg_array_lens[k];

            ai[k] = mod->structs[i].template_arg_array_inner_lens[k];

        }

        bool symbolic = false;

        for (size_t k = 0; k < an && k < 8; k++) {

            if (type_has_symbolic_params(mod, a[k], as[k], 0) ||

                (a[k] == RS_TY_ARRAY &&

                 (rs_type_is_unresolved(ae[k]) ||

                  type_has_symbolic_params(mod, ae[k], aes[k], 0)))) {

                symbolic = true;

                break;

            }

        }

        if (symbolic) continue;

        set_last_arg_meta(ae, aes, al, ai, an);

        const char *nm = mod->structs[i].name;

        size_t nml = mod->structs[i].name_len;

        int saved_emit = s_active_emit_module;

        if (s_active_emit_module < 0 && s_mg.lower_crate >= 0 &&

            s_mg.lower_crate < s_mg.crate_count) {

            int lroot = s_mg.crates[s_mg.lower_crate].root_module;

            if (lroot >= 0) s_active_emit_module = lroot;

        }

        instantiate_generic_impls(mod, gsid, false, nm, nml, a, as, ac, an);

        s_active_emit_module = saved_emit;

    }

}



static void instantiate_generic_impls_for_existing_enums(RsModule *mod, int geid) {

    size_t count = mod->enum_count;

    for (size_t i = 0; i < count; i++) {

        if (!mod->enums[i].is_instance || mod->enums[i].template_eid != geid)

            continue;

        RsTypeKind a[8];

        int as[8];

        size_t ac[8] = {0};

        RsTypeKind ae[8];

        int aes[8];

        size_t al[8] = {0};

        size_t ai[8] = {0};

        size_t an = mod->enums[i].template_arg_count;

        if (an > 8) an = 8;

        for (size_t k = 0; k < an; k++) {

            a[k] = mod->enums[i].template_args[k];

            as[k] = mod->enums[i].template_arg_sids[k];

            ae[k] = mod->enums[i].template_arg_elem_types[k];

            aes[k] = mod->enums[i].template_arg_elem_sids[k];

            al[k] = mod->enums[i].template_arg_array_lens[k];

            ai[k] = mod->enums[i].template_arg_array_inner_lens[k];

        }

        bool symbolic = false;

        for (size_t k = 0; k < an; k++) {

            if (type_has_symbolic_params(mod, a[k], as[k], 0) ||

                (a[k] == RS_TY_ARRAY &&

                 (rs_type_is_unresolved(ae[k]) ||

                  type_has_symbolic_params(mod, ae[k], aes[k], 0)))) {

                symbolic = true;

                break;

            }

        }

        if (symbolic) continue;

        set_last_arg_meta(ae, aes, al, ai, an);

        const char *nm = mod->enums[i].name;

        size_t nml = mod->enums[i].name_len;

        int saved_emit = s_active_emit_module;

        if (s_active_emit_module < 0 && s_mg.lower_crate >= 0 &&

            s_mg.lower_crate < s_mg.crate_count) {

            int lroot = s_mg.crates[s_mg.lower_crate].root_module;

            if (lroot >= 0) s_active_emit_module = lroot;

        }

        instantiate_generic_impls(mod, geid, true, nm, nml, a, as, ac, an);

        s_active_emit_module = saved_emit;

    }

}



void rs_instantiate_generic_impls_arg(RsModule *mod, int target_sid,

                                      RsTypeKind arg, int arg_sid) {

    if (!mod || target_sid < 0 || (size_t)target_sid >= mod->struct_count)

        return;

    RsTypeKind a[1] = { arg };

    int as[1] = { arg_sid };

    int saved_emit = s_active_emit_module;

    if (s_active_emit_module < 0 && s_mg.lower_crate >= 0 &&

        s_mg.lower_crate < s_mg.crate_count) {

        int lroot = s_mg.crates[s_mg.lower_crate].root_module;

        if (lroot >= 0) s_active_emit_module = lroot;

    }

    instantiate_generic_impls(mod, target_sid, false, mod->structs[target_sid].name,

                              mod->structs[target_sid].name_len, a, as, NULL, 1);

    s_active_emit_module = saved_emit;

}



static void assoc_skip_angle_group(RsParser *p) {

    if (cur(p)->kind != RS_TOK_LT) return;

    int d = 0;

    do {

        if (cur(p)->kind == RS_TOK_LT) d++;

        else if (cur(p)->kind == RS_TOK_GT) d--;

        else if (cur(p)->kind == RS_TOK_SHR) {

            if (d >= 2) d -= 2;

            else d = 0;

        }

        advance(p);

    } while (d > 0 && cur(p)->kind != RS_TOK_EOF);

}



static void assoc_skip_paren_group(RsParser *p) {

    if (cur(p)->kind != RS_TOK_LPAREN) return;

    int d = 0;

    do {

        if (cur(p)->kind == RS_TOK_LPAREN) d++;

        else if (cur(p)->kind == RS_TOK_RPAREN) d--;

        advance(p);

    } while (d > 0 && cur(p)->kind != RS_TOK_EOF);

}



static bool assoc_unify_type(const RsModule *mod,

                             RsTypeKind pty, int psid,

                             RsTypeKind aty, int asid,

                             RsTypeKind *targs, int *tsids, bool *assigned,

                             size_t nfull, int depth) {

    if (depth > 10) return true;

    if (pty == RS_TY_INFER) {

        int pi = rs_type_param_sid_index(psid);

        if (pi >= 0 && (size_t)pi < nfull) {

            if (!assigned[pi] && !rs_type_is_unresolved(aty)) {

                targs[pi] = aty;

                tsids[pi] = asid;

                assigned[pi] = true;

            }

            return true;

        }

    }

    if (rs_type_is_unresolved(pty)) return true;

    if (pty == RS_TY_PTR && psid >= 0 && (size_t)psid < mod->ptr_count) {

        const RsPtrDef *pd = &mod->ptrs[psid];

        if (aty == RS_TY_PTR && asid >= 0 && (size_t)asid < mod->ptr_count) {

            const RsPtrDef *ad = &mod->ptrs[asid];

            return assoc_unify_type(mod, pd->elem_type, pd->elem_struct_id,

                                    ad->elem_type, ad->elem_struct_id,

                                    targs, tsids, assigned, nfull, depth + 1);

        }

        return assoc_unify_type(mod, pd->elem_type, pd->elem_struct_id,

                                aty, asid, targs, tsids, assigned, nfull,

                                depth + 1);

    }

    if (pty == RS_TY_SLICE && psid >= 0 && (size_t)psid < mod->slice_count) {

        const RsSliceDef *ps = &mod->slices[psid];

        if (aty == RS_TY_SLICE && asid >= 0 && (size_t)asid < mod->slice_count) {

            const RsSliceDef *as = &mod->slices[asid];

            return assoc_unify_type(mod, ps->elem_type, ps->elem_struct_id,

                                    as->elem_type, as->elem_struct_id,

                                    targs, tsids, assigned, nfull, depth + 1);

        }

        return true;

    }

    if (pty == RS_TY_STRUCT && aty == RS_TY_STRUCT &&

        psid >= 0 && (size_t)psid < mod->struct_count &&

        asid >= 0 && (size_t)asid < mod->struct_count) {

        const RsStructDef *pd = &mod->structs[psid];

        const RsStructDef *ad = &mod->structs[asid];

        if (pd->is_instance && ad->is_instance &&

            pd->template_sid >= 0 && pd->template_sid == ad->template_sid) {

            size_t n = pd->template_arg_count < ad->template_arg_count

                           ? pd->template_arg_count : ad->template_arg_count;

            for (size_t i = 0; i < n && i < 8; i++)

                assoc_unify_type(mod, pd->template_args[i],

                                 pd->template_arg_sids[i],

                                 ad->template_args[i],

                                 ad->template_arg_sids[i],

                                 targs, tsids, assigned, nfull, depth + 1);

        }

        return true;

    }

    if (pty == RS_TY_ENUM && aty == RS_TY_ENUM &&

        psid >= 0 && (size_t)psid < mod->enum_count &&

        asid >= 0 && (size_t)asid < mod->enum_count) {

        const RsEnumDef *pd = &mod->enums[psid];

        const RsEnumDef *ad = &mod->enums[asid];

        if (pd->is_instance && ad->is_instance &&

            pd->template_eid >= 0 && pd->template_eid == ad->template_eid) {

            size_t n = pd->template_arg_count < ad->template_arg_count

                           ? pd->template_arg_count : ad->template_arg_count;

            for (size_t i = 0; i < n && i < 8; i++)

                assoc_unify_type(mod, pd->template_args[i],

                                 pd->template_arg_sids[i],

                                 ad->template_args[i],

                                 ad->template_arg_sids[i],

                                 targs, tsids, assigned, nfull, depth + 1);

        }

        return true;

    }

    return true;

}



static bool assoc_name_matches(const char *full, size_t full_len,

                               const char *want, size_t want_len) {

    if (full_len == want_len && memcmp(full, want, want_len) == 0) return true;

    if (full_len > want_len + 2 &&

        full[full_len - want_len - 2] == '_' &&

        full[full_len - want_len - 1] == '_' &&

        memcmp(full + full_len - want_len, want, want_len) == 0)

        return true;

    return false;

}



int rs_prepare_assoc_generic_call(RsModule *mod,

                                  const char *type_name, size_t type_len,

                                  const char *method_name, size_t method_len,

                                  const RsTypeKind *arg_types,

                                  const int *arg_sids, size_t arg_count,

                                  int *out_fn_idx) {

    if (out_fn_idx) *out_fn_idx = -1;

    if (!mod || !type_name || !method_name || type_len == 0) return 0;

    int result = 0;

    int tpl_sid = rs_find_struct(mod, type_name, type_len);

    if (tpl_sid >= 0 && (size_t)tpl_sid < mod->struct_count &&

        !mod->structs[tpl_sid].is_instance &&

        mod->structs[tpl_sid].type_param_count == 0)

        tpl_sid = -1;

    if (tpl_sid < 0) {

        for (size_t si = 0; si < mod->struct_count; si++) {

            const RsStructDef *sd = &mod->structs[si];

            if (!sd->is_instance &&

                memmem(sd->name, sd->name_len, "__", 2) &&

                assoc_name_matches(sd->name, sd->name_len,

                                   type_name, type_len)) {

                tpl_sid = (int)si;

                break;

            }

        }

    }

    size_t old_struct_count = mod->struct_count;

    for (size_t i = 0; i < old_struct_count; i++) {

        const RsStructDef *sd = &mod->structs[i];

        if (!sd->is_instance) continue;

        if (!memmem(sd->name, sd->name_len, "__", 2)) continue;

        bool match = (sd->name_len == type_len &&

                      memcmp(sd->name, type_name, type_len) == 0);

        if (!match && sd->template_sid >= 0 &&

            (size_t)sd->template_sid < mod->struct_count) {

            const RsStructDef *td = &mod->structs[sd->template_sid];

            match = assoc_name_matches(td->name, td->name_len,

                                       type_name, type_len);

        }

        if (!match) continue;

        rs_activate_struct_instance_force(mod, (int)i);

        result = 1;

        if (out_fn_idx && *out_fn_idx < 0) {

            size_t flen = sd->name_len + 2 + method_len;

            if (flen < 1024) {

                char fname[1024];

                memcpy(fname, sd->name, sd->name_len);

                fname[sd->name_len] = '_';

                fname[sd->name_len + 1] = '_';

                memcpy(fname + sd->name_len + 2, method_name, method_len);

                for (size_t fi = 0; fi < mod->fn_count; fi++) {

                    if (mod->fns[fi].type_param_count > 0) continue;

                    if (mod->fns[fi].name_len == flen &&

                        memcmp(mod->fns[fi].name, fname, flen) == 0) {

                        *out_fn_idx = (int)fi;

                        break;

                    }

                }

            }

        }

    }

    if (tpl_sid >= 0 && (size_t)tpl_sid < mod->struct_count &&

        mod->structs[tpl_sid].is_instance &&

        mod->structs[tpl_sid].template_sid >= 0)

        tpl_sid = mod->structs[tpl_sid].template_sid;

    if (tpl_sid < 0 || (size_t)tpl_sid >= mod->struct_count ||

        mod->structs[tpl_sid].type_param_count == 0)

        return result;

    size_t gcount = s_generic_impl_count;

    for (size_t gi = 0; gi < gcount; gi++) {

        RsGenericImplTpl *tpl = &s_generic_impls[gi];

        if (tpl->is_enum || tpl->struct_id != tpl_sid || tpl->trait_name)

            continue;

        if (tpl->tp_count == 0 || tpl->tp_count > 8) continue;

        RsParser ip = tpl->body_start;

        ip.mod = mod;

        if (ip.lex.cur.kind != RS_TOK_LBRACE) continue;

        int scan_saved_mod = s_parse_module_id;

        s_parse_module_id = tpl->module_id;

        advance(&ip);

        int depth = 1;

        bool sig_found = false;

        RsTypeKind ptypes[8];

        int psids[8];

        size_t pcount = 0;

        while (cur(&ip)->kind != RS_TOK_EOF && depth > 0) {

            if (depth == 1) {

                int item_enabled = 1;

                (void)parse_attrs(&ip, &item_enabled);

                if (!item_enabled) {

                    int pdepth = 0, bdepth = 0;

                    while (cur(&ip)->kind != RS_TOK_EOF) {

                        RsTokKind k = cur(&ip)->kind;

                        if (k == RS_TOK_LPAREN) pdepth++;

                        else if (k == RS_TOK_RPAREN && pdepth > 0) pdepth--;

                        else if (k == RS_TOK_LBRACKET) bdepth++;

                        else if (k == RS_TOK_RBRACKET && bdepth > 0) bdepth--;

                        if (pdepth == 0 && bdepth == 0 && k == RS_TOK_LBRACE) {

                            int bd = 1;

                            advance(&ip);

                            while (bd > 0 && cur(&ip)->kind != RS_TOK_EOF) {

                                if (cur(&ip)->kind == RS_TOK_LBRACE) bd++;

                                else if (cur(&ip)->kind == RS_TOK_RBRACE) bd--;

                                advance(&ip);

                            }

                            break;

                        }

                        if (pdepth == 0 && bdepth == 0 && k == RS_TOK_SEMI) {

                            advance(&ip);

                            break;

                        }

                        advance(&ip);

                    }

                    continue;

                }

                bool qual = true;

                while (qual && cur(&ip)->kind == RS_TOK_ID) {

                    const char *t = cur(&ip)->text;

                    size_t tl = cur(&ip)->text_len;

                    if (tl == 3 && memcmp(t, "pub", 3) == 0) {

                        advance(&ip);

                        if (cur(&ip)->kind == RS_TOK_LPAREN)

                            assoc_skip_paren_group(&ip);

                    } else if ((tl == 5 && memcmp(t, "const", 5) == 0) ||

                               (tl == 5 && memcmp(t, "async", 5) == 0) ||

                               (tl == 6 && memcmp(t, "unsafe", 6) == 0) ||

                               (tl == 7 && memcmp(t, "default", 7) == 0)) {

                        advance(&ip);

                    } else if (tl == 6 && memcmp(t, "extern", 6) == 0) {

                        advance(&ip);

                        if (cur(&ip)->kind == RS_TOK_STR) advance(&ip);

                    } else {

                        qual = false;

                    }

                }

            }

            if (cur(&ip)->kind == RS_TOK_LBRACE) {

                depth++;

                advance(&ip);

                continue;

            }

            if (cur(&ip)->kind == RS_TOK_RBRACE) {

                depth--;

                advance(&ip);

                continue;

            }

            if (depth != 1 || cur(&ip)->kind != RS_TOK_FN) {

                advance(&ip);

                continue;

            }

            advance(&ip);

            if (cur(&ip)->kind != RS_TOK_ID) continue;

            const char *mn = cur(&ip)->text;

            size_t mnl = cur(&ip)->text_len;

            advance(&ip);

            if (mnl != method_len || memcmp(mn, method_name, method_len) != 0)

                continue;

            if (cur(&ip)->kind == RS_TOK_LT) {

                assoc_skip_angle_group(&ip);

                continue;

            }

            if (cur(&ip)->kind != RS_TOK_LPAREN) continue;

            advance(&ip);

            const RsTypeParam *saved_tps = s_active_tps;

            size_t saved_tpc = s_active_tp_count;

            bool saved_subst = s_active_subst;

            int saved_mod = s_parse_module_id;

            const char *saved_self = s_impl_self_name;

            size_t saved_self_len = s_impl_self_len;

            s_active_tps = tpl->tps;

            s_active_tp_count = tpl->tp_count;

            s_active_subst = false;

            s_parse_module_id = tpl->module_id;

            s_impl_self_name = mod->structs[tpl->struct_id].name;

            s_impl_self_len = mod->structs[tpl->struct_id].name_len;

            bool ok = true;

            while (cur(&ip)->kind != RS_TOK_RPAREN &&

                   cur(&ip)->kind != RS_TOK_EOF) {

                int param_enabled = 1;

                (void)parse_attrs(&ip, &param_enabled);

                if (!param_enabled) {

                    int pdepth = 0;

                    while (cur(&ip)->kind != RS_TOK_EOF) {

                        RsTokKind k = cur(&ip)->kind;

                        if (k == RS_TOK_LPAREN) pdepth++;

                        else if (k == RS_TOK_RPAREN) {

                            if (pdepth == 0) break;

                            pdepth--;

                        }

                        if (pdepth == 0 && k == RS_TOK_COMMA) break;

                        advance(&ip);

                    }

                    if (cur(&ip)->kind == RS_TOK_COMMA) advance(&ip);

                    continue;

                }

                if (cur(&ip)->kind == RS_TOK_AMP) {

                    advance(&ip);

                    if (cur(&ip)->kind == RS_TOK_LABEL) advance(&ip);

                    if (cur(&ip)->kind == RS_TOK_MUT) advance(&ip);

                }

                if (cur(&ip)->kind != RS_TOK_ID) { ok = false; break; }

                const char *pn = cur(&ip)->text;

                size_t pnl = cur(&ip)->text_len;

                advance(&ip);

                if (pnl == 4 && memcmp(pn, "self", 4) == 0) {

                    if (cur(&ip)->kind == RS_TOK_COLON) {

                        advance(&ip);

                        int sid = -1;

                        (void)parse_type_full(&ip, &sid, NULL, NULL, NULL);

                    }

                } else {

                    if (cur(&ip)->kind == RS_TOK_COLON) {

                        advance(&ip);

                        int sid = -1;

                        RsTypeKind pty = parse_type_full(&ip, &sid, NULL, NULL, NULL);

                        if (pcount < 8) {

                            ptypes[pcount] = pty;

                            psids[pcount] = sid;

                            pcount++;

                        }

                    } else {

                        ok = false;

                        break;

                    }

                }

                if (cur(&ip)->kind == RS_TOK_COMMA) advance(&ip);

                else break;

            }

            s_active_tps = saved_tps;

            s_active_tp_count = saved_tpc;

            s_active_subst = saved_subst;

            s_parse_module_id = saved_mod;

            s_impl_self_name = saved_self;

            s_impl_self_len = saved_self_len;

            if (!ok) continue;

            sig_found = true;

            break;

        }

        s_parse_module_id = scan_saved_mod;

        if (!sig_found) continue;

        RsTypeKind targs[8];

        int tsids[8];

        bool assigned[8] = {0};

        for (size_t k = 0; k < tpl->tp_count; k++) {

            targs[k] = RS_TY_UNKNOWN;

            tsids[k] = -1;

        }

        for (size_t ai = 0; ai < arg_count && ai < pcount; ai++)

            assoc_unify_type(mod, ptypes[ai], psids[ai],

                             arg_types[ai], arg_sids[ai],

                             targs, tsids, assigned, tpl->tp_count, 0);

        bool all = true;

        for (size_t k = 0; k < tpl->tp_count; k++)

            if (!tpl->tps[k].is_const && !assigned[k]) all = false;

        if (!all) continue;

        RsTypeKind sa[8];

        int sas[8];

        size_t sconst[8] = {0};

        size_t nfull = mod->structs[tpl_sid].type_param_count;

        if (nfull != tpl->tp_count) continue;

        for (size_t k = 0; k < nfull; k++) {

            sa[k] = targs[k];

            sas[k] = tsids[k];

        }

        int inst = rs_intern_generic_struct_n(mod, tpl_sid, sa, sas, sconst,

                                              nfull, tpl->body_start.lex.cur.span);

        if (inst >= 0 && (size_t)inst < mod->struct_count) {

            rs_activate_struct_instance_force(mod, inst);

            const RsStructDef *isd = &mod->structs[inst];

            size_t flen = isd->name_len + 2 + method_len;

            if (flen < 1024) {

                char fname[1024];

                memcpy(fname, isd->name, isd->name_len);

                fname[isd->name_len] = '_';

                fname[isd->name_len + 1] = '_';

                memcpy(fname + isd->name_len + 2, method_name, method_len);

                for (size_t fi = 0; fi < mod->fn_count; fi++) {

                    if (mod->fns[fi].type_param_count > 0) continue;

                    if (mod->fns[fi].name_len == flen &&

                        memcmp(mod->fns[fi].name, fname, flen) == 0) {

                        result = 1;

                        if (out_fn_idx) *out_fn_idx = (int)fi;

                        break;

                    }

                }

            }

        }

    }

    return result;

}



static void activate_struct_instance(RsModule *mod, int sid) {

    if (!mod || sid < 0 || (size_t)sid >= mod->struct_count) return;

    RsStructDef *sd = &mod->structs[sid];

    if (!sd->is_instance || sd->template_sid < 0) return;

    if (sd->instantiating || (sd->field_count > 0 && !sd->fields)) return;

    if (!sd->active_used) sd->active_used = true;

    if (sd->impls_activated) return;

    sd->impls_activated = true;

    int tpl_sid = sd->template_sid;

    size_t an = sd->template_arg_count;

    if (an > 8) an = 8;

    RsTypeKind a[8];

    int as[8];

    size_t ac[8] = {0};

    RsTypeKind ae[8];

    int aes[8];

    size_t al[8] = {0};

    size_t ai[8] = {0};

    for (size_t k = 0; k < an; k++) {

        a[k] = sd->template_args[k];

        as[k] = sd->template_arg_sids[k];

        ac[k] = sd->template_const_args[k];

        ae[k] = sd->template_arg_elem_types[k];

        aes[k] = sd->template_arg_elem_sids[k];

        al[k] = sd->template_arg_array_lens[k];

        ai[k] = sd->template_arg_array_inner_lens[k];

    }

    const char *nm = sd->name;

    size_t nml = sd->name_len;

    bool symbolic = false;

    for (size_t k = 0; k < an; k++) {

        if (type_has_symbolic_params(mod, a[k], as[k], 0) ||

            (a[k] == RS_TY_ARRAY &&

             (rs_type_is_unresolved(ae[k]) ||

              type_has_symbolic_params(mod, ae[k], aes[k], 0)))) {

            symbolic = true;

            break;

        }

    }

    if (!symbolic) {

        int saved_emit = s_active_emit_module;

        if (s_active_emit_module < 0 && s_mg.lower_crate >= 0 &&

            s_mg.lower_crate < s_mg.crate_count) {

            int lroot = s_mg.crates[s_mg.lower_crate].root_module;

            if (lroot >= 0) s_active_emit_module = lroot;

        }

        set_last_arg_meta(ae, aes, al, ai, an);

        instantiate_generic_impls(mod, tpl_sid, false, nm, nml, a, as, ac, an);

        s_active_emit_module = saved_emit;

    }

    if (sid < (int)mod->struct_count && mod->structs[sid].field_count > 0) {

        size_t fc = mod->structs[sid].field_count;

        for (size_t i = 0; i < fc; i++) {

            RsStructField f = mod->structs[sid].fields[i];

            activate_type_tree(mod, f.type, f.struct_id, f.elem_type,

                               f.elem_struct_id, f.array_len, 0);

        }

    }

    for (size_t k = 0; k < an; k++)

        activate_type_tree(mod, a[k], as[k], ae[k], aes[k], al[k], 0);

}



void rs_activate_struct_instance(RsModule *mod, int sid) {

    activate_struct_instance(mod, sid);

}

void rs_activate_enum_instance(RsModule *mod, int eid) {

    if (!mod || eid < 0 || (size_t)eid >= mod->enum_count) return;

    if (!mod->enums[eid].is_instance) return;

    instantiate_generic_impls_for_existing_enums(mod, eid);

}



void rs_activate_struct_instance_force(RsModule *mod, int sid) {

    if (!mod || sid < 0 || (size_t)sid >= mod->struct_count) return;

    RsStructDef *sd = &mod->structs[sid];

    if (!sd->is_instance || sd->template_sid < 0) return;

    if (sd->instantiating || (sd->field_count > 0 && !sd->fields)) return;

    sd->active_used = true;

    sd->impls_activated = false;

    activate_struct_instance(mod, sid);

}



static void activate_type_tree(RsModule *mod, RsTypeKind ty, int sid,

                               RsTypeKind ety, int esid, size_t alen,

                               int depth) {

    if (!mod || depth > 12) return;

    (void)alen;

    if (ty == RS_TY_STRUCT && sid >= 0 && (size_t)sid < mod->struct_count) {

        activate_struct_instance(mod, sid);

        return;

    }

    if (ty == RS_TY_ARRAY) {

        activate_type_tree(mod, ety, esid, RS_TY_INFER, -1, 0, depth + 1);

        return;

    }

    if (ty == RS_TY_SLICE && sid >= 0 && (size_t)sid < mod->slice_count) {

        RsSliceDef sl = mod->slices[sid];

        activate_type_tree(mod, sl.elem_type, sl.elem_struct_id,

                           RS_TY_INFER, -1, 0, depth + 1);

        return;

    }

    if (ty == RS_TY_PTR && sid >= 0 && (size_t)sid < mod->ptr_count &&

        !mod->ptrs[sid].is_fn) {

        RsPtrDef pd = mod->ptrs[sid];

        activate_type_tree(mod, pd.elem_type, pd.elem_struct_id,

                           RS_TY_INFER, -1, 0, depth + 1);

        return;

    }

    if (ty == RS_TY_DYN && sid >= 0 && (size_t)sid < mod->dyn_count) {

        const RsDynDef *dd = &mod->dyns[sid];

        for (size_t i = 0; i < dd->assoc_count; i++)

            activate_type_tree(mod, dd->assoc_types[i], dd->assoc_sids[i],

                               dd->assoc_elem_types[i],

                               dd->assoc_elem_sids[i],

                               dd->assoc_array_lens[i], depth + 1);

        return;

    }

}



static unsigned long long overload_name_code(const RsFn *f) {

    unsigned long long h = 1469598103934665603ULL;

    #define OV_MIX(v) do { h ^= (unsigned long long)(v); h *= 1099511628211ULL; } while (0)

    OV_MIX(f->span.line);

    OV_MIX(f->span.col);

    OV_MIX(f->param_count);

    OV_MIX(f->ret_type);

    OV_MIX(f->ret_struct_id);

    for (size_t pi = 0; pi < f->param_count; pi++) {

        OV_MIX(f->params[pi].type);

        OV_MIX(f->params[pi].struct_id);

        OV_MIX(f->params[pi].elem_type);

        OV_MIX(f->params[pi].elem_struct_id);

    }

    #undef OV_MIX

    return h & 0x7fffffffffffffffULL;

}



static void push_fn(RsModule *mod, RsFn fn) {

    fn.is_async = s_next_fn_async;

    s_next_fn_async = false;

    /* Trait impls for the same type can define the same type__method name

     * (for example Debug::fmt and Display::fmt). Keep the first concrete

     * definition when the signatures agree, but disambiguate overloaded

     * associated functions such as From::from for different source types. */

    for (size_t i = 0; i < mod->fn_count; i++) {

        if (mod->fns[i].name_len == fn.name_len &&

            memcmp(mod->fns[i].name, fn.name, fn.name_len) == 0) {

            const RsFn *ef = &mod->fns[i];

            bool same_sig = ef->param_count == fn.param_count &&

                            ef->ret_type == fn.ret_type &&

                            ef->ret_struct_id == fn.ret_struct_id;

            for (size_t pi = 0; same_sig && pi < fn.param_count; pi++) {

                if (ef->params[pi].type != fn.params[pi].type ||

                    ef->params[pi].struct_id != fn.params[pi].struct_id ||

                    ef->params[pi].elem_type != fn.params[pi].elem_type ||

                    ef->params[pi].elem_struct_id != fn.params[pi].elem_struct_id)

                    same_sig = false;

            }

            if (same_sig) return;

            /* Rename only the incoming overload. Renaming the definition that

             * is already there would invalidate call sites that were resolved

             * to its name before this one was parsed. */

            size_t srclen = fn.name_len;

            size_t pos = srclen;

            while (pos >= 2) {

                if (fn.name[pos - 2] == '_' && fn.name[pos - 1] == '_') {

                    pos -= 2;

                    break;

                }

                pos--;

            }

            if (pos >= 2 && pos < srclen) {

                char suffix[64];

                int sl = snprintf(suffix, sizeof(suffix), "__ov%llu",

                                  overload_name_code(&fn));

                if (sl > 0) {

                    size_t nlen = srclen + (size_t)sl;

                    char *nn = (char *)rs_alloc(&mod->arena, nlen + 1);

                    memcpy(nn, fn.name, pos);

                    memcpy(nn + pos, suffix, (size_t)sl);

                    memcpy(nn + pos + (size_t)sl, fn.name + pos, srclen - pos);

                    nn[nlen] = '\0';

                    /* Keep names unique if the same signature was renamed

                     * before (for example across repeated instantiation). */

                    for (int bump = 0; bump < 16; bump++) {

                        bool taken = false;

                        for (size_t k = 0; k < mod->fn_count; k++) {

                            if (mod->fns[k].name_len == nlen &&

                                memcmp(mod->fns[k].name, nn, nlen) == 0) {

                                taken = true;

                                break;

                            }

                        }

                        if (!taken) break;

                        int add = snprintf(nn + nlen, 16, "_%d", bump + 2);

                        if (add <= 0) break;

                        nlen += (size_t)add;

                    }

                    fn.name = nn;

                    fn.name_len = nlen;

                }

            }

            break;

        }

    }

    if (mod->fn_count == mod->fn_cap) {

        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;

        mod->fns = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));

        mod->fn_cap = ncap;

    }

    mod->fns[mod->fn_count++] = fn;

}



static int find_type_param(const RsTypeParam *tps, size_t count, const char *s, size_t len) {

    for (size_t i = 0; i < count; i++) {

        if (tps[i].len == len && memcmp(tps[i].name, s, len) == 0) return (int)i;

    }

    return -1;

}



static void resolve_trait_bound(RsTok token, const char **out,

                                size_t *out_len) {

    MgPath path;

    memset(&path, 0, sizeof(path));

    path.segs[0] = token.text;

    path.lens[0] = token.text_len;

    path.count = 1;

    RsMgResolved res;

    char err[160];

    err[0] = '\0';

    int rc = mg_lookup_path(s_parse_module_id, path.segs, path.lens, 1, &res,

                            err, sizeof(err));

    if (rc < 0)

        cf_micro_diag_error_at(token.span.line, token.span.col, "%s",

                               err[0] ? err : "invalid trait bound");

    if (rc > 0 && res.kind == RS_MG_ITEM_TRAIT) {

        *out = res.mangled;

        *out_len = res.mlen;

        return;

    }

    *out = token.text;

    *out_len = token.text_len;

}



static void rs_record_generic_method(RsModule *mod, const char *type_name,

                                     size_t type_len, const char *method_name,

                                     size_t method_len) {

    for (size_t i = 0; i < mod->generic_method_count; i++) {

        RsGenericMethod *gm = &mod->generic_methods[i];

        if (gm->type_len == type_len && gm->method_len == method_len &&

            memcmp(gm->type_name, type_name, type_len) == 0 &&

            memcmp(gm->method_name, method_name, method_len) == 0)

            return;

    }

    if (mod->generic_method_count == mod->generic_method_cap) {

        size_t ncap = mod->generic_method_cap ? mod->generic_method_cap * 2 : 8;

        mod->generic_methods = (RsGenericMethod *)realloc(

            mod->generic_methods, ncap * sizeof(RsGenericMethod));

        mod->generic_method_cap = ncap;

    }

    mod->generic_methods[mod->generic_method_count++] = (RsGenericMethod){

        type_name, type_len, method_name, method_len

    };

}



/* Parse `impl Fn/FnMut/FnOnce(args) -> Ret` in parameter position as an

 * anonymous type parameter carrying the callable signature. This lets the

 * monomorphizer specialize the callee per concrete closure/function argument. */

static void skip_impl_plus_bounds(RsParser *p) {

    while (match(p, RS_TOK_PLUS)) {

        int ad = 0, pd = 0, bd = 0;

        while (cur(p)->kind != RS_TOK_EOF) {

            RsTokKind k = cur(p)->kind;

            if (ad == 0 && pd == 0 && bd == 0 &&

                (k == RS_TOK_COMMA || k == RS_TOK_RPAREN || k == RS_TOK_PLUS))

                break;

            if (k == RS_TOK_LT) ad++;

            else if (k == RS_TOK_GT && ad > 0) ad--;

            else if (k == RS_TOK_SHR && ad > 0) ad = ad >= 2 ? ad - 2 : 0;

            else if (k == RS_TOK_LPAREN) pd++;

            else if (k == RS_TOK_RPAREN && pd > 0) pd--;

            else if (k == RS_TOK_LBRACKET) bd++;

            else if (k == RS_TOK_RBRACKET && bd > 0) bd--;

            advance(p);

        }

    }

}



static void parse_impl_fn_param(RsParser *p, RsTypeParam *tp) {

    expect(p, RS_TOK_IMPL);

    RsTok trait = expect(p, RS_TOK_ID);

    MgPath impl_path;

    memset(&impl_path, 0, sizeof(impl_path));

    if (impl_path.count < RS_MG_MAX_PATH) {

        impl_path.segs[impl_path.count] = trait.text;

        impl_path.lens[impl_path.count] = trait.text_len;

        impl_path.count++;

    }

    while (match(p, RS_TOK_COLONCOLON)) {

        if (cur(p)->kind == RS_TOK_ID) {

            trait = *cur(p);

            if (impl_path.count < RS_MG_MAX_PATH) {

                impl_path.segs[impl_path.count] = trait.text;

                impl_path.lens[impl_path.count] = trait.text_len;

                impl_path.count++;

            }

        }

        advance(p);

    }

    RsMgResolved ires;

    char ierr[160];

    ierr[0] = '\0';

    int irc = mg_lookup_path(s_parse_module_id, impl_path.segs,

                             impl_path.lens, impl_path.count, &ires,

                             ierr, sizeof(ierr));

    if (irc > 0 && ires.kind == RS_MG_ITEM_TRAIT) {

        tp->trait_bound = ires.mangled;

        tp->trait_bound_len = ires.mlen;

    } else {

        tp->trait_bound = trait.text;

        tp->trait_bound_len = trait.text_len;

    }

    tp->default_type = RS_TY_INFER;

    tp->default_sid = -1;

    tp->fn_ret_type = RS_TY_VOID;

    tp->fn_ret_sid = -1;

    if (cur(p)->kind == RS_TOK_LT) {

        int depth = 1;

        advance(p);

        while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

            if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

                memcmp(cur(p)->text, "Item", 4) == 0) {

                advance(p);

                if (match(p, RS_TOK_EQ)) {

                    bool saved_sig = s_in_fn_bound_sig;

                    s_in_fn_bound_sig = true;

                    tp->iter_item_type = parse_type_full(p, &tp->iter_item_sid,

                                                         NULL, NULL, NULL);

                    s_in_fn_bound_sig = saved_sig;

                    tp->has_iter_item = true;

                }

                continue;

            }

            if (cur(p)->kind == RS_TOK_LT) depth++;

            else if (cur(p)->kind == RS_TOK_GT) depth--;

            else if (cur(p)->kind == RS_TOK_SHR) {

                if (depth >= 2) depth -= 2;

                else {

                    p->lex.cur.kind = RS_TOK_GT;

                    p->lex.cur.text_len = 1;

                    depth = 0;

                    break;

                }

            }

            advance(p);

        }

    }

    bool is_fn = (trait.text_len == 2 && memcmp(trait.text, "Fn", 2) == 0) ||

                 (trait.text_len == 5 && memcmp(trait.text, "FnMut", 5) == 0) ||

                 (trait.text_len == 6 && memcmp(trait.text, "FnOnce", 6) == 0);

    if (!is_fn) {

        if (match(p, RS_TOK_LPAREN)) {

            int depth = 1;

            while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {

                if (cur(p)->kind == RS_TOK_LPAREN) depth++;

                else if (cur(p)->kind == RS_TOK_RPAREN) depth--;

                advance(p);

            }

        }

        if (match(p, RS_TOK_ARROW))

            (void)parse_type_full(p, NULL, NULL, NULL, NULL);

        skip_impl_plus_bounds(p);

        return;

    }

    if (!match(p, RS_TOK_LPAREN)) {

        skip_impl_plus_bounds(p);

        return;

    }

    while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_LABEL) {

            advance(p);

            if (!match(p, RS_TOK_COMMA)) break;

            continue;

        }

        int sid = -1;

        bool saved = s_in_fn_bound_sig;

        s_in_fn_bound_sig = true;

        RsTypeKind ty = parse_type_full(p, &sid, NULL, NULL, NULL);

        s_in_fn_bound_sig = saved;

        if (tp->fn_arg_count < 4) {

            tp->fn_arg_types[tp->fn_arg_count] = ty;

            tp->fn_arg_sids[tp->fn_arg_count] = sid;

            tp->fn_arg_count++;

        }

        if (!match(p, RS_TOK_COMMA)) break;

    }

    expect(p, RS_TOK_RPAREN);

    tp->has_fn_sig = true;

    if (match(p, RS_TOK_ARROW)) {

        bool saved = s_in_fn_bound_sig;

        s_in_fn_bound_sig = true;

        tp->fn_ret_type = parse_type_full(p, &tp->fn_ret_sid, NULL, NULL, NULL);

        s_in_fn_bound_sig = saved;

    }

    skip_impl_plus_bounds(p);

}



static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,

                                 const char *prefix, size_t prefix_len) {

    int saved_import_scope = s_parse_import_scope;

    int new_import_scope = ++s_next_parse_import_scope;

    ensure_import_scope_parent(new_import_scope);

    s_import_scope_parent[new_import_scope] = saved_import_scope;

    s_parse_import_scope = new_import_scope;

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "unsafe", 6) == 0)

        advance(p);

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

        memcmp(cur(p)->text, "async", 5) == 0) {

        s_next_fn_async = true;

        advance(p);

    }

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

        memcmp(cur(p)->text, "extern", 6) == 0) {

        advance(p);

        if (cur(p)->kind == RS_TOK_STR) advance(p);

    }

    RsTok fn_tok = expect(p, RS_TOK_FN);

    RsTok name = expect(p, RS_TOK_ID);

    RsTypeParam tps[8];

    size_t tp_count = 0;

    const RsTypeParam *saved_item_tps = s_active_tps;

    size_t saved_item_tpc = s_active_tp_count;

    if (match(p, RS_TOK_LT)) {

        /* Pre-scan names (as in parse_type_param_list) so early bounds

         * can reference later parameters symbolically. */

        size_t prescan_count = 0;

        {

            RsLexer lx = p->lex;

            int depth = 1;

            bool seg_start = true;

            bool seg_const = false;

            while (depth > 0 && lx.cur.kind != RS_TOK_EOF) {

                if (depth == 1 && seg_start) {

                    if (lx.cur.kind == RS_TOK_LABEL) {

                        seg_start = false;

                    } else if (lx.cur.kind == RS_TOK_CONST) {

                        seg_const = true;

                    } else if (lx.cur.kind == RS_TOK_ID && prescan_count < 8) {

                        tps[prescan_count].name = lx.cur.text;

                        tps[prescan_count].len = lx.cur.text_len;

                        tps[prescan_count].is_const = seg_const;

                        prescan_count++;

                        seg_start = false;

                        seg_const = false;

                    } else {

                        seg_start = false;

                    }

                }

                RsTokKind k = lx.cur.kind;

                rs_lex_next(&lx);

                if (k == RS_TOK_LT) depth++;

                else if (k == RS_TOK_GT) depth--;

                else if (k == RS_TOK_SHR) { depth -= 2; if (depth < 0) depth = 0; }

                else if (k == RS_TOK_COMMA && depth == 1) {

                    seg_start = true;

                    seg_const = false;

                }

            }

        }

        if (prescan_count > 0) {

            s_active_tps = tps;

            s_active_tp_count = prescan_count;

        }

        for (;;) {

            if (cur(p)->kind == RS_TOK_GT || cur(p)->kind == RS_TOK_SHR) break;

            if (cur(p)->kind == RS_TOK_HASH) {

                int gen = 1;

                (void)parse_attrs(p, &gen);

                continue;

            }

            if (match(p, RS_TOK_LABEL)) {

                if (match(p, RS_TOK_COLON)) {

                    int ldepth = 0;

                    while (cur(p)->kind != RS_TOK_EOF) {

                        if (ldepth == 0 &&

                            (cur(p)->kind == RS_TOK_COMMA ||

                             cur(p)->kind == RS_TOK_GT))

                            break;

                        if (cur(p)->kind == RS_TOK_LT) ldepth++;

                        else if (cur(p)->kind == RS_TOK_GT && ldepth > 0) ldepth--;

                        advance(p);

                    }

                }

                if (!match(p, RS_TOK_COMMA)) break;

                if (cur(p)->kind == RS_TOK_GT) break;

                continue;

            }

            if (tp_count >= 8) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "too many type parameters (max 8)");

            }

            if (match(p, RS_TOK_CONST)) {

                RsTok np = expect(p, RS_TOK_ID);

                expect(p, RS_TOK_COLON);

                (void)parse_type(p, NULL);

                RsTypeParam cparam;

                memset(&cparam, 0, sizeof(cparam));

                cparam.name = np.text;

                cparam.len = np.text_len;

                cparam.is_const = true;

                cparam.default_type = RS_TY_INFER;

                cparam.default_sid = -1;

                cparam.fn_ret_type = RS_TY_INFER;

                cparam.fn_ret_sid = -1;

                tps[tp_count++] = cparam;

                if (!match(p, RS_TOK_COMMA)) break;

                continue;

            }

            RsTok tp = expect(p, RS_TOK_ID);

            RsTypeParam tparam;

            memset(&tparam, 0, sizeof(tparam));

            tparam.name = tp.text;

            tparam.len = tp.text_len;

            tparam.default_type = RS_TY_INFER;

            tparam.default_sid = -1;

            tparam.fn_ret_type = RS_TY_INFER;

            tparam.fn_ret_sid = -1;

            if (match(p, RS_TOK_COLON)) {

                parse_generic_param_bounds(p, &tparam);

            }

            tps[tp_count++] = tparam;

            if (!match(p, RS_TOK_COMMA)) break;

        }

        expect(p, RS_TOK_GT);

    }

    s_active_tps = saved_item_tps;

    s_active_tp_count = saved_item_tpc;

    expect(p, RS_TOK_LPAREN);

    size_t explicit_tp_count = tp_count;



    const RsTypeParam *saved_fn_tps = s_active_fn_tps;

    size_t saved_fn_tp_count = s_active_fn_tp_count;

    if (tp_count > 0) {

        s_active_fn_tps = tps;

        s_active_fn_tp_count = tp_count;

    } else {

        s_active_fn_tps = NULL;

        s_active_fn_tp_count = 0;

    }



    RsParam tmp[64];

    size_t param_count = 0;

    RsStmt *prologue[64];

    size_t prologue_count = 0;

    if (cur(p)->kind != RS_TOK_RPAREN) {

        for (;;) {

            int param_enabled = 1;

            (void)parse_attrs(p, &param_enabled);

            if (!param_enabled) {

                int pd = 0, ad = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    RsTokKind pk = cur(p)->kind;

                    if (pd == 0 && ad == 0 &&

                        (pk == RS_TOK_COMMA || pk == RS_TOK_RPAREN))

                        break;

                    if (pk == RS_TOK_LPAREN) pd++;

                    else if (pk == RS_TOK_RPAREN && pd > 0) pd--;

                    else if (pk == RS_TOK_LT) ad++;

                    else if (pk == RS_TOK_GT && ad > 0) ad--;

                    else if (pk == RS_TOK_SHR && ad > 0)

                        ad = ad >= 2 ? ad - 2 : 0;

                    advance(p);

                }

                if (match(p, RS_TOK_COMMA)) {

                    if (cur(p)->kind == RS_TOK_RPAREN) break;

                    continue;

                }

                break;

            }

            if (param_count >= 64) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "too many parameters (max 64)");

            }

            bool is_ref = match(p, RS_TOK_AMP);

            (void)match(p, RS_TOK_LABEL);

            bool is_mut = match(p, RS_TOK_MUT);

            RsSpan pspan = cur(p)->span;

            const char *destr_names[32];

            size_t destr_lens[32];

            bool destr_mut[32];

            bool destr_is_field[32];

            const char *destr_fields[32];

            size_t destr_field_lens[32];

            size_t destr_count = 0;

            bool is_destr = false;

            bool destr_tuple_syntax = false;

            bool destr_struct_syntax = false;

            if (match(p, RS_TOK_LPAREN)) {

                destr_tuple_syntax = true;

            } else if (cur(p)->kind == RS_TOK_ID) {

                RsLexer lx = p->lex;

                rs_lex_next(&lx);

                if (lx.cur.kind == RS_TOK_LPAREN) {

                    advance(p);

                    advance(p);

                    destr_tuple_syntax = true;

                } else if (lx.cur.kind == RS_TOK_LBRACE) {

                    advance(p);

                    advance(p);

                    destr_struct_syntax = true;

                }

            }

            if (destr_tuple_syntax) {

                is_destr = true;

                while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {

                    if (destr_count >= 32) {

                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                               "too many tuple pattern bindings (max 32)");

                    }

                    (void)match(p, RS_TOK_AMP);

                    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&

                        memcmp(cur(p)->text, "ref", 3) == 0)

                        advance(p);

                    destr_mut[destr_count] = match(p, RS_TOK_MUT);

                    RsTok bt = expect(p, RS_TOK_ID);

                    destr_names[destr_count] = bt.text;

                    destr_lens[destr_count] = bt.text_len;

                    destr_is_field[destr_count] = false;

                    destr_fields[destr_count] = NULL;

                    destr_field_lens[destr_count] = 0;

                    destr_count++;

                    if (!match(p, RS_TOK_COMMA)) break;

                }

                expect(p, RS_TOK_RPAREN);

            }

            if (destr_struct_syntax) {

                is_destr = true;

                while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

                    if (match(p, RS_TOK_DOTDOT)) {
                        if (!match(p, RS_TOK_COMMA)) break;
                        continue;
                    }
                    RsTok ft = expect(p, RS_TOK_ID);
                    RsTok st = ft;
                    if (match(p, RS_TOK_COLON)) {
                        (void)match(p, RS_TOK_AMP);
                        destr_mut[destr_count] = match(p, RS_TOK_MUT);
                        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 && memcmp(cur(p)->text, "ref", 3) == 0) { advance(p); (void)match(p, RS_TOK_MUT); }
                        st = expect(p, RS_TOK_ID);
                    } else {
                        destr_mut[destr_count] = false;
                    }
                    if (destr_count >= 32) {
                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                               "too many struct pattern bindings (max 32)");
                    }
                    destr_names[destr_count] = st.text;
                    destr_lens[destr_count] = st.text_len;
                    destr_is_field[destr_count] = true;
                    destr_fields[destr_count] = ft.text;
                    destr_field_lens[destr_count] = ft.text_len;
                    destr_count++;
                    if (!match(p, RS_TOK_COMMA)) break;
                }
                expect(p, RS_TOK_RBRACE);
            }

            bool unnamed_param = false;

            RsTok pname;

            if (is_destr) {

                char *pn = (char *)rs_alloc(&p->mod->arena, 32);

                int pnl = snprintf(pn, 32, "_rs_dp_%zu", ++s_closure_seq);

                pname = (RsTok){ .kind = RS_TOK_ID, .span = pspan, .text = pn,

                                 .text_len = (size_t)pnl };

            } else {

                RsLexer ulx = p->lex;

                rs_lex_next(&ulx);

                if (cur(p)->kind == RS_TOK_ID &&
                    !(cur(p)->text_len == 4 &&
                      memcmp(cur(p)->text, "self", 4) == 0) &&
                    (ulx.cur.kind == RS_TOK_COMMA ||
                     ulx.cur.kind == RS_TOK_RPAREN)) {
                    /* Unnamed parameter (trait declarations):
                     * `fn quux(u8)` — the tokens are a type. */
                    unnamed_param = true;
                    char *pn = (char *)rs_alloc(&p->mod->arena, 32);
                    int pnl = snprintf(pn, 32, "_rs_arg_%zu", ++s_closure_seq);
                    pname = (RsTok){ .kind = RS_TOK_ID, .span = pspan, .text = pn,
                                     .text_len = (size_t)pnl };
                } else {
                    /* `ref x: T` / `ref mut x: T` param patterns. */

                    if (cur(p)->kind == RS_TOK_ID &&

                        cur(p)->text_len == 3 &&

                        memcmp(cur(p)->text, "ref", 3) == 0) {

                        advance(p);

                        (void)match(p, RS_TOK_MUT);

                    }

                    pname = expect(p, RS_TOK_ID);
                }

            }

            int psid = -1, pesid = -1;

            RsTypeKind pty = RS_TY_INFER, pety = RS_TY_INFER;

            size_t palen = 0, painner = 0, palen_param1 = 0;

            const char *ptp = NULL;

            size_t ptp_len = 0;

            if (!unnamed_param && prefix && param_count == 0 &&

                pname.text_len == 4 && memcmp(pname.text, "self", 4) == 0) {

                int sid = rs_find_struct(p->mod, prefix, prefix_len);

                int eid = rs_find_enum(p->mod, prefix, prefix_len);

                RsTypeKind prim = rs_parse_type_name(prefix, prefix_len);

                if (sid >= 0) { pty = RS_TY_STRUCT; psid = sid; }

                else if (eid >= 0) { pty = RS_TY_ENUM; psid = eid; }

                else if (prim != RS_TY_INFER) { pty = prim; psid = -1; }

                else if (prefix_len == 3 && memcmp(prefix, "str", 3) == 0) {

                    pty = RS_TY_SLICE;

                    psid = rs_intern_slice(p->mod, RS_TY_U8, -1, false);

                } else if (s_active_tps && rs_active_tp_index(prefix, prefix_len) >= 0) {

                    /* Blanket impl self type: one of the impl's type params. */
                    pty = RS_TY_INFER;

                    psid = rs_type_param_sid(
                        (size_t)rs_active_tp_index(prefix, prefix_len));

                } else if (tuple_self_lookup(prefix, prefix_len, &pty, &psid)) {
                    /* Tuple impl self type: registered concrete tuple. */
                } else {

                    cf_micro_diag_error_at(pname.span.line, pname.span.col,

                                           "unknown impl type '%.*s'",

                                           (int)prefix_len, prefix);

                }

                if (match(p, RS_TOK_COLON)) {

                    /* Keep the receiver name bound to the impl type, but

                     * recognize Pin<&mut Self>/&mut Self as mutable receivers. */

                    RsLexer slx = p->lex;

                    bool type_ref = false;

                    bool type_mut_ref = false;

                    if (slx.cur.kind == RS_TOK_AMP) {

                        type_ref = true;

                        rs_lex_next(&slx);

                        if (slx.cur.kind == RS_TOK_LABEL) rs_lex_next(&slx);

                        if (slx.cur.kind == RS_TOK_MUT) type_mut_ref = true;

                    }

                    int tmp_sid = -1;

                    RsTypeKind tmp_elem = RS_TY_INFER;

                    int tmp_esid = -1;

                    size_t tmp_len = 0;

                    (void)parse_type_full(p, &tmp_sid, &tmp_elem, &tmp_esid,

                                          &tmp_len);

                    if (type_ref) is_ref = true;

                    if (type_mut_ref) {

                        is_ref = true;

                        is_mut = true;

                    }

                }

            } else {

                if (unnamed_param) {

                    pty = parse_type_full_ex(p, &psid, &pety, &pesid, &palen, &painner);

                } else {

                expect(p, RS_TOK_COLON);

                {

                    RsLexer rlx = p->lex;

                    bool type_ref = false;

                    bool mut_ref = false;

                    if (rlx.cur.kind == RS_TOK_AMP) {

                        type_ref = true;

                        rs_lex_next(&rlx);

                        if (rlx.cur.kind == RS_TOK_LABEL) rs_lex_next(&rlx);

                        if (rlx.cur.kind == RS_TOK_MUT) mut_ref = true;

                    }

                    if (type_ref) is_ref = true;

                    if (mut_ref) is_mut = true;

                    if (cur(p)->kind == RS_TOK_AMP) {

                        RsLexer ilx = p->lex;

                        rs_lex_next(&ilx);

                        if (ilx.cur.kind == RS_TOK_LABEL) rs_lex_next(&ilx);

                        if (ilx.cur.kind == RS_TOK_MUT) rs_lex_next(&ilx);

                        if (ilx.cur.kind == RS_TOK_IMPL) {

                            advance(p);

                            (void)match(p, RS_TOK_LABEL);

                            (void)match(p, RS_TOK_MUT);

                        }

                    }

                }

                bool matched_tp_ref = false;

                if (tp_count > 0 && cur(p)->kind == RS_TOK_AMP) {

                    RsLexer saved_lx = p->lex;

                    advance(p);

                    (void)match(p, RS_TOK_LABEL);

                    (void)match(p, RS_TOK_MUT);

                    if (cur(p)->kind == RS_TOK_ID &&

                        find_type_param(tps, tp_count, cur(p)->text,

                                        cur(p)->text_len) >= 0) {

                        ptp = cur(p)->text;

                        ptp_len = cur(p)->text_len;

                        pty = RS_TY_INFER;

                        advance(p);

                        matched_tp_ref = true;

                    } else {

                        p->lex = saved_lx;

                    }

                }

                if (matched_tp_ref) {

                } else if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&

                    find_type_param(tps, tp_count, cur(p)->text, cur(p)->text_len) >= 0) {

                    ptp = cur(p)->text;

                    ptp_len = cur(p)->text_len;

                    pty = RS_TY_INFER;

                    advance(p);

                    if (match(p, RS_TOK_COLONCOLON)) {

                        ptp = NULL;

                        ptp_len = 0;

                        while (cur(p)->kind == RS_TOK_ID) {

                            advance(p);

                            if (!match(p, RS_TOK_COLONCOLON)) break;

                        }

                        skip_angle_args_if_any(p);

                    }

                } else if (cur(p)->kind == RS_TOK_IMPL) {

                    char *synth = (char *)rs_alloc(&p->mod->arena, 32);

                    int synlen = snprintf(synth, 32, "__impl_fn_%zu", tp_count);

                    RsTypeParam itp;

                    memset(&itp, 0, sizeof(itp));

                    itp.name = synth;

                    itp.len = (size_t)synlen;

                    itp.default_type = RS_TY_INFER;

                    itp.default_sid = -1;

                    parse_impl_fn_param(p, &itp);

                    bool impl_is_fn =

                        itp.trait_bound &&

                        ((itp.trait_bound_len == 2 &&

                          memcmp(itp.trait_bound, "Fn", 2) == 0) ||

                         (itp.trait_bound_len == 5 &&

                          memcmp(itp.trait_bound, "FnMut", 5) == 0) ||

                         (itp.trait_bound_len == 6 &&

                          memcmp(itp.trait_bound, "FnOnce", 6) == 0));

                    if (impl_is_fn && itp.has_fn_sig) {

                        int did = rs_intern_dyn_ex(

                            p->mod, itp.trait_bound, itp.trait_bound_len,

                            false, true, itp.fn_arg_types, itp.fn_arg_sids,

                            itp.fn_arg_count, itp.fn_ret_type, itp.fn_ret_sid);

                        pty = RS_TY_DYN;

                        psid = did;

                    } else {

                        if (tp_count >= 8) {

                            cf_micro_diag_error_at(cur(p)->span.line,

                                                   cur(p)->span.col,

                                                   "too many type parameters (max 8)");

                        }

                        tps[tp_count++] = itp;

                        s_active_fn_tps = tps;

                        s_active_fn_tp_count = tp_count;

                        ptp = synth;

                        ptp_len = (size_t)synlen;

                        pty = RS_TY_INFER;

                        psid = rs_type_param_sid(tp_count - 1);

                    }

                } else {

                    pty = parse_type_full_ex(p, &psid, &pety, &pesid, &palen, &painner);

                }

                }

            }

            if (is_destr) {

                for (size_t di = 0; di < destr_count; di++) {

                    if (destr_lens[di] == 1 && destr_names[di][0] == '_') continue;

                    RsExpr *pref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, pspan);

                    pref->u.var.name = pname.text;

                    pref->u.var.len = pname.text_len;

                    pref->struct_id = -1;

                    RsExpr *idx;
                    if (destr_is_field[di]) {
                        idx = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, pspan);
                        idx->u.field.base = pref;
                        idx->u.field.name = destr_fields[di];
                        idx->u.field.name_len = destr_field_lens[di];
                    } else {
                        idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, pspan);
                        idx->u.tuple_index.base = pref;
                        idx->u.tuple_index.index = di;
                        idx->u.tuple_index.implicit_for = true;
                    }
                    idx->struct_id = -1;

                    RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, pspan);

                    bs->u.let_s.is_mut = destr_mut[di];

                    bs->u.let_s.name = destr_names[di];

                    bs->u.let_s.name_len = destr_lens[di];

                    bs->u.let_s.type = RS_TY_INFER;

                    bs->u.let_s.struct_id = -1;

                    bs->u.let_s.init = idx;

                    if (prologue_count < 64) prologue[prologue_count++] = bs;

                }

            }

            if (is_ref && pty == RS_TY_PTR && psid >= 0 &&

                (size_t)psid < p->mod->ptr_count) {

                /* Reference parameters are carried as `is_ref` plus the

                 * pointee type, like `&mut self`: the ABI slot holds the

                 * address. */

                pty = p->mod->ptrs[psid].elem_type;

                psid = p->mod->ptrs[psid].elem_struct_id;

            }

            if (pty == RS_TY_ARRAY && s_last_array_len_param_idx >= 0)

                palen_param1 = (size_t)s_last_array_len_param_idx + 1;

            tmp[param_count++] = (RsParam){

                .name = pname.text,

                .name_len = pname.text_len,

                .is_mut = is_mut,

                .is_ref = is_ref,

                .type = pty,

                .struct_id = psid,

                .elem_type = pety,

                .elem_struct_id = pesid,

                .array_len = palen,

                .array_inner_len = painner,

                .type_param = ptp,

                .type_param_len = ptp_len,

                .span = pname.span,

                .array_len_param1 = palen_param1

            };

            if (!match(p, RS_TOK_COMMA)) break;

            if (cur(p)->kind == RS_TOK_RPAREN) break;

        }

    }

    expect(p, RS_TOK_RPAREN);



    RsTypeKind ret_type = RS_TY_VOID;

    int ret_struct_id = -1;

    const char *ret_tp = NULL;

    size_t ret_tp_len = 0;

    if (match(p, RS_TOK_ARROW)) {

        if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&

            find_type_param(tps, tp_count, cur(p)->text, cur(p)->text_len) >= 0) {

            ret_tp = cur(p)->text;

            ret_tp_len = cur(p)->text_len;

            ret_type = RS_TY_INFER;

            advance(p);

            if (match(p, RS_TOK_COLONCOLON)) {

                /* `-> K::Value`: leave an assoc placeholder (keyed by the

                 * type parameter's index) for monomorphization, instead

                 * of discarding the associated type name. */

                int rpi = find_type_param(tps, tp_count, ret_tp, ret_tp_len);

                const char *assocn = NULL;

                size_t assocnl = 0;

                ret_tp = NULL;

                ret_tp_len = 0;

                while (cur(p)->kind == RS_TOK_ID) {

                    assocn = cur(p)->text;

                    assocnl = cur(p)->text_len;

                    advance(p);

                    if (!match(p, RS_TOK_COLONCOLON)) break;

                }

                skip_angle_args_if_any(p);

                if (rpi >= 0 && assocn)

                    ret_struct_id = register_assoc_placeholder((size_t)rpi,

                                                               assocn, assocnl);

            }

        } else {

            ret_type = parse_type(p, &ret_struct_id);

        }

    }



    bool inferred_ret = false;

    if (ret_type == RS_TY_STRUCT && ret_struct_id >= 0 &&

        (size_t)ret_struct_id < p->mod->struct_count &&

        p->mod->structs[ret_struct_id].iter_def > 0) {

        int ider = p->mod->structs[ret_struct_id].iter_def - 1;

        if ((size_t)ider < p->mod->iter_count &&

            p->mod->iters[ider].kind == RS_ITER_ABSTRACT)

            inferred_ret = true;

    }

    if (cur(p)->kind == RS_TOK_ID &&

        cur(p)->text_len == 5 && memcmp(cur(p)->text, "where", 5) == 0) {

        advance(p);

        while (cur(p)->kind == RS_TOK_ID || cur(p)->kind == RS_TOK_FOR ||

               cur(p)->kind == RS_TOK_LT || cur(p)->kind == RS_TOK_AMP ||

               cur(p)->kind == RS_TOK_LBRACKET || cur(p)->kind == RS_TOK_FN ||

               cur(p)->kind == RS_TOK_LPAREN || cur(p)->kind == RS_TOK_MUT ||

               cur(p)->kind == RS_TOK_COLONCOLON) {

            if (cur(p)->kind == RS_TOK_FOR) {

                advance(p);

                if (cur(p)->kind == RS_TOK_LT) {

                    int hdepth = 1;

                    advance(p);

                    while (hdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) hdepth++;

                        else if (cur(p)->kind == RS_TOK_GT) hdepth--;

                        advance(p);

                    }

                }

                int hpdepth = 0, hang = 0;

                while (cur(p)->kind != RS_TOK_EOF) {

                    RsTokKind hk = cur(p)->kind;

                    if (hpdepth == 0 && hang == 0 &&

                        (hk == RS_TOK_COMMA || hk == RS_TOK_LBRACE))

                        break;

                    if (hk == RS_TOK_LPAREN || hk == RS_TOK_LBRACKET) hpdepth++;

                    else if ((hk == RS_TOK_RPAREN || hk == RS_TOK_RBRACKET) && hpdepth > 0)

                        hpdepth--;

                    else if (hk == RS_TOK_LT) hang++;

                    else if (hk == RS_TOK_GT && hang > 0) hang--;

                    else if (hk == RS_TOK_SHR && hang > 0)

                        hang = hang >= 2 ? hang - 2 : 0;

                    advance(p);

                }

                if (!match(p, RS_TOK_COMMA)) break;

                continue;

            }

            RsTok wtp;

            bool has_assoc = false;

            if (cur(p)->kind == RS_TOK_LT) {

                int qdepth = 1;

                advance(p);

                while (qdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) qdepth++;

                    else if (cur(p)->kind == RS_TOK_GT) qdepth--;

                    else if (cur(p)->kind == RS_TOK_SHR) {

                        if (qdepth >= 2) qdepth -= 2;

                        else {

                            p->lex.cur.kind = RS_TOK_GT;

                            p->lex.cur.text_len = 1;

                            qdepth = 0;

                            break;

                        }

                    }

                    advance(p);

                }

                if (cur(p)->kind == RS_TOK_SHR) {

                    p->lex.cur.kind = RS_TOK_GT;

                    p->lex.cur.text_len = 1;

                }

                wtp.text = "";

                wtp.text_len = 0;

                wtp.kind = RS_TOK_ID;

            } else {

                wtp = *cur(p);

                advance(p);

            }

            /* Consume the rest of the predicate LHS type (generic
             * args, references, slices, fn-pointer shapes) up to
             * the ':' at depth zero. A plain type parameter is
             * already fully consumed, so this stops immediately. */
            {
                int wang = 0, wpar = 0, wbrk = 0;

                for (;;) {

                    RsTokKind wk = cur(p)->kind;

                    if (wang == 0 && wpar == 0 && wbrk == 0 &&
                        (wk == RS_TOK_COLON || wk == RS_TOK_COMMA ||
                         wk == RS_TOK_LBRACE || wk == RS_TOK_EOF))
                        break;

                    if (wk == RS_TOK_COLONCOLON) has_assoc = true;

                    if (wk == RS_TOK_LT) wang++;

                    else if (wk == RS_TOK_GT && wang > 0) wang--;

                    else if (wk == RS_TOK_SHR && wang > 0)
                        wang = wang >= 2 ? wang - 2 : 0;

                    else if (wk == RS_TOK_LPAREN) wpar++;

                    else if (wk == RS_TOK_RPAREN && wpar > 0) wpar--;

                    else if (wk == RS_TOK_LBRACKET) wbrk++;

                    else if (wk == RS_TOK_RBRACKET && wbrk > 0) wbrk--;

                    advance(p);

                }

            }

            expect(p, RS_TOK_COLON);

            for (;;) {

                if (match(p, RS_TOK_LABEL)) {

                    if (!match(p, RS_TOK_PLUS)) break;

                    continue;

                }

                if (cur(p)->kind == RS_TOK_FOR) {

                    advance(p);

                    split_shl_to_lt(p);

                    if (cur(p)->kind == RS_TOK_LT) {

                        int hdepth = 1;

                        advance(p);

                        while (hdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                            if (cur(p)->kind == RS_TOK_LT) hdepth++;

                            else if (cur(p)->kind == RS_TOK_GT) hdepth--;

                            else if (cur(p)->kind == RS_TOK_SHR) {

                                if (hdepth >= 2) hdepth -= 2;

                                else {

                                    p->lex.cur.kind = RS_TOK_GT;

                                    p->lex.cur.text_len = 1;

                                    hdepth = 0;

                                    break;

                                }

                            }

                            advance(p);

                        }

                    }

                    continue;

                }

                (void)match(p, RS_TOK_QUESTION);

                if (cur(p)->kind != RS_TOK_ID) break;

                RsTok wtrait = *cur(p);

                RsTok last_seg = wtrait;

                advance(p);

                bool multi_seg = false;

                while (match(p, RS_TOK_COLONCOLON)) {

                    multi_seg = true;

                    if (cur(p)->kind == RS_TOK_ID) {

                        last_seg = *cur(p);

                        advance(p);

                    }

                }

                bool is_fn_trait =

                    (last_seg.text_len == 2 && memcmp(last_seg.text, "Fn", 2) == 0) ||

                    (last_seg.text_len == 5 && memcmp(last_seg.text, "FnMut", 5) == 0) ||

                    (last_seg.text_len == 6 && memcmp(last_seg.text, "FnOnce", 6) == 0);

                bool is_fn_bound = false;

                split_shl_to_lt(p);

                if (cur(p)->kind == RS_TOK_LT) {

                    int adepth = 1;

                    advance(p);

                    while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LT) adepth++;

                        else if (cur(p)->kind == RS_TOK_GT) adepth--;

                        else if (cur(p)->kind == RS_TOK_SHR) {

                            if (adepth >= 2) adepth -= 2;

                            else {

                                p->lex.cur.kind = RS_TOK_GT;

                                p->lex.cur.text_len = 1;

                                adepth = 0;

                                break;

                            }

                        }

                        advance(p);

                    }

                } else if (cur(p)->kind == RS_TOK_LPAREN) {

                    is_fn_bound = true;

                    int idx = find_type_param(tps, tp_count, wtp.text, wtp.text_len);

                    RsTypeParam *ftp = (idx >= 0 && is_fn_trait && !has_assoc)

                                           ? &tps[idx] : NULL;

                    if (ftp) ftp->fn_arg_count = 0;

                    advance(p);

                    while (cur(p)->kind != RS_TOK_RPAREN &&

                           cur(p)->kind != RS_TOK_EOF) {

                        if (cur(p)->kind == RS_TOK_LABEL) {

                            advance(p);

                            if (!match(p, RS_TOK_COMMA)) break;

                            continue;

                        }

                        if (ftp) {

                            int sid = -1;

                            bool saved = s_in_fn_bound_sig;

                            s_in_fn_bound_sig = true;

                            RsTypeKind ty = parse_type_full(p, &sid, NULL, NULL, NULL);

                            s_in_fn_bound_sig = saved;

                            if (ftp->fn_arg_count < 4) {

                                ftp->fn_arg_types[ftp->fn_arg_count] = ty;

                                ftp->fn_arg_sids[ftp->fn_arg_count] = sid;

                                ftp->fn_arg_count++;

                            }

                        } else {

                            int pdepth = 1;

                            advance(p);

                            while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {

                                if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;

                                else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;

                                advance(p);

                            }

                            break;

                        }

                        if (!match(p, RS_TOK_COMMA)) break;

                    }

                    expect(p, RS_TOK_RPAREN);

                    if (ftp) {

                        ftp->has_fn_sig = true;

                        ftp->fn_ret_type = RS_TY_VOID;

                        ftp->fn_ret_sid = -1;

                    }

                    if (match(p, RS_TOK_ARROW)) {

                        if (ftp) {

                            bool saved = s_in_fn_bound_sig;

                            s_in_fn_bound_sig = true;

                            ftp->fn_ret_type = parse_type_full(p, &ftp->fn_ret_sid,

                                                               NULL, NULL, NULL);

                            s_in_fn_bound_sig = saved;

                        } else {

                            int depth = 0;

                            while (cur(p)->kind != RS_TOK_EOF) {

                                if (depth == 0 &&

                                    (cur(p)->kind == RS_TOK_COMMA ||

                                     cur(p)->kind == RS_TOK_PLUS ||

                                     cur(p)->kind == RS_TOK_LBRACE))

                                    break;

                                if (cur(p)->kind == RS_TOK_LT ||

                                    cur(p)->kind == RS_TOK_LPAREN ||

                                    cur(p)->kind == RS_TOK_RBRACKET) depth++;

                                else if (cur(p)->kind == RS_TOK_SHR && depth > 0)

                                    depth = depth >= 2 ? depth - 2 : 0;

                                else if ((cur(p)->kind == RS_TOK_GT ||

                                          cur(p)->kind == RS_TOK_RPAREN ||

                                          cur(p)->kind == RS_TOK_RBRACKET) && depth > 0) depth--;

                                advance(p);

                            }

                        }

                    }

                }

                if (!has_assoc && !multi_seg && !is_fn_bound) {

                    const char *resolved_trait = wtrait.text;

                    size_t resolved_trait_len = wtrait.text_len;

                    resolve_trait_bound(wtrait, &resolved_trait, &resolved_trait_len);

                    int idx = find_type_param(tps, tp_count, wtp.text, wtp.text_len);

                    if (idx >= 0 && !tps[idx].trait_bound) {

                        tps[idx].trait_bound = resolved_trait;

                        tps[idx].trait_bound_len = resolved_trait_len;

                    }

                }

                if (!match(p, RS_TOK_PLUS)) break;

            }

            if (!match(p, RS_TOK_COMMA)) break;

        }

    }



    bool is_nested_fn_prefix =

        prefix && prefix_len >= 7 && memcmp(prefix, "_rs_nf_", 7) == 0;

    if (tp_count > 0 && prefix && prefix_len > 0 && !is_nested_fn_prefix)

        rs_record_generic_method(p->mod, prefix, prefix_len,

                                 name.text, name.text_len);

    bool is_retain_mut = (tp_count > 0 && prefix && prefix_len > 0 && s_active_subst &&

                          name.text_len == 10 && memcmp(name.text, "retain_mut", 10) == 0 &&

                          param_count == 2);

    if (is_retain_mut) {

        int rsid = rs_find_struct(p->mod, prefix, prefix_len);

        bool has_len = false, has_data = false;

        if (rsid >= 0 && (size_t)rsid < p->mod->struct_count) {

            const RsStructDef *rsd = &p->mod->structs[rsid];

            for (size_t fi = 0; fi < rsd->field_count; fi++) {

                if (rsd->fields[fi].name_len == 3 &&

                    memcmp(rsd->fields[fi].name, "len", 3) == 0)

                    has_len = true;

                if (rsd->fields[fi].name_len == 4 &&

                    memcmp(rsd->fields[fi].name, "data", 4) == 0)

                    has_data = true;

            }

        }

        if (!(has_len && has_data)) is_retain_mut = false;

    }

    (void)explicit_tp_count;



    RsFn fn;

    memset(&fn, 0, sizeof(fn));

    if (prefix && prefix_len > 0) {

        const char *np = s_fn_name_prefix ? s_fn_name_prefix : prefix;

        size_t npl = s_fn_name_prefix ? s_fn_name_prefix_len : prefix_len;

        size_t full_len = npl + 2 + name.text_len;

        char *mangled = (char *)rs_alloc(&p->mod->arena, full_len + 1);

        memcpy(mangled, np, npl);

        mangled[npl] = '_';

        mangled[npl + 1] = '_';

        memcpy(mangled + npl + 2, name.text, name.text_len);

        mangled[full_len] = '\0';

        fn.name = mangled;

        fn.name_len = full_len;

    } else {

        fn.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text,

                                 name.text_len, &fn.name_len);

    }

    fn.param_count = param_count;

    fn.type_param_count = tp_count;

    for (size_t i = 0; i < tp_count; i++) fn.type_params[i] = tps[i];

    if (param_count > 0) {

        fn.params = (RsParam *)rs_alloc(&p->mod->arena, param_count * sizeof(RsParam));

        memcpy(fn.params, tmp, param_count * sizeof(RsParam));

    }

    fn.ret_type = ret_type;

    if (is_retain_mut) {

        RsArena *arena = &p->mod->arena;

        skip_parser_braces(p);

        /* Lower retain_mut without panic-unwind JoinOnDrop guard:

         *   let _rm_len = self.len;

         *   let mut _rm_done = 0usize;

         *   for _rm_i in 0.._rm_len {

         *     if acceptable(self.data[_rm_i]) {

         *       self.data.as_slice_mut().swap(_rm_done, _rm_i);

         *       _rm_done += 1;

         *     }

         *   }

         *   self.len = _rm_done;

         */

        RsExpr *self_len = rs_new_expr(arena, RS_EXPR_FIELD, name.span);

        self_len->u.field.base = cp_var_expr(arena, "self", name.span);

        self_len->u.field.name = "len";

        self_len->u.field.name_len = 3;

        RsStmt *s_len = cp_let_stmt(arena, "_rm_len", self_len, name.span);

        s_len->u.let_s.type = RS_TY_USIZE;

        rs_block_push(arena, &fn.body, s_len);



        RsExpr *z0 = rs_new_expr(arena, RS_EXPR_INT, name.span);

        z0->type = RS_TY_USIZE;

        z0->u.int_lit.val = 0;

        RsStmt *s_done = cp_let_stmt(arena, "_rm_done", z0, name.span);

        s_done->u.let_s.is_mut = true;

        s_done->u.let_s.type = RS_TY_USIZE;

        rs_block_push(arena, &fn.body, s_done);



        RsStmt *fl = rs_new_stmt(arena, RS_STMT_FOR, name.span);

        fl->u.for_s.var = "_rm_i";

        fl->u.for_s.var_len = 5;

        fl->u.for_s.start = z0;

        fl->u.for_s.end = cp_var_expr(arena, "_rm_len", name.span);

        fl->u.for_s.inclusive = false;



        RsExpr *self_data = rs_new_expr(arena, RS_EXPR_FIELD, name.span);

        self_data->u.field.base = cp_var_expr(arena, "self", name.span);

        self_data->u.field.name = "data";

        self_data->u.field.name_len = 4;

        RsExpr *elem_e = rs_new_expr(arena, RS_EXPR_INDEX, name.span);

        elem_e->u.index.base = self_data;

        elem_e->u.index.index = cp_var_expr(arena, "_rm_i", name.span);

        elem_e->struct_id = -1;



        RsExpr *pred_call = rs_new_expr(arena, RS_EXPR_CALL, name.span);

        pred_call->u.call.name = fn.params[1].name;

        pred_call->u.call.name_len = fn.params[1].name_len;

        rs_expr_list_push(arena, &pred_call->u.call.args, elem_e);



        RsStmt *ifs = rs_new_stmt(arena, RS_STMT_IF, name.span);

        ifs->u.if_s.cond = pred_call;



        RsExpr *as_mut = rs_new_expr(arena, RS_EXPR_METHOD_CALL, name.span);

        as_mut->u.method_call.receiver = self_data;

        as_mut->u.method_call.name = "as_slice_mut";

        as_mut->u.method_call.name_len = 12;

        as_mut->u.method_call.recv_struct_id = -1;

        RsExpr *sw = rs_new_expr(arena, RS_EXPR_METHOD_CALL, name.span);

        sw->u.method_call.receiver = as_mut;

        sw->u.method_call.name = "swap";

        sw->u.method_call.name_len = 4;

        sw->u.method_call.recv_struct_id = -1;

        rs_expr_list_push(arena, &sw->u.method_call.args, cp_var_expr(arena, "_rm_done", name.span));

        rs_expr_list_push(arena, &sw->u.method_call.args, cp_var_expr(arena, "_rm_i", name.span));

        RsStmt *sws = rs_new_stmt(arena, RS_STMT_EXPR, name.span);

        sws->u.expr = sw;

        rs_block_push(arena, &ifs->u.if_s.then_blk, sws);



        RsExpr *one = rs_new_expr(arena, RS_EXPR_INT, name.span);

        one->type = RS_TY_USIZE;

        one->u.int_lit.val = 1;

        RsStmt *inc = rs_new_stmt(arena, RS_STMT_ASSIGN, name.span);

        inc->u.assign_s.name = "_rm_done";

        inc->u.assign_s.name_len = 8;

        inc->u.assign_s.op = RS_ASSIGN_ADD;

        inc->u.assign_s.value = one;

        rs_block_push(arena, &ifs->u.if_s.then_blk, inc);



        rs_block_push(arena, &fl->u.for_s.body, ifs);

        rs_block_push(arena, &fn.body, fl);



        RsStmt *set_len = rs_new_stmt(arena, RS_STMT_ASSIGN, name.span);

        set_len->u.assign_s.name = "self";

        set_len->u.assign_s.name_len = 4;

        set_len->u.assign_s.field = "len";

        set_len->u.assign_s.field_len = 3;

        set_len->u.assign_s.op = RS_ASSIGN_EQ;

        set_len->u.assign_s.value = cp_var_expr(arena, "_rm_done", name.span);

        rs_block_push(arena, &fn.body, set_len);



        fn.ret_struct_id = ret_struct_id;

        fn.ret_type_param = ret_tp;

        fn.ret_type_param_len = ret_tp_len;

        fn.inferred_ret = inferred_ret;

        fn.is_public = is_public;

        fn.is_trait_impl = s_impl_trait_name && s_impl_trait_len > 0;

        fn.attrs = attrs;

        fn.span = fn_tok.span;

        fn.module_id = s_parse_module_id;

        if (s_parse_module_id >= 0 && s_parse_module_id < s_mg.module_count) {

            fn.source_path = s_mg.modules[s_parse_module_id].path;

            fn.source = s_mg.modules[s_parse_module_id].source;

        }

        push_fn(p->mod, fn);

        s_active_fn_tps = saved_fn_tps;

        s_active_fn_tp_count = saved_fn_tp_count;

        s_parse_import_scope = saved_import_scope;

        return;

    }

    fn.ret_struct_id = ret_struct_id;

    fn.ret_type_param = ret_tp;

    fn.ret_type_param_len = ret_tp_len;

    fn.inferred_ret = inferred_ret;

    fn.is_public = is_public;

    fn.is_trait_impl = s_impl_trait_name && s_impl_trait_len > 0;

    fn.attrs = attrs;

    for (const RsAttr *a = attrs; a; a = a->next) {

        if (a->kind == RS_ATTR_TEST) fn.is_test = true;

        if (a->kind == RS_ATTR_SHOULD_PANIC) fn.is_should_panic = true;

    }

    fn.span = fn_tok.span;

    fn.module_id = s_parse_module_id;

    if (s_parse_module_id >= 0 && s_parse_module_id < s_mg.module_count) {

        fn.source_path = s_mg.modules[s_parse_module_id].path;

        fn.source = s_mg.modules[s_parse_module_id].source;

    }

    size_t saved_locals = s_parse_local_count;

    size_t saved_closure_count = s_closure_count;

    size_t saved_fn_params = s_fn_param_count;

    RsParseParam saved_fn_param_entries[64];

    memcpy(saved_fn_param_entries, s_fn_params, sizeof(saved_fn_param_entries));

    s_fn_param_count = 0;

    for (size_t i = 0; i < param_count && s_fn_param_count < 64; i++) {

        s_fn_params[s_fn_param_count++] = (RsParseParam){

            fn.params[i].name, fn.params[i].name_len,

            fn.params[i].type, fn.params[i].struct_id,

            fn.params[i].is_mut

        };

    }

    for (size_t i = 0; i < param_count && s_parse_local_count < 128; i++) {

        s_parse_locals[s_parse_local_count++] = (RsParseLocal){

            fn.params[i].name, fn.params[i].name_len,

            fn.params[i].type, fn.params[i].struct_id, RS_TY_INFER, -1,

            fn.params[i].is_mut

        };

    }

    parse_block(p, &fn.body);

    if (prologue_count > 0) {

        RsBlock nb;

        memset(&nb, 0, sizeof(nb));

        for (size_t pi = 0; pi < prologue_count; pi++)

            rs_block_push(&p->mod->arena, &nb, prologue[pi]);

        for (size_t bi = 0; bi < fn.body.count; bi++)

            rs_block_push(&p->mod->arena, &nb, fn.body.items[bi]);

        nb.tail = fn.body.tail;

        fn.body = nb;

    }

    s_parse_local_count = saved_locals;

    s_closure_count = saved_closure_count;

    memcpy(s_fn_params, saved_fn_param_entries, sizeof(saved_fn_param_entries));

    s_fn_param_count = saved_fn_params;

    s_active_fn_tps = saved_fn_tps;

    s_active_fn_tp_count = saved_fn_tp_count;

    s_parse_import_scope = saved_import_scope;

    push_fn(p->mod, fn);

}



static const char *s_parse_path = NULL;



void rs_set_parse_path(const char *path) {

    s_parse_path = path;

}



void rs_set_crate_graph_path(const char *path) {

    s_crate_graph_file = path;

}



int rs_module_crate_index(int module_id) {

    return mg_module_crate(module_id);

}



int rs_module_crate_count(void) {

    return s_mg.crate_count;

}



int rs_module_crate_order(int position) {

    if (position < 0 || position >= s_mg.crate_count) return -1;

    return s_mg.order[position];

}



const char *rs_module_crate_name(int crate, size_t *len) {

    if (crate < 0 || crate >= s_mg.crate_count) {

        if (len) *len = 0;

        return NULL;

    }

    if (len) *len = s_mg.crates[crate].name_len;

    return s_mg.crates[crate].name;

}



bool rs_crate_trusted(int crate) {

    if (crate < 0 || crate >= s_mg.crate_count) return false;

    return s_mg.crates[crate].trusted != 0;

}



bool rs_module_crate_trusted(int module_id) {

    return rs_crate_trusted(mg_module_crate(module_id));

}



bool rs_module_has_lower_crate(void) {

    return s_mg.lower_crate >= 0;

}



bool rs_module_crate_in_lower_deps(int module_id) {

    int crate = mg_module_crate(module_id);

    if (crate < 0 || crate >= s_mg.crate_count) return true;

    int lower = s_mg.lower_crate;

    if (lower < 0 || lower >= s_mg.crate_count) return true;

    if (crate == lower) return true;

    unsigned long mask = 1UL << lower;

    for (int pass = 0; pass < s_mg.crate_count; pass++) {

        unsigned long add = 0;

        for (int i = 0; i < s_mg.crate_count; i++) {

            if (mask & (1UL << i))

                add |= s_mg.crates[i].deps_mask;

        }

        if ((add & ~mask) == 0) break;

        mask |= add;

    }

    return (mask & (1UL << crate)) != 0;

}



bool rs_module_crate_consumes_lower(int module_id) {

    int crate = mg_module_crate(module_id);

    if (crate < 0 || crate >= s_mg.crate_count) return false;

    int lower = s_mg.lower_crate;

    if (lower < 0 || lower >= s_mg.crate_count) return false;

    if (crate == lower) return true;

    unsigned long mask = 1UL << lower;

    for (int pass = 0; pass < s_mg.crate_count; pass++) {

        unsigned long add = 0;

        for (int i = 0; i < s_mg.crate_count; i++) {

            if ((s_mg.crates[i].deps_mask & mask) != 0)

                add |= 1UL << i;

        }

        if ((add & ~mask) == 0) break;

        mask |= add;

    }

    return (mask & (1UL << crate)) != 0;

}



bool rs_module_crate_active(int module_id) {

    int crate = mg_module_crate(module_id);

    if (s_mg.lower_crate >= 0 && crate != s_mg.lower_crate)

        return false;

    return !rs_crate_trusted(crate);

}



bool rs_module_crate_external(int module_id) {

    int crate = mg_module_crate(module_id);

    if (s_mg.lower_crate >= 0)

        return crate != s_mg.lower_crate;

    return rs_crate_trusted(crate);

}



bool rs_check_cache_active(void) {

    if (s_mg.status_path && s_mg.status_path[0]) return true;

    for (int i = 0; i < s_mg.crate_count; i++)

        if (s_mg.crates[i].trusted) return true;

    return false;

}



void rs_report_crate_done(int crate) {

    if (!s_mg.status_path || !s_mg.status_path[0] ||

        crate < 0 || crate >= s_mg.crate_count)

        return;

    FILE *file = fopen(s_mg.status_path, "ab");

    if (!file) return;

    const RsMgCrate *c = &s_mg.crates[crate];

    fprintf(file, "done %.*s\n", (int)c->name_len, c->name);

    fclose(file);

}



static void parse_module_tree(RsModule *mod, int module_id);



static bool s_prepass_consts = false;

static bool s_prepass_enums = false;

static bool s_prepass_assoc = false;

static bool s_prepass_aliases = false;



static void parse_impl_assoc_prepass(RsParser *p) {

    advance(p); /* impl */

    RsTypeParam impl_tps[8];

    size_t impl_tp_count = 0;

    const RsTypeParam *saved_tps = s_active_tps;

    size_t saved_tpc = s_active_tp_count;

    if (cur(p)->kind == RS_TOK_LT) {

        impl_tp_count = parse_type_param_list(p, impl_tps);

        if (impl_tp_count > 0) {

            s_active_tps = impl_tps;

            s_active_tp_count = impl_tp_count;

        }

    }

    const char *self_name = NULL;

    size_t self_len = 0;

    const char *trait_name = NULL;

    size_t trait_len = 0;

    int ad = 0, pd = 0, bd = 0;

    while (cur(p)->kind != RS_TOK_EOF) {

        RsTokKind k = cur(p)->kind;

        if (ad == 0 && pd == 0 && bd == 0 && k == RS_TOK_LBRACE) break;

        if (ad == 0 && pd == 0 && bd == 0 &&

            (k == RS_TOK_FOR ||

             (k == RS_TOK_ID && cur(p)->text_len == 3 &&

              memcmp(cur(p)->text, "for", 3) == 0))) {

            RsLexer nx = p->lex;

            rs_lex_next(&nx);

            if (nx.cur.kind != RS_TOK_LT) {

                advance(p); /* for */

                int tsid = -1, tesid = -1;

                RsTypeKind tety = RS_TY_INFER;

                size_t talen = 0;

                RsTypeKind tkind = parse_type_full(p, &tsid, &tety, &tesid, &talen);

                if (tkind == RS_TY_STRUCT && tsid >= 0 &&

                    (size_t)tsid < p->mod->struct_count) {

                    self_name = p->mod->structs[tsid].name;

                    self_len = p->mod->structs[tsid].name_len;

                } else if (tkind == RS_TY_ENUM && tsid >= 0 &&

                           (size_t)tsid < p->mod->enum_count) {

                    self_name = p->mod->enums[tsid].name;

                    self_len = p->mod->enums[tsid].name_len;

                }

                ad = pd = bd = 0;

                continue;

            }

        }

        if (k == RS_TOK_LT) ad++;

        else if (k == RS_TOK_GT && ad > 0) ad--;

        else if (k == RS_TOK_SHR && ad > 0) ad = ad >= 2 ? ad - 2 : 0;

        else if (k == RS_TOK_LPAREN) pd++;

        else if (k == RS_TOK_RPAREN && pd > 0) pd--;

        else if (k == RS_TOK_LBRACKET) bd++;

        else if (k == RS_TOK_RBRACKET && bd > 0) bd--;

        else if (ad == 0 && pd == 0 && bd == 0 && k == RS_TOK_ID) {

            trait_name = cur(p)->text;

            trait_len = cur(p)->text_len;

        }

        advance(p);

    }

    if (cur(p)->kind != RS_TOK_LBRACE) {

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tpc;

        skip_parser_item_tail(p);

        return;

    }

    advance(p); /* { */

    int depth = 1;

    while (cur(p)->kind != RS_TOK_EOF && depth > 0) {

        RsTokKind k = cur(p)->kind;

        if (k == RS_TOK_LBRACE) {

            depth++;

            advance(p);

            continue;

        }

        if (k == RS_TOK_RBRACE) {

            depth--;

            advance(p);

            continue;

        }

        if (depth == 1 && k == RS_TOK_ID && cur(p)->text_len == 4 &&

            memcmp(cur(p)->text, "type", 4) == 0 && self_name) {

            advance(p);

            if (cur(p)->kind != RS_TOK_ID) {

                skip_parser_until_semi(p);

                continue;

            }

            RsTok aname = *cur(p);

            advance(p);

            if (cur(p)->kind == RS_TOK_LT) {

                int gd = 1;

                advance(p);

                while (gd > 0 && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_LT) gd++;

                    else if (cur(p)->kind == RS_TOK_GT) gd--;

                    else if (cur(p)->kind == RS_TOK_SHR) gd -= 2;

                    advance(p);

                }

            }

            if (!match(p, RS_TOK_EQ)) {

                skip_parser_until_semi(p);

                continue;

            }

            const char *saved_self = s_impl_self_name;

            size_t saved_self_len = s_impl_self_len;

            bool saved_fn_sig = s_in_fn_bound_sig;

            s_impl_self_name = self_name;

            s_impl_self_len = self_len;

            s_in_fn_bound_sig = true;

            int asid = -1, aesid = -1;

            RsTypeKind aety = RS_TY_INFER;

            size_t aalen = 0;

            RsTypeKind aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);

            s_in_fn_bound_sig = saved_fn_sig;

            s_impl_self_name = saved_self;

            s_impl_self_len = saved_self_len;

            record_impl_assoc_type(self_name, self_len, trait_name, trait_len,

                                   aname.text, aname.text_len,

                                   aty, asid, aety, aesid, aalen);

            if (cur(p)->kind == RS_TOK_SEMI) advance(p);

            continue;

        }

        advance(p);

    }

    s_active_tps = saved_tps;

    s_active_tp_count = saved_tpc;

}



static const char *atomic_prim_type_name(const char *name, size_t len) {

    if (len == 10 && memcmp(name, "AtomicBool", 10) == 0) return "bool";

    if (len == 11 && memcmp(name, "AtomicUsize", 11) == 0) return "usize";

    if (len == 11 && memcmp(name, "AtomicIsize", 11) == 0) return "isize";

    if (len == 8 && memcmp(name, "AtomicU8", 8) == 0) return "u8";

    if (len == 9 && memcmp(name, "AtomicU16", 9) == 0) return "u16";

    if (len == 9 && memcmp(name, "AtomicU32", 9) == 0) return "u32";

    if (len == 9 && memcmp(name, "AtomicU64", 9) == 0) return "u64";

    if (len == 8 && memcmp(name, "AtomicI8", 8) == 0) return "i8";

    if (len == 9 && memcmp(name, "AtomicI16", 9) == 0) return "i16";

    if (len == 9 && memcmp(name, "AtomicI32", 9) == 0) return "i32";

    if (len == 9 && memcmp(name, "AtomicI64", 9) == 0) return "i64";

    return NULL;

}



static void parse_type_alias_item(RsParser *p) {

    advance(p); /* type */

    RsTok aname = expect(p, RS_TOK_ID);

    RsTypeParam alias_tps[8];

    size_t alias_tp_count = 0;

    if (cur(p)->kind == RS_TOK_LT)

        alias_tp_count = parse_type_param_list(p, alias_tps);

    /* `type Foo<T> where T: Copy = Bar<T>;` */
    parse_where_clause_bounds(p, alias_tps, alias_tp_count);

    expect(p, RS_TOK_EQ);

    int asid = -1, aesid = -1;

    RsTypeKind aety = RS_TY_INFER;

    size_t aalen = 0;

    RsTypeKind aty = RS_TY_INFER;

    if (alias_tp_count > 0) {

        const RsTypeParam *saved_tps = s_active_tps;

        size_t saved_tpc = s_active_tp_count;

        s_active_tps = alias_tps;

        s_active_tp_count = alias_tp_count;

        aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);

        s_active_tps = saved_tps;

        s_active_tp_count = saved_tpc;

    } else {

        aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);

    }

    expect(p, RS_TOK_SEMI);

    size_t amlen = 0;

    const char *amangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                          aname.text, aname.text_len,

                                          &amlen);

    RsTypeAlias entry;

    memset(&entry, 0, sizeof(entry));

    entry.name = amangled;

    entry.len = amlen;

    entry.type = aty;

    entry.struct_id = asid;

    entry.elem_type = aety;

    entry.elem_struct_id = aesid;

    entry.array_len = aalen;

    entry.tp_count = alias_tp_count;

    if (alias_tp_count > 0)

        memcpy(entry.tps, alias_tps, alias_tp_count * sizeof(RsTypeParam));

    for (size_t ai = 0; ai < s_type_alias_count; ai++) {

        if (s_type_aliases[ai].len == amlen &&

            memcmp(s_type_aliases[ai].name, amangled, amlen) == 0) {

            s_type_aliases[ai] = entry;

            return;

        }

    }

    if (s_type_alias_count < 1024)

        s_type_aliases[s_type_alias_count++] = entry;

}



static void parse_extern_block_items(RsParser *p) {

    expect(p, RS_TOK_LBRACE);

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {

        if (cur(p)->kind == RS_TOK_HASH) {

            int aen = 1;

            (void)parse_attrs(p, &aen);

        }

        (void)match(p, RS_TOK_PUB);

        if (cur(p)->kind == RS_TOK_ID &&

            (cur(p)->text_len == 6 && memcmp(cur(p)->text, "unsafe", 6) == 0))

            advance(p);

        if (cur(p)->kind == RS_TOK_FN) {

            advance(p);

            skip_parser_item_tail(p);

            (void)match(p, RS_TOK_SEMI);

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

            memcmp(cur(p)->text, "static", 6) == 0) {

            advance(p);

            if (cur(p)->kind == RS_TOK_MUT)

                advance(p);

            RsTok sname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            int sid = -1;

            RsTypeKind ety = RS_TY_INFER;

            int esid = -1;

            size_t alen = 0;

            RsTypeKind sty = parse_type_full(p, &sid, &ety, &esid, &alen);

            if (match(p, RS_TOK_EQ)) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "extern static cannot have an initializer");

                while (cur(p)->kind != RS_TOK_SEMI &&

                       cur(p)->kind != RS_TOK_EOF)

                    advance(p);

            }

            (void)match(p, RS_TOK_SEMI);

            size_t smlen = 0;

            const char *smangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                  sname.text, sname.text_len,

                                                  &smlen);

            if (rs_find_const(p->mod, smangled, smlen) < 0) {

                RsExpr *dv = rs_new_expr(&p->mod->arena, RS_EXPR_DEFAULT, sname.span);

                dv->type = rs_type_is_unresolved(sty) || sty == RS_TY_VOID

                               ? RS_TY_UNKNOWN : sty;

                dv->struct_id = sid;

                dv->elem_type = ety;

                dv->elem_struct_id = esid;

                dv->array_len = alen;

                push_const(p->mod, (RsConstDef){

                    .name = smangled, .name_len = smlen,

                    .type = sty, .struct_id = sid,

                    .elem_type = ety, .elem_struct_id = esid,

                    .array_len = alen, .array_inner_len = 0,

                    .value = dv, .span = sname.span

                });

            }

            continue;

        }

        if (cur(p)->kind == RS_TOK_SEMI) {

            advance(p);

            continue;

        }

        advance(p);

    }

    (void)match(p, RS_TOK_RBRACE);

}



static void parse_top_const_decl(RsParser *p) {

    advance(p); /* const */

    RsTok cname = expect(p, RS_TOK_ID);

    expect(p, RS_TOK_COLON);

    RsConstTypeShape csh = parse_const_type_shape(p);

    expect(p, RS_TOK_EQ);

    RsExpr *cval = parse_expr(p);

    expect(p, RS_TOK_SEMI);

    size_t cmlen = 0;

    const char *cmangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                          cname.text, cname.text_len,

                                          &cmlen);

    push_const(p->mod, (RsConstDef){

        .name = cmangled, .name_len = cmlen,

        .type = csh.kind, .struct_id = csh.sid,

        .elem_type = csh.elem_type, .elem_struct_id = csh.elem_sid,

        .array_len = csh.array_len, .array_inner_len = csh.array_inner_len,

        .value = cval, .span = cname.span

    });

}



static void parse_top_items_until(RsParser *p, RsTokKind stop) {

    while (cur(p)->kind != stop && cur(p)->kind != RS_TOK_EOF) {

        int attr_enabled = 1;

        RsAttr *attrs = parse_attrs(p, &attr_enabled);

        bool is_public = match(p, RS_TOK_PUB);

        if (is_public && match(p, RS_TOK_LPAREN)) {

            (void)expect(p, RS_TOK_ID);

            while (cur(p)->kind != RS_TOK_RPAREN &&

                   cur(p)->kind != RS_TOK_EOF)

                advance(p);

            expect(p, RS_TOK_RPAREN);

        }

        s_parse_item_is_public = is_public;

        if (!attr_enabled) {

            skip_disabled_top_item(p);

            continue;

        }

        if (match(p, RS_TOK_SEMI)) {

            continue;

        }

        if (s_prepass_consts) {

            if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) break;

            if (cur(p)->kind == RS_TOK_CONST) {

                RsLexer lx = p->lex;

                rs_lex_next(&lx);

                if (lx.cur.kind == RS_TOK_FN) skip_parser_item_tail(p);

                else parse_top_const_decl(p);

            } else {

                skip_parser_item_tail(p);

            }

            continue;

        }

        if (s_prepass_aliases) {

            if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) break;

            if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

                memcmp(cur(p)->text, "type", 4) == 0)

                parse_type_alias_item(p);

            else skip_parser_item_tail(p);

            continue;

        }

        if (s_prepass_assoc) {

            if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) break;

            if (cur(p)->kind == RS_TOK_IMPL) parse_impl_assoc_prepass(p);

            else skip_parser_item_tail(p);

            continue;

        }

        if (s_prepass_enums) {

            if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) break;

            if (cur(p)->kind == RS_TOK_ENUM) parse_enum(p, attrs);

            else if (cur(p)->kind == RS_TOK_STRUCT ||

                     (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

                      memcmp(cur(p)->text, "union", 5) == 0))

                parse_struct(p, attrs);

            else if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&

                     memcmp(cur(p)->text, "type", 4) == 0)

                parse_type_alias_item(p);

            else skip_parser_item_tail(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID) {

            RsLexer tl = p->lex;

            bool is_tl = false;

            while (tl.cur.kind == RS_TOK_ID) {

                if (tl.cur.text_len == 12 &&

                    memcmp(tl.cur.text, "thread_local", 12) == 0) {

                    is_tl = true;

                    break;

                }

                rs_lex_next(&tl);

                if (tl.cur.kind == RS_TOK_COLONCOLON) {

                    rs_lex_next(&tl);

                    continue;

                }

                break;

            }

            if (is_tl) {

                while (cur(p)->kind != RS_TOK_BANG && cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_BANG);

                RsTokKind open = cur(p)->kind;

                if (open != RS_TOK_LBRACE && open != RS_TOK_LPAREN)

                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                           "expected '{' or '(' after thread_local!");

                expect(p, open);

                RsTokKind close = open == RS_TOK_LPAREN ? RS_TOK_RPAREN : RS_TOK_RBRACE;

                while (cur(p)->kind != close && cur(p)->kind != RS_TOK_EOF) {

                    if (cur(p)->kind == RS_TOK_ID &&

                        cur(p)->text_len == 6 &&

                        memcmp(cur(p)->text, "static", 6) == 0) {

                        advance(p);

                        (void)match(p, RS_TOK_MUT);

                        RsTok sname = expect(p, RS_TOK_ID);

                        expect(p, RS_TOK_COLON);

                        RsConstTypeShape ssh = parse_const_type_shape(p);

                        expect(p, RS_TOK_EQ);

                        RsExpr *sval = parse_expr(p);

                        if (close == RS_TOK_RBRACE) expect(p, RS_TOK_SEMI);

                        else (void)match(p, RS_TOK_SEMI);

                        bool mg_registered = false;

                        for (int mi = 0; mi < s_mg.item_count; mi++) {

                            const RsMgItem *it = &s_mg.items[mi];

                            if (it->home_module == s_parse_module_id &&

                                it->kind == RS_MG_ITEM_CONST &&

                                it->len == sname.text_len &&

                                memcmp(it->name, sname.text,

                                       sname.text_len) == 0) {

                                mg_registered = true;

                                break;

                            }

                        }

                        if (!mg_registered)

                            mg_add_decl(p->mod, s_parse_module_id, sname.text,

                                        sname.text_len, RS_MG_ITEM_CONST, 0,

                                        sname.span.line, sname.span.col, -1);

                        size_t smlen = 0;

                        const char *smangled = mg_mangle_decl(

                            p->mod, s_parse_module_id, sname.text,

                            sname.text_len, &smlen);

                        push_const(p->mod, (RsConstDef){

                            .name = smangled, .name_len = smlen,

                            .type = ssh.kind, .struct_id = ssh.sid,

                            .elem_type = ssh.elem_type,

                            .elem_struct_id = ssh.elem_sid,

                            .array_len = ssh.array_len,

                            .array_inner_len = ssh.array_inner_len,

                            .value = sval, .span = sname.span,

                            .is_thread_local = true, .is_static = true,

                            .is_mut = true

                        });

                    } else {

                        advance(p);

                    }

                }

                expect(p, close);

                continue;

            }

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 11 &&

            memcmp(cur(p)->text, "macro_rules", 11) == 0) {

            advance(p);

            if (cur(p)->kind == RS_TOK_BANG) advance(p);

            skip_parser_item_tail(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_USE) {

            while (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_EOF) advance(p);

            expect(p, RS_TOK_SEMI);

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&

            memcmp(cur(p)->text, "extern", 6) == 0) {

            advance(p);

            bool rust_abi = false;

            if (cur(p)->kind == RS_TOK_STR) {
                rust_abi = cur(p)->text_len == 4 &&
                           memcmp(cur(p)->text, "Rust", 4) == 0;
                advance(p);
            }

            if (cur(p)->kind == RS_TOK_LBRACE) {

                parse_extern_block_items(p);

                continue;

            }

            bool extern_has_body = false;

            if (cur(p)->kind == RS_TOK_FN) {
                RsLexer blx = p->lex;
                int bpd = 0;
                while (blx.cur.kind != RS_TOK_EOF) {
                    if (blx.cur.kind == RS_TOK_LPAREN) bpd++;
                    else if (blx.cur.kind == RS_TOK_RPAREN) bpd--;
                    else if (bpd == 0 && blx.cur.kind == RS_TOK_LBRACE) {
                        extern_has_body = true;
                        break;
                    } else if (bpd == 0 && blx.cur.kind == RS_TOK_SEMI)
                        break;
                    rs_lex_next(&blx);
                }
            }

            if (cur(p)->kind == RS_TOK_FN && !extern_has_body && !rust_abi) {

                /* Foreign function declaration: skip in the subset; calls are

                 * resolved through the runtime/prelude. (extern "Rust" fn
                 * with a body falls through to normal fn parsing.) */

                advance(p);

                skip_parser_item_tail(p);

                (void)match(p, RS_TOK_SEMI);

                continue;

            }

            if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

                memcmp(cur(p)->text, "crate", 5) == 0) {

                while (cur(p)->kind != RS_TOK_SEMI &&

                       cur(p)->kind != RS_TOK_EOF)

                    advance(p);

                expect(p, RS_TOK_SEMI);

                continue;

            }

        }

        if (cur(p)->kind == RS_TOK_MOD) {

            advance(p);

            RsTok mname = expect(p, RS_TOK_ID);

            int child = mg_find_child_module(s_parse_module_id, mname.text,

                                             mname.text_len);

            if (child < 0) {

                cf_micro_diag_error_at(mname.span.line, mname.span.col,

                                       "internal error: module '%.*s' was not loaded",

                                       (int)mname.text_len, mname.text);

            }

            if (match(p, RS_TOK_SEMI)) {

                parse_module_tree(p->mod, child);

                continue;

            }

            if (cur(p)->kind == RS_TOK_LBRACE) {

                advance(p);

                int depth = 1;

                while (depth > 0) {

                    if (cur(p)->kind == RS_TOK_EOF)

                        cf_micro_diag_error_at(mname.span.line, mname.span.col,

                                               "unterminated module '%.*s'",

                                               (int)mname.text_len, mname.text);

                    if (cur(p)->kind == RS_TOK_LBRACE) depth++;

                    else if (cur(p)->kind == RS_TOK_RBRACE) depth--;

                    advance(p);

                }

                parse_module_tree(p->mod, child);

                continue;

            }

            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                   "expected ';' or '{' after module name");

        }

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 6 && memcmp(cur(p)->text, "unsafe", 6) == 0) {

            advance(p);

        }

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 5 && memcmp(cur(p)->text, "async", 5) == 0) {

            advance(p);

            s_next_fn_async = true;

            parse_fn_with_prefix(p, attrs, is_public, NULL, 0);

            continue;

        }

        if (cur(p)->kind == RS_TOK_CONST) {

            advance(p);

            if (cur(p)->kind == RS_TOK_FN) {

                parse_fn_with_prefix(p, attrs, is_public, NULL, 0);

                continue;

            }

            RsTok cname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            RsConstTypeShape csh = parse_const_type_shape(p);

            int csid = csh.sid;

            RsTypeKind cty = csh.kind;

            expect(p, RS_TOK_EQ);

            RsExpr *cval = parse_expr(p);

            expect(p, RS_TOK_SEMI);

            size_t cmlen = 0;

            const char *cmangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                  cname.text, cname.text_len,

                                                  &cmlen);

            push_const(p->mod, (RsConstDef){

                .name = cmangled, .name_len = cmlen,

                .type = cty, .struct_id = csid,

                .elem_type = csh.elem_type, .elem_struct_id = csh.elem_sid,

                .array_len = csh.array_len, .array_inner_len = csh.array_inner_len,

                .value = cval, .span = cname.span

            });

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 6 && memcmp(cur(p)->text, "static", 6) == 0) {

            advance(p);

            bool static_mut = match(p, RS_TOK_MUT);

            RsTok sname = expect(p, RS_TOK_ID);

            expect(p, RS_TOK_COLON);

            RsConstTypeShape ssh = parse_const_type_shape(p);

            int ssid = ssh.sid;

            RsTypeKind sty = ssh.kind;

            expect(p, RS_TOK_EQ);

            RsExpr *sval = parse_expr(p);

            expect(p, RS_TOK_SEMI);

            size_t smlen = 0;

            const char *smangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                  sname.text, sname.text_len,

                                                  &smlen);

            push_const(p->mod, (RsConstDef){

                .name = smangled, .name_len = smlen,

                .type = sty, .struct_id = ssid,

                .elem_type = ssh.elem_type, .elem_struct_id = ssh.elem_sid,

                .array_len = ssh.array_len, .array_inner_len = ssh.array_inner_len,

                .value = sval, .span = sname.span,

                .is_static = true, .is_mut = static_mut

            });

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID &&

            cur(p)->text_len == 4 && memcmp(cur(p)->text, "type", 4) == 0) {

            parse_type_alias_item(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_STRUCT) {

            skip_parser_item_tail(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&

            memcmp(cur(p)->text, "union", 5) == 0) {

            skip_parser_item_tail(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_ENUM) {

            /* Enum bodies were parsed in the prepass so variants are visible

             * to functions defined earlier in the module. */

            skip_parser_item_tail(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_TRAIT) {

            parse_trait(p);

            continue;

        }

            if (cur(p)->kind == RS_TOK_IMPL) {

            parse_impl(p);

            continue;

        }

        if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) {

            if (attrs) {

                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,

                                       "attribute must be followed by 'fn'");

            }

            break;

        }

        if (cur(p)->kind == RS_TOK_ID) {

            RsTok mac = *cur(p);

            RsTok last = mac;

            advance(p);

            while (match(p, RS_TOK_COLONCOLON)) {

                if (cur(p)->kind != RS_TOK_ID) break;

                last = *cur(p);

                advance(p);

            }

            if (match(p, RS_TOK_BANG)) {

                if (last.text_len == 13 &&

                    memcmp(last.text, "compile_error", 13) == 0) {

                    /* compile_error!("...") is a hard error when the item is

                     * reachable; disabled items never get here. */

                    RsLexer msg = p->lex;

                    if (msg.cur.kind == RS_TOK_LPAREN) {

                        rs_lex_next(&msg);

                        if (msg.cur.kind == RS_TOK_STR)

                            cf_micro_diag_error_at(

                                last.span.line, last.span.col, "%.*s",

                                (int)msg.cur.text_len, msg.cur.text);

                        else

                            cf_micro_diag_error_at(last.span.line, last.span.col,

                                                   "compile_error!");

                    }

                }

                skip_parser_item_tail(p);

                (void)match(p, RS_TOK_SEMI);

                continue;

            }

            cf_micro_diag_error_at(mac.span.line, mac.span.col,

                                   "unexpected token identifier at item scope");

        }

        parse_fn_with_prefix(p, attrs, is_public, NULL, 0);

    }

}



static void register_prelude_struct(RsModule *mod, const char *name,

                                    size_t tp_count) {

    size_t len = strlen(name);

    if (rs_find_struct(mod, name, len) >= 0) return;

    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    sd.name = name;

    sd.name_len = len;

    sd.type_param_count = tp_count;

    if (tp_count >= 1)

        sd.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

    if (tp_count >= 2)

        sd.type_params[1] = (RsTypeParam){ "V", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

    if (tp_count >= 3)

        sd.type_params[2] = (RsTypeParam){ "S", 1, NULL, 0, false, true, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

    sd.field_count = 1;

    sd.fields = (RsStructField *)rs_alloc(&mod->arena, sizeof(RsStructField));

    memset(sd.fields, 0, sizeof(RsStructField));

    sd.fields[0].name = "handle";

    sd.fields[0].name_len = 6;

    sd.fields[0].type = RS_TY_PTR;

    sd.fields[0].struct_id = rs_intern_ptr(mod, RS_TY_U8, -1, true);

    push_struct(mod, sd);

}



static void register_prelude_duration(RsModule *mod) {

    if (rs_find_struct(mod, "Duration", 8) >= 0) return;

    RsStructDef sd;

    memset(&sd, 0, sizeof(sd));

    sd.name = "Duration";

    sd.name_len = 8;

    sd.field_count = 2;

    sd.fields = (RsStructField *)rs_alloc(&mod->arena,

                                          2 * sizeof(RsStructField));

    memset(sd.fields, 0, 2 * sizeof(RsStructField));

    sd.fields[0].name = "secs";

    sd.fields[0].name_len = 4;

    sd.fields[0].type = RS_TY_U64;

    sd.fields[0].struct_id = -1;

    sd.fields[1].name = "nanos";

    sd.fields[1].name_len = 5;

    sd.fields[1].type = RS_TY_U32;

    sd.fields[1].struct_id = -1;

    sd.derive_default = true;

    sd.derive_clone = true;

    sd.derive_copy = true;

    push_struct(mod, sd);

}



static void register_prelude_enums(RsModule *mod, const char *src) {

    /* Everything registered here is a prelude type: a user definition with

     * the same name (e.g. `struct Box`) shadows it (store_or_replace_*). */

    size_t prelude_struct_start = mod->struct_count;

    size_t prelude_enum_start = mod->enum_count;

    if (rs_find_struct(mod, "PhantomData", 11) < 0) {

        RsStructDef pd;

        memset(&pd, 0, sizeof(pd));

        pd.name = "PhantomData";

        pd.name_len = 11;

        pd.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

        pd.type_param_count = 1;

        pd.field_count = 0;

        pd.derive_default = true;

        push_struct(mod, pd);

    }

    if (!(g_cf.cli_flags & CLI_VERILOG)) {

        register_prelude_struct(mod, "Box", 1);

        register_prelude_struct(mod, "Vec", 1);

        register_prelude_struct(mod, "String", 0);

        register_prelude_struct(mod, "Arc", 1);

        register_prelude_struct(mod, "Weak", 1);

        register_prelude_struct(mod, "Rc", 1);

        register_prelude_struct(mod, "JoinHandle", 1);

        register_prelude_struct(mod, "Mutex", 1);

        register_prelude_struct(mod, "RwLock", 1);

        register_prelude_struct(mod, "RwLockReadGuard", 1);

        register_prelude_struct(mod, "RwLockWriteGuard", 1);

        register_prelude_struct(mod, "DebugStruct", 0);

        register_prelude_struct(mod, "DebugMap", 0);

        register_prelude_struct(mod, "DebugList", 0);

        register_prelude_struct(mod, "DebugTuple", 0);

        register_prelude_struct(mod, "DebugSet", 0);

        register_prelude_struct(mod, "RefCell", 1);

        register_prelude_struct(mod, "Cell", 1);

        register_prelude_struct(mod, "UnsafeCell", 1);

        register_prelude_struct(mod, "Ref", 1);

        register_prelude_struct(mod, "RefMut", 1);

        register_prelude_struct(mod, "HashMap", 3);

        register_prelude_struct(mod, "BTreeMap", 3);

        register_prelude_struct(mod, "VecDeque", 1);

        register_prelude_struct(mod, "Sender", 1);

        register_prelude_struct(mod, "Receiver", 1);

        register_prelude_struct(mod, "Waker", 0);

        register_prelude_struct(mod, "Context", 0);

        register_prelude_struct(mod, "RawWaker", 0);

        register_prelude_struct(mod, "RawWakerVTable", 0);

        register_prelude_duration(mod);

    }

    if (!strstr(src, "enum Option")) {

        RsEnumDef opt;

        memset(&opt, 0, sizeof(opt));

        opt.name = "Option";

        opt.name_len = 6;

        opt.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

        opt.type_param_count = 1;

        opt.has_any_payload = true;

        opt.variant_count = 2;

        opt.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));

        opt.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };

        opt.variants[1] = (RsEnumVariant){

            .name = "Some", .name_len = 4, .has_payload = true,

            .payload_type_param = "T", .payload_type_param_len = 1

        };

        push_enum(mod, opt);

    }

    if (!strstr(src, "enum Poll")) {

        RsEnumDef pol;

        memset(&pol, 0, sizeof(pol));

        pol.name = "Poll";

        pol.name_len = 4;

        pol.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

        pol.type_param_count = 1;

        pol.has_any_payload = true;

        pol.variant_count = 2;

        pol.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));

        pol.variants[0] = (RsEnumVariant){ .name = "Pending", .name_len = 7 };

        pol.variants[1] = (RsEnumVariant){

            .name = "Ready", .name_len = 5, .has_payload = true,

            .payload_type_param = "T", .payload_type_param_len = 1

        };

        push_enum(mod, pol);

    }

    if (!strstr(src, "enum Result")) {

        RsEnumDef res;

        memset(&res, 0, sizeof(res));

        res.name = "Result";

        res.name_len = 6;

        res.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

        res.type_params[1] = (RsTypeParam){ "E", 1, NULL, 0, false, false, RS_TY_INFER, -1, false, {0}, {0}, 0, RS_TY_INFER, -1, false, RS_TY_INFER, -1, {0}, {0}, 0, false, RS_TY_INFER, -1 };

        res.type_param_count = 2;

        res.has_any_payload = true;

        res.variant_count = 2;

        res.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));

        res.variants[0] = (RsEnumVariant){

            .name = "Err", .name_len = 3, .has_payload = true,

            .payload_type_param = "E", .payload_type_param_len = 1

        };

        res.variants[1] = (RsEnumVariant){

            .name = "Ok", .name_len = 2, .has_payload = true,

            .payload_type_param = "T", .payload_type_param_len = 1

        };

        push_enum(mod, res);

    }

    if (!strstr(src, "enum Bound")) {

        RsEnumDef bnd;

        memset(&bnd, 0, sizeof(bnd));

        bnd.name = "Bound";

        bnd.name_len = 5;

        bnd.has_any_payload = true;

        bnd.variant_count = 3;

        bnd.variants = (RsEnumVariant *)rs_alloc(&mod->arena,

                                                 3 * sizeof(RsEnumVariant));

        bnd.variants[0] = (RsEnumVariant){

            .name = "Included", .name_len = 8, .has_payload = true,

            .payload_type = RS_TY_USIZE, .payload_struct_id = -1

        };

        bnd.variants[1] = (RsEnumVariant){

            .name = "Excluded", .name_len = 8, .has_payload = true,

            .payload_type = RS_TY_USIZE, .payload_struct_id = -1

        };

        bnd.variants[2] = (RsEnumVariant){ .name = "Unbounded", .name_len = 9 };

        push_enum(mod, bnd);

    }

    if (!strstr(src, "enum Ordering")) {

        RsEnumDef ord;

        memset(&ord, 0, sizeof(ord));

        ord.name = "Ordering";

        ord.name_len = 8;

        ord.variant_count = 3;

        ord.variants = (RsEnumVariant *)rs_alloc(&mod->arena,

                                                 3 * sizeof(RsEnumVariant));

        ord.variants[0] = (RsEnumVariant){ .name = "Less", .name_len = 4 };

        ord.variants[1] = (RsEnumVariant){ .name = "Equal", .name_len = 5 };

        ord.variants[2] = (RsEnumVariant){ .name = "Greater", .name_len = 7 };

        push_enum(mod, ord);

    }

    if (rs_find_enum(mod, "FpCategory", 10) < 0) {

        RsEnumDef fpc;

        memset(&fpc, 0, sizeof(fpc));

        fpc.name = "FpCategory";

        fpc.name_len = 10;

        fpc.variant_count = 5;

        fpc.variants = (RsEnumVariant *)rs_alloc(&mod->arena,

                                                 5 * sizeof(RsEnumVariant));

        fpc.variants[0] = (RsEnumVariant){ .name = "Nan", .name_len = 3 };

        fpc.variants[1] = (RsEnumVariant){ .name = "Infinite", .name_len = 8 };

        fpc.variants[2] = (RsEnumVariant){ .name = "Zero", .name_len = 4 };

        fpc.variants[3] = (RsEnumVariant){ .name = "Subnormal", .name_len = 9 };

        fpc.variants[4] = (RsEnumVariant){ .name = "Normal", .name_len = 6 };

        push_enum(mod, fpc);

    }

    if (!strstr(src, "enum SeekFrom")) {

        RsEnumDef sf;

        memset(&sf, 0, sizeof(sf));

        sf.name = "SeekFrom";

        sf.name_len = 8;

        sf.has_any_payload = true;

        sf.variant_count = 3;

        sf.variants = (RsEnumVariant *)rs_alloc(&mod->arena,

                                                3 * sizeof(RsEnumVariant));

        sf.variants[0] = (RsEnumVariant){

            .name = "Start", .name_len = 5, .has_payload = true,

            .payload_type = RS_TY_INFER, .payload_struct_id = -1

        };

        sf.variants[1] = (RsEnumVariant){

            .name = "End", .name_len = 3, .has_payload = true,

            .payload_type = RS_TY_INFER, .payload_struct_id = -1

        };

        sf.variants[2] = (RsEnumVariant){

            .name = "Current", .name_len = 7, .has_payload = true,

            .payload_type = RS_TY_INFER, .payload_struct_id = -1

        };

        push_enum(mod, sf);

    }

    {

        static const struct { const char *name; RsTypeKind type; } atomics[] = {

            { "ATOMIC_BOOL_INIT", RS_TY_BOOL },

            { "ATOMIC_I8_INIT", RS_TY_I8 },

            { "ATOMIC_I16_INIT", RS_TY_I16 },

            { "ATOMIC_I32_INIT", RS_TY_I32 },

            { "ATOMIC_I64_INIT", RS_TY_I64 },

            { "ATOMIC_ISIZE_INIT", RS_TY_ISIZE },

            { "ATOMIC_U8_INIT", RS_TY_U8 },

            { "ATOMIC_U16_INIT", RS_TY_U16 },

            { "ATOMIC_U32_INIT", RS_TY_U32 },

            { "ATOMIC_U64_INIT", RS_TY_U64 },

            { "ATOMIC_USIZE_INIT", RS_TY_USIZE },

        };

        for (size_t ai = 0; ai < sizeof(atomics) / sizeof(atomics[0]); ai++) {

            const char *an = atomics[ai].name;

            size_t anl = strlen(an);

            if (rs_find_const(mod, an, anl) >= 0) continue;

            RsExpr *zv = rs_new_expr(&mod->arena, RS_EXPR_INT, (RsSpan){0, 0, 0, 0});

            zv->type = atomics[ai].type;

            zv->u.int_lit.val = 0;

            zv->u.int_lit.suffix = atomics[ai].type;

            push_const(mod, (RsConstDef){

                .name = an, .name_len = anl,

                .type = atomics[ai].type, .struct_id = -1,

                .elem_type = RS_TY_INFER, .elem_struct_id = -1,

                .value = zv, .span = (RsSpan){0, 0, 0, 0}

            });

        }

    }

    for (size_t i = prelude_struct_start; i < mod->struct_count; i++)

        mod->structs[i].is_prelude = true;

    for (size_t i = prelude_enum_start; i < mod->enum_count; i++)

        mod->enums[i].is_prelude = true;

}



typedef struct {

    const char *name;

    size_t name_len;

    const char *params[8];

    size_t param_lens[8];

    size_t param_count;

    const char *body;

    size_t body_len;

    bool rep_only;

    bool simple_pattern;

    const char *rep_param;

    size_t rep_param_len;

    char rep_sep;

    const char *pat;

    size_t pat_len;

} RsMacroRule;



static void mb_grow_copy(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {

    if (*len + n + 1 > *cap) {

        size_t ncap = (*cap ? *cap * 2 : 1024);

        while (ncap < *len + n + 1) ncap *= 2;

        *buf = (char *)realloc(*buf, ncap);

        *cap = ncap;

    }

    memcpy(*buf + *len, s, n);

    *len += n;

    (*buf)[*len] = '\0';

}



static const char *mb_skip_noise(const char *p) {

    if (p[0] == '/' && p[1] == '/') {

        while (*p && *p != '\n') p++;

        return p;

    }

    if (p[0] == '/' && p[1] == '*') {

        int depth = 1;

        p += 2;

        while (*p && depth > 0) {

            if (p[0] == '/' && p[1] == '*') { depth++; p += 2; }

            else if (p[0] == '*' && p[1] == '/') { depth--; p += 2; }

            else p++;

        }

        return p;

    }

    if (p[0] == 'r' || (p[0] == 'b' && p[1] == 'r')) {

        const char *q = p + (p[0] == 'b' ? 2 : 1);

        size_t hashes = 0;

        while (*q == '#') { hashes++; q++; }

        if (*q == '"') {

            q++;

            while (*q) {

                if (*q == '"') {

                    size_t found = 0;

                    while (found < hashes && q[1 + found] == '#') found++;

                    if (found == hashes) {

                        q += 1 + hashes;

                        return q;

                    }

                }

                q++;

            }

            return q;

        }

    }

    if (p[0] == 'b' && p[1] == '"') {

        p++;

    }

    if (p[0] == '"') {

        p++;

        while (*p && *p != '"') {

            if (*p == '\\' && p[1]) p += 2;

            else p++;

        }

        if (*p == '"') p++;

        return p;

    }

    if (p[0] == '\'') {

        const char *q = p + 1;

        if (*q == '\\' && q[1]) q += 2;

        else if (*q) q++;

        while (*q && *q != '\'' && *q != '\n') q++;

        if (*q == '\'') return q + 1;

    }

    return p;

}



static const char *mb_macro_definition_end(const char *p) {

    while (*p && *p != '{' && *p != '(' && *p != '[') {

        if (p[0] == '/' && p[1] == '/') {

            while (*p && *p != '\n') p++;

            continue;

        }

        if (p[0] == '/' && p[1] == '*') {

            int depth = 1;

            p += 2;

            while (*p && depth > 0) {

                if (p[0] == '/' && p[1] == '*') { depth++; p += 2; }

                else if (p[0] == '*' && p[1] == '/') { depth--; p += 2; }

                else p++;

            }

            continue;

        }

        p++;

    }

    if (!*p) return p;

    char open = *p;

    char close = open == '{' ? '}' : open == '(' ? ')' : ']';

    int depth = 0;

    while (*p) {

        if (p[0] == '/' && p[1] == '/') {

            while (*p && *p != '\n') p++;

            continue;

        }

        if (p[0] == '/' && p[1] == '*') {

            int cd = 1;

            p += 2;

            while (*p && cd > 0) {

                if (p[0] == '/' && p[1] == '*') { cd++; p += 2; }

                else if (p[0] == '*' && p[1] == '/') { cd--; p += 2; }

                else p++;

            }

            continue;

        }

        if (*p == '"') {

            p++;

            while (*p && *p != '"') {

                if (*p == '\\' && p[1]) p += 2;

                else p++;

            }

            if (*p == '"') p++;

            continue;

        }

        if (*p == open) {

            depth++;

            p++;

            continue;

        }

        if (*p == close) {

            depth--;

            p++;

            if (depth == 0) return p;

            continue;

        }

        p++;

    }

    return p;

}



static int mb_macro_pattern_simple(const char *s, const char *end) {

    int simple_params = 0;

    int rep_without_sep = 0;

    while (s < end) {

        while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' ||

                           *s == '\r' || *s == ',')) s++;

        if (s >= end) break;

        if (*s == '$' && s + 1 < end && s[1] == '(') {

            s += 2;

            int depth = 1;

            while (s < end && depth > 0) {

                if (*s == '(') depth++;

                else if (*s == ')') {

                    depth--;

                    if (depth == 0) { s++; break; }

                }

                s++;

            }

            int has_sep = 0;

            if (s < end && (*s == ',' || *s == ';')) {

                has_sep = 1;

                s++;

            }

            while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' ||

                               *s == '\r')) s++;

            if (s < end && (*s == '*' || *s == '+' || *s == '?')) s++;

            rep_without_sep = !has_sep;

            continue;

        }

        if (*s == '$' && s + 1 < end &&

            (isalpha((unsigned char)s[1]) || s[1] == '_')) {

            s++;

            while (s < end && (isalnum((unsigned char)*s) || *s == '_')) s++;

            while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' ||

                               *s == '\r')) s++;

            if (s >= end || *s != ':') return 0;

            s++;

            while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' ||

                               *s == '\r')) s++;

            if (s >= end || !(isalpha((unsigned char)*s) || *s == '_')) return 0;

            while (s < end && (isalnum((unsigned char)*s) || *s == '_')) s++;

            simple_params++;

            rep_without_sep = 0;

            continue;

        }

        return 0;

    }

    if (simple_params == 0 && rep_without_sep) return 0;

    return 1;

}



static const char *mb_pin_project_end(const char *p, const char **content_start,

                                      const char **content_end) {

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

    if (*p != '{' && *p != '(' && *p != '[') return NULL;

    char open = *p;

    char close = open == '{' ? '}' : open == '(' ? ')' : ']';

    const char *start = p + 1;

    int depth = 0;

    while (*p) {

        if (p[0] == '/' && p[1] == '/') {

            while (*p && *p != '\n') p++;

            continue;

        }

        if (p[0] == '/' && p[1] == '*') {

            int cd = 1;

            p += 2;

            while (*p && cd > 0) {

                if (p[0] == '/' && p[1] == '*') { cd++; p += 2; }

                else if (p[0] == '*' && p[1] == '/') { cd--; p += 2; }

                else p++;

            }

            continue;

        }

        if (*p == '"') {

            p++;

            while (*p && *p != '"') {

                if (*p == '\\' && p[1]) p += 2;

                else p++;

            }

            if (*p == '"') p++;

            continue;

        }

        if (*p == open) { depth++; p++; continue; }

        if (*p == close) {

            depth--;

            if (depth == 0) {

                *content_start = start;

                *content_end = p;

                return p + 1;

            }

            p++;

            continue;

        }

        p++;

    }

    return NULL;

}



static void mb_rewrite_pin_project(char **out, size_t *olen, size_t *ocap,

                                   const char *s, const char *e) {

    while (s < e) {

        const char *skip = mb_skip_noise(s);

        if (skip > s && skip <= e) {

            mb_grow_copy(out, olen, ocap, s, (size_t)(skip - s));

            s = skip;

            continue;

        }

        if (s[0] == '#' && s + 1 < e && s[1] == '[') {

            const char *a = s + 2;

            int depth = 1;

            const char *q = a;

            while (q < e && depth > 0) {

                const char *ns = mb_skip_noise(q);

                if (ns > q && ns <= e) { q = ns; continue; }

                if (*q == '[') depth++;

                else if (*q == ']') {

                    depth--;

                    if (depth == 0) break;

                }

                q++;

            }

            if (q < e && *q == ']') {

                const char *id = a;

                while (id < q && (*id == ' ' || *id == '\t' || *id == '\n' ||

                                  *id == '\r' || *id == '#' || *id == '!')) id++;

                const char *ie = id;

                while (ie < q && (isalnum((unsigned char)*ie) || *ie == '_')) ie++;

                size_t il = (size_t)(ie - id);

                int drop = (il == 3 && memcmp(id, "pin", 3) == 0) ||

                           (il == 7 && memcmp(id, "project", 7) == 0) ||

                           (il == 15 && memcmp(id, "project_replace", 15) == 0);

                if (drop) {

                    s = q + 1;

                    continue;

                }

            }

        }

        mb_grow_copy(out, olen, ocap, s, 1);

        s++;

    }

}



static int mb_expand_delegate_all(char **out, size_t *olen, size_t *ocap,

                                  const char *cs, const char *ce) {

    const char *q = cs;

    for (;;) {

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q + 1 < ce && q[0] == '/' && q[1] == '/') {

            while (q < ce && *q != '\n') q++;

            continue;

        }

        if (q + 1 < ce && q[0] == '/' && q[1] == '*') {

            const char *ns = mb_skip_noise(q);

            q = ns <= ce ? ns : ce;

            continue;

        }

        if (q < ce && *q == '#' && q + 1 < ce && q[1] == '[') {

            int depth = 1;

            q += 2;

            while (q < ce && depth > 0) {

                if (*q == '[') depth++;

                else if (*q == ']') depth--;

                q++;

            }

            continue;

        }

        break;

    }

    if (q >= ce || !(isalpha((unsigned char)*q) || *q == '_')) return 0;

    const char *name_s = q;

    while (q < ce && (isalnum((unsigned char)*q) || *q == '_')) q++;

    const char *name_e = q;

    const char *gen_s = NULL, *gen_e = NULL;

    while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                      *q == '\r')) q++;

    if (q < ce && *q == '<') {

        int depth = 1;

        q++;

        gen_s = q;

        while (q < ce && depth > 0) {

            if (*q == '<') depth++;

            else if (*q == '>') { depth--; if (!depth) break; }

            q++;

        }

        if (depth != 0) return 0;

        gen_e = q;

        if (q < ce && *q == '>') q++;

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

    }

    if (q >= ce || *q != '(') return 0;

    q++;

    int depth = 1;

    const char *ty_s = q;

    while (q < ce && depth > 0) {

        if (*q == '(') depth++;

        else if (*q == ')') {

            depth--;

            if (depth == 0) break;

        }

        q++;

    }

    if (depth != 0) return 0;

    const char *ty_e = q;

    while (ty_e > ty_s && (ty_e[-1] == ' ' || ty_e[-1] == '\t' ||

                           ty_e[-1] == '\n' || ty_e[-1] == '\r')) ty_e--;

    if (ty_e <= ty_s) return 0;

    mb_grow_copy(out, olen, ocap, "pub struct ", 11);

    mb_grow_copy(out, olen, ocap, name_s, (size_t)(name_e - name_s));

    if (gen_s && gen_e > gen_s) {

        mb_grow_copy(out, olen, ocap, "<", 1);

        mb_grow_copy(out, olen, ocap, gen_s, (size_t)(gen_e - gen_s));

        mb_grow_copy(out, olen, ocap, ">", 1);

    }

    mb_grow_copy(out, olen, ocap, " { inner: ", 10);

    mb_grow_copy(out, olen, ocap, ty_s, (size_t)(ty_e - ty_s));

    mb_grow_copy(out, olen, ocap, " }", 2);

    return 1;

}



static int mb_expand_delegate(char **out, size_t *olen, size_t *ocap,

                              const char *name, size_t name_len,

                              const char *cs, const char *ce) {

    (void)cs; (void)ce;

    if (name_len == 15 && memcmp(name, "delegate_stream", 15) == 0) {

        static const char *const sig =

            "fn poll_next(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Option<i64>> { } "

            "fn size_hint(&self) -> (usize, Option<usize>) { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    if (name_len == 13 && memcmp(name, "delegate_sink", 13) == 0) {

        static const char *const sig =

            "fn poll_ready(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<(), i64>> { } "

            "fn start_send(self: core::pin::Pin<&mut Self>, "

            "item: i64) -> Result<(), i64> { } "

            "fn poll_flush(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<(), i64>> { } "

            "fn poll_close(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<(), i64>> { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    if (name_len == 15 && memcmp(name, "delegate_future", 15) == 0) {

        static const char *const sig =

            "fn poll(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<i64> { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    if (name_len == 20 && memcmp(name, "delegate_async_write", 20) == 0) {

        static const char *const sig =

            "fn poll_write(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>, buf: &[u8]) -> "

            "core::task::Poll<Result<usize, i64>> { } "

            "fn poll_flush(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<(), i64>> { } "

            "fn poll_close(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<(), i64>> { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    if (name_len == 19 && memcmp(name, "delegate_async_read", 19) == 0) {

        static const char *const sig =

            "fn poll_read(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>, buf: &mut [u8]) -> "

            "core::task::Poll<Result<usize, i64>> { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    if (name_len == 23 && memcmp(name, "delegate_async_buf_read", 23) == 0) {

        static const char *const sig =

            "fn poll_fill_buf(self: core::pin::Pin<&mut Self>, "

            "cx: &mut core::task::Context<'_>) -> "

            "core::task::Poll<Result<&[u8], i64>> { } "

            "fn consume(self: core::pin::Pin<&mut Self>, amt: usize) { } ";

        mb_grow_copy(out, olen, ocap, sig, strlen(sig));

        return 1;

    }

    return 0;

}



static int mb_expand_generate(char **out, size_t *olen, size_t *ocap,

                              const char *cs, const char *ce, int try_mode) {

    typedef struct {

        const char *name;

        size_t name_len;

        const char *futs[8];

        size_t fut_lens[8];

        size_t fut_count;

    } GenEntry;

    GenEntry entries[8];

    size_t entry_count = 0;

    const char *q = cs;

    for (;;) {

        while (q < ce) {

            if (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' ||

                *q == ',') {

                q++;

                continue;

            }

            if (q + 1 < ce && q[0] == '/' && q[1] == '/') {

                while (q < ce && *q != '\n') q++;

                continue;

            }

            if (q + 1 < ce && q[0] == '/' && q[1] == '*') {

                const char *ns = mb_skip_noise(q);

                q = ns <= ce ? ns : ce;

                continue;

            }

            if (*q == '#' && q + 1 < ce && q[1] == '[') {

                int depth = 1;

                q += 2;

                while (q < ce && depth > 0) {

                    if (*q == '[') depth++;

                    else if (*q == ']') {

                        depth--;

                        if (depth == 0) { q++; break; }

                    }

                    q++;

                }

                continue;

            }

            break;

        }

        if (q >= ce) break;

        if (*q != '(' || entry_count >= 8) return 0;

        q++;

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q >= ce || !(isalpha((unsigned char)*q) || *q == '_')) return 0;

        GenEntry *ge = &entries[entry_count];

        memset(ge, 0, sizeof(*ge));

        ge->name = q;

        while (q < ce && (isalnum((unsigned char)*q) || *q == '_')) q++;

        ge->name_len = (size_t)(q - ge->name);

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q >= ce || *q != ',') return 0;

        q++;

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q >= ce || *q != '<') return 0;

        q++;

        for (;;) {

            while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                              *q == '\r')) q++;

            if (q < ce && *q == '>') { q++; break; }

            if (q >= ce || !(isalpha((unsigned char)*q) || *q == '_')) return 0;

            if (ge->fut_count >= 8) return 0;

            const char *fs = q;

            while (q < ce && (isalnum((unsigned char)*q) || *q == '_')) q++;

            ge->futs[ge->fut_count] = fs;

            ge->fut_lens[ge->fut_count++] = (size_t)(q - fs);

            while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                              *q == '\r')) q++;

            if (q < ce && *q == ',') { q++; continue; }

            if (q < ce && *q == '>') { q++; break; }

            return 0;

        }

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q >= ce || *q != ')') return 0;

        q++;

        entry_count++;

    }

    if (!entry_count) return 0;

    const char *make_fn = try_mode ? "try_maybe_done" : "maybe_done";

    size_t make_len = strlen(make_fn);

    const char *field_ty = try_mode ? "TryMaybeDone" : "MaybeDone";

    size_t field_ty_len = strlen(field_ty);

    for (size_t ei = 0; ei < entry_count; ei++) {

        GenEntry *ge = &entries[ei];

        mb_grow_copy(out, olen, ocap, "pub struct ", 11);

        mb_grow_copy(out, olen, ocap, ge->name, ge->name_len);

        mb_grow_copy(out, olen, ocap, "<", 1);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            if (fi) mb_grow_copy(out, olen, ocap, ", ", 2);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

        }

        mb_grow_copy(out, olen, ocap, "> { ", 4);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

            mb_grow_copy(out, olen, ocap, ": ", 2);

            mb_grow_copy(out, olen, ocap, field_ty, field_ty_len);

            mb_grow_copy(out, olen, ocap, "<", 1);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

            mb_grow_copy(out, olen, ocap, ">, ", 3);

        }

        mb_grow_copy(out, olen, ocap, "}", 1);

        mb_grow_copy(out, olen, ocap, " impl<", 6);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            if (fi) mb_grow_copy(out, olen, ocap, ", ", 2);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

        }

        mb_grow_copy(out, olen, ocap, "> ", 2);

        mb_grow_copy(out, olen, ocap, ge->name, ge->name_len);

        mb_grow_copy(out, olen, ocap, "<", 1);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            if (fi) mb_grow_copy(out, olen, ocap, ", ", 2);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

        }

        mb_grow_copy(out, olen, ocap, "> { pub fn new(", 15);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            if (fi) mb_grow_copy(out, olen, ocap, ", ", 2);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

            mb_grow_copy(out, olen, ocap, ": ", 2);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

        }

        mb_grow_copy(out, olen, ocap, ") -> Self { Self { ", 18);

        for (size_t fi = 0; fi < ge->fut_count; fi++) {

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

            mb_grow_copy(out, olen, ocap, ": ", 2);

            mb_grow_copy(out, olen, ocap, make_fn, make_len);

            mb_grow_copy(out, olen, ocap, "(", 1);

            mb_grow_copy(out, olen, ocap, ge->futs[fi], ge->fut_lens[fi]);

            mb_grow_copy(out, olen, ocap, "), ", 3);

        }

        mb_grow_copy(out, olen, ocap, "} } }", 5);

    }

    return 1;

}



static int mb_expand_new_key_type(char **out, size_t *olen, size_t *ocap,

                                  const char *cs, const char *ce) {

    const char *q = cs;

    int emitted = 0;

    while (q < ce) {

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r')) q++;

        if (q + 1 < ce && q[0] == '/' && q[1] == '/') {

            while (q < ce && *q != '\n') q++;

            continue;

        }

        if (q + 1 < ce && q[0] == '/' && q[1] == '*') {

            const char *ns = mb_skip_noise(q);

            q = ns <= ce ? ns : ce;

            continue;

        }

        if (*q == '#' && q + 1 < ce && q[1] == '[') {

            int depth = 1;

            q += 2;

            while (q < ce && depth > 0) {

                if (*q == '[') depth++;

                else if (*q == ']') {

                    depth--;

                    if (depth == 0) { q++; break; }

                }

                q++;

            }

            continue;

        }

        if (strncmp(q, "pub", 3) == 0 &&

            !(isalnum((unsigned char)q[3]) || q[3] == '_')) {

            q += 3;

            while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                              *q == '\r')) q++;

            if (q < ce && *q == '(') {

                int depth = 1;

                q++;

                while (q < ce && depth > 0) {

                    if (*q == '(') depth++;

                    else if (*q == ')') depth--;

                    q++;

                }

                while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                                  *q == '\r')) q++;

            }

            continue;

        }

        if (strncmp(q, "struct", 6) == 0 &&

            !(isalnum((unsigned char)q[6]) || q[6] == '_')) {

            q += 6;

            while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                              *q == '\r')) q++;

            if (q >= ce || !(isalpha((unsigned char)*q) || *q == '_')) return 0;

            const char *ns = q;

            while (q < ce && (isalnum((unsigned char)*q) || *q == '_')) q++;

            size_t nl = (size_t)(q - ns);

            while (q < ce && *q != ';') q++;

            if (q < ce && *q == ';') q++;

            mb_grow_copy(out, olen, ocap, "#[derive(Copy, Clone, Default)] ", 32);

            mb_grow_copy(out, olen, ocap, "pub struct ", 11);

            mb_grow_copy(out, olen, ocap, ns, nl);

            mb_grow_copy(out, olen, ocap, " { handle: u64 } ", 17);

            mb_grow_copy(out, olen, ocap, "impl From<KeyData> for ", 23);

            mb_grow_copy(out, olen, ocap, ns, nl);

            mb_grow_copy(out, olen, ocap,

                         " { fn from(k: KeyData) -> Self { ", 33);

            mb_grow_copy(out, olen, ocap, ns, nl);

            mb_grow_copy(out, olen, ocap, " { handle: k.as_ffi() } } } ", 28);

            mb_grow_copy(out, olen, ocap, "impl Key for ", 13);

            mb_grow_copy(out, olen, ocap, ns, nl);

            mb_grow_copy(out, olen, ocap,

                         " { fn data(&self) -> KeyData { KeyData::from_ffi(self.handle) } } ", 66);

            emitted++;

            continue;

        }

        q++;

    }

    return emitted > 0;

}



static int mb_expand_float_const_impl(char **out, size_t *olen, size_t *ocap,

                                      const char *cs, const char *ce) {

    const char *q = cs;

    while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                      *q == '\r')) q++;

    if (q >= ce || *q == '@') return 0;

    const char *names[64];

    size_t lens[64];

    size_t count = 0;

    while (q < ce) {

        while (q < ce && (*q == ' ' || *q == '\t' || *q == '\n' ||

                          *q == '\r' || *q == ',')) q++;

        if (q + 1 < ce && q[0] == '/' && q[1] == '/') {

            while (q < ce && *q != '\n') q++;

            continue;

        }

        if (q + 1 < ce && q[0] == '/' && q[1] == '*') {

            const char *ns = mb_skip_noise(q);

            q = ns <= ce ? ns : ce;

            continue;

        }

        if (*q == '#' && q + 1 < ce && q[1] == '[') {

            int depth = 1;

            q += 2;

            while (q < ce && depth > 0) {

                if (*q == '[') depth++;

                else if (*q == ']') {

                    depth--;

                    if (depth == 0) { q++; break; }

                }

                q++;

            }

            continue;

        }

        if (!(isalpha((unsigned char)*q) || *q == '_')) { q++; continue; }

        const char *ns = q;

        while (q < ce && (isalnum((unsigned char)*q) || *q == '_')) q++;

        if (count < 64) {

            names[count] = ns;

            lens[count] = (size_t)(q - ns);

            count++;

        }

    }

    if (!count) return 0;

    mb_grow_copy(out, olen, ocap, "pub trait FloatConst { ", 23);

    for (size_t i = 0; i < count; i++) {

        mb_grow_copy(out, olen, ocap, "fn ", 3);

        mb_grow_copy(out, olen, ocap, names[i], lens[i]);

        mb_grow_copy(out, olen, ocap, "() -> Self; ", 12);

    }

    mb_grow_copy(out, olen, ocap, "}", 1);

    return 1;

}



static int mb_expand_cfg_if(char **out, size_t *olen, size_t *ocap,

                            const char *cs, const char *ce) {

    size_t len = (size_t)(ce - cs);

    char *tmp = (char *)malloc(len + 1);

    if (!tmp) return 0;

    memcpy(tmp, cs, len);

    tmp[len] = '\0';

    RsLexer lex;

    rs_lex_init(&lex, tmp);

    int expect_if = 1;

    for (;;) {

        if (expect_if) {

            if (mcur(&lex)->kind != RS_TOK_IF) {

                free(tmp);

                return 0;

            }

            madv(&lex);

        } else {

            if (mcur(&lex)->kind != RS_TOK_ELSE) {

                free(tmp);

                return 1;

            }

            madv(&lex);

            if (mcur(&lex)->kind == RS_TOK_IF) {

                madv(&lex);

            } else if (mcur(&lex)->kind == RS_TOK_LBRACE) {

                const char *blk = lex.src + mcur(&lex)->span.pos;

                const char *bs = NULL, *be = NULL;

                const char *after = mb_pin_project_end(blk, &bs, &be);

                if (!after || !bs || !be) { free(tmp); return 0; }

                mb_grow_copy(out, olen, ocap, bs, (size_t)(be - bs));

                free(tmp);

                return 1;

            } else {

                free(tmp);

                return 0;

            }

        }

        if (mcur(&lex)->kind != RS_TOK_HASH) { free(tmp); return 0; }

        madv(&lex);

        if (mcur(&lex)->kind != RS_TOK_LBRACKET) { free(tmp); return 0; }

        madv(&lex);

        if (mcur(&lex)->kind != RS_TOK_ID ||

            !mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "cfg")) {

            free(tmp);

            return 0;

        }

        madv(&lex);

        RsTok toks[64];

        size_t count = 0;

        int bracket_depth = 0;

        while (mcur(&lex)->kind != RS_TOK_EOF) {

            if (mcur(&lex)->kind == RS_TOK_RBRACKET && bracket_depth == 0)

                break;

            if (mcur(&lex)->kind == RS_TOK_LBRACKET) bracket_depth++;

            else if (mcur(&lex)->kind == RS_TOK_RBRACKET) bracket_depth--;

            if (count < sizeof(toks) / sizeof(toks[0]))

                toks[count++] = *mcur(&lex);

            madv(&lex);

        }

        if (mcur(&lex)->kind != RS_TOK_RBRACKET) { free(tmp); return 0; }

        madv(&lex);

        int enabled = rs_cfg_eval_tokens(toks, count);

        if (mcur(&lex)->kind != RS_TOK_LBRACE) { free(tmp); return 0; }

        const char *blk = lex.src + mcur(&lex)->span.pos;

        const char *bs = NULL, *be = NULL;

        const char *after = mb_pin_project_end(blk, &bs, &be);

        if (!after || !bs || !be) { free(tmp); return 0; }

        if (enabled) {

            mb_grow_copy(out, olen, ocap, bs, (size_t)(be - bs));

            free(tmp);

            return 1;

        }

        rs_lex_init(&lex, after);

        expect_if = 0;

    }

}





/* ---- General macro_rules matching -------------------------------------

 * Fallback for patterns that mix fixed tokens with repetitions, e.g.

 *   ($v:ident :: $($f:tt),+ $(,)?) => { ... }

 * The simple matcher only handles repetition-only patterns. */



#define MB_CAP_MAX_VALUES 16



typedef struct {

    const char *name;

    size_t len;

    const char *vals[MB_CAP_MAX_VALUES];

    size_t val_lens[MB_CAP_MAX_VALUES];

    size_t count;

} MbCapture;



typedef struct {

    MbCapture caps[8];

    size_t count;

    size_t rep_counts[8];

    size_t rep_count_n;

    unsigned hygiene_id; /* per-expansion label/lifetime suffix */

} MbMatch;



typedef struct { const char *p; const char *end; } MbCursor;



static void mb_skip_ws(MbCursor *c) {

    while (c->p < c->end) {

        if (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r') {

            c->p++;

            continue;

        }

        if (c->p + 1 < c->end && c->p[0] == '/' && c->p[1] == '/') {

            while (c->p < c->end && *c->p != '\n') c->p++;

            continue;

        }

        if (c->p + 1 < c->end && c->p[0] == '/' && c->p[1] == '*') {

            int d = 1;

            c->p += 2;

            while (c->p < c->end && d > 0) {

                if (c->p + 1 < c->end && c->p[0] == '/' && c->p[1] == '*') { d++; c->p += 2; }

                else if (c->p + 1 < c->end && c->p[0] == '*' && c->p[1] == '/') { d--; c->p += 2; }

                else c->p++;

            }

            continue;

        }

        break;

    }

}



static bool mb_group_open(char c) { return c == '(' || c == '[' || c == '{'; }



/* Next token: a whole delimited group, an identifier/number run, a

 * multi-character operator, or one character. */

static bool mb_cur_tok(MbCursor *c, const char **s, size_t *len) {

    mb_skip_ws(c);

    if (c->p >= c->end) return false;

    const char *start = c->p;

    char ch = *c->p;

    if (mb_group_open(ch)) {

        char close = ch == '(' ? ')' : ch == '[' ? ']' : '}';

        int depth = 0;

        while (c->p < c->end) {

            if (*c->p == '"') {

                c->p++;

                while (c->p < c->end && *c->p != '"') {

                    if (*c->p == '\\' && c->p + 1 < c->end) c->p += 2;

                    else c->p++;

                }

                if (c->p < c->end) c->p++;

                continue;

            }

            if (*c->p == ch) depth++;

            else if (*c->p == close) {

                depth--;

                if (!depth) { c->p++; break; }

            }

            c->p++;

        }

    } else if (isalnum((unsigned char)ch) || ch == '_') {

        while (c->p < c->end && (isalnum((unsigned char)*c->p) || *c->p == '_'))

            c->p++;

    } else {

        static const char *const multi[] = {

            "..=", "::", "=>", "->", "..", "==", "!=", "<=", ">=",

            "&&", "||", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",

            "<<", ">>"

        };

        bool matched = false;

        for (size_t i = 0; i < sizeof(multi) / sizeof(multi[0]); i++) {

            size_t ml = strlen(multi[i]);

            if ((size_t)(c->end - c->p) >= ml && !memcmp(c->p, multi[i], ml)) {

                c->p += ml;

                matched = true;

                break;

            }

        }

        if (!matched) c->p++;

    }

    *s = start;

    *len = (size_t)(c->p - start);

    return true;

}



static bool mb_peek_tok(MbCursor c, const char **s, size_t *len) {

    return mb_cur_tok(&c, s, len);

}



static int mb_find_capture(MbMatch *m, const char *name, size_t len) {

    for (size_t i = 0; i < m->count; i++)

        if (m->caps[i].len == len && !memcmp(m->caps[i].name, name, len))

            return (int)i;

    return -1;

}



static void mb_push_capture(MbMatch *m, const char *name, size_t len,

                            const char *val, size_t vlen) {

    int ci = mb_find_capture(m, name, len);

    if (ci < 0) {

        if (m->count >= 8) return;

        ci = (int)m->count++;

        memset(&m->caps[ci], 0, sizeof(m->caps[ci]));

        m->caps[ci].name = name;

        m->caps[ci].len = len;

    }

    MbCapture *c = &m->caps[ci];

    if (c->count < MB_CAP_MAX_VALUES) {

        c->vals[c->count] = val;

        c->val_lens[c->count] = vlen;

        c->count++;

    }

}



static bool mb_match_seq(MbMatch *m, MbCursor *pat, MbCursor *in, int depth);



static bool mb_consume_frag(MbMatch *m, const char *name, size_t nlen,

                            const char *frag, size_t flen,

                            MbCursor *pat, MbCursor *in) {

    mb_skip_ws(in);

    if (in->p >= in->end) return false;

    if (flen == 5 && !memcmp(frag, "ident", 5)) {

        const char *s;

        size_t len;

        MbCursor c = *in;

        if (!mb_cur_tok(&c, &s, &len)) return false;

        if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return false;

        *in = c;

        mb_push_capture(m, name, nlen, s, len);

        return true;

    }

    if (flen == 2 && !memcmp(frag, "tt", 2)) {

        const char *s;

        size_t len;

        if (!mb_cur_tok(in, &s, &len)) return false;

        mb_push_capture(m, name, nlen, s, len);

        return true;

    }

    /* expr/ty/pat/...: consume until the next literal token of the pattern

     * at the same nesting level (or the end of the input). */

    const char *stop = NULL;

    size_t stop_len = 0;

    {

        const char *s;

        size_t len;

        if (mb_peek_tok(*pat, &s, &len) && !(len == 1 && s[0] == '$')) {

            stop = s;

            stop_len = len;

        }

    }

    const char *start = in->p;

    int pd = 0, bd = 0, cd = 0;

    while (in->p < in->end) {

        const char *s;

        size_t len;

        MbCursor c = *in;

        if (!mb_cur_tok(&c, &s, &len)) break;

        if (pd == 0 && bd == 0 && cd == 0 && stop &&

            len == stop_len && !memcmp(s, stop, len))

            break;

        if (len == 1 && s[0] == '(') pd++;

        else if (len == 1 && s[0] == ')') {

            if (pd == 0 && bd == 0 && cd == 0) break;

            if (pd > 0) pd--;

        } else if (len == 1 && s[0] == '[') bd++;

        else if (len == 1 && s[0] == ']') { if (bd > 0) bd--; }

        else if (len == 1 && s[0] == '{') cd++;

        else if (len == 1 && s[0] == '}') { if (cd > 0) cd--; }

        *in = c;

    }

    const char *end = in->p;

    while (end > start && (end[-1] == ' ' || end[-1] == '\t' ||

                          end[-1] == '\n' || end[-1] == '\r'))

        end--;

    if (end == start) return false;

    mb_push_capture(m, name, nlen, start, (size_t)(end - start));

    return true;

}



static bool mb_match_seq(MbMatch *m, MbCursor *pat, MbCursor *in, int depth) {

    if (depth > 16) return false;

    for (;;) {

        mb_skip_ws(pat);

        if (pat->p >= pat->end) return true;

        const char *ps;

        size_t pl;

        if (!mb_cur_tok(pat, &ps, &pl)) return true;

        if (pl == 1 && ps[0] == '$') {

            const char *ns;

            size_t nl;

            if (!mb_peek_tok(*pat, &ns, &nl)) return false;

            mb_cur_tok(pat, &ns, &nl);

            if (nl >= 2 && ns[0] == '(' && ns[nl - 1] == ')') {

                /* Repetition: match the inner sequence as often as possible.

                 * The tokenizer already returns `( ... )` as one group. */

                MbCursor pc = *pat;

                const char *inner = ns + 1;

                const char *inner_end = ns + nl - 1;

                char sep = 0;

                const char *ts;

                size_t tl;

                if (mb_peek_tok(pc, &ts, &tl) && tl == 1 &&

                    (ts[0] == ',' || ts[0] == ';')) {

                    sep = ts[0];

                    mb_cur_tok(&pc, &ts, &tl);

                }

                char op = '*';

                if (mb_peek_tok(pc, &ts, &tl) && tl == 1 &&

                    (ts[0] == '*' || ts[0] == '+' || ts[0] == '?')) {

                    op = ts[0];

                    mb_cur_tok(&pc, &ts, &tl);

                }

                *pat = pc;

                size_t iters = 0;

                for (;;) {

                    MbMatch trial = *m;

                    MbCursor iin = *in;

                    if (iters > 0 && sep) {

                        if (!mb_peek_tok(iin, &ts, &tl) || tl != 1 || ts[0] != sep)

                            break;

                        mb_cur_tok(&iin, &ts, &tl);

                    }

                    MbCursor ipat = { inner, inner_end };

                    if (!mb_match_seq(&trial, &ipat, &iin, depth + 1)) break;

                    MbCursor rest = ipat;

                    mb_skip_ws(&rest);

                    if (rest.p != rest.end) break;

                    if (iin.p == in->p) break;

                    *m = trial;

                    *in = iin;

                    iters++;

                    if (iters > 64) break;

                }

                if (op == '+' && iters == 0) return false;

                if (op == '?' && iters > 1) return false;

                if (m->rep_count_n < 8) m->rep_counts[m->rep_count_n++] = iters;

                continue;

            }

            const char *frag = "tt";

            size_t frag_len = 2;

            {

                const char *cs;

                size_t cl;

                if (mb_peek_tok(*pat, &cs, &cl) && cl == 1 && cs[0] == ':') {

                    mb_cur_tok(pat, &cs, &cl);

                    if (mb_peek_tok(*pat, &cs, &cl)) {

                        mb_cur_tok(pat, &cs, &cl);

                        frag = cs;

                        frag_len = cl;

                    }

                }

            }

            if (!mb_consume_frag(m, ns, nl, frag, frag_len, pat, in))

                return false;

            continue;

        }

        if (pl >= 2 && mb_group_open(ps[0])) {

            const char *is;

            size_t il;

            if (!mb_cur_tok(in, &is, &il)) return false;

            if (il < 2 || is[0] != ps[0] || is[il - 1] != ps[pl - 1]) return false;

            MbCursor pin = { ps + 1, ps + pl - 1 };

            MbCursor iin = { is + 1, is + il - 1 };

            if (!mb_match_seq(m, &pin, &iin, depth + 1)) return false;

            mb_skip_ws(&iin);

            if (iin.p != iin.end) return false;

            continue;

        }

        {

            const char *is;

            size_t il;

            if (!mb_cur_tok(in, &is, &il)) return false;

            if (il != pl || memcmp(is, ps, pl) != 0) return false;

        }

    }

}



/* Hygiene: copy a label/lifetime token from a macro template with a
 * per-expansion suffix so it cannot capture call-site labels (or be
 * captured by them). Char literals ('a') and 'static are exempt.
 * Returns true when *bpp was advanced past a renamed token. */
static bool mb_hyg_copy(char **out, size_t *olen, size_t *ocap,
                        const char **bpp, const char *be, unsigned hyg_id) {
    const char *bp = *bpp;
    if (!hyg_id || bp >= be || bp[0] != '\'' || bp + 1 >= be ||
        !(isalpha((unsigned char)bp[1]) || bp[1] == '_'))
        return false;
    const char *id_end = bp + 1;
    while (id_end < be && (isalnum((unsigned char)*id_end) || *id_end == '_'))
        id_end++;
    bool is_char_lit = id_end < be && *id_end == '\'';
    bool is_static = (size_t)(id_end - (bp + 1)) == 6 &&
                     memcmp(bp + 1, "static", 6) == 0;
    if (is_char_lit || is_static) return false;
    char suf[24];
    int sl = snprintf(suf, sizeof(suf), "__h%u", hyg_id);
    mb_grow_copy(out, olen, ocap, bp, (size_t)(id_end - bp));
    mb_grow_copy(out, olen, ocap, suf, (size_t)sl);
    *bpp = id_end;
    return true;
}

static void mb_expand_body(MbMatch *m, const char *bp, const char *be,

                           int iter, size_t *rep_pos,

                           char **out, size_t *olen, size_t *ocap) {

    while (bp < be) {

        if (bp + 1 < be && bp[0] == '$' && bp[1] == '(') {

            const char *inner = bp + 2;

            const char *q = inner;

            int d = 1;

            while (q < be && d > 0) {

                if (*q == '(') d++;

                else if (*q == ')') d--;

                if (d > 0) q++;

            }

            const char *inner_end = q;

            if (q < be) q++;

            char sep = 0;

            while (q < be && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;

            if (q < be && (*q == ',' || *q == ';')) { sep = *q; q++; }

            while (q < be && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;

            if (q < be && (*q == '*' || *q == '+' || *q == '?')) q++;

            size_t count = *rep_pos < m->rep_count_n ? m->rep_counts[*rep_pos] : 0;

            (*rep_pos)++;

            for (size_t i = 0; i < count; i++) {

                if (i > 0 && sep) mb_grow_copy(out, olen, ocap, &sep, 1);

                mb_expand_body(m, inner, inner_end, (int)i, rep_pos, out, olen, ocap);

            }

            bp = q;

            continue;

        }

        if (bp[0] == '$') {

            const char *ps = ++bp;

            while (bp < be && (isalnum((unsigned char)*bp) || *bp == '_')) bp++;

            size_t pl = (size_t)(bp - ps);

            int ci = mb_find_capture(m, ps, pl);

            if (ci >= 0 && m->caps[ci].count > 0) {

                size_t idx = iter >= 0 && (size_t)iter < m->caps[ci].count

                                 ? (size_t)iter : 0;

                mb_grow_copy(out, olen, ocap, m->caps[ci].vals[idx],

                             m->caps[ci].val_lens[idx]);

            } else {

                mb_grow_copy(out, olen, ocap, "$", 1);

                mb_grow_copy(out, olen, ocap, ps, pl);

            }

            continue;

        }

        if (mb_hyg_copy(out, olen, ocap, &bp, be, m->hygiene_id))
            continue;

        mb_grow_copy(out, olen, ocap, bp, 1);

        bp++;

    }

}



static bool mb_try_general(const RsMacroRule *r, const char *in,

                           const char *in_end, char **out, size_t *olen,

                           size_t *ocap) {

    MbMatch m;

    memset(&m, 0, sizeof(m));

    m.hygiene_id = ++s_macro_hyg_seq;

    MbCursor pat = { r->pat, r->pat + r->pat_len };

    MbCursor cur = { in, in_end };

    mb_skip_ws(&cur);

    /* The stored pattern includes its outer delimiters; match the inner
     * contents against the invocation argument contents. */
    if (pat.p < pat.end && mb_group_open(pat.p[0])) {
        pat.p++;
        pat.end--;
    }

    if (!mb_match_seq(&m, &pat, &cur, 0))
        return false;

    size_t rep_pos = 0;

    mb_expand_body(&m, r->body, r->body + r->body_len, -1, &rep_pos, out, olen, ocap);

    return true;

}



static const char *expand_macro_rules(const char *src, RsArena *arena) {

    if (!strstr(src, "macro_rules!") && !strstr(src, "concat!") &&

        !strstr(src, "pin_project!") && !strstr(src, "delegate_all!") &&

        !strstr(src, "delegate_stream!") && !strstr(src, "delegate_sink!") &&

        !strstr(src, "delegate_future!") && !strstr(src, "delegate_async_") &&

        !strstr(src, "generate!") && !strstr(src, "new_key_type!") &&

        !strstr(src, "float_const_impl!") && !strstr(src, "cfg_if!") &&

        !strstr(src, "prelude!") && !strstr(src, "s!") &&

        !strstr(src, "s_paren!") && !strstr(src, "s_no_extra_traits!"))

        return src;

    int generate_try_mode = strstr(src, "TryMaybeDone") != NULL;

    rs_shim_use(RS_SHIM_PARSER_MACRO_RULES, 1, 1);

    RsMacroRule rules[32];

    size_t rule_count = 0;



    char *out = NULL;

    size_t olen = 0, ocap = 0;

    const char *cur_src = src;

    for (int pass = 0; pass < 4; pass++) {

        olen = 0;

        if (out) out[0] = '\0';

        bool did_expand = false;

        const char *p = cur_src;

    while (*p) {

        if (p[0] == '/' && p[1] == '/') {

            const char *cs = p;

            while (*p && *p != '\n') p++;

            mb_grow_copy(&out, &olen, &ocap, cs, (size_t)(p - cs));

            continue;

        }

        if (p[0] == '/' && p[1] == '*') {

            const char *cs = p;

            int cdepth = 1;

            p += 2;

            while (*p && cdepth > 0) {

                if (p[0] == '/' && p[1] == '*') { cdepth++; p += 2; }

                else if (p[0] == '*' && p[1] == '/') { cdepth--; p += 2; }

                else p++;

            }

            mb_grow_copy(&out, &olen, &ocap, cs, (size_t)(p - cs));

            continue;

        }

        if (*p == '"') {

            const char *ss = p++;

            while (*p && *p != '"') {

                if (*p == '\\' && p[1]) p += 2;

                else p++;

            }

            if (*p == '"') p++;

            mb_grow_copy(&out, &olen, &ocap, ss, (size_t)(p - ss));

            continue;

        }

        if (strncmp(p, "macro_rules!", 12) == 0 && rule_count < 32) {

            const char *def_start = p;

            p += 12;

            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

            const char *ns = p;

            while (isalnum((unsigned char)*p) || *p == '_') p++;

            size_t nl = (size_t)(p - ns);

            const char *def_end = mb_macro_definition_end(p);

            while (*p && *p != '{') p++;

            if (*p == '{') p++;

            /* Parse one or more arms: ( $p1:expr, ... ) => { body } ; */

            while (*p && (!def_end || p < def_end - 1)) {

                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ';') p++;

                if (*p == '}') { p++; break; }

                if (*p != '(') { p++; continue; }

                p++;

                const char *pat_start = p;

                RsMacroRule r;

                memset(&r, 0, sizeof(r));

                r.name = ns;

                r.name_len = nl;

                int pdepth = 1;

                while (*p && pdepth > 0) {

                    while (pdepth == 1 && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',')) p++;

                    if (*p == '(') {

                        pdepth++;

                        p++;

                        continue;

                    }

                    if (*p == ')') {

                        pdepth--;

                        if (pdepth > 0) p++;

                        continue;

                    }

                    if (pdepth == 1 && *p == '$' && p[1] == '(') {

                        const char *rstart = p + 2;

                        p += 2;

                        int rd = 1;

                        while (*p && rd > 0) {

                            if (*p == '(') rd++;

                            else if (*p == ')') rd--;

                            if (rd > 0) p++;

                        }

                        const char *rend = p;

                        if (*p == ')') p++;

                        for (const char *q = rstart; q < rend; q++) {

                            if (*q == '$' && q + 1 < rend &&

                                (isalpha((unsigned char)q[1]) || q[1] == '_')) {

                                const char *ps = q + 1;

                                const char *pe = ps;

                                while (pe < rend && (isalnum((unsigned char)*pe) || *pe == '_')) pe++;

                                if (!r.rep_param) {

                                    r.rep_param = ps;

                                    r.rep_param_len = (size_t)(pe - ps);

                                }

                                break;

                            }

                        }

                        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                        if (*p == ',' || *p == ';') {

                            r.rep_sep = *p;

                            p++;

                            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                        }

                        if (*p == '*' || *p == '+' || *p == '?') p++;

                        continue;

                    }

                    if (pdepth == 1 && *p == '$') {

                        p++;

                        const char *ps = p;

                        while (isalnum((unsigned char)*p) || *p == '_') p++;

                        if (r.param_count < 8 && (size_t)(p - ps) > 0) {

                            r.params[r.param_count] = ps;

                            r.param_lens[r.param_count] = (size_t)(p - ps);

                            r.param_count++;

                        }

                        if (*p == ':') {

                            p++;

                            while (isalnum((unsigned char)*p) || *p == '_') p++;

                        } else {

                            while (*p && pdepth > 0 &&

                                   !(*p == ',' && pdepth == 1) &&

                                   !(*p == '$' &&

                                     (isalnum((unsigned char)p[1]) ||

                                      p[1] == '_' || p[1] == '('))) {

                                if (*p == '(') pdepth++;

                                else if (*p == ')') {

                                    pdepth--;

                                    if (pdepth == 0) break;

                                }

                                p++;

                            }

                        }

                    } else {

                        p++;

                    }

                }

                const char *pat_end = p;

                if (*p == ')') p++;

                r.simple_pattern = mb_macro_pattern_simple(pat_start, pat_end);

                r.pat = pat_start;

                r.pat_len = (size_t)(pat_end - pat_start);

                if (r.param_count == 0 && r.rep_param && r.rep_param_len > 0)

                    r.rep_only = true;

                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                if (p[0] == '=' && p[1] == '>') p += 2;

                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                {

                    char open_c = *p;

                    char close_c = open_c == '(' ? ')' :

                                   open_c == '[' ? ']' : '}';

                    if (open_c == '(' || open_c == '[' || open_c == '{') p++;

                    const char *bs = p;

                    int depth = 1;

                    while (*p && depth > 0) {

                        const char *skip = mb_skip_noise(p);

                        if (skip != p) { p = skip; continue; }

                        if (*p == open_c) depth++;

                        else if (*p == close_c) {

                            depth--;

                            if (depth == 0) break;

                        }

                        p++;

                    }

                    r.body = bs;

                    r.body_len = (size_t)(p - bs);

                    if (*p == close_c) p++;

                }

                if (rule_count < 32) rules[rule_count++] = r;

            }

            if (def_end > def_start) {

                p = def_end;

                mb_grow_copy(&out, &olen, &ocap, def_start,

                             (size_t)(def_end - def_start));

            } else {

                size_t dlen = (size_t)(p - def_start);

                char *defcopy = (char *)malloc(dlen + 1);

                for (size_t di = 0; di < dlen; di++)

                    defcopy[di] = def_start[di] == '$' ? 'x' : def_start[di];

                mb_grow_copy(&out, &olen, &ocap, defcopy, dlen);

                free(defcopy);

            }

            continue;

        }

        /* Check if current identifier matches a macro call `name!(...)` */

        if (isalpha((unsigned char)*p) || *p == '_') {

            const char *is = p;

            while (isalnum((unsigned char)*p) || *p == '_') p++;

            size_t il = (size_t)(p - is);

            const char *pp_bang = NULL;

            if ((il == 11 && memcmp(is, "pin_project", 11) == 0 &&

                 *p == '!')) {

                pp_bang = p + 1;

            } else if (il == 16 && memcmp(is, "pin_project_lite", 16) == 0 &&

                       p[0] == ':' && p[1] == ':') {

                const char *q = p + 2;

                while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;

                if (strncmp(q, "pin_project", 11) == 0) {

                    q += 11;

                    while (*q == ' ' || *q == '\t' || *q == '\n' ||

                           *q == '\r') q++;

                    if (*q == '!') pp_bang = q + 1;

                }

            }

            if (((il == 1 && is[0] == 's') ||

                 (il == 7 && memcmp(is, "s_paren", 7) == 0) ||

                 (il == 17 && memcmp(is, "s_no_extra_traits", 17) == 0)) &&

                *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    (strstr(cs, "struct ") != NULL ||

                     strstr(cs, "union ") != NULL)) {

                    mb_grow_copy(&out, &olen, &ocap, cs, (size_t)(ce - cs));

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il == 7 && memcmp(is, "prelude", 7) == 0 && *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after) {

                    const char *decl =

                        "mod types; mod prelude {"

                        " pub type c_char = i8; pub type c_schar = i8;"

                        " pub type c_uchar = u8; pub type c_short = i16;"

                        " pub type c_ushort = u16; pub type c_int = i32;"

                        " pub type c_uint = u32; pub type c_long = i64;"

                        " pub type c_ulong = u64; pub type c_longlong = i64;"

                        " pub type c_ulonglong = u64; pub type c_float = f32;"

                        " pub type c_double = f64; pub type c_void = u8;"

                        " pub type size_t = usize; pub type ssize_t = isize;"

                        " pub type ptrdiff_t = isize; pub type intptr_t = isize;"

                        " pub type uintptr_t = usize; pub type int8_t = i8;"

                        " pub type int16_t = i16; pub type int32_t = i32;"

                        " pub type int64_t = i64; pub type uint8_t = u8;"

                        " pub type uint16_t = u16; pub type uint32_t = u32;"

                        " pub type uint64_t = u64; pub struct Padding<T>(T);"

                        " pub fn u16_cast_short(x: u16) -> i16 { x as i16 }"

                        " pub fn u32_cast_int(x: u32) -> i32 { x as i32 }"

                        " pub fn u32_cast_long(x: u32) -> i64 { x as i64 }"

                        " pub fn ulong_cast_int(x: u64) -> i32 { x as i32 }"

                        " pub fn ulong_cast_uint(x: u64) -> u32 { x as u32 }"

                        " pub fn u32_cast_ioctl(x: u32) -> u64 { x as u64 }"

                        " }";

                    mb_grow_copy(&out, &olen, &ocap, decl, strlen(decl));

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il == 6 && memcmp(is, "cfg_if", 6) == 0) {

                const char *bang = NULL;

                if (*p == '!') {

                    bang = p;

                } else if (p[0] == ':' && p[1] == ':') {

                    const char *q = p + 2;

                    while (*q == ' ' || *q == '\t' || *q == '\n' ||

                           *q == '\r') q++;

                    if (strncmp(q, "cfg_if", 6) == 0) {

                        q += 6;

                        while (*q == ' ' || *q == '\t' || *q == '\n' ||

                               *q == '\r') q++;

                        if (*q == '!') bang = q;

                    }

                }

                if (bang) {

                    const char *cs = NULL, *ce = NULL;

                    const char *after = mb_pin_project_end(bang + 1, &cs, &ce);

                    if (after && cs && ce &&

                        mb_expand_cfg_if(&out, &olen, &ocap, cs, ce)) {

                        p = after;

                        did_expand = true;

                        continue;

                    }

                }

            }

            if (il == 16 && memcmp(is, "float_const_impl", 16) == 0 &&

                *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    mb_expand_float_const_impl(&out, &olen, &ocap, cs, ce)) {

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il == 12 && memcmp(is, "new_key_type", 12) == 0 &&

                *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    mb_expand_new_key_type(&out, &olen, &ocap, cs, ce)) {

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il == 8 && memcmp(is, "generate", 8) == 0 && *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    mb_expand_generate(&out, &olen, &ocap, cs, ce,

                                       generate_try_mode)) {

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (pp_bang) {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(pp_bang, &cs, &ce);

                if (after && cs && ce) {

                    mb_rewrite_pin_project(&out, &olen, &ocap, cs, ce);

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il == 12 && memcmp(is, "delegate_all", 12) == 0 &&

                *p == '!') {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    mb_expand_delegate_all(&out, &olen, &ocap, cs, ce)) {

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (il > 9 && memcmp(is, "delegate_", 9) == 0 &&

                *p == '!' && il != 12) {

                const char *cs = NULL, *ce = NULL;

                const char *after = mb_pin_project_end(p + 1, &cs, &ce);

                if (after && cs && ce &&

                    mb_expand_delegate(&out, &olen, &ocap, is, il, cs, ce)) {

                    p = after;

                    did_expand = true;

                    continue;

                }

            }

            if (*p == '!' && p[1] == '(' && il == 9 &&

                memcmp(is, "stringify", 9) == 0) {

                /* stringify!(...) -> the argument tokens as a string literal. */

                const char *q = p + 2;

                int sd = 1;

                const char *as = q;

                while (*q && sd > 0) {

                    if (*q == '(') sd++;

                    else if (*q == ')') { sd--; if (!sd) break; }

                    q++;

                }

                while (as < q && (*as == ' ' || *as == '\t' ||

                                  *as == '\n' || *as == '\r')) as++;

                const char *ae = q;

                while (ae > as && (ae[-1] == ' ' || ae[-1] == '\t' ||

                                   ae[-1] == '\n' || ae[-1] == '\r')) ae--;

                mb_grow_copy(&out, &olen, &ocap, "\"", 1);

                for (const char *t = as; t < ae; t++) {

                    if (*t == '"' || *t == '\\')

                        mb_grow_copy(&out, &olen, &ocap, "\\", 1);

                    mb_grow_copy(&out, &olen, &ocap, t, 1);

                }

                mb_grow_copy(&out, &olen, &ocap, "\"", 1);

                if (*q == ')') q++;

                p = q;

                did_expand = true;

                continue;

            }

            if (*p == '!' && p[1] == '(' && il == 6 && memcmp(is, "concat", 6) == 0) {

                const char *save_p = p;

                p += 2;

                char *cbuf = NULL;

                size_t clen = 0, ccap = 0;

                int cok = 1;

                for (;;) {

                    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') p++;

                    if (p[0] == '/' && p[1] == '/') {

                        while (*p && *p != '\n') p++;

                        continue;

                    }

                    if (p[0] == '/' && p[1] == '*') {

                        int cd = 1;

                        p += 2;

                        while (*p && cd > 0) {

                            if (p[0] == '/' && p[1] == '*') { cd++; p += 2; }

                            else if (p[0] == '*' && p[1] == '/') { cd--; p += 2; }

                            else p++;

                        }

                        continue;

                    }

                    if (*p == ')') { p++; break; }

                    if (*p == '"') {

                        const char *ss = p + 1;

                        p++;

                        while (*p && *p != '"') {

                            if (*p == '\\' && p[1]) p += 2;

                            else p++;

                        }

                        if (*p != '"') { cok = 0; break; }

                        mb_grow_copy(&cbuf, &clen, &ccap, ss, (size_t)(p - ss));

                        p++;

                    } else if (*p == '\'') {

                        /* Char literal: append the decoded character. */

                        p++;

                        unsigned long cp = 0;

                        int cdigits = 0;

                        if (*p == '\\') {

                            p++;

                            if (*p == 'n') { cp = '\n'; p++; }

                            else if (*p == 'r') { cp = '\r'; p++; }

                            else if (*p == 't') { cp = '\t'; p++; }

                            else if (*p == '0') { cp = 0; p++; }

                            else if (*p == 'x') {

                                p++;

                                while (isxdigit((unsigned char)*p)) {

                                    cp = cp * 16 + (unsigned long)rs_hex_val(*p);

                                    p++;

                                    cdigits++;

                                }

                            } else if (*p == 'u' && p[1] == '{') {

                                p += 2;

                                while (isxdigit((unsigned char)*p)) {

                                    cp = cp * 16 + (unsigned long)rs_hex_val(*p);

                                    p++;

                                    cdigits++;

                                }

                                if (*p == '}') p++;

                            } else if (*p) { cp = (unsigned char)*p; p++; }

                        } else if (*p) {

                            /* Copy one UTF-8 sequence verbatim. */

                            const char *cs = p;

                            unsigned char c0 = (unsigned char)*p;

                            int extra = (c0 & 0xE0u) == 0xC0u ? 1 :

                                        (c0 & 0xF0u) == 0xE0u ? 2 :

                                        (c0 & 0xF8u) == 0xF0u ? 3 : 0;

                            p++;

                            for (int ei = 0; ei < extra && *p; ei++) p++;

                            if (*p != '\'') { cok = 0; break; }

                            mb_grow_copy(&cbuf, &clen, &ccap, cs, (size_t)(p - cs));

                            p++;

                            cdigits = -1;

                        }

                        if (cdigits >= 0) {

                            if (*p != '\'') { cok = 0; break; }

                            p++;

                            char enc[4];

                            int en = 0;

                            if (cp < 0x80u) enc[en++] = (char)cp;

                            else if (cp < 0x800u) {

                                enc[en++] = (char)(0xC0u | (cp >> 6));

                                enc[en++] = (char)(0x80u | (cp & 0x3Fu));

                            } else if (cp < 0x10000u) {

                                enc[en++] = (char)(0xE0u | (cp >> 12));

                                enc[en++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));

                                enc[en++] = (char)(0x80u | (cp & 0x3Fu));

                            } else {

                                enc[en++] = (char)(0xF0u | (cp >> 18));

                                enc[en++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));

                                enc[en++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));

                                enc[en++] = (char)(0x80u | (cp & 0x3Fu));

                            }

                            for (int ei = 0; ei < en; ei++) {

                                if (enc[ei] == '"' || enc[ei] == '\\')

                                    mb_grow_copy(&cbuf, &clen, &ccap, "\\", 1);

                                mb_grow_copy(&cbuf, &clen, &ccap, enc + ei, 1);

                            }

                        }

                    } else if ((*p == '-' && isdigit((unsigned char)p[1])) ||

                               isdigit((unsigned char)*p)) {

                        const char *ns = p;

                        if (*p == '-') p++;

                        int is_float = 0;

                        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X' ||

                                            p[1] == 'o' || p[1] == 'O' ||

                                            p[1] == 'b' || p[1] == 'B')) {

                            int base_n2 = (p[1] == 'x' || p[1] == 'X') ? 16 :

                                          (p[1] == 'o' || p[1] == 'O') ? 8 : 2;

                            p += 2;

                            while (*p == '_' || (rs_hex_val(*p) >= 0 &&

                                                  rs_hex_val(*p) < base_n2))

                                p++;

                        } else {

                        while (isdigit((unsigned char)*p) || *p == '_') p++;

                        if (*p == '.' && isdigit((unsigned char)p[1])) {

                            is_float = 1;

                            p++;

                            while (isdigit((unsigned char)*p) || *p == '_') p++;

                        }

                        if (*p == 'e' || *p == 'E') {

                            const char *ep = p + 1;

                            if (*ep == '-' || *ep == '+') ep++;

                            if (isdigit((unsigned char)*ep)) {

                                is_float = 1;

                                p = ep;

                                while (isdigit((unsigned char)*p) || *p == '_') p++;

                            }

                        }

                        }

                        const char *num_end = p;

                        while (isalnum((unsigned char)*p) || *p == '_') p++;

                        if (is_float) {

                            /* Keep the literal spelling without its suffix. */

                            for (const char *t = ns; t < num_end; t++)

                                if (*t != '_') mb_grow_copy(&cbuf, &clen, &ccap, t, 1);

                        } else {

                            char nbuf[64];

                            size_t nl2 = 0;

                            int neg2 = 0;

                            if (ns < num_end && *ns == '-') { neg2 = 1; ns++; }

                            unsigned long long val = 0;

                            int base_n = 10;

                            const char *dp = ns;

                            if (dp + 1 < num_end && dp[0] == '0' &&

                                (dp[1] == 'x' || dp[1] == 'X')) { base_n = 16; dp += 2; }

                            else if (dp + 1 < num_end && dp[0] == '0' &&

                                     (dp[1] == 'o' || dp[1] == 'O')) { base_n = 8; dp += 2; }

                            else if (dp + 1 < num_end && dp[0] == '0' &&

                                     (dp[1] == 'b' || dp[1] == 'B')) { base_n = 2; dp += 2; }

                            for (; dp < num_end; dp++) {

                                if (*dp == '_') continue;

                                int dv = rs_hex_val(*dp);

                                if (dv < 0 || dv >= base_n) dv = 0;

                                val = val * (unsigned long long)base_n + (unsigned long long)dv;

                            }

                            if (neg2)

                                nl2 = (size_t)snprintf(nbuf, sizeof(nbuf), "-%llu", val);

                            else

                                nl2 = (size_t)snprintf(nbuf, sizeof(nbuf), "%llu", val);

                            mb_grow_copy(&cbuf, &clen, &ccap, nbuf, nl2);

                        }

                    } else if ((p[0] == 't' && p[1] == 'r' && p[2] == 'u' && p[3] == 'e' &&

                                !(isalnum((unsigned char)p[4]) || p[4] == '_')) ||

                               (p[0] == 'f' && p[1] == 'a' && p[2] == 'l' && p[3] == 's' &&

                                p[4] == 'e' && !(isalnum((unsigned char)p[5]) || p[5] == '_'))) {

                        int is_true = p[0] == 't';

                        mb_grow_copy(&cbuf, &clen, &ccap, is_true ? "true" : "false",

                                     is_true ? 4 : 5);

                        p += is_true ? 4 : 5;

                    } else { cok = 0; break; }

                    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                    if (p[0] == '/' && p[1] == '/') {

                        while (*p && *p != '\n') p++;

                    }

                    if (*p == ',') { p++; continue; }

                    if (*p == ')') { p++; break; }

                    cok = 0;

                    break;

                }

                if (cok) {

                    mb_grow_copy(&out, &olen, &ocap, "\"", 1);

                    if (clen) mb_grow_copy(&out, &olen, &ocap, cbuf ? cbuf : "", clen);

                    mb_grow_copy(&out, &olen, &ocap, "\"", 1);

                    free(cbuf);

                    did_expand = true;

                    continue;

                }

                free(cbuf);

                p = is + il;

                (void)save_p;

            }

            if (*p == '!' && p[1] == '(') {

                bool name_known = false;

                for (size_t ri = 0; ri < rule_count; ri++) {

                    if (rules[ri].name_len == il && memcmp(rules[ri].name, is, il) == 0) {

                        name_known = true;

                        break;

                    }

                }

                if (name_known) {

                    p += 2; /* skip '!(' */

                    const char *inv_start = p;

                    const char *args[8];

                    size_t arg_lens[8];

                    size_t ac = 0;

                    while (*p && *p != ')') {

                        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

                        if (p[0] == '/' && p[1] == '/') {

                            while (*p && *p != '\n') p++;

                            continue;

                        }

                        if (p[0] == '/' && p[1] == '*') {

                            int cd = 1;

                            p += 2;

                            while (*p && cd > 0) {

                                if (p[0] == '/' && p[1] == '*') { cd++; p += 2; }

                                else if (p[0] == '*' && p[1] == '/') { cd--; p += 2; }

                                else p++;

                            }

                            continue;

                        }

                        if (*p == ')') break;

                        const char *as = p;

                        int pd = 0, bd = 0, cd = 0;

                        while (*p) {

                            const char *skip = mb_skip_noise(p);

                            if (skip != p) { p = skip; continue; }

                            if (*p == '(') pd++;

                            else if (*p == ')') {

                                if (pd == 0 && bd == 0 && cd == 0) break;

                                if (pd > 0) pd--;

                            } else if (*p == '[') bd++;

                            else if (*p == ']') { if (bd > 0) bd--; }

                            else if (*p == '{') cd++;

                            else if (*p == '}') { if (cd > 0) cd--; }

                            else if (*p == ',' && pd == 0 && bd == 0 && cd == 0) break;

                            p++;

                        }

                        const char *ae = p;

                        while (ae > as && (ae[-1] == ' ' || ae[-1] == '\t' || ae[-1] == '\n' || ae[-1] == '\r')) ae--;

                        if (ac < 8) { args[ac] = as; arg_lens[ac] = (size_t)(ae - as); ac++; }

                        if (*p == ',') p++;

                    }

                    const char *inv_end = p;

                    if (*p == ')') p++;

                    /* futures-util's trivial_fn_impls! generates small

                     * Default-returning helper constructors through a pattern

                     * shape that the simple macro_rules matcher cannot match.

                     * Expand the declaration part so downstream imports and

                     * calls resolve. */

                    if (il == 16 && memcmp(is, "trivial_fn_impls", 16) == 0 &&

                        ac >= 1) {

                        const char *a = args[0];

                        const char *ae = a + arg_lens[0];

                        while (a < ae && (*a == ' ' || *a == '\t' ||

                                          *a == '\n' || *a == '\r')) a++;

                        const char *name_s = a;

                        while (a < ae && (isalnum((unsigned char)*a) ||

                                          *a == '_')) a++;

                        const char *name_e = a;

                        while (a < ae && (*a == ' ' || *a == '\t' ||

                                          *a == '\n' || *a == '\r')) a++;

                        const char *gen_s = NULL, *gen_e = NULL;

                        if (a < ae && *a == '<') {

                            gen_s = a + 1;

                            int gd = 1;

                            a++;

                            while (a < ae && gd > 0) {

                                if (*a == '<') gd++;

                                else if (*a == '>') { gd--; if (!gd) break; }

                                a++;

                            }

                            gen_e = a;

                            if (a < ae && *a == '>') a++;

                        }

                        while (a < ae && (*a == ' ' || *a == '\t' ||

                                          *a == '\n' || *a == '\r')) a++;

                        const char *ty_s = a;

                        while (a < ae && *a != '=') a++;

                        const char *ty_e = a;

                        while (ty_e > ty_s && (ty_e[-1] == ' ' ||

                                               ty_e[-1] == '\t' ||

                                               ty_e[-1] == '\n' ||

                                               ty_e[-1] == '\r')) ty_e--;

                        if (name_e > name_s && ty_e > ty_s) {

                            mb_grow_copy(&out, &olen, &ocap, "pub fn ", 7);

                            mb_grow_copy(&out, &olen, &ocap, name_s,

                                         (size_t)(name_e - name_s));

                            if (gen_s && gen_e > gen_s) {

                                mb_grow_copy(&out, &olen, &ocap, "<", 1);

                                mb_grow_copy(&out, &olen, &ocap, gen_s,

                                             (size_t)(gen_e - gen_s));

                                mb_grow_copy(&out, &olen, &ocap, ">", 1);

                            }

                            mb_grow_copy(&out, &olen, &ocap, "() -> ", 6);

                            mb_grow_copy(&out, &olen, &ocap, ty_s,

                                         (size_t)(ty_e - ty_s));

                            mb_grow_copy(&out, &olen, &ocap,

                                         " { Default::default() }", 23);

                            did_expand = true;

                            continue;

                        }

                    }

                    int matched = -1;

                    bool general_matched = false;

                    for (size_t ri = 0; ri < rule_count; ri++) {

                        if (rules[ri].simple_pattern &&

                            rules[ri].name_len == il &&

                            memcmp(rules[ri].name, is, il) == 0 &&

                            (rules[ri].rep_only || rules[ri].param_count == ac)) {

                            matched = (int)ri;

                            break;

                        }

                    }

                    if (matched < 0) {

                        /* Mixed fixed/repetition patterns: general matcher. */

                        for (size_t ri = 0; ri < rule_count; ri++) {

                            if (rules[ri].name_len != il ||

                                memcmp(rules[ri].name, is, il) != 0)

                                continue;

                            if (mb_try_general(&rules[ri], inv_start, inv_end,

                                               &out, &olen, &ocap)) {

                                matched = (int)ri;

                                general_matched = true;

                                break;

                            }

                        }

                    }

                    if (matched < 0) {

                        mb_grow_copy(&out, &olen, &ocap, is, (size_t)(p - is));

                        continue;

                    }

                    if (general_matched) {

                        did_expand = true;

                        continue;

                    }

                    const RsMacroRule *r = &rules[matched];

                    unsigned hyg_id = ++s_macro_hyg_seq;

                    /* Expand body substituting $param -> arg */

                    const char *bp = r->body;

                    const char *be = r->body + r->body_len;

                    while (bp < be) {

                        if (*bp == '$' && bp + 1 < be && bp[1] == '(') {

                            if (r->rep_only) {

                                const char *inner = bp + 2;

                                const char *q = inner;

                                int rd = 1;

                                while (q < be && rd > 0) {

                                    if (*q == '(') rd++;

                                    else if (*q == ')') rd--;

                                    if (rd > 0) q++;

                                }

                                const char *inner_end = q;

                                if (q < be && *q == ')') q++;

                                char sep = 0;

                                while (q < be && (*q == ' ' || *q == '\t' ||

                                                  *q == '\n' || *q == '\r')) q++;

                                if (q < be && (*q == ',' || *q == ';')) {

                                    sep = *q;

                                    q++;

                                    while (q < be && (*q == ' ' || *q == '\t' ||

                                                      *q == '\n' || *q == '\r')) q++;

                                }

                                if (q < be && (*q == '*' || *q == '+' || *q == '?')) q++;

                                for (size_t ai = 0; ai < ac; ai++) {

                                    if (ai > 0 && sep) mb_grow_copy(&out, &olen, &ocap, &sep, 1);

                                    for (const char *ip = inner; ip < inner_end; ) {

                                        if (*ip == '$' && ip + 1 < inner_end &&

                                            (isalpha((unsigned char)ip[1]) || ip[1] == '_')) {

                                            const char *ps = ip + 1;

                                            const char *pe = ps;

                                            while (pe < inner_end &&

                                                   (isalnum((unsigned char)*pe) || *pe == '_')) pe++;

                                            size_t pl = (size_t)(pe - ps);

                                            if (pl == r->rep_param_len &&

                                                memcmp(ps, r->rep_param, pl) == 0)

                                                mb_grow_copy(&out, &olen, &ocap,

                                                             args[ai], arg_lens[ai]);

                                            else {

                                                mb_grow_copy(&out, &olen, &ocap, ip, (size_t)(pe - ip));

                                            }

                                            ip = pe;

                                        } else if (mb_hyg_copy(&out, &olen, &ocap, &ip, inner_end, hyg_id)) {

                                            continue;

                                        } else {

                                            mb_grow_copy(&out, &olen, &ocap, ip, 1);

                                            ip++;

                                        }

                                    }

                                }

                                bp = q;

                                continue;

                            }

                            /* Skip uncaptured repetition like $(#[$m])* */

                            bp += 2;

                            int rd = 1;

                            while (bp < be && rd > 0) {

                                if (*bp == '(') rd++;

                                else if (*bp == ')') rd--;

                                bp++;

                            }

                            if (bp < be && (*bp == '*' || *bp == '+' || *bp == '?')) bp++;

                            continue;

                        }

                        if (*bp == '$') {

                            bp++;

                            const char *ps = bp;

                            while (bp < be && (isalnum((unsigned char)*bp) || *bp == '_')) bp++;

                            size_t pl = (size_t)(bp - ps);

                            bool replaced = false;

                            for (size_t pi = 0; pi < r->param_count && pi < ac; pi++) {

                                if (r->param_lens[pi] == pl && memcmp(r->params[pi], ps, pl) == 0) {

                                    mb_grow_copy(&out, &olen, &ocap, args[pi], arg_lens[pi]);

                                    replaced = true;

                                    break;

                                }

                            }

                            if (!replaced) {

                                if (pl == 5 && memcmp(ps, "crate", 5) == 0) {

                                    mb_grow_copy(&out, &olen, &ocap, "crate", 5);

                                } else {

                                    mb_grow_copy(&out, &olen, &ocap, "$", 1);

                                    mb_grow_copy(&out, &olen, &ocap, ps, pl);

                                }

                            }

                        } else if (mb_hyg_copy(&out, &olen, &ocap, &bp, be, hyg_id)) {

                            continue;

                        } else {

                            mb_grow_copy(&out, &olen, &ocap, bp, 1);

                            bp++;

                        }

                    }

                    did_expand = true;

                    continue;

                }

            }

            mb_grow_copy(&out, &olen, &ocap, is, il);

            continue;

        }

        mb_grow_copy(&out, &olen, &ocap, p, 1);

        p++;

    }

    if (!out) break;

    char *next_src = (char *)rs_alloc(arena, olen + 1);

    memcpy(next_src, out, olen + 1);

    cur_src = next_src;

    if (!did_expand) break;

    }

    free(out);

    return cur_src;

}



static void reset_parse_state(void) {

    memset(s_capture_muts, 0, sizeof(s_capture_muts));

    s_fn_param_count = 0;

    s_closure_count = 0;

    s_closure_seq = 0;

    s_parse_local_count = 0;

    s_type_alias_count = 0;

    s_impl_assoc_count = 0;

    s_impl_self_name = NULL;

    s_impl_self_len = 0;

    s_generic_impl_count = 0;

    s_impl_inst_key_count = 0;

    s_active_subst = false;

    s_parse_import_scope = 0;

    s_next_parse_import_scope = 0;

}



static size_t scan_type_param_decls(RsLexer *lx, RsTypeParam out[8]) {

    memset(out, 0, sizeof(RsTypeParam) * 8);

    if (lx->cur.kind != RS_TOK_LT) return 0;

    rs_lex_next(lx);

    size_t count = 0;

    int depth = 0;

    bool expect_param = true;

    while (lx->cur.kind != RS_TOK_EOF) {

        RsTokKind k = lx->cur.kind;

        if (depth == 0 && k == RS_TOK_GT) {

            rs_lex_next(lx);

            break;

        }

        if (depth == 0 && k == RS_TOK_SHR) {

            rs_lex_next(lx);

            break;

        }

        if (k == RS_TOK_SHR && depth > 0) {

            rs_lex_next(lx);

            if (depth >= 2) {

                depth -= 2;

                continue;

            }

            break;

        }

        if (depth == 0 && k == RS_TOK_COMMA) {

            expect_param = true;

            rs_lex_next(lx);

            continue;

        }

        if (expect_param) {

            if (k == RS_TOK_LABEL || k == RS_TOK_HASH) {

                expect_param = false;

                rs_lex_next(lx);

                continue;

            }

            if (k == RS_TOK_CONST) {

                rs_lex_next(lx);

                if (lx->cur.kind == RS_TOK_ID && count < 8) {

                    out[count].name = lx->cur.text;

                    out[count].len = lx->cur.text_len;

                    out[count].is_const = true;

                }

                if (lx->cur.kind == RS_TOK_ID) rs_lex_next(lx);

                count++;

                expect_param = false;

                continue;

            }

            if (k == RS_TOK_ID) {

                if (count < 8) {

                    out[count].name = lx->cur.text;

                    out[count].len = lx->cur.text_len;

                }

                count++;

                expect_param = false;

                rs_lex_next(lx);

                continue;

            }

        }

        if (k == RS_TOK_LT || k == RS_TOK_LPAREN || k == RS_TOK_LBRACKET) {

            depth++;

        } else if ((k == RS_TOK_GT || k == RS_TOK_RPAREN ||

                    k == RS_TOK_RBRACKET) && depth > 0) {

            depth--;

        }

        rs_lex_next(lx);

    }

    return count;

}



static bool predeclare_attrs_enabled(RsParser *pp) {

    bool enabled = true;

    while (pp->lex.cur.kind == RS_TOK_HASH) {

        advance(pp);

        if (pp->lex.cur.kind == RS_TOK_BANG) advance(pp);

        if (pp->lex.cur.kind != RS_TOK_LBRACKET) break;

        advance(pp);

        int depth = 1;

        bool first = true;

        bool is_cfg = false;

        RsTok toks[64];

        size_t n = 0;

        while (pp->lex.cur.kind != RS_TOK_EOF) {

            RsTokKind k = pp->lex.cur.kind;

            if (k == RS_TOK_RBRACKET && depth == 1) {

                advance(pp);

                break;

            }

            if (k == RS_TOK_LBRACKET) depth++;

            else if (k == RS_TOK_RBRACKET && depth > 1) depth--;

            if (first) {

                is_cfg = k == RS_TOK_ID && pp->lex.cur.text_len == 3 &&

                         memcmp(pp->lex.cur.text, "cfg", 3) == 0;

                first = false;

            } else if (is_cfg && n < sizeof(toks) / sizeof(toks[0])) {

                toks[n++] = pp->lex.cur;

            }

            advance(pp);

        }

        if (is_cfg && !rs_cfg_eval_tokens(toks, n)) enabled = false;

    }

    return enabled;

}



static void predeclare_module_types(RsParser *p, const char *source) {

    RsParser pp;

    memset(&pp, 0, sizeof(pp));

    pp.mod = p->mod;

    rs_lex_init(&pp.lex, source);

    int brace_depth = 0;

    bool disabled = false;

    while (pp.lex.cur.kind != RS_TOK_EOF) {

        RsTok tok = pp.lex.cur;

        if (brace_depth == 0 && tok.kind == RS_TOK_HASH) {

            if (!predeclare_attrs_enabled(&pp)) disabled = true;

            continue;

        }

        if (tok.kind == RS_TOK_LBRACE) {

            brace_depth++;

            rs_lex_next(&pp.lex);

            continue;

        }

        if (tok.kind == RS_TOK_RBRACE) {

            if (brace_depth > 0) brace_depth--;

            if (brace_depth == 0) disabled = false;

            rs_lex_next(&pp.lex);

            continue;

        }

        if (disabled) {

            if (brace_depth == 0 && tok.kind == RS_TOK_SEMI) disabled = false;

            rs_lex_next(&pp.lex);

            continue;

        }

        bool is_union_decl = brace_depth == 0 && tok.kind == RS_TOK_ID &&

                             tok.text_len == 5 &&

                             memcmp(tok.text, "union", 5) == 0;

        if (brace_depth == 0 &&

            (tok.kind == RS_TOK_STRUCT || tok.kind == RS_TOK_ENUM ||

             is_union_decl)) {

            bool is_struct = tok.kind == RS_TOK_STRUCT || is_union_decl;

            rs_lex_next(&pp.lex);

            if (pp.lex.cur.kind != RS_TOK_ID) continue;

            RsTok name = pp.lex.cur;

            rs_lex_next(&pp.lex);

            RsTypeParam tps[8];

            size_t tp_count = 0;

            if (pp.lex.cur.kind == RS_TOK_LT)

                tp_count = scan_type_param_decls(&pp.lex, tps);

            size_t mlen = 0;

            const char *mangled = mg_mangle_decl(p->mod, s_parse_module_id,

                                                 name.text, name.text_len, &mlen);

            if (is_struct) {

                if (rs_find_struct(p->mod, mangled, mlen) < 0) {

                    RsStructDef sd;

                    memset(&sd, 0, sizeof(sd));

                    sd.name = mangled;

                    sd.name_len = mlen;

                    sd.type_param_count = tp_count;

                    if (tp_count > 0)

                        memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));

                    sd.placeholder = true;

                    sd.span = name.span;

                    push_struct(p->mod, sd);

                }

            } else {

                if (rs_find_enum(p->mod, mangled, mlen) < 0) {

                    RsEnumDef ed;

                    memset(&ed, 0, sizeof(ed));

                    ed.name = mangled;

                    ed.name_len = mlen;

                    ed.type_param_count = tp_count;

                    if (tp_count > 0)

                        memcpy(ed.type_params, tps, tp_count * sizeof(RsTypeParam));

                    ed.placeholder = true;

                    ed.span = name.span;

                    push_enum(p->mod, ed);

                }

            }

            continue;

        }

        rs_lex_next(&pp.lex);

    }

}



static void predeclare_all_module_types(RsModule *mod) {

    int saved_module = s_parse_module_id;

    for (int i = 0; i < s_mg.module_count; i++) {

        RsMgModule *module = &s_mg.modules[i];

        if (!module->source) continue;

        s_parse_module_id = i;

        RsParser pp;

        memset(&pp, 0, sizeof(pp));

        pp.mod = mod;

        predeclare_module_types(&pp, module->source);

    }

    s_parse_module_id = saved_module;

}



static void predeclare_all_type_aliases(RsModule *mod) {

    int saved_module = s_parse_module_id;

    const char *prev_path = s_mg_diag_path;

    const char *prev_source = s_mg_diag_source;

    for (int ci = 0; ci < s_mg.crate_count; ci++) {

        int target_crate = s_mg.order[ci];

        for (int i = 0; i < s_mg.module_count; i++) {

            RsMgModule *module = &s_mg.modules[i];

            if (!module->source || module->crate != target_crate) continue;

            s_parse_module_id = i;

            if (module->path) {

                s_mg_diag_path = module->path;

                s_mg_diag_source = module->source;

                cf_micro_diag_set_source("rust", module->path, module->source);

            }

            RsParser pp;

            memset(&pp, 0, sizeof(pp));

            pp.mod = mod;

            rs_lex_init(&pp.lex, module->source);

            s_prepass_aliases = true;

            parse_top_items_until(&pp, RS_TOK_EOF);

            s_prepass_aliases = false;

        }

    }

    s_parse_module_id = saved_module;

    s_mg_diag_path = prev_path;

    s_mg_diag_source = prev_source;

    if (prev_path && prev_source)

        cf_micro_diag_set_source("rust", prev_path, prev_source);

}



static void predeclare_all_consts(RsModule *mod) {

    int saved_module = s_parse_module_id;

    const char *prev_path = s_mg_diag_path;

    const char *prev_source = s_mg_diag_source;

    for (int ci = 0; ci < s_mg.crate_count; ci++) {

        int target_crate = s_mg.order[ci];

        for (int i = 0; i < s_mg.module_count; i++) {

            RsMgModule *module = &s_mg.modules[i];

            if (!module->source || module->crate != target_crate) continue;

            s_parse_module_id = i;

            if (module->path) {

                s_mg_diag_path = module->path;

                s_mg_diag_source = module->source;

                cf_micro_diag_set_source("rust", module->path, module->source);

            }

            RsParser pp;

            memset(&pp, 0, sizeof(pp));

            pp.mod = mod;

            rs_lex_init(&pp.lex, module->source);

            s_prepass_consts = true;

            parse_top_items_until(&pp, RS_TOK_EOF);

            s_prepass_consts = false;

        }

    }

    s_parse_module_id = saved_module;

    s_mg_diag_path = prev_path;

    s_mg_diag_source = prev_source;

    if (prev_path && prev_source)

        cf_micro_diag_set_source("rust", prev_path, prev_source);

}



static void predeclare_all_enum_bodies(RsModule *mod) {

    int saved_module = s_parse_module_id;

    const char *prev_path = s_mg_diag_path;

    const char *prev_source = s_mg_diag_source;

    for (int ci = 0; ci < s_mg.crate_count; ci++) {

        int target_crate = s_mg.order[ci];

        for (int i = 0; i < s_mg.module_count; i++) {

            RsMgModule *module = &s_mg.modules[i];

            if (!module->source || module->crate != target_crate) continue;

            s_parse_module_id = i;

            if (module->path) {

                s_mg_diag_path = module->path;

                s_mg_diag_source = module->source;

                cf_micro_diag_set_source("rust", module->path, module->source);

            }

            RsParser pp;

            memset(&pp, 0, sizeof(pp));

            pp.mod = mod;

            rs_lex_init(&pp.lex, module->source);

            s_prepass_enums = true;

            parse_top_items_until(&pp, RS_TOK_EOF);

            s_prepass_enums = false;

        }

    }

    s_parse_module_id = saved_module;

    s_mg_diag_path = prev_path;

    s_mg_diag_source = prev_source;

    if (prev_path && prev_source)

        cf_micro_diag_set_source("rust", prev_path, prev_source);

}



static void predeclare_all_impl_assoc_types(RsModule *mod) {

    int saved_module = s_parse_module_id;

    const char *prev_path = s_mg_diag_path;

    const char *prev_source = s_mg_diag_source;

    for (int ci = 0; ci < s_mg.crate_count; ci++) {

        int target_crate = s_mg.order[ci];

        for (int i = 0; i < s_mg.module_count; i++) {

            RsMgModule *module = &s_mg.modules[i];

            if (!module->source || module->crate != target_crate) continue;

            s_parse_module_id = i;

            if (module->path) {

                s_mg_diag_path = module->path;

                s_mg_diag_source = module->source;

                cf_micro_diag_set_source("rust", module->path, module->source);

            }

            RsParser pp;

            memset(&pp, 0, sizeof(pp));

            pp.mod = mod;

            rs_lex_init(&pp.lex, module->source);

            s_prepass_assoc = true;

            parse_top_items_until(&pp, RS_TOK_EOF);

            s_prepass_assoc = false;

        }

    }

    s_parse_module_id = saved_module;

    s_mg_diag_path = prev_path;

    s_mg_diag_source = prev_source;

    if (prev_path && prev_source)

        cf_micro_diag_set_source("rust", prev_path, prev_source);

}



static void parse_module_tree(RsModule *mod, int module_id) {

    if (module_id < 0 || module_id >= s_mg.module_count) return;

    RsMgModule *module = &s_mg.modules[module_id];

    if (module->parsed) return;

    module->parsed = 1;

    int saved_module = s_parse_module_id;

    const char *prev_diag_path = s_mg_diag_path;

    const char *prev_diag_source = s_mg_diag_source;

    s_parse_module_id = module_id;

    if (module->path && module->source) {

        s_mg_diag_path = module->path;

        s_mg_diag_source = module->source;

        cf_micro_diag_set_source("rust", module->path, module->source);

    }

    RsParser p;

    memset(&p, 0, sizeof(p));

    p.mod = mod;

    predeclare_module_types(&p, module->source);

    rs_lex_init(&p.lex, module->source);

    parse_top_items_until(&p, RS_TOK_EOF);

    s_parse_module_id = saved_module;

    s_mg_diag_path = prev_diag_path;

    s_mg_diag_source = prev_diag_source;

    if (prev_diag_path && prev_diag_source)

        cf_micro_diag_set_source("rust", prev_diag_path, prev_diag_source);

}



static const char *mg_test_display(RsArena *arena, const char *mangled,

                                   size_t len, size_t *out_len) {

    int module = s_mg.root_module;

    const char *fn_name = mangled;

    size_t fn_len = len;

    if (len > 5 && memcmp(mangled, "_rs_m", 5) == 0) {

        size_t pos = 5;

        int id = 0;

        while (pos < len && mangled[pos] >= '0' && mangled[pos] <= '9') {

            id = id * 10 + (mangled[pos] - '0');

            pos++;

        }

        if (pos + 2 <= len && mangled[pos] == '_' && mangled[pos + 1] == '_' &&

            id >= 0 && id < s_mg.module_count) {

            module = id;

            fn_name = mangled + pos + 2;

            fn_len = len - (pos + 2);

        }

    }

    int chain[32];

    int chain_count = 0;

    int cur = module;

    while (cur >= 0 && cur < s_mg.module_count && chain_count < 32) {

        int parent = s_mg.modules[cur].parent;

        if (parent < 0) break;

        chain[chain_count++] = cur;

        cur = parent;

    }

    int crate = mg_module_crate(module);

    const char *crate_name = (crate >= 0 && crate < s_mg.crate_count)

                                 ? s_mg.crates[crate].name

                                 : "main";

    char buf[512];

    size_t used = 0;

    int n = snprintf(buf + used, sizeof(buf) - used, "%s", crate_name);

    if (n > 0) used += (size_t)n;

    for (int i = chain_count - 1; i >= 0 && used + 8 < sizeof(buf); i--) {

        RsMgModule *m = &s_mg.modules[chain[i]];

        n = snprintf(buf + used, sizeof(buf) - used, "::%.*s",

                     (int)m->name_len, m->name);

        if (n > 0) used += (size_t)n;

        if (used >= sizeof(buf)) used = sizeof(buf) - 1;

    }

    if (used + fn_len + 4 >= sizeof(buf)) fn_len = sizeof(buf) - used - 4;

    n = snprintf(buf + used, sizeof(buf) - used, "::%.*s", (int)fn_len,

                 fn_name);

    if (n > 0) used += (size_t)n;

    if (used >= sizeof(buf)) used = sizeof(buf) - 1;

    char *result = (char *)rs_alloc(arena, used + 1);

    memcpy(result, buf, used);

    result[used] = '\0';

    if (out_len) *out_len = used;

    return result;

}



static void prepare_test_mode(RsModule *mod) {

    mod->test_mode = true;

    for (size_t i = 0; i < mod->fn_count; i++) {

        RsFn *fn = &mod->fns[i];

        if (!fn->is_test && fn->name_len == 4 &&

            memcmp(fn->name, "main", 4) == 0) {

            const char *renamed = "__rs_user_main";

            size_t rlen = strlen(renamed);

            char *copy = (char *)rs_alloc(&mod->arena, rlen + 1);

            memcpy(copy, renamed, rlen + 1);

            fn->name = copy;

            fn->name_len = rlen;

            continue;

        }

        if (!fn->is_test) continue;

        if (fn->param_count != 0)

            cf_micro_diag_error_at(fn->span.line, fn->span.col,

                                   "test function '%.*s' must take no parameters",

                                   (int)fn->name_len, fn->name);

        fn->test_name = mg_test_display(&mod->arena, fn->name, fn->name_len,

                                        &fn->test_name_len);

    }

}



static void parse_program_common(const char *source, const char *path,

                                 RsModule *mod) {

    reset_parse_state();

    s_parse_current_mod = mod;

    if (s_crate_graph_file && s_crate_graph_file[0])

        mg_build_graph(mod, s_crate_graph_file, path);

    else

        mg_build_single(mod, source, path);

    mg_resolve_imports(mod);

    const char *root_source = s_mg.modules[s_mg.root_module].source;

    register_prelude_enums(mod, root_source ? root_source : "");

    predeclare_all_module_types(mod);

    predeclare_all_type_aliases(mod);

    predeclare_all_consts(mod);

    predeclare_all_enum_bodies(mod);

    predeclare_all_impl_assoc_types(mod);

    for (int i = 0; i < s_mg.crate_count; i++)

        parse_module_tree(mod, s_mg.crates[s_mg.order[i]].root_module);

    for (size_t ti = 0; ti < mod->trait_impl_count; ti++) {

        const RsTraitImpl *impl = &mod->trait_impls[ti];

        if (impl->is_template)

            continue;

        instantiate_trait_default_methods(mod, impl->trait_name,

                                          impl->trait_len, impl->type_name,

                                          impl->type_len, 0);

    }

    if (s_cfg_test_mode) prepare_test_mode(mod);

}



void rs_parse_program(const char *source, const char *path, RsModule *mod) {

    parse_program_common(source, path, mod);

}



void rs_parse_module(const char *src, RsModule *mod) {

    const char *saved = s_crate_graph_file;

    s_crate_graph_file = NULL;

    parse_program_common(src, s_parse_path, mod);

    s_crate_graph_file = saved;

}
