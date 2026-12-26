#include <limits.h>
#include "internal.h"
#include "diag.h"
#include "cfabric_ir.h"
#include "policy.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    size_t name_len;
    const char *pattern;
    const char *pattern_end;
    const char *body;
    size_t body_len;
    bool exported, reexport, builtin;
    int owner, def_crate;
    unsigned visibility;
} RsMacroRule;

typedef struct {
    RsMacroRule *rules;
    size_t count;
    int module;
} RsMacroScope;

static const char *expand_macro_rules(const char *src, RsArena *arena, RsMacroScope *scope);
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

static const RsTok *cur(const RsParser *p) {
    return &p->lex.cur;
}

static void advance(RsParser *p) {
    rs_lex_next(&p->lex);
}

static bool match(RsParser *p, RsTokKind kind) {
    if (cur(p)->kind == kind) {
        advance(p);
        return true;
    }
    return false;
}

static RsTok expect(RsParser *p, RsTokKind kind) {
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
static void push_enum(RsModule *mod, RsEnumDef ed);
typedef struct RsTypeAlias {
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
    bool resolving;
} RsTypeAlias;

static const char *s_impl_self_name = NULL;
static const RsTypeParam *s_active_tps = NULL;
static size_t s_active_tp_count = 0;
static const RsTypeParam *s_active_fn_tps = NULL;
static size_t s_active_fn_tp_count = 0;

typedef struct {
    int struct_id;
    const char *trait_name;
    size_t trait_len;
    RsTypeParam tps[4];
    size_t tp_count;
    RsParser body_start;
    int module_id;
    bool active;
    bool is_unsafe;
} RsGenericImplTpl;

static RsGenericImplTpl s_generic_impls[64];
static size_t s_generic_impl_count = 0;

static bool s_active_subst = false;
static RsTypeKind s_active_subst_types[4];
static int s_active_subst_sids[4];
static size_t s_active_subst_consts[4];
static size_t s_active_subst_arr_lens[4];
static RsTypeKind s_active_subst_elem_types[4];
static int s_active_subst_elem_sids[4];
static size_t s_last_arg_arr_lens[4];
static RsTypeKind s_last_arg_elem_types[4];
static int s_last_arg_elem_sids[4];

static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len);
static void instantiate_generic_impls(RsModule *mod, int tpl_sid,
                                      const char *inst_name, size_t inst_len,
                                      const RsTypeKind *args,
                                      const int *arg_sids,
                                      const size_t *const_args,
                                      size_t arg_count);

typedef struct {
    const char *self_name;
    size_t self_len;
    const char *name;
    size_t name_len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
} RsImplAssocType;

static RsImplAssocType s_impl_assoc_types[64];
static size_t s_impl_assoc_count = 0;
static bool s_in_trait_body = false;
static size_t s_impl_self_len = 0;
static void push_const(RsModule *mod, RsConstDef cd);

static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,
                                  RsTypeKind *out_elem_type, int *out_elem_sid,
                                  size_t *out_arr_len);

/* Resolve an alias once, in its declaration scope, even when it is
 * first referenced from an earlier module or a generic function. */
static const RsTypeAlias *resolve_alias(RsModule *mod, const char *name, size_t len, RsSpan span) {
    RsMgItem *item = NULL;
    for (int i = 0; i < s_mg.item_count; i++) {
        RsMgItem *candidate = &s_mg.items[i];
        if (!candidate->origin && candidate->kind == RS_MG_ITEM_ALIAS &&
            candidate->mlen == len && !memcmp(candidate->mangled, name, len)) {
            item = candidate;
            break;
        }
    }
    if (!item || !item->alias_source)
        cf_micro_diag_error_at(span.line, span.col, "expected non-generic alias '%.*s'", (int)len, name);
    if (item->alias_type) {
        if (item->alias_type->resolving)
            cf_micro_diag_error_at(span.line, span.col, "cyclic type alias '%.*s'", (int)len, name);
        return item->alias_type;
    }
    RsTypeAlias *alias = rs_alloc(&mod->arena, sizeof(*alias));
    item->alias_type = alias;
    alias->resolving = true;
    alias->struct_id = alias->elem_struct_id = -1;
    RsParser source = {.lex = *item->alias_source, .mod = mod};
    int saved = s_parse_module_id;
    size_t nt = s_active_tp_count, nf = s_active_fn_tp_count;
    const char *self = s_impl_self_name;
    RsBlockImport *imports = s_block_imports;
    s_parse_module_id = item->home_module;
    s_impl_self_name = NULL;
    s_block_imports = NULL;
    s_active_tp_count = s_active_fn_tp_count = 0;
    cf_micro_diag_set_source("rust", s_mg.modules[item->home_module]->path, source.lex.src);
    expect(&source, RS_TOK_EQ);
    alias->type = parse_type_full(&source, &alias->struct_id, &alias->elem_type,
                                  &alias->elem_struct_id, &alias->array_len);
    expect(&source, RS_TOK_SEMI);
    alias->resolving = false;
    s_parse_module_id = saved;
    s_impl_self_name = self;
    s_block_imports = imports;
    s_active_tp_count = nt;
    s_active_fn_tp_count = nf;
    cf_micro_diag_set_source("rust", s_mg.modules[saved]->path, s_mg.modules[saved]->source);
    return alias;
}

static int mangle_type_suffix(const RsModule *mod, char *buf, size_t cap,
                              RsTypeKind ty, int sid) {
    if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0) {
        const char *n = (ty == RS_TY_STRUCT) ? mod->structs[sid].name : mod->enums[sid].name;
        size_t l = (ty == RS_TY_STRUCT) ? mod->structs[sid].name_len : mod->enums[sid].name_len;
        return snprintf(buf, cap, "__%.*s", (int)l, n);
    }
    return snprintf(buf, cap, "__%s", rs_type_name(ty));
}

static size_t parse_type_arg_list(RsParser *p, RsTypeKind out_types[4],
                                  int out_sids[4], size_t out_consts[4]) {
    expect(p, RS_TOK_LT);
    size_t count = 0;
    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&
           cur(p)->kind != RS_TOK_EOF) {
        if (match(p, RS_TOK_LABEL)) {
            if (!match(p, RS_TOK_COMMA)) break;
            continue;
        }
        if (count >= 4) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many generic type arguments (max 4)");
        }
        out_sids[count] = -1;
        s_last_arg_arr_lens[count] = 0;
        s_last_arg_elem_types[count] = RS_TY_INFER;
        s_last_arg_elem_sids[count] = -1;
        if (out_consts) out_consts[count] = 0;
        if (cur(p)->kind == RS_TOK_INT) {
            if (out_consts) out_consts[count] = (size_t)cur(p)->int_val;
            out_types[count] = RS_TY_USIZE;
            advance(p);
        } else {
            size_t alen = 0;
            RsTypeKind ety = RS_TY_INFER;
            int esid = -1;
            out_types[count] = parse_type_full(p, &out_sids[count], &ety, &esid, &alen);
            s_last_arg_arr_lens[count] = alen;
            s_last_arg_elem_types[count] = ety;
            s_last_arg_elem_sids[count] = esid;
        }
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

static size_t fill_type_defaults(const RsTypeParam *params, size_t count,
                                 RsTypeKind *args, int *ids, size_t supplied) {
    while (supplied < count && params[supplied].default_type != RS_TY_INFER) {
        args[supplied] = params[supplied].default_type;
        ids[supplied++] = -1;
    }
    return supplied;
}

static int instantiate_generic_struct(RsModule *mod, int tpl_sid,
                                      const RsTypeKind *args, const int *arg_sids,
                                      const size_t *const_args,
                                      size_t arg_count, RsSpan span) {
    const RsStructDef *tpl = &mod->structs[tpl_sid];
    if (arg_count != tpl->type_param_count) {
        cf_micro_diag_error_at(span.line, span.col,
                               "generic struct '%.*s' expects %zu type arg(s), got %zu",
                               (int)tpl->name_len, tpl->name,
                               tpl->type_param_count, arg_count);
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);
    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {
        if (tpl->type_params[i].is_const) {
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%zu",
                          const_args ? const_args[i] : 0);
        } else {
            n += mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n, args[i], arg_sids[i]);
        }
    }
    size_t mlen = (size_t)n;
    int existing = rs_find_struct(mod, buf, mlen);
    if (existing >= 0) return existing;

    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, buf, mlen + 1);

    RsStructDef inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = mangled;
    inst.name_len = mlen;
    inst.field_count = tpl->field_count;
    inst.is_union = tpl->is_union;
    inst.span = tpl->span;
    if (tpl->field_count > 0) {
        inst.fields = (RsStructField *)rs_alloc(&mod->arena, tpl->field_count * sizeof(RsStructField));
        for (size_t i = 0; i < tpl->field_count; i++) {
            inst.fields[i] = tpl->fields[i];
            if (tpl->fields[i].type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (!tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].type_param,
                               tpl->fields[i].type_param_len) == 0) {
                        inst.fields[i].type = args[k];
                        inst.fields[i].struct_id = arg_sids[k];
                        if (args[k] == RS_TY_ARRAY) {
                            inst.fields[i].elem_type = s_last_arg_elem_types[k];
                            inst.fields[i].elem_struct_id = s_last_arg_elem_sids[k];
                            inst.fields[i].array_len = s_last_arg_arr_lens[k];
                        }
                        inst.fields[i].type_param = NULL;
                        inst.fields[i].type_param_len = 0;
                        break;
                    }
                }
            }
            if (tpl->fields[i].elem_type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (!tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].elem_type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].elem_type_param,
                               tpl->fields[i].elem_type_param_len) == 0) {
                        inst.fields[i].elem_type = args[k];
                        inst.fields[i].elem_struct_id = arg_sids[k];
                        if (inst.fields[i].type == RS_TY_SLICE) {
                            bool is_mut_sl = (inst.fields[i].struct_id >= 0 &&
                                              (size_t)inst.fields[i].struct_id < mod->slice_count)
                                             ? mod->slices[inst.fields[i].struct_id].is_mut : false;
                            inst.fields[i].struct_id = rs_intern_slice(mod, args[k], arg_sids[k], is_mut_sl);
                        }
                        inst.fields[i].elem_type_param = NULL;
                        inst.fields[i].elem_type_param_len = 0;
                        break;
                    }
                }
            }
            if (tpl->fields[i].array_len_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].array_len_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].array_len_param,
                               tpl->fields[i].array_len_param_len) == 0) {
                        inst.fields[i].array_len = const_args ? const_args[k] : 0;
                        inst.fields[i].array_len_param = NULL;
                        inst.fields[i].array_len_param_len = 0;
                        break;
                    }
                }
            }
        }
    }
    int idx = (int)mod->struct_count;
    push_struct(mod, inst);
    instantiate_generic_impls(mod, tpl_sid, inst.name, inst.name_len,
                              args, arg_sids, const_args, arg_count);
    return idx;
}

typedef struct RsEnumArgs {
    int template_id;
    RsTypeKind types[4], elements[4];
    int sids[4], element_ids[4];
    size_t lengths[4];
} RsEnumArgs;

static void fill_enum_instance(RsModule *mod, RsEnumDef *inst,
                               const RsEnumDef *tpl, const RsEnumArgs *arg) {
    inst->pending_args = NULL;
    inst->variant_count = tpl->variant_count;
    inst->has_any_payload = tpl->has_any_payload;
    inst->span = tpl->span;
    if (tpl->variant_count > 0) {
        inst->variants = (RsEnumVariant *)rs_alloc(&mod->arena, tpl->variant_count * sizeof(RsEnumVariant));
        for (size_t i = 0; i < tpl->variant_count; i++) {
            inst->variants[i] = tpl->variants[i];
            if (tpl->variants[i].payload_type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].len == tpl->variants[i].payload_type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->variants[i].payload_type_param,
                               tpl->variants[i].payload_type_param_len) == 0) {
                        inst->variants[i].payload_type = arg->types[k];
                        inst->variants[i].payload_struct_id = arg->sids[k];
                        if (arg->types[k] == RS_TY_ARRAY) {
                            inst->variants[i].payload_elem_type = arg->elements[k];
                            inst->variants[i].payload_elem_struct_id = arg->element_ids[k];
                            inst->variants[i].payload_array_len = arg->lengths[k];
                        }
                        inst->variants[i].payload_type_param = NULL;
                        inst->variants[i].payload_type_param_len = 0;
                        break;
                    }
                }
            }
        }
    }
}

static int instantiate_generic_enum(RsModule *mod, int tpl_eid,
                                    const RsTypeKind *args, const int *arg_sids,
                                    size_t arg_count, RsSpan span) {
    const RsEnumDef *tpl = &mod->enums[tpl_eid];
    if (arg_count != tpl->type_param_count) {
        cf_micro_diag_error_at(span.line, span.col,
                               "generic enum '%.*s' expects %zu type arg(s), got %zu",
                               (int)tpl->name_len, tpl->name,
                               tpl->type_param_count, arg_count);
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);
    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {
        n += mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n, args[i], arg_sids[i]);
    }
    size_t mlen = (size_t)n;
    int existing = rs_find_enum(mod, buf, mlen);
    if (existing >= 0) return existing;

    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, buf, mlen + 1);

    RsEnumDef inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = mangled;
    inst.name_len = mlen;
    RsEnumArgs values = {.template_id = tpl_eid};
    for (size_t i = 0; i < arg_count; i++) {
        values.types[i] = args[i];
        values.sids[i] = arg_sids[i];
        values.elements[i] = s_last_arg_elem_types[i];
        values.element_ids[i] = s_last_arg_elem_sids[i];
        values.lengths[i] = s_last_arg_arr_lens[i];
    }
    if (tpl->forward_decl) {
        inst.pending_args = rs_alloc(&mod->arena, sizeof(values));
        *inst.pending_args = values;
        inst.span = span;
    } else {
        fill_enum_instance(mod, &inst, tpl, &values);
    }
    int idx = (int)mod->enum_count;
    push_enum(mod, inst);
    return idx;
}

static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,
                                  RsTypeKind *out_elem_type, int *out_elem_sid,
                                  size_t *out_arr_len) {
    if (out_struct_id) *out_struct_id = -1;
    if (out_elem_type) *out_elem_type = RS_TY_INFER;
    if (out_elem_sid) *out_elem_sid = -1;
    if (out_arr_len) *out_arr_len = 0;

    if (match(p, RS_TOK_FN)) {
        expect(p, RS_TOK_LPAREN);
        int pdepth = 1;
        while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {
            if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;
            else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;
            advance(p);
        }
        if (match(p, RS_TOK_ARROW)) {
            int depth = 0;
            while (cur(p)->kind != RS_TOK_EOF) {
                if (depth == 0 &&
                    (cur(p)->kind == RS_TOK_COMMA ||
                     cur(p)->kind == RS_TOK_RPAREN ||
                     cur(p)->kind == RS_TOK_RBRACE ||
                     cur(p)->kind == RS_TOK_SEMI ||
                     cur(p)->kind == RS_TOK_GT))
                    break;
                if (cur(p)->kind == RS_TOK_LT ||
                    cur(p)->kind == RS_TOK_LPAREN ||
                    cur(p)->kind == RS_TOK_LBRACKET) depth++;
                else if ((cur(p)->kind == RS_TOK_GT ||
                          cur(p)->kind == RS_TOK_RPAREN ||
                          cur(p)->kind == RS_TOK_RBRACKET) && depth > 0) depth--;
                advance(p);
            }
        }
        if (out_struct_id)
            *out_struct_id = rs_intern_ptr(p->mod, RS_TY_VOID, -1, false);
        return RS_TY_PTR;
    }

    if (cur(p)->kind == RS_TOK_LPAREN) {
        advance(p);
        if (match(p, RS_TOK_RPAREN)) return RS_TY_VOID;
        RsTypeKind types[8];
        int sids[8];
        size_t count = 0;
        for (;;) {
            if (count >= 8) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many tuple elements (max 8)");
            }
            sids[count] = -1;
            types[count] = parse_type_full(p, &sids[count], NULL, NULL, NULL);
            count++;
            if (!match(p, RS_TOK_COMMA)) break;
            if (cur(p)->kind == RS_TOK_RPAREN) break;
        }
        expect(p, RS_TOK_RPAREN);
        if (count == 1) {
            if (out_struct_id) *out_struct_id = sids[0];
            return types[0];
        }
        if (out_struct_id) *out_struct_id = rs_intern_tuple(p->mod, types, sids, count);
        return RS_TY_TUPLE;
    }
    if (match(p, RS_TOK_AMP)) {
        (void)match(p, RS_TOK_LABEL);
        bool is_mut_slice = match(p, RS_TOK_MUT);
        if (match(p, RS_TOK_LBRACKET)) {
            int esid = -1;
            RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);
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
        if (out_struct_id) *out_struct_id = rs_intern_ptr(p->mod, ety, esid, is_mut_ptr);
        return RS_TY_PTR;
    }
    if (match(p, RS_TOK_LBRACKET)) {
        int esid = -1;
        RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);
        if (match(p, RS_TOK_RBRACKET)) {
            if (out_elem_type) *out_elem_type = ety;
            if (out_elem_sid) *out_elem_sid = esid;
            if (out_struct_id) *out_struct_id = rs_intern_slice(p->mod, ety, esid, false);
            return RS_TY_SLICE;
        }
        expect(p, RS_TOK_SEMI);
        RsTok len_tok = expect(p, RS_TOK_INT);
        expect(p, RS_TOK_RBRACKET);
        if (out_elem_type) *out_elem_type = ety;
        if (out_elem_sid) *out_elem_sid = esid;
        if (out_arr_len) *out_arr_len = (size_t)len_tok.int_val;
        return RS_TY_ARRAY;
    }
    RsTok id = expect(p, RS_TOK_ID);
    if (s_active_fn_tps && s_active_fn_tp_count > 0) {
        for (size_t i = 0; i < s_active_fn_tp_count; i++) {
            if (!s_active_fn_tps[i].is_const &&
                s_active_fn_tps[i].len == id.text_len &&
                memcmp(s_active_fn_tps[i].name, id.text, id.text_len) == 0) {
                if (match(p, RS_TOK_COLONCOLON)) {
                    while (cur(p)->kind == RS_TOK_ID) {
                        advance(p);
                        if (!match(p, RS_TOK_COLONCOLON)) break;
                    }
                }
                if (out_struct_id) *out_struct_id = -1;
                return RS_TY_INFER;
            }
        }
    }
    if (s_active_tps && s_active_tp_count > 0) {
        for (size_t i = 0; i < s_active_tp_count; i++) {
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
                        while (match(p, RS_TOK_COLONCOLON)) {
                            if (cur(p)->kind != RS_TOK_ID) break;
                            advance(p);
                        }
                        if (out_struct_id) *out_struct_id = -1;
                        return RS_TY_INFER;
                    }
                    if (out_struct_id) *out_struct_id = s_active_subst_sids[i];
                    if (out_elem_type) *out_elem_type = s_active_subst_elem_types[i];
                    if (out_elem_sid) *out_elem_sid = s_active_subst_elem_sids[i];
                    if (out_arr_len) *out_arr_len = s_active_subst_arr_lens[i];
                    return s_active_subst_types[i];
                }
                if (match(p, RS_TOK_COLONCOLON)) {
                    while (cur(p)->kind == RS_TOK_ID) {
                        advance(p);
                        if (!match(p, RS_TOK_COLONCOLON)) break;
                    }
                }
                if (out_struct_id) *out_struct_id = -1;
                return RS_TY_INFER;
            }
        }
    }
    bool is_self_type = false;
    if ((s_impl_self_name || s_in_trait_body) &&
        id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {
        if (match(p, RS_TOK_COLONCOLON)) {
            RsTok aname = expect(p, RS_TOK_ID);
            if (s_in_trait_body) return RS_TY_INFER;
            for (size_t i = s_impl_assoc_count; i-- > 0;) {
                const RsImplAssocType *at = &s_impl_assoc_types[i];
                if (at->self_len == s_impl_self_len &&
                    at->self_name && s_impl_self_name &&
                    memcmp(at->self_name, s_impl_self_name, s_impl_self_len) == 0 &&
                    at->name_len == aname.text_len &&
                    memcmp(at->name, aname.text, aname.text_len) == 0) {
                    if (out_struct_id) *out_struct_id = at->struct_id;
                    if (out_elem_type) *out_elem_type = at->elem_type;
                    if (out_elem_sid) *out_elem_sid = at->elem_struct_id;
                    if (out_arr_len) *out_arr_len = at->array_len;
                    return at->type;
                }
            }
            cf_micro_diag_error_at(aname.span.line, aname.span.col,
                                   "unknown associated type 'Self::%.*s'",
                                   (int)aname.text_len, aname.text);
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
    if (s_active_tps && s_active_tp_count > 0 && !s_active_subst && path.count == 1 &&
        !(g_cf.cli_flags & CLI_VERILOG) &&
        (mg_text_eq(path.segs[0], path.lens[0], "Vec") ||
         mg_text_eq(path.segs[0], path.lens[0], "Drain") ||
         mg_text_eq(path.segs[0], path.lens[0], "String") ||
         mg_text_eq(path.segs[0], path.lens[0], "Box"))) {
        if (cur(p)->kind == RS_TOK_LT) {
            RsTypeKind _t[4];
            int _s[4];
            size_t _c[4];
            (void)parse_type_arg_list(p, _t, _s, _c);
        }
        if (out_struct_id) *out_struct_id = -1;
        return RS_TY_INFER;
    }
    if (((s_active_tps && s_active_tp_count > 0 && !s_active_subst) ||
         (s_active_fn_tps && s_active_fn_tp_count > 0)) && path.count >= 2 &&
        (mg_text_eq(path.segs[0], path.lens[0], "core") ||
         mg_text_eq(path.segs[0], path.lens[0], "slice") ||
         (mg_text_eq(path.segs[0], path.lens[0], "alloc") &&
          !(g_cf.cli_flags & CLI_VERILOG)))) {
        if (cur(p)->kind == RS_TOK_LT) {
            RsTypeKind _t[4];
            int _s[4];
            size_t _c[4];
            (void)parse_type_arg_list(p, _t, _s, _c);
        }
        if (out_struct_id) *out_struct_id = -1;
        return RS_TY_INFER;
    }
    char raw_path[256];
    rs_join_path(raw_path, sizeof(raw_path), path.segs, path.lens, path.count);
    const char *resolved_name = NULL;
    size_t resolved_len = 0;
    int resolved_kind = 0; /* RS_MG_ITEM_ALIAS when an alias */
    if (is_self_type) {
        RsTypeKind primitive = rs_parse_type_name(s_impl_self_name, s_impl_self_len);
        if (primitive != RS_TY_INFER) return primitive;
        resolved_name = s_impl_self_name;
        resolved_len = s_impl_self_len;
        resolved_kind = RS_MG_ITEM_STRUCT;
    } else {
        RsMgResolved res;
        char err[192];
        err[0] = '\0';
        int rc = mg_lookup_path(s_parse_module_id, path.segs, path.lens,
                                path.count, &res, err, sizeof(err));
        if (rc < 0)
            cf_micro_diag_error_at(id.span.line, id.span.col, "%s",
                                   err[0] ? err : "invalid type path");
        if (rc > 0) {
            if (res.kind == RS_MG_ITEM_PRIMITIVE) {
                RsTypeKind primitive = rs_parse_type_name(res.mangled, res.mlen);
                if (primitive == RS_TY_INFER)
                    cf_micro_diag_error_at(id.span.line, id.span.col,
                                           "unsupported primitive type '%.*s'",
                                           (int)res.mlen, res.mangled);
                return primitive;
            }
            if (res.kind == RS_MG_ITEM_ALIAS ||
                res.kind == RS_MG_ITEM_STRUCT ||
                res.kind == RS_MG_ITEM_ENUM) {
                resolved_name = res.mangled;
                resolved_len = res.mlen;
                resolved_kind = res.kind;
            } else {
                cf_micro_diag_error_at(id.span.line, id.span.col,
                                       "'%s' is not a type", raw_path);
            }
        }
    }
    if (resolved_kind == RS_MG_ITEM_ALIAS) {
        const RsTypeAlias *alias = resolve_alias(p->mod, resolved_name, resolved_len, id.span);
        if (out_struct_id) *out_struct_id = alias->struct_id;
        if (out_elem_type) *out_elem_type = alias->elem_type;
        if (out_elem_sid) *out_elem_sid = alias->elem_struct_id;
        if (out_arr_len) *out_arr_len = alias->array_len;
        return alias->type;
    }
    if (!resolved_name && !is_self_type) {
        RsTypeKind prim = rs_parse_type_name(id.text, id.text_len);
        if (prim != RS_TY_INFER) return prim;
        /* Prelude enums and legacy raw declarations. */
        resolved_name = id.text;
        resolved_len = id.text_len;
    }
    if (!resolved_name)
        cf_micro_diag_error_at(id.span.line, id.span.col,
                               "unknown type '%s'", raw_path);
    int sid = rs_find_struct(p->mod, resolved_name, resolved_len);
    if (sid < 0 && resolved_kind == RS_MG_ITEM_STRUCT && !is_self_type) {
        sid = (int)p->mod->struct_count;
        push_struct(p->mod, (RsStructDef){
            .name = resolved_name, .name_len = resolved_len,
            .span = id.span, .forward_decl = true
        });
    }
    if (sid >= 0) {
        if (p->mod->structs[sid].type_param_count > 0) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t const_args[4] = {0};
            size_t ac = cur(p)->kind == RS_TOK_LT ? parse_type_arg_list(p, args, arg_sids, const_args) : 0;
            const RsStructDef *def = &p->mod->structs[sid];
            ac = fill_type_defaults(def->type_params, def->type_param_count, args, arg_sids, ac);
            sid = instantiate_generic_struct(p->mod, sid, args, arg_sids, const_args, ac, id.span);
        } else if (cur(p)->kind == RS_TOK_LT) {
            /* Lifetimes do not participate in the instantiated type identity. */
            RsLexer look = p->lex;
            madv(&look);
            if (mcur(&look)->kind == RS_TOK_LABEL) {
                RsTypeKind args[4];
                int ids[4];
                if (parse_type_arg_list(p, args, ids, NULL))
                    cf_micro_diag_error_at(id.span.line, id.span.col, "unexpected struct type argument");
            }
        }
        if (out_struct_id) *out_struct_id = sid;
        return RS_TY_STRUCT;
    }
    int eid = rs_find_enum(p->mod, resolved_name, resolved_len);
    bool reserve_enum = eid < 0 && resolved_kind == RS_MG_ITEM_ENUM;
    if (reserve_enum) {
        /* Reserve a stable index for a later definition in the module graph. */
        eid = (int)p->mod->enum_count;
        push_enum(p->mod, (RsEnumDef){
            .name = resolved_name, .name_len = resolved_len,
            .span = id.span, .forward_decl = true
        });
    }
    if (eid >= 0) {
        bool forward = p->mod->enums[eid].forward_decl;
        if (p->mod->enums[eid].type_param_count > 0 || (forward && cur(p)->kind == RS_TOK_LT)) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t ac = cur(p)->kind == RS_TOK_LT ? parse_type_arg_list(p, args, arg_sids, NULL) : 0;
            const RsEnumDef *def = &p->mod->enums[eid];
            ac = fill_type_defaults(def->type_params, def->type_param_count, args, arg_sids, ac);
            if (reserve_enum)
                p->mod->enums[eid].type_param_count = ac;
            eid = instantiate_generic_enum(p->mod, eid, args, arg_sids, ac, id.span);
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
    cf_micro_diag_error_at(id.span.line, id.span.col,
                           "unknown type '%s'", raw_path);
}

static RsTypeKind parse_type(RsParser *p, int *out_struct_id) {
    return parse_type_full(p, out_struct_id, NULL, NULL, NULL);
}

static RsExpr *parse_expr(RsParser *p);
static void parse_block(RsParser *p, RsBlock *blk);

static void push_fn(RsModule *mod, RsFn fn);

typedef struct {
    const char *name;
    size_t len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_sid;
} RsParseLocal;

static RsParseLocal s_parse_locals[128];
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

typedef struct {
    const char *local_name;
    size_t local_len;
    const char *fn_name;
    size_t fn_len;
    const char *cap_names[4];
    size_t cap_lens[4];
    size_t cap_count;
} RsClosureAlias;

static RsClosureAlias s_closures[64];
static size_t s_closure_count = 0;
static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public, bool foreign,
                                 const char *prefix, size_t prefix_len);

typedef struct RsBlockFn {
    RsTok name;
    const char *symbol;
    struct RsBlockFn *next;
} RsBlockFn;
static RsBlockFn *s_block_fns;
static size_t s_closure_seq = 0;

static void collect_captures_block(const RsBlock *blk, const RsParam *params, size_t pcount,
                                   const char *cap_names[4], size_t cap_lens[4],
                                   RsTypeKind cap_types[4], int cap_sids[4], size_t *cap_count);

static void collect_captures(const RsExpr *e, const RsParam *params, size_t pcount,
                             const char *cap_names[4], size_t cap_lens[4],
                             RsTypeKind cap_types[4], int cap_sids[4], size_t *cap_count) {
    if (!e || *cap_count >= 4) return;
    switch (e->kind) {
    case RS_EXPR_VAR: {
        for (size_t i = 0; i < pcount; i++) {
            if (params[i].name_len == e->u.var.len &&
                memcmp(params[i].name, e->u.var.name, e->u.var.len) == 0) return;
        }
        for (size_t i = 0; i < *cap_count; i++) {
            if (cap_lens[i] == e->u.var.len &&
                memcmp(cap_names[i], e->u.var.name, e->u.var.len) == 0) return;
        }
        const RsParseLocal *pl = find_parse_local(e->u.var.name, e->u.var.len);
        if (pl && *cap_count < 4) {
            cap_names[*cap_count] = e->u.var.name;
            cap_lens[*cap_count] = e->u.var.len;
            cap_types[*cap_count] = pl->type;
            cap_sids[*cap_count] = pl->struct_id;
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
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++)
            collect_captures(e->u.call.args.items[i], params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        break;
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
        break;
    case RS_EXPR_FIELD: collect_captures(e->u.field.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    case RS_EXPR_INDEX:
        collect_captures(e->u.index.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        collect_captures(e->u.index.index, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        break;
    case RS_EXPR_TRY: collect_captures(e->u.try_expr.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    default: break;
    }
}

static void collect_captures_block(const RsBlock *blk, const RsParam *params, size_t pcount,
                                   const char *cap_names[4], size_t cap_lens[4],
                                   RsTypeKind cap_types[4], int cap_sids[4], size_t *cap_count) {
    for (size_t i = 0; i < blk->count; i++) {
        const RsStmt *s = blk->items[i];
        if (s->kind == RS_STMT_LET) collect_captures(s->u.let_s.init, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        else if (s->kind == RS_STMT_EXPR) collect_captures(s->u.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        else if (s->kind == RS_STMT_RETURN) collect_captures(s->u.ret_expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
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
    RsParam tmp[16];
    size_t pcount = 0;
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
                bool is_mut = match(p, RS_TOK_MUT);
                RsTok pname = expect(p, RS_TOK_ID);
                int psid = -1;
                RsTypeKind pty = RS_TY_I64;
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

    RsTypeKind ret_ty = RS_TY_I64;
    int ret_sid = -1;
    if (match(p, RS_TOK_ARROW)) {
        ret_ty = parse_type(p, &ret_sid);
    }

    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    char *mangled = (char *)rs_alloc(&p->mod->arena, 40);
    size_t mlen = (size_t)snprintf(mangled, 40, "_rs_closure_%zu", ++s_closure_seq);
    fn.name = mangled;
    fn.name_len = mlen;
    fn.ret_type = ret_ty;
    fn.ret_struct_id = ret_sid;
    fn.span = let_tok.span;
    const char *cap_names[4] = {0};
    size_t cap_lens[4] = {0};
    RsTypeKind cap_types[4] = {0};
    int cap_sids[4] = {0};
    size_t cap_count = 0;
    if (cur(p)->kind == RS_TOK_LBRACE) {
        parse_block(p, &fn.body);
    } else {
        fn.body.tail = parse_expr(p);
    }
    expect(p, RS_TOK_SEMI);
    collect_captures_block(&fn.body, tmp, pcount, cap_names, cap_lens, cap_types, cap_sids, &cap_count);
    for (size_t ci = 0; ci < cap_count && pcount < 16; ci++) {
        tmp[pcount++] = (RsParam){
            .name = cap_names[ci],
            .name_len = cap_lens[ci],
            .type = (cap_types[ci] == RS_TY_INFER) ? RS_TY_I64 : cap_types[ci],
            .struct_id = cap_sids[ci],
            .span = let_tok.span
        };
    }
    fn.param_count = pcount;
    if (pcount > 0) {
        fn.params = (RsParam *)rs_alloc(&p->mod->arena, pcount * sizeof(RsParam));
        memcpy(fn.params, tmp, pcount * sizeof(RsParam));
    }
    push_fn(p->mod, fn);

    if (s_closure_count < 64) {
        RsClosureAlias ca;
        memset(&ca, 0, sizeof(ca));
        ca.local_name = var_name;
        ca.local_len = var_len;
        ca.fn_name = mangled;
        ca.fn_len = mlen;
        ca.cap_count = cap_count;
        for (size_t ci = 0; ci < cap_count; ci++) {
            ca.cap_names[ci] = cap_names[ci];
            ca.cap_lens[ci] = cap_lens[ci];
        }
        s_closures[s_closure_count++] = ca;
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
        if (match(p, RS_TOK_DOTDOT)) {
            update_base = parse_expr(p);
            (void)match(p, RS_TOK_COMMA);
            break;
        }
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many struct field initializers (max 64)");
        }
        RsTok fname = expect(p, RS_TOK_ID);
        RsExpr *fval = NULL;
        if (match(p, RS_TOK_COLON)) {
            fval = parse_expr(p);
        } else {
            fval = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, fname.span);
            fval->u.var.name = fname.text;
            fval->u.var.len = fname.text_len;
            fval->struct_id = -1;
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
        if (sd->is_union)
            cf_micro_diag_error_at(span.line, span.col, "union update is not allowed");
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
                RsExpr *fe = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, span);
                fe->u.field.base = update_base;
                fe->u.field.name = sf->name;
                fe->u.field.name_len = sf->name_len;
                fe->struct_id = -1;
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
            rs_expr_list_push(&p->mod->arena, args, parse_expr(p));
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
    int rc = mg_lookup_path(s_parse_module_id, path->segs, path->lens,
                            path->count, &res, err, sizeof(err));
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
        if (res.kind == RS_MG_ITEM_ALIAS) {
            const RsTypeAlias *alias = resolve_alias(p->mod, res.mangled, res.mlen, span);
            RsTypeKind kind = alias->type;
            int sid = alias->struct_id;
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
    if (path->count == 1) {
        const char *name = path->segs[0];
        size_t len = path->lens[0];
        if (s_impl_self_name && mg_text_eq(name, len, "Self")) {
            name = s_impl_self_name;
            len = s_impl_self_len;
        }
        RsTypeKind prim = rs_parse_type_name(name, len);
        if (prim != RS_TY_INFER) {
            *out_name = name;
            *out_len = len;
            *out_kind = prim;
            *out_sid = -1;
            return 1;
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

static RsExpr *parse_panic_macro(RsParser *p, RsSpan span) {
    advance(p);
    expect(p, RS_TOK_LPAREN);
    int pdepth = 1;
    while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {
        if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;
        else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;
        advance(p);
    }
    RsExpr *f = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);
    f->type = RS_TY_BOOL;
    f->u.bool_val = false;
    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, span);
    e->type = RS_TY_VOID;
    e->u.assert_expr.cond = f;
    return e;
}

static RsExpr *finish_path_expr(RsParser *p, MgPath *path, RsSpan span) {
    char raw[256];
    rs_join_path(raw, sizeof(raw), path->segs, path->lens, path->count);
    if (path->count == 1) {
        const char *name = path->segs[0];
        size_t len = path->lens[0];
        if (parse_local_shadowed(name, len)) {
            if (cur(p)->kind == RS_TOK_LPAREN) {
                advance(p);
                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);
                e->u.call.name = name;
                e->u.call.name_len = len;
                parse_call_args_list(p, &e->u.call.args);
                return e;
            }
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
            e->u.var.name = name;
            e->u.var.len = len;
            e->struct_id = -1;
            return e;
        }
        for (RsBlockFn *fn = s_block_fns; fn; fn = fn->next) {
            if (fn->name.text_len != len || memcmp(name, fn->name.text, len)) continue;
            if (match(p, RS_TOK_LPAREN)) {
                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);
                e->u.call.name = fn->symbol;
                e->u.call.name_len = strlen(fn->symbol);
                parse_call_args_list(p, &e->u.call.args);
                return e;
            }
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
            e->u.var.name = fn->symbol;
            e->u.var.len = strlen(fn->symbol);
            e->struct_id = -1;
            return e;
        }
        if (s_impl_self_name && len == 4 && memcmp(name, "Self", 4) == 0) {
            int sid = rs_find_struct(p->mod, s_impl_self_name, s_impl_self_len);
            if (sid >= 0 && cur(p)->kind == RS_TOK_LBRACE)
                return parse_struct_lit_body(p, sid, s_impl_self_name,
                                             s_impl_self_len, span);
        }
    }
    RsMgResolved full;
    char err[192];
    err[0] = '\0';
    int rc = mg_lookup_path_kind(s_parse_module_id, path->segs, path->lens,
                                 path->count, &full, err, sizeof(err),
                                 cur(p)->kind == RS_TOK_LPAREN);
    if (rc < 0)
        cf_micro_diag_error_at(span.line, span.col, "%s",
                               err[0] ? err : "invalid path");
    if (rc > 0) {
        if (full.kind == RS_MG_ITEM_VARIANT) {
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, span);
            e->struct_id = -1;
            e->u.path.type_name = full.mangled;
            e->u.path.type_len = full.mlen;
            e->u.path.member = full.variant;
            e->u.path.member_len = full.variant_len;
            if (match(p, RS_TOK_LPAREN)) {
                e->u.path.is_call = true;
                parse_call_args_list(p, &e->u.path.args);
            }
            return e;
        }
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
                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
                e->u.var.name = path->segs[0];
                e->u.var.len = path->lens[0];
                e->struct_id = -1;
                return e;
            }
            cf_micro_diag_error_at(span.line, span.col,
                                   "function '%s' cannot be used as a value",
                                   raw);
        }
        if (full.kind == RS_MG_ITEM_CONST) {
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
            e->u.var.name = full.mangled;
            e->u.var.len = full.mlen;
            e->struct_id = -1;
            return e;
        }
        if (full.kind == RS_MG_ITEM_STRUCT) {
            if (cur(p)->kind == RS_TOK_LBRACE) {
                int sid = rs_find_struct(p->mod, full.mangled, full.mlen);
                if (sid < 0)
                    cf_micro_diag_error_at(span.line, span.col,
                                           "unknown struct '%s'", raw);
                return parse_struct_lit_body(p, sid, full.mangled, full.mlen,
                                             span);
            }
            cf_micro_diag_error_at(span.line, span.col,
                                   "expected '{' after struct name '%s'", raw);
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
        const char *tname = NULL;
        size_t tlen = 0;
        RsTypeKind tkind = RS_TY_INFER;
        int tsid = -1;
        if (resolve_type_prefix(p, &prefix, span, &tname, &tlen, &tkind,
                                &tsid)) {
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
    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    e->u.var.name = path->segs[0];
    e->u.var.len = path->lens[0];
    e->struct_id = -1;
    return e;
}

static RsExpr *finish_turbofish_path(RsParser *p, MgPath *base, RsSpan span) {
    char raw[256];
    rs_join_path(raw, sizeof(raw), base->segs, base->lens, base->count);
    const char *tname = NULL;
    size_t tlen = 0;
    RsTypeKind tkind = RS_TY_INFER;
    int tsid = -1;
    if (!resolve_type_prefix(p, base, span, &tname, &tlen, &tkind, &tsid) ||
        (tkind != RS_TY_STRUCT && tkind != RS_TY_ENUM)) {
        RsMgResolved item;
        char err[192] = {0};
        if (mg_lookup_path(s_parse_module_id, base->segs, base->lens, base->count,
                           &item, err, sizeof(err)) > 0 && item.kind == RS_MG_ITEM_TRAIT) {
            RsExpr *call = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);
            call->u.call.trait_name = item.mangled;
            call->u.call.trait_len = item.mlen;
            expect(p, RS_TOK_LT);
            for (size_t i = 0; i < s_active_fn_tp_count; i++) {
                const RsTypeParam *tp = &s_active_fn_tps[i];
                if (!tp->is_const && tp->len == cur(p)->text_len &&
                    !memcmp(tp->name, cur(p)->text, tp->len)) {
                    call->u.call.trait_param = (unsigned)i + 1;
                    break;
                }
            }
            call->u.call.trait_arg = parse_type(p, NULL);
            expect(p, RS_TOK_GT);
            expect(p, RS_TOK_COLONCOLON);
            RsTok method = expect(p, RS_TOK_ID);
            call->u.call.name = method.text;
            call->u.call.name_len = method.text_len;
            expect(p, RS_TOK_LPAREN);
            parse_call_args_list(p, &call->u.call.args);
            return call;
        }
        cf_micro_diag_error_at(span.line, span.col,
                               "'%s' is not a generic struct or enum", raw);
    }
    RsTypeKind args[4];
    int arg_sids[4];
    size_t const_args[4] = {0};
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

#include "core_prelude.inc"

static void skip_parser_braces(RsParser *p);

/* String lowering expects ordinary escaped text. A raw string's
 * backslashes must survive that conversion literally. */
static void raw_literal_text(RsParser *p, RsTok *tok) {
    if (tok->span.len == tok->text_len + 2 || !memchr(tok->text, '\\', tok->text_len)) return;
    char *text = rs_alloc(&p->mod->arena, 2 * tok->text_len + 1);
    size_t len = 0;
    for (size_t i = 0; i < tok->text_len; i++) {
        if (tok->text[i] == '\\') text[len++] = '\\';
        text[len++] = tok->text[i];
    }
    tok->text = text;
    tok->text_len = len;
}

/* Resolve the macro namespace before parsing an expression path. Only
 * exported compiler builtins may reuse the unqualified expression parser. */
static void resolve_builtin_macro(RsParser *p) {
    RsLexer scan = p->lex;
    MgPath path = {0};
    while (mcur(&scan)->kind == RS_TOK_ID && path.count < RS_MG_MAX_PATH) {
        RsTok segment = *mcur(&scan);
        madv(&scan);
        if (!mmatch(&scan, RS_TOK_COLONCOLON)) return;
        path.segs[path.count] = segment.text;
        path.lens[path.count++] = segment.text_len;
        if (mcur(&scan)->kind != RS_TOK_ID) return;
        RsLexer name = scan;
        RsTok id = *mcur(&scan);
        madv(&scan);
        if (mcur(&scan)->kind != RS_TOK_BANG) {
            scan = name;
            continue;
        }
        RsMgResolved target;
        char err[192] = {0};
        if (mg_lookup_path(s_parse_module_id, path.segs, path.lens, path.count,
                           &target, err, sizeof(err)) != 1 || target.kind != RS_MG_ITEM_MODULE) return;
        int owner = target.target_module;
        const RsMacroScope *scope = &s_mg.modules[owner]->macros;
        for (size_t i = 0; i < scope->count; i++) {
            const RsMacroRule *rule = &scope->rules[i];
            if (rule->builtin && rule->owner == owner && rule->reexport &&
                mg_visible(rule->visibility, owner, s_parse_module_id) &&
                rule->name_len == id.text_len && !memcmp(rule->name, id.text, id.text_len)) {
                p->lex = name;
                return;
            }
        }
        return;
    }
}

static void parse_qualified_name(RsParser *p, MgPath *path);

static RsExpr *parse_primary(RsParser *p) {
    if (cur(p)->kind == RS_TOK_LT) {
        RsSpan span = cur(p)->span;
        advance(p);
        MgPath path;
        parse_qualified_name(p, &path);
        expect(p, RS_TOK_GT);
        expect(p, RS_TOK_COLONCOLON);
        RsTok member = expect(p, RS_TOK_ID);
        if (path.count >= RS_MG_MAX_PATH)
            cf_micro_diag_error_at(span.line, span.col, "qualified type path too long");
        path.segs[path.count] = member.text;
        path.lens[path.count++] = member.text_len;
        return finish_path_expr(p, &path, span);
    }
    if (cur(p)->kind == RS_TOK_ID) resolve_builtin_macro(p);
    RsTok tok = *cur(p);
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
        if (!match(p, RS_TOK_OROR)) {
            expect(p, RS_TOK_PIPE);
            if (cur(p)->kind != RS_TOK_PIPE) {
                for (;;) {
                    if (pcount >= 16) {
                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                               "too many closure parameters (max 16)");
                    }
                    (void)match(p, RS_TOK_AMP);
                    bool is_mut = match(p, RS_TOK_MUT);
                    RsTok pname = expect(p, RS_TOK_ID);
                    int psid = -1;
                    RsTypeKind pty = RS_TY_I64;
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
        RsTypeKind ret_ty = RS_TY_I64;
        int ret_sid = -1;
        if (match(p, RS_TOK_ARROW)) {
            ret_ty = parse_type(p, &ret_sid);
        }
        RsFn fn;
        memset(&fn, 0, sizeof(fn));
        char *mangled = (char *)rs_alloc(&p->mod->arena, 40);
        size_t mlen = (size_t)snprintf(mangled, 40, "_rs_closure_%zu", ++s_closure_seq);
        fn.name = mangled;
        fn.name_len = mlen;
        fn.ret_type = ret_ty;
        fn.ret_struct_id = ret_sid;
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
                fn.params[i].type, fn.params[i].struct_id, RS_TY_INFER, -1
            };
        }
        if (cur(p)->kind == RS_TOK_LBRACE) {
            parse_block(p, &fn.body);
        } else {
            fn.body.tail = parse_expr(p);
        }
        const char *cap_names[4] = {0};
        size_t cap_lens[4] = {0};
        RsTypeKind cap_types[4] = {0};
        int cap_sids[4] = {0};
        size_t cap_count = 0;
        collect_captures_block(&fn.body, tmp, pcount, cap_names, cap_lens,
                               cap_types, cap_sids, &cap_count);
        for (size_t ci = 0; ci < cap_count && pcount < 16; ci++) {
            tmp[pcount++] = (RsParam){
                .name = cap_names[ci],
                .name_len = cap_lens[ci],
                .type = (cap_types[ci] == RS_TY_INFER) ? RS_TY_I64 : cap_types[ci],
                .struct_id = cap_sids[ci],
                .span = tok.span
            };
        }
        fn.param_count = pcount;
        fn.closure_cap_count = cap_count;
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
        return blk;
    }
    if (tok.kind == RS_TOK_RETURN) {
        advance(p);
        RsStmt *rs = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, tok.span);
        if (cur(p)->kind != RS_TOK_COMMA &&
            cur(p)->kind != RS_TOK_RBRACE &&
            cur(p)->kind != RS_TOK_SEMI &&
            cur(p)->kind != RS_TOK_RPAREN &&
            cur(p)->kind != RS_TOK_EOF) {
            rs->u.ret_expr = parse_expr(p);
        }
        RsExpr *blk = cp_unit(&p->mod->arena, tok.span);
        blk->type = RS_TY_INFER;
        rs_block_push(&p->mod->arena, &blk->u.if_expr.then_blk, rs);
        return blk;
    }
    if (tok.kind == RS_TOK_UNSUPPORTED_NUMBER)
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "unknown numeric suffix in '%.*s'", (int)tok.text_len, tok.text);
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
        if (tok.suffix_type == RS_TY_F16 || tok.suffix_type == RS_TY_F128)
            e->u.float_lit.exact = mg_arena_copy(&p->mod->arena, tok.text, tok.text_len);
        else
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
        e->type = RS_TY_SLICE;
        e->elem_type = RS_TY_U8;
        e->elem_struct_id = -1;
        e->struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);
        return e;
    }
    if (tok.kind == RS_TOK_STR) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);
        raw_literal_text(p, &tok);
        e->u.str_lit.ptr = tok.text;
        e->u.str_lit.len = tok.text_len;
        return e;
    }
    if (tok.kind == RS_TOK_LBRACKET) {
        advance(p);
        if (cur(p)->kind == RS_TOK_RBRACKET) {
            advance(p);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);
            e->type = RS_TY_ARRAY;
            return e;
        }
        RsExpr *first = parse_expr(p);
        if (match(p, RS_TOK_SEMI)) {
            RsTok cnt = expect(p, RS_TOK_INT);
            expect(p, RS_TOK_RBRACKET);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_REPEAT, tok.span);
            e->type = RS_TY_ARRAY;
            e->array_len = (size_t)cnt.int_val;
            e->u.array_repeat.val = first;
            e->u.array_repeat.count = (size_t)cnt.int_val;
            return e;
        }
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);
        e->type = RS_TY_ARRAY;
        rs_expr_list_push(&p->mod->arena, &e->u.array_lit.elems, first);
        while (match(p, RS_TOK_COMMA)) {
            if (cur(p)->kind == RS_TOK_RBRACKET) break;
            rs_expr_list_push(&p->mod->arena, &e->u.array_lit.elems, parse_expr(p));
        }
        e->array_len = e->u.array_lit.elems.count;
        expect(p, RS_TOK_RBRACKET);
        return e;
    }
    if (tok.kind == RS_TOK_MATCH) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, tok.span);
        e->u.match_expr.subject = parse_expr(p);
        expect(p, RS_TOK_LBRACE);
        RsMatchArm tmp_arms[64];
        size_t arm_count = 0;
        while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
            if (arm_count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many match arms (max 64)");
            }
            RsSpan aspan = cur(p)->span;
            RsMatchPat tmp_pats[16];
            size_t pat_count = 0;
            for (;;) {
                if (pat_count >= 16) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many patterns in match arm (max 16)");
                }
                RsMatchPat pat;
                memset(&pat, 0, sizeof(pat));
                if (cur(p)->kind == RS_TOK_ID &&
                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {
                    advance(p);
                    pat.is_wildcard = true;
                } else if (match(p, RS_TOK_LBRACKET)) {
                    pat.lo = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, aspan);
                    pat.lo->type = RS_TY_ARRAY;
                    RsExprList *elems = &pat.lo->u.array_lit.elems;
                    while (cur(p)->kind != RS_TOK_RBRACKET) {
                        if (match(p, RS_TOK_DOTDOT)) {
                            pat.has_rest = true;
                        } else {
                            RsExpr *el = parse_expr(p);
                            if (el->kind == RS_EXPR_VAR && match(p, RS_TOK_AT)) {
                                expect(p, RS_TOK_DOTDOT);
                                pat.has_rest = true;
                                pat.rest_name = el->u.var.name;
                                pat.rest_len = el->u.var.len;
                            } else {
                                rs_expr_list_push(&p->mod->arena, elems, el);
                            }
                        }
                        if (!match(p, RS_TOK_COMMA) || pat.has_rest) break;
                    }
                    pat.lo->array_len = elems->count;
                    expect(p, RS_TOK_RBRACKET);
                } else {
                    pat.lo = parse_primary(p);
                    if (pat.lo->kind == RS_EXPR_PATH && pat.lo->u.path.is_call &&
                        pat.lo->u.path.args.count == 1 &&
                        pat.lo->u.path.args.items[0]->kind == RS_EXPR_VAR) {
                        pat.bind_name = pat.lo->u.path.args.items[0]->u.var.name;
                        pat.bind_len = pat.lo->u.path.args.items[0]->u.var.len;
                    } else if (match(p, RS_TOK_DOTDOTEQ)) {
                        pat.is_range = true;
                        pat.hi = parse_primary(p);
                    }
                }
                tmp_pats[pat_count++] = pat;
                if (!match(p, RS_TOK_PIPE)) break;
            }
            RsExpr *guard = NULL;
            if (match(p, RS_TOK_IF)) {
                guard = parse_expr(p);
            }
            expect(p, RS_TOK_FATARROW);
            RsExpr *body = parse_expr(p);
            RsMatchArm arm;
            memset(&arm, 0, sizeof(arm));
            arm.span = aspan;
            arm.pat_count = pat_count;
            arm.pats = (RsMatchPat *)rs_alloc(&p->mod->arena, pat_count * sizeof(RsMatchPat));
            memcpy(arm.pats, tmp_pats, pat_count * sizeof(RsMatchPat));
            arm.guard = guard;
            arm.body = body;
            tmp_arms[arm_count++] = arm;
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
            return t;
        }
        expect(p, RS_TOK_RPAREN);
        return first;
    }
    if (tok.kind == RS_TOK_IF) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);
        e->u.if_expr.cond = parse_expr(p);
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
        if (mg_text_eq(tok.text, tok.text_len, "cfg") && match(p, RS_TOK_BANG)) {
            expect(p, RS_TOK_LPAREN);
            RsCfgEval eval = {.lex = &p->lex};
            bool value = cfg_eval_expr(&eval);
            (void)match(p, RS_TOK_COMMA);
            expect(p, RS_TOK_RPAREN);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);
            e->u.bool_val = value;
            e->type = RS_TY_BOOL;
            return e;
        }
        if (tok.text_len == 4 && memcmp(tok.text, "core", 4) == 0 &&
            mg_find_crate("core", 4) < 0 && cur(p)->kind == RS_TOK_COLONCOLON) {
            return try_parse_core_prelude(p, tok);
        }
        if (tok.text_len == 5 && memcmp(tok.text, "alloc", 5) == 0 &&
            mg_find_crate("alloc", 5) < 0 && cur(p)->kind == RS_TOK_COLONCOLON) {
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
            RsExpr *al = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);
            al->type = RS_TY_USIZE;
            al->u.int_lit.val = (int64_t)cp_align_of_type(p->mod, tty, tsid, tety);
            al->u.int_lit.suffix = RS_TY_USIZE;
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
            if (cf_safe_enabled()) {
                cf_micro_diag_error_at(key_tok.span.line, key_tok.span.col,
                                       "env! is disabled in safe mode");
            }
            const char *env_val = key[0] ? cf_safe_getenv(key) : NULL;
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
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "option_env! is not supported yet");
            advance(p);
            while (cur(p)->kind != RS_TOK_RPAREN &&
                   cur(p)->kind != RS_TOK_EOF)
                advance(p);
            (void)match(p, RS_TOK_RPAREN);
            RsExpr *ev = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);
            ev->u.str_lit.ptr = "";
            ev->u.str_lit.len = 0;
            return ev;
        }
        if (cur(p)->kind == RS_TOK_BANG && mg_text_eq(tok.text, tok.text_len, "format_args"))
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "format_args! requires core::fmt::Arguments construction, which is not supported");
        if (cur(p)->kind == RS_TOK_BANG &&
            ((tok.text_len == 7 && memcmp(tok.text, "println", 7) == 0) ||
             (tok.text_len == 5 && memcmp(tok.text, "print", 5) == 0))) {
            bool no_nl = (tok.text_len == 5);
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PRINTLN, tok.span);
            e->type = RS_TY_VOID;
            RsTok fmt = expect(p, RS_TOK_STR);
            raw_literal_text(p, &fmt);
            e->u.println.fmt = fmt.text;
            e->u.println.fmt_len = fmt.text_len;
            e->u.println.no_newline = no_nl;
            while (match(p, RS_TOK_COMMA)) {
                if (cur(p)->kind == RS_TOK_RPAREN) break;
                rs_expr_list_push(&p->mod->arena, &e->u.println.args, parse_expr(p));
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
            RsMatchPat pats[16];
            size_t pc = 0;
            for (;;) {
                if (pc >= 16) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many patterns in matches! (max 16)");
                }
                if (cur(p)->kind == RS_TOK_ID &&
                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {
                    advance(p);
                    pats[pc++] = (RsMatchPat){ .is_wildcard = true };
                } else {
                    RsExpr *lo = parse_expr(p);
                    if (match(p, RS_TOK_DOTDOTEQ)) {
                        RsExpr *hi = parse_expr(p);
                        pats[pc++] = (RsMatchPat){ .is_range = true, .lo = lo, .hi = hi };
                    } else {
                        pats[pc++] = (RsMatchPat){ .lo = lo };
                    }
                }
                if (!match(p, RS_TOK_PIPE)) break;
            }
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
            me->u.match_expr.arms[0] = (RsMatchArm){ .pats = ap, .pat_count = pc, .body = tv, .span = tok.span };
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
            return parse_panic_macro(p, tok.span);
        }
        if (cur(p)->kind == RS_TOK_LPAREN) {
            const RsClosureAlias *ca = find_closure_alias(tok.text, tok.text_len);
            if (ca) {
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
}

static RsExpr *parse_postfix(RsParser *p) {
    RsExpr *e = parse_primary(p);
    for (;;) {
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
            if (match(p, RS_TOK_LPAREN)) {
                RsExpr *mc = rs_new_expr(&p->mod->arena, RS_EXPR_METHOD_CALL, fname.span);
                mc->u.method_call.receiver = e;
                mc->u.method_call.name = fname.text;
                mc->u.method_call.name_len = fname.text_len;
                mc->u.method_call.recv_struct_id = -1;
                mc->struct_id = -1;
                if (cur(p)->kind != RS_TOK_RPAREN) {
                    for (;;) {
                        rs_expr_list_push(&p->mod->arena, &mc->u.method_call.args, parse_expr(p));
                        if (!match(p, RS_TOK_COMMA)) break;
                        if (cur(p)->kind == RS_TOK_RPAREN) break;
                    }
                }
                expect(p, RS_TOK_RPAREN);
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
            if (match(p, RS_TOK_DOTDOT)) {
                is_range = true;
                if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_expr(p);
            } else {
                lo = parse_expr(p);
                if (match(p, RS_TOK_DOTDOT)) {
                    is_range = true;
                    if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_expr(p);
                }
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

static RsExpr *parse_unary(RsParser *p) {
    RsTok tok = *cur(p);
    if (tok.kind == RS_TOK_AMP) {
        advance(p);
        bool is_mut = match(p, RS_TOK_MUT);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);
        e->struct_id = -1;
        e->u.borrow.is_mut = is_mut;
        e->u.borrow.expr = parse_unary(p);
        return e;
    }
    if (tok.kind == RS_TOK_STAR) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);
        e->u.unary.op = RS_UN_DEREF;
        e->u.unary.operand = parse_unary(p);
        e->struct_id = -1;
        return e;
    }
    if (tok.kind == RS_TOK_MINUS || tok.kind == RS_TOK_BANG || tok.kind == RS_TOK_TILDE) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);
        e->u.unary.op = (tok.kind == RS_TOK_MINUS) ? RS_UN_NEG :
                        (tok.kind == RS_TOK_BANG)  ? RS_UN_NOT : RS_UN_BITNOT;
        e->u.unary.operand = parse_unary(p);
        return e;
    }
    RsExpr *e = parse_postfix(p);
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

static RsExpr *parse_expr(RsParser *p) {
    return parse_bin(p, 1);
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

static RsExpr *make_match_test_expr(RsParser *p, const char *tmp_name, size_t tmp_len,
                                    RsExpr *pat_path, RsSpan span) {
    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    subj->u.var.name = tmp_name;
    subj->u.var.len = tmp_len;
    subj->struct_id = -1;

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);
    me->u.match_expr.subject = subj;
    me->u.match_expr.arm_count = 2;
    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));

    RsExpr *t_lit = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);
    t_lit->type = RS_TY_BOOL;
    t_lit->u.bool_val = true;
    RsMatchPat *p0 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p0 = (RsMatchPat){ .lo = pat_path };
    me->u.match_expr.arms[0] = (RsMatchArm){ .pats = p0, .pat_count = 1, .body = t_lit, .span = span };

    RsExpr *f_lit = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);
    f_lit->type = RS_TY_BOOL;
    f_lit->u.bool_val = false;
    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p1 = (RsMatchPat){ .is_wildcard = true };
    me->u.match_expr.arms[1] = (RsMatchArm){ .pats = p1, .pat_count = 1, .body = f_lit, .span = span };
    return me;
}

static RsStmt *make_bind_extract_stmt(RsParser *p, const char *tmp_name, size_t tmp_len,
                                      RsExpr *pat_path, const char *bind_name, size_t bind_len,
                                      RsTypeKind bind_ty, int bind_sid, RsSpan span) {
    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    subj->u.var.name = tmp_name;
    subj->u.var.len = tmp_len;
    subj->struct_id = -1;

    RsExpr *bvar = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    bvar->u.var.name = bind_name;
    bvar->u.var.len = bind_len;
    bvar->struct_id = -1;

    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);
    zero->type = (bind_ty == RS_TY_BOOL) ? RS_TY_BOOL : RS_TY_I64;
    zero->u.int_lit.val = 0;

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);
    me->u.match_expr.subject = subj;
    me->u.match_expr.arm_count = 2;
    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));

    RsMatchPat *p0 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p0 = (RsMatchPat){ .lo = pat_path, .bind_name = bind_name, .bind_len = bind_len };
    me->u.match_expr.arms[0] = (RsMatchArm){ .pats = p0, .pat_count = 1, .body = bvar, .span = span };

    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p1 = (RsMatchPat){ .is_wildcard = true };
    me->u.match_expr.arms[1] = (RsMatchArm){ .pats = p1, .pat_count = 1, .body = zero, .span = span };

    RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, span);
    ls->u.let_s.name = bind_name;
    ls->u.let_s.name_len = bind_len;
    ls->u.let_s.type = bind_ty;
    ls->u.let_s.struct_id = bind_sid;
    ls->u.let_s.init = me;
    return ls;
}

static void prepend_stmt(RsArena *arena, RsBlock *blk, RsStmt *s) {
    RsBlock nb;
    memset(&nb, 0, sizeof(nb));
    rs_block_push(arena, &nb, s);
    for (size_t i = 0; i < blk->count; i++) rs_block_push(arena, &nb, blk->items[i]);
    nb.tail = blk->tail;
    *blk = nb;
}

static RsExpr *parse_let_pat_path(RsParser *p, const char **out_bind, size_t *out_bind_len,
                                  RsTypeKind *out_bty, int *out_bsid) {
    *out_bind = NULL;
    *out_bind_len = 0;
    *out_bty = RS_TY_I64;
    *out_bsid = -1;
    RsTok first = expect(p, RS_TOK_ID);
    MgPath base;
    memset(&base, 0, sizeof(base));
    base.segs[0] = first.text;
    base.lens[0] = first.text_len;
    base.count = 1;
    const char *tname = NULL;
    size_t tlen = 0;
    const char *member_name = NULL;
    size_t member_len = 0;
    for (;;) {
        if (cur(p)->kind != RS_TOK_COLONCOLON) {
            if (base.count < 2)
                cf_micro_diag_error_at(first.span.line, first.span.col,
                                       "expected '::' in enum pattern");
            member_name = base.segs[base.count - 1];
            member_len = base.lens[base.count - 1];
            base.count--;
            const char *tn = NULL;
            size_t tl = 0;
            RsTypeKind tk = RS_TY_INFER;
            int tsid = -1;
            if (!resolve_type_prefix(p, &base, first.span, &tn, &tl, &tk,
                                     &tsid) ||
                tk != RS_TY_ENUM)
                cf_micro_diag_error_at(first.span.line, first.span.col,
                                       "expected an enum type in pattern");
            tname = tn;
            tlen = tl;
            break;
        }
        advance(p); /* '::' */
        if (cur(p)->kind == RS_TOK_LT) {
            const char *tn = NULL;
            size_t tl = 0;
            RsTypeKind tk = RS_TY_INFER;
            int tsid = -1;
            if (!resolve_type_prefix(p, &base, first.span, &tn, &tl, &tk,
                                     &tsid) ||
                tk != RS_TY_ENUM)
                cf_micro_diag_error_at(first.span.line, first.span.col,
                                       "expected a generic enum type in pattern");
            RsTypeKind args[4];
            int arg_sids[4];
            size_t ac = parse_type_arg_list(p, args, arg_sids, NULL);
            if (tsid < 0 || (size_t)tsid >= p->mod->enum_count ||
                p->mod->enums[tsid].type_param_count == 0)
                cf_micro_diag_error_at(first.span.line, first.span.col,
                                       "enum in pattern is not generic");
            int eid = instantiate_generic_enum(p->mod, tsid, args, arg_sids,
                                               ac, first.span);
            tname = p->mod->enums[eid].name;
            tlen = p->mod->enums[eid].name_len;
            expect(p, RS_TOK_COLONCOLON);
            RsTok member = expect(p, RS_TOK_ID);
            member_name = member.text;
            member_len = member.text_len;
            break;
        }
        if (cur(p)->kind != RS_TOK_ID)
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "expected identifier after '::'");
        if (base.count >= RS_MG_MAX_PATH)
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "pattern path is too long");
        base.segs[base.count] = cur(p)->text;
        base.lens[base.count] = cur(p)->text_len;
        base.count++;
        advance(p);
    }
    RsExpr *path = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, first.span);
    path->struct_id = -1;
    path->u.path.type_name = tname;
    path->u.path.type_len = tlen;
    path->u.path.member = member_name;
    path->u.path.member_len = member_len;
    if (match(p, RS_TOK_LPAREN)) {
        RsTok b = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_RPAREN);
        if (!(b.text_len == 1 && b.text[0] == '_')) {
            *out_bind = b.text;
            *out_bind_len = b.text_len;
            int eid = rs_find_enum(p->mod, tname, tlen);
            if (eid >= 0) {
                int vid = rs_find_enum_variant(&p->mod->enums[eid], member_name,
                                               member_len);
                if (vid >= 0 && p->mod->enums[eid].variants[vid].has_payload) {
                    *out_bty = p->mod->enums[eid].variants[vid].payload_type;
                    *out_bsid = p->mod->enums[eid].variants[vid].payload_struct_id;
                }
            }
        }
    }
    return path;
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
    mskip_item(&p->lex);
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
    if (!mextern_fn(&p->lex, NULL, NULL)) mextern_prefix(&p->lex);
    if (!masync_fn(&p->lex)) (void)munsafe_fn(&p->lex);
    mconst_trait_or_impl(&p->lex);
    (void)mtrait_qualifiers(&p->lex, NULL);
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
        if (cur(p)->kind == RS_TOK_FN || munsafe_fn(&p->lex)) {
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
    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                           "unexpected token %s at item scope",
                           rs_tok_name(kind));
}

static void skip_disabled_statement(RsParser *p) {
    RsTokKind kind = cur(p)->kind;
    RsLexer look = p->lex;
    if (kind == RS_TOK_CONST) madv(&look);
    if (mcur(&look)->kind == RS_TOK_FN || munsafe_fn(&look)) {
        if (kind == RS_TOK_CONST) advance(p);
        (void)munsafe_fn(&p->lex);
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

/* Block items are visible before their declarations. Never walk into
 * nested blocks, which have their own item namespace. */
static void collect_block_items(RsParser scan) {
    RsBlockImport *parent = s_block_imports;
    RsBlockFn *outer = s_block_fns;
    while (cur(&scan)->kind != RS_TOK_RBRACE && cur(&scan)->kind != RS_TOK_EOF) {
        if (cur(&scan)->kind == RS_TOK_LBRACE) {
            mskip_braces(&scan.lex);
            continue;
        }
        if (cur(&scan)->kind == RS_TOK_HASH) {
            int enabled = 1;
            (void)parse_attrs(&scan, &enabled);
            if (!enabled) skip_disabled_statement(&scan);
            continue;
        }
        if (cur(&scan)->kind == RS_TOK_USE) {
            RsTok tok = *cur(&scan);
            advance(&scan);
            MgPath prefix = {0};
            int first = s_mg.use_count;
            mg_parse_use_branch(scan.mod, &scan.lex, s_parse_module_id, RS_MG_VIS_PRIVATE,
                                &prefix, tok.span.line, tok.span.col);
            expect(&scan, RS_TOK_SEMI);
            int end = s_mg.use_count;
            s_mg.use_count = first;
            for (int i = first; i < end; i++) {
                const RsMgUse *use = &s_mg.uses[i];
                if (use->is_glob)
                    cf_micro_diag_error_at(use->line, use->col, "unsupported block glob import");
                RsMgResolved target;
                char err[192] = {0};
                if (mg_lookup_path(s_parse_module_id, use->segs, use->lens, use->seg_count,
                                   &target, err, sizeof(err)) != 1)
                    cf_micro_diag_error_at(use->line, use->col, "%s", *err ? err : "unknown block import");
                if (mg_text_eq(use->alias, use->alias_len, "_")) continue;
                for (RsBlockImport *it = s_block_imports; it != parent; it = it->next)
                    if (it->len == use->alias_len && !memcmp(it->name, use->alias, it->len))
                        cf_micro_diag_error_at(use->line, use->col, "duplicate block import");
                RsBlockImport *item = rs_alloc(&scan.mod->arena, sizeof(*item));
                *item = (RsBlockImport){use->alias, use->alias_len, s_parse_module_id, target, s_block_imports};
                s_block_imports = item;
            }
            continue;
        }
        if (!match(&scan, RS_TOK_FN)) {
            advance(&scan);
            continue;
        }
        if (cur(&scan)->kind != RS_TOK_ID) continue;
        RsTok name = *cur(&scan);
        for (RsBlockFn *fn = s_block_fns; fn != outer; fn = fn->next)
            if (fn->name.text_len == name.text_len && !memcmp(fn->name.text, name.text, name.text_len))
                cf_micro_diag_error_at(name.span.line, name.span.col, "duplicate block function");
        RsBlockFn *fn = rs_alloc(&scan.mod->arena, sizeof(*fn));
        char *symbol = rs_alloc(&scan.mod->arena, 48);
        snprintf(symbol, 48, "__rs_local_fn_%zu", ++s_closure_seq);
        *fn = (RsBlockFn){name, symbol, s_block_fns};
        s_block_fns = fn;
        advance(&scan);
    }
}

static void parse_block_fn(RsParser *p, RsAttr *attrs) {
    RsParser header = *p;
    (void)munsafe_fn(&header.lex);
    expect(&header, RS_TOK_FN);
    RsTok name = expect(&header, RS_TOK_ID);
    RsBlockFn *binding = s_block_fns;
    while (binding && binding->name.text != name.text) binding = binding->next;
    if (!binding) cf_micro_diag_error_at(name.span.line, name.span.col, "missing block function binding");
    size_t count = s_parse_local_count;
    RsParseLocal locals[128];
    memcpy(locals, s_parse_locals, count * sizeof(*locals));
    s_parse_local_count = 0;
    const char *self = s_impl_self_name;
    const RsTypeParam *params = s_active_fn_tps;
    size_t nparams = s_active_fn_tp_count;
    s_impl_self_name = NULL;
    s_active_fn_tps = NULL;
    s_active_fn_tp_count = 0;
    parse_fn_with_prefix(p, attrs, false, false, NULL, 0);
    RsFn *fn = &p->mod->fns[p->mod->fn_count - 1];
    fn->name = binding->symbol;
    fn->name_len = strlen(binding->symbol);
    s_active_fn_tps = params;
    s_active_fn_tp_count = nparams;
    s_impl_self_name = self;
    memcpy(s_parse_locals, locals, count * sizeof(*locals));
    s_parse_local_count = count;
}

typedef struct {
    const char *bnames[8];
    size_t blens[8];
    bool bmut[8];
    bool deref[8];
    size_t bcount;
} RsTupleBindings;

static void tuple_pattern(RsParser *p, RsTupleBindings *pat) {
    while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
        if (pat->bcount >= 8) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many tuple bindings (max 8)");
        }
        pat->deref[pat->bcount] = match(p, RS_TOK_AMP);
        pat->bmut[pat->bcount] = match(p, RS_TOK_MUT);
        RsTok btok = expect(p, RS_TOK_ID);
        pat->bnames[pat->bcount] = btok.text;
        pat->blens[pat->bcount] = btok.text_len;
        pat->bcount++;
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_RPAREN);
}

static void bind_tuple(RsParser *p, RsBlock *blk, RsTupleBindings *pat, RsTok tok, RsExpr *init) {
    char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
    int tlen = snprintf(tbuf, 32, "_rs_tup_%zu", ++s_closure_seq);
    RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
    ts->u.let_s.name = tbuf;
    ts->u.let_s.name_len = (size_t)tlen;
    ts->u.let_s.type = RS_TY_INFER;
    ts->u.let_s.struct_id = -1;
    ts->u.let_s.init = init;
    rs_block_push(&p->mod->arena, blk, ts);
    for (size_t bi = 0; bi < pat->bcount; bi++) {
        if (pat->blens[bi] == 1 && pat->bnames[bi][0] == '_') continue;
        RsExpr *tref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
        tref->u.var.name = tbuf;
        tref->u.var.len = (size_t)tlen;
        tref->struct_id = -1;
        RsExpr *idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, tok.span);
        idx->u.tuple_index.base = tref;
        idx->u.tuple_index.index = bi;
        idx->struct_id = -1;
        RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
        bs->u.let_s.is_mut = pat->bmut[bi];
        bs->u.let_s.name = pat->bnames[bi];
        bs->u.let_s.name_len = pat->blens[bi];
        bs->u.let_s.type = RS_TY_INFER;
        bs->u.let_s.struct_id = -1;
        if (pat->deref[bi]) {
            RsExpr *read = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);
            read->u.unary.op = RS_UN_DEREF;
            read->u.unary.operand = idx;
            read->struct_id = -1;
            idx = read;
        }
        bs->u.let_s.init = idx;
        rs_block_push(&p->mod->arena, blk, bs);
        if (s_parse_local_count < 128) {
            s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                pat->bnames[bi], pat->blens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1
            };
        }
    }
}

static bool parenthesized_range(RsLexer scan) {
    if (!mmatch(&scan, RS_TOK_LPAREN)) return false;
    unsigned depth = 0;
    while (mcur(&scan)->kind != RS_TOK_EOF) {
        RsTokKind k = mcur(&scan)->kind;
        if (!depth && (k == RS_TOK_DOTDOT || k == RS_TOK_DOTDOTEQ)) return true;
        if (k == RS_TOK_LBRACKET || k == RS_TOK_LPAREN || k == RS_TOK_LBRACE) depth++;
        if (k == RS_TOK_RBRACKET || k == RS_TOK_RPAREN || k == RS_TOK_RBRACE) {
            if (!depth) return false;
            depth--;
        }
        madv(&scan);
    }
    return false;
}

static void parse_block(RsParser *p, RsBlock *blk) {
    size_t saved_locals = s_parse_local_count;
    expect(p, RS_TOK_LBRACE);
    memset(blk, 0, sizeof(*blk));
    RsBlockFn *outer = s_block_fns;
    RsBlockImport *parent = s_block_imports;
    collect_block_items(*p);
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (match(p, RS_TOK_SEMI)) continue;
        RsAttr *attrs = NULL;
        if (cur(p)->kind == RS_TOK_HASH) {
            int stmt_enabled = 1;
            attrs = parse_attrs(p, &stmt_enabled);
            if (!stmt_enabled) {
                skip_disabled_statement(p);
                continue;
            }
        }
        if (match(p, RS_TOK_USE)) {
            skip_parser_until_semi(p);
            continue;
        }
        RsTok tok = *cur(p);
        RsLexer look = p->lex;
        if (tok.kind == RS_TOK_CONST) madv(&look);
        if (mcur(&look)->kind == RS_TOK_FN || munsafe_fn(&look)) {
            if (tok.kind == RS_TOK_CONST) advance(p);
            parse_block_fn(p, attrs);
            continue;
        }
        if (tok.kind == RS_TOK_CONST) {
            advance(p);
            RsTok name = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int sid = -1;
            RsTypeKind type = parse_type(p, &sid);
            expect(p, RS_TOK_EQ);
            RsExpr *value = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            for (size_t i = blk->local_constants; i; i = p->mod->consts[i - 1].next_local) {
                const RsConstDef *prev = &p->mod->consts[i - 1];
                if (!mg_text_eq(name.text, name.text_len, "_") && name.text_len == prev->name_len &&
                    !memcmp(name.text, prev->name, name.text_len))
                    cf_micro_diag_error_at(name.span.line, name.span.col, "duplicate block constant");
            }
            push_const(p->mod, (RsConstDef){
                .name = name.text, .name_len = name.text_len, .type = type, .struct_id = sid,
                .value = value, .span = name.span, .local = true, .next_local = blk->local_constants
            });
            blk->local_constants = p->mod->const_count;
            continue;
        }
        if (tok.kind == RS_TOK_LET) {
            advance(p);
            if (match(p, RS_TOK_LPAREN)) {
                RsTupleBindings pattern = {0};
                tuple_pattern(p, &pattern);
                expect(p, RS_TOK_EQ);
                RsExpr *init = parse_expr(p);
                expect(p, RS_TOK_SEMI);
                bind_tuple(p, blk, &pattern, tok, init);
                continue;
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
                    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);
                    zero->type = (s->u.let_s.type == RS_TY_INFER) ? RS_TY_I64 : s->u.let_s.type;
                    zero->u.int_lit.val = 0;
                    s->u.let_s.is_mut = true;
                    s->u.let_s.init = zero;
                    rs_block_push(&p->mod->arena, blk, s);
                    rs_block_push(&p->mod->arena, blk, ls);
                    if (s_parse_local_count < 128) {
                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                            s->u.let_s.name, s->u.let_s.name_len,
                            s->u.let_s.type, s->u.let_s.struct_id, RS_TY_INFER, -1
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
                    let_ety, let_esid
                };
            }
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_RETURN) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, tok.span);
            if (cur(p)->kind != RS_TOK_SEMI) {
                s->u.ret_expr = parse_expr(p);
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
                    let_ety, let_esid
                };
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
            if (cur(p)->kind != RS_TOK_SEMI) {
                bs->u.ret_expr = parse_expr(p);
            }
            expect(p, RS_TOK_SEMI);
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
            expect(p, RS_TOK_SEMI);
            rs_block_push(&p->mod->arena, blk, cs);
            continue;
        }
        if (tok.kind == RS_TOK_WHILE) {
            advance(p);
            if (match(p, RS_TOK_LET)) {
                const char *bind_name = NULL;
                size_t bind_len = 0;
                RsTypeKind bty = RS_TY_I64;
                int bsid = -1;
                RsExpr *pat_path = parse_let_pat_path(p, &bind_name, &bind_len, &bty, &bsid);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_wl_%zu", ++s_closure_seq);
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = tbuf;
                ls->u.let_s.name_len = (size_t)tlen;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = subj_expr;

                RsStmt *ifs = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);
                ifs->u.if_s.cond = make_match_test_expr(p, tbuf, (size_t)tlen, pat_path, tok.span);
                parse_block(p, &ifs->u.if_s.then_blk);
                if (bind_name) {
                    prepend_stmt(&p->mod->arena, &ifs->u.if_s.then_blk,
                                 make_bind_extract_stmt(p, tbuf, (size_t)tlen, pat_path,
                                                        bind_name, bind_len, bty, bsid, tok.span));
                }
                ifs->u.if_s.has_else = true;
                memset(&ifs->u.if_s.else_blk, 0, sizeof(ifs->u.if_s.else_blk));
                rs_block_push(&p->mod->arena, &ifs->u.if_s.else_blk,
                              rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span));

                RsStmt *loop_s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);
                rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, ls);
                rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, ifs);
                rs_block_push(&p->mod->arena, blk, loop_s);
                continue;
            }
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_WHILE, tok.span);
            s->label = stmt_label;
            s->label_len = stmt_label_len;
            s->u.while_s.cond = parse_expr(p);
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
            RsTupleBindings pattern = {0};
            bool tuple = match(p, RS_TOK_LPAREN);
            RsTok var = {0};
            if (tuple) tuple_pattern(p, &pattern);
            else var = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_IN);
            bool grouped = parenthesized_range(p->lex);
            if (grouped) advance(p);
            RsExpr *start_e = parse_expr(p);
            if (cur(p)->kind == RS_TOK_LBRACE) {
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
                len_call->u.method_call.receiver = start_e;
                len_call->u.method_call.name = "len";
                len_call->u.method_call.name_len = 3;
                len_call->u.method_call.recv_struct_id = -1;
                s->u.for_s.end = len_call;
                RsExpr *iref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                iref->u.var.name = ibuf;
                iref->u.var.len = (size_t)ilen;
                iref->struct_id = -1;
                RsExpr *idx_e = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, tok.span);
                idx_e->u.index.base = start_e;
                idx_e->u.index.index = iref;
                idx_e->struct_id = -1;
                if (tuple) {
                    size_t saved = s_parse_local_count;
                    RsBlock bindings = {0};
                    bind_tuple(p, &bindings, &pattern, tok, idx_e);
                    parse_block(p, &s->u.for_s.body);
                    s_parse_local_count = saved;
                    for (size_t i = bindings.count; i; i--)
                        prepend_stmt(&p->mod->arena, &s->u.for_s.body, bindings.items[i - 1]);
                    rs_block_push(&p->mod->arena, blk, s);
                    continue;
                }
                parse_block(p, &s->u.for_s.body);
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = var.text;
                ls->u.let_s.name_len = var.text_len;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = idx_e;
                prepend_stmt(&p->mod->arena, &s->u.for_s.body, ls);
                rs_block_push(&p->mod->arena, blk, s);
                continue;
            }
            if (tuple) cf_micro_diag_error_at(tok.span.line, tok.span.col, "tuple binding on scalar range");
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
            if (grouped) {
                expect(p, RS_TOK_RPAREN);
                if (match(p, RS_TOK_DOT)) {
                    RsTok adaptor = expect(p, RS_TOK_ID);
                    if (!mg_text_eq(adaptor.text, adaptor.text_len, "rev"))
                        cf_micro_diag_error_at(adaptor.span.line, adaptor.span.col, "unsupported range adaptor");
                    expect(p, RS_TOK_LPAREN);
                    expect(p, RS_TOK_RPAREN);
                    s->u.for_s.reverse = true;
                }
            }
            parse_block(p, &s->u.for_s.body);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_ID && tok.text_len == 6 &&
            memcmp(tok.text, "unsafe", 6) == 0) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_BLOCK, tok.span);
            s->unsafe_block = true;
            parse_block(p, &s->u.block_s);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_LBRACE) {
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_BLOCK, tok.span);
            parse_block(p, &s->u.block_s);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_IF) {
            advance(p);
            if (match(p, RS_TOK_LET)) {
                const char *bind_name = NULL;
                size_t bind_len = 0;
                RsTypeKind bty = RS_TY_I64;
                int bsid = -1;
                RsExpr *pat_path = parse_let_pat_path(p, &bind_name, &bind_len, &bty, &bsid);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_il_%zu", ++s_closure_seq);
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = tbuf;
                ls->u.let_s.name_len = (size_t)tlen;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = subj_expr;
                rs_block_push(&p->mod->arena, blk, ls);

                RsStmt *ifs = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);
                ifs->u.if_s.cond = make_match_test_expr(p, tbuf, (size_t)tlen, pat_path, tok.span);
                parse_block(p, &ifs->u.if_s.then_blk);
                if (bind_name) {
                    prepend_stmt(&p->mod->arena, &ifs->u.if_s.then_blk,
                                 make_bind_extract_stmt(p, tbuf, (size_t)tlen, pat_path,
                                                        bind_name, bind_len, bty, bsid, tok.span));
                }
                if (match(p, RS_TOK_ELSE)) {
                    ifs->u.if_s.has_else = true;
                    parse_block(p, &ifs->u.if_s.else_blk);
                }
                rs_block_push(&p->mod->arena, blk, ifs);
                continue;
            }
            RsExpr *cond = parse_expr(p);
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

        /* Assignment or expression statement / tail expression. */
        RsExpr *expr = parse_expr(p);
        RsAssignOp aop;
        if ((expr->kind == RS_EXPR_VAR ||
             (expr->kind == RS_EXPR_UNARY && expr->u.unary.op == RS_UN_DEREF) ||
             (expr->kind == RS_EXPR_FIELD && expr->u.field.base->kind == RS_EXPR_VAR) ||
             (expr->kind == RS_EXPR_INDEX &&
              (expr->u.index.base->kind == RS_EXPR_VAR ||
               (expr->u.index.base->kind == RS_EXPR_FIELD &&
                expr->u.index.base->u.field.base->kind == RS_EXPR_VAR)))) &&
            tok_to_assign_op(cur(p)->kind, &aop)) {
            RsSpan aspan = cur(p)->span;
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_ASSIGN, aspan);
            if (expr->kind == RS_EXPR_UNARY && expr->u.unary.op == RS_UN_DEREF) {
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
                    let_ety, let_esid
                };
            }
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
    s_block_imports = parent;
    s_block_fns = outer;
    s_parse_local_count = saved_locals;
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
            if (!rs_cfg_eval_attribute(&p->lex) && out_enabled) *out_enabled = 0;
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        if (is_inner && mg_text_eq(id.text, id.text_len, "feature") &&
            s_parse_module_id == mg_crate_root_module(mg_module_crate(s_parse_module_id))) {
            /* CFabric has no release channels. Parse the crate's opt-ins,
             * and diagnose unsupported constructs where they are used. */
            expect(p, RS_TOK_LPAREN);
            while (cur(p)->kind != RS_TOK_RPAREN) {
                expect(p, RS_TOK_ID);
                if (!match(p, RS_TOK_COMMA)) break;
            }
            expect(p, RS_TOK_RPAREN);
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        if (is_inner && mg_text_eq(id.text, id.text_len, "rustc_preserve_ub_checks") &&
            s_parse_module_id == mg_crate_root_module(mg_module_crate(s_parse_module_id))) {
            /* The graph is compiled as a unit. Folding cfg!(ub_checks)
             * early is equivalent only if every crate has the same setting. */
            int saved = s_parse_module_id;
            int checks = rs_cfg_match("ub_checks", 9, NULL, 0, 0);
            for (int i = 0; i < s_mg.crate_count; i++) {
                s_parse_module_id = s_mg.crates[i].root_module;
                if (rs_cfg_match("ub_checks", 9, NULL, 0, 0) != checks)
                    cf_micro_diag_error_at(id.span.line, id.span.col,
                                           "mixed ub_checks settings require deferred intrinsic evaluation");
            }
            s_parse_module_id = saved;
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        if (is_inner && mg_text_eq(id.text, id.text_len, "rustc_coherence_is_core")) {
            int crate = mg_module_crate(s_parse_module_id);
            if (s_parse_module_id != mg_crate_root_module(crate) || !s_mg.crates[crate].no_core)
                cf_micro_diag_error_at(id.span.line, id.span.col,
                                       "primitive impls require a no_core crate root");
            expect(p, RS_TOK_RBRACKET);
            s_mg.crates[crate].coherence_core = true;
            p->mod->primitive_impls = true;
            continue;
        }
        if (is_inner && (mg_text_eq(id.text, id.text_len, "no_std") ||
                         mg_text_eq(id.text, id.text_len, "no_implicit_prelude")) &&
            s_parse_module_id == mg_crate_root_module(mg_module_crate(s_parse_module_id))) {
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        if (is_inner && mg_text_eq(id.text, id.text_len, "no_core") &&
            s_parse_module_id == mg_crate_root_module(mg_module_crate(s_parse_module_id))) {
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        /* The defining core crate already owns these primitive impls. */
        if (mg_text_eq(id.text, id.text_len, "rustc_allow_incoherent_impl") &&
            s_impl_self_name && s_mg.crates[mg_module_crate(s_parse_module_id)].coherence_core &&
            rs_parse_type_name(s_impl_self_name, s_impl_self_len) != RS_TY_INFER) {
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        int skip_attr = (out_enabled && !*out_enabled) ||
            mg_text_eq(id.text, id.text_len, "prelude_import") ||
            /* Names for compiler diagnostic messages have no effect on codegen. */
            mg_text_eq(id.text, id.text_len, "rustc_diagnostic_item") ||
            /* Release-channel metadata on upstream library items. */
            mg_text_eq(id.text, id.text_len, "stable") ||
            mg_text_eq(id.text, id.text_len, "unstable") ||
            mg_text_eq(id.text, id.text_len, "rustc_const_stable") ||
            mg_text_eq(id.text, id.text_len, "rustc_const_unstable") ||
            mg_text_eq(id.text, id.text_len, "rustc_allow_const_fn_unstable") ||
            (id.text_len == 3 && memcmp(id.text, "doc", 3) == 0) ||
            (id.text_len == 6 && memcmp(id.text, "inline", 6) == 0) ||
            (id.text_len == 5 && memcmp(id.text, "allow", 5) == 0) ||
            mg_text_eq(id.text, id.text_len, "expect") ||
            (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||
            (id.text_len == 6 && memcmp(id.text, "forbid", 6) == 0) ||
            (id.text_len == 8 && memcmp(id.text, "must_use", 8) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "cold", 4) == 0) ||
            (id.text_len == 12 && memcmp(id.text, "track_caller", 12) == 0) ||
            (id.text_len == 8 && memcmp(id.text, "cfg_attr", 8) == 0) ||
            (id.text_len == 10 && memcmp(id.text, "deprecated", 10) == 0) ||
            (id.text_len == 9 && memcmp(id.text, "macro_use", 9) == 0) ||
            (id.text_len == 12 && memcmp(id.text, "macro_export", 12) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "path", 4) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "repr", 4) == 0) ||
            (id.text_len == 6 && memcmp(id.text, "derive", 6) == 0);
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
        if (mg_text_eq(id.text, id.text_len, "lang")) {
            expect(p, RS_TOK_EQ);
            RsTok name = expect(p, RS_TOK_STR);
            expect(p, RS_TOK_RBRACKET);
            if (!name.text_len)
                cf_micro_diag_error_at(name.span.line, name.span.col, "empty language item name");
            RsAttr *attr = rs_alloc(&p->mod->arena, sizeof(*attr));
            attr->kind = RS_ATTR_LANG;
            attr->lang_name = mg_arena_copy(&p->mod->arena, name.text, name.text_len);
            *tail = attr;
            tail = &attr->next;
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
                 mg_text_eq(id.text, id.text_len, "expect") ||
            (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||
                 (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||
                 (id.text_len == 6 && memcmp(id.text, "derive", 6) == 0) ||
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

static size_t parse_type_param_list(RsParser *p, RsTypeParam out[4]) {
    size_t count = 0;
    if (!match(p, RS_TOK_LT)) return 0;
    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&
           cur(p)->kind != RS_TOK_EOF) {
        if (match(p, RS_TOK_LABEL)) {
            if (match(p, RS_TOK_COLON)) {
                int adepth = 0;
                while (cur(p)->kind != RS_TOK_EOF) {
                    if (adepth == 0 &&
                        (cur(p)->kind == RS_TOK_EQ || cur(p)->kind == RS_TOK_COMMA ||
                         cur(p)->kind == RS_TOK_GT ||
                         cur(p)->kind == RS_TOK_SHR))
                        break;
                    if (cur(p)->kind == RS_TOK_LT) adepth++;
                    else if (cur(p)->kind == RS_TOK_GT && adepth > 0) adepth--;
                    else if (cur(p)->kind == RS_TOK_SHR) {
                        if (adepth >= 2) {
                            adepth -= 2;
                        } else if (adepth == 1) {
                            p->lex.cur.kind = RS_TOK_GT;
                            p->lex.cur.text_len = 1;
                            adepth = 0;
                            break;
                        }
                    }
                    advance(p);
                }
            }
            if (!match(p, RS_TOK_COMMA)) break;
            continue;
        }
        if (count >= 4) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many generic type parameters (max 4)");
        }
        memset(&out[count], 0, sizeof(out[count]));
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
                int adepth = 0;
                while (cur(p)->kind != RS_TOK_EOF) {
                    if (adepth == 0 &&
                        (cur(p)->kind == RS_TOK_EQ || cur(p)->kind == RS_TOK_COMMA ||
                         cur(p)->kind == RS_TOK_GT ||
                         cur(p)->kind == RS_TOK_SHR))
                        break;
                    if (cur(p)->kind == RS_TOK_LT) adepth++;
                    else if (cur(p)->kind == RS_TOK_GT && adepth > 0) adepth--;
                    else if (cur(p)->kind == RS_TOK_SHR) {
                        if (adepth >= 2) {
                            adepth -= 2;
                        } else if (adepth == 1) {
                            p->lex.cur.kind = RS_TOK_GT;
                            p->lex.cur.text_len = 1;
                            adepth = 0;
                            break;
                        }
                    }
                    advance(p);
                }
            }
        }
        if (!out[count].is_const && match(p, RS_TOK_EQ)) {
            RsTok type = expect(p, RS_TOK_ID);
            out[count].default_type = rs_parse_type_name(type.text, type.text_len);
            if (out[count].default_type == RS_TY_INFER)
                cf_micro_diag_error_at(type.span.line, type.span.col, "expected scalar default type");
        } else if (count && out[count - 1].default_type != RS_TY_INFER) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col, "missing trailing type default");
        }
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

static void define_struct(RsModule *mod, RsStructDef sd) {
    int prior = rs_find_struct(mod, sd.name, sd.name_len);
    if (prior < 0 || !mod->structs[prior].forward_decl) {
        push_struct(mod, sd);
        return;
    }
    if (sd.type_param_count)
        cf_micro_diag_error_at(sd.span.line, sd.span.col,
                               "forward reference requires struct type arguments");
    mod->structs[prior] = sd;
}

static void parse_struct(RsParser *p) {
    RsTok stok = *cur(p);
    bool is_union = stok.kind == RS_TOK_ID;
    advance(p);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = parse_type_param_list(p, tps);

    RsStructField tmp[64];
    size_t count = 0;
    const RsTypeParam *saved_tps = s_active_tps;
    size_t saved_tp_count = s_active_tp_count;
    s_active_tps = tp_count > 0 ? tps : NULL;
    s_active_tp_count = tp_count;
    if (!is_union && match(p, RS_TOK_LPAREN)) {
        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
            if (count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many struct fields (max 64)");
            }
            (void)mparse_visibility(&p->lex, s_parse_module_id);
            int fsid = -1, fesid = -1;
            RsTypeKind fety = RS_TY_INFER;
            size_t falen = 0;
            RsTypeKind fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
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
            };
            if (!match(p, RS_TOK_COMMA)) break;
        }
        expect(p, RS_TOK_RPAREN);
        expect(p, RS_TOK_SEMI);
        s_active_tps = saved_tps;
        s_active_tp_count = saved_tp_count;
        RsStructDef sd;
        memset(&sd, 0, sizeof(sd));
        sd.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text,
                                 name.text_len, &sd.name_len);
        sd.type_param_count = tp_count;
        if (tp_count > 0) memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));
        sd.field_count = count;
        sd.span = stok.span;
        if (count > 0) {
            sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));
            memcpy(sd.fields, tmp, count * sizeof(RsStructField));
        }
        define_struct(p->mod, sd);
        return;
    }
    expect(p, RS_TOK_LBRACE);
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        int var_enabled = 1;
        (void)parse_attrs(p, &var_enabled);
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many struct fields (max 64)");
        }
        (void)mparse_visibility(&p->lex, s_parse_module_id);
        RsTok fname = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_COLON);
        int fsid = -1;
        RsTypeKind fety = RS_TY_INFER;
        int fesid = -1;
        size_t falen = 0;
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
                    fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
                }
            } else {
                p->lex = save;
                fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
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
            } else {
                RsTok len_tok = expect(p, RS_TOK_INT);
                falen = (size_t)len_tok.int_val;
            }
            expect(p, RS_TOK_RBRACKET);
        } else if (cur(p)->kind == RS_TOK_ID &&
                   is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
            ftp = cur(p)->text;
            ftp_len = cur(p)->text_len;
            advance(p);
        } else {
            fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
        }
        tmp[count++] = (RsStructField){
            .name = fname.text,
            .name_len = fname.text_len,
            .type = fty,
            .struct_id = fsid,
            .elem_type = fety,
            .elem_struct_id = fesid,
            .array_len = falen,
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
    s_active_tps = saved_tps;
    s_active_tp_count = saved_tp_count;

    RsStructDef sd;
    memset(&sd, 0, sizeof(sd));
    sd.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,
                             &sd.name_len);
    memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));
    sd.type_param_count = tp_count;
    sd.field_count = count;
    sd.is_union = is_union;
    if (is_union && !count)
        cf_micro_diag_error_at(stok.span.line, stok.span.col, "empty union");
    sd.span = stok.span;
    if (count > 0) {
        sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));
        memcpy(sd.fields, tmp, count * sizeof(RsStructField));
    }
    define_struct(p->mod, sd);
}

static void push_const(RsModule *mod, RsConstDef cd) {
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

static void parse_enum(RsParser *p) {
    RsTok etok = expect(p, RS_TOK_ENUM);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = parse_type_param_list(p, tps);
    expect(p, RS_TOK_LBRACE);

    RsEnumVariant tmp[64];
    size_t count = 0;
    const RsTypeParam *saved_tps = s_active_tps;
    size_t saved_tp_count = s_active_tp_count;
    s_active_tps = tp_count > 0 ? tps : NULL;
    s_active_tp_count = tp_count;
    bool has_any_payload = false;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        int var_enabled = 1;
        (void)parse_attrs(p, &var_enabled);
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many enum variants (max 64)");
        }
        RsTok vname = expect(p, RS_TOK_ID);
        bool has_payload = false;
        RsTypeKind pty = RS_TY_INFER;
        int psid = -1;
        const char *ptp = NULL;
        size_t ptp_len = 0;
        if (match(p, RS_TOK_LPAREN)) {
            has_payload = true;
            has_any_payload = true;
            if (cur(p)->kind == RS_TOK_ID &&
                is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
                ptp = cur(p)->text;
                ptp_len = cur(p)->text_len;
                advance(p);
            } else {
                pty = parse_type(p, &psid);
            }
            expect(p, RS_TOK_RPAREN);
        }
        tmp[count++] = (RsEnumVariant){
            .name = vname.text,
            .name_len = vname.text_len,
            .has_payload = has_payload,
            .payload_type = pty,
            .payload_struct_id = psid,
            .payload_type_param = ptp,
            .payload_type_param_len = ptp_len,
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
    ed.span = etok.span;
    if (count > 0) {
        ed.variants = (RsEnumVariant *)rs_alloc(&p->mod->arena, count * sizeof(RsEnumVariant));
        memcpy(ed.variants, tmp, count * sizeof(RsEnumVariant));
    }
    int prior = rs_find_enum(p->mod, ed.name, ed.name_len);
    if (prior >= 0 && p->mod->enums[prior].forward_decl) {
        if (tp_count != p->mod->enums[prior].type_param_count)
            cf_micro_diag_error_at(name.span.line, name.span.col,
                                   "forward enum reference has wrong type argument count");
        p->mod->enums[prior] = ed;
        for (size_t i = 0; i < p->mod->enum_count; i++) {
            RsEnumDef *inst = &p->mod->enums[i];
            const RsEnumArgs *args = inst->pending_args;
            if (args && args->template_id == prior)
                fill_enum_instance(p->mod, inst, &ed, args);
        }
    } else {
        push_enum(p->mod, ed);
    }
}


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

static void parse_trait(RsParser *p, bool is_unsafe, bool is_auto) {
    RsTok ttok = expect(p, RS_TOK_TRAIT);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam params[4];
    size_t nparams = parse_type_param_list(p, params);
    if (nparams && (nparams != 1 || is_auto || params[0].is_const || params[0].trait_bound))
        cf_micro_diag_error_at(name.span.line, name.span.col, "expected one unbounded trait type parameter");
    const RsTypeParam *outer = s_active_tps;
    size_t outer_count = s_active_tp_count;
    s_active_tps = params;
    s_active_tp_count = nparams;
    if (match(p, RS_TOK_COLON)) {
        /* All supported impl targets (scalars, records and enums) are Sized. */
        RsTok bound = expect(p, RS_TOK_ID);
        if (!mg_text_eq(bound.text, bound.text_len, "Sized") || cur(p)->kind != RS_TOK_LBRACE)
            cf_micro_diag_error_at(bound.span.line, bound.span.col, "unsupported supertrait bound");
    }
    expect(p, RS_TOK_LBRACE);

    if (is_auto && cur(p)->kind != RS_TOK_RBRACE)
        cf_micro_diag_error_at(ttok.span.line, ttok.span.col, "auto traits must be empty");
    bool saved_in_trait = s_in_trait_body;
    s_in_trait_body = true;
    RsTraitMethodSig tmp[32];
    size_t count = 0;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&
            memcmp(cur(p)->text, "type", 4) == 0) {
            advance(p);
            (void)expect(p, RS_TOK_ID);
            if (match(p, RS_TOK_COLON)) {
                while (cur(p)->kind != RS_TOK_SEMI &&
                       cur(p)->kind != RS_TOK_EOF)
                    advance(p);
            }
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
        if (count >= 32) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many trait methods (max 32)");
        }
        bool has_receiver = false;
        bool unsafe_method = munsafe_fn(&p->lex);
        RsTok fn_tok = expect(p, RS_TOK_FN);
        RsTok mname = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_LPAREN);
        size_t pcount = 0;
        if (cur(p)->kind != RS_TOK_RPAREN) {
            for (;;) {
                (void)match(p, RS_TOK_AMP);
                (void)match(p, RS_TOK_MUT);
                RsTok pname = expect(p, RS_TOK_ID);
                if (pcount == 0 && mg_text_eq(pname.text, pname.text_len, "self")) {
                    has_receiver = true;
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
        bool returns_param = false;
        if (match(p, RS_TOK_ARROW)) {
            returns_param = nparams && is_type_param_name(params, nparams, cur(p)->text, cur(p)->text_len);
            (void)parse_type(p, NULL);
        }
        expect(p, RS_TOK_SEMI);
        tmp[count++] = (RsTraitMethodSig){
            .returns_param = returns_param,
            .has_receiver = has_receiver,
            .name = mname.text,
            .name_len = mname.text_len,
            .param_count = pcount,
            .is_unsafe = unsafe_method,
            .span = fn_tok.span
        };
    }
    expect(p, RS_TOK_RBRACE);
    s_in_trait_body = saved_in_trait;
    s_active_tps = outer;
    s_active_tp_count = outer_count;

    RsTraitDef td;
    memset(&td, 0, sizeof(td));
    td.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,
                             &td.name_len);
    td.is_unsafe = is_unsafe;
    td.generic = nparams != 0;
    td.is_auto = is_auto;
    td.method_count = count;
    td.span = ttok.span;
    if (count > 0) {
        td.methods = (RsTraitMethodSig *)rs_alloc(&p->mod->arena, count * sizeof(RsTraitMethodSig));
        memcpy(td.methods, tmp, count * sizeof(RsTraitMethodSig));
    }
    push_trait(p->mod, td);
}

static void parse_qualified_name(RsParser *p, MgPath *path) {
    memset(path, 0, sizeof(*path));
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

static void parse_impl(RsParser *p, bool is_unsafe) {
    RsTok itok = expect(p, RS_TOK_IMPL);
    RsTypeParam impl_tps[4];
    size_t impl_tp_count = parse_type_param_list(p, impl_tps);
    (void)impl_tp_count;
    (void)match(p, RS_TOK_CONST);
    bool negative = match(p, RS_TOK_BANG);
    if (negative && (is_unsafe || impl_tp_count))
        cf_micro_diag_error_at(itok.span.line, itok.span.col, "unsupported negative impl qualifiers");
    MgPath first_path;
    parse_qualified_name(p, &first_path);
    RsParser trait_args = *p;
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
        if (cur(p)->kind != RS_TOK_FOR) {
            if (impl_tp_count > 0) {
                /* Store inherent generic impl (e.g. impl<T> Pair<T> { ... }) for on-demand instantiation. */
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
                            p->mod->structs[gsid].type_param_count == impl_tp_count) {
                            RsGenericImplTpl *tpl = &s_generic_impls[s_generic_impl_count++];
                            tpl->struct_id = gsid;
                            tpl->trait_name = NULL;
                            tpl->trait_len = 0;
                            memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));
                            tpl->tp_count = impl_tp_count;
                            tpl->body_start = *p;
                            tpl->module_id = s_parse_module_id;
                            tpl->active = false;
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
    const char *trait_name = NULL;
    size_t trait_len = 0;
    RsTypeKind argument = RS_TY_INFER;
    if (match(p, RS_TOK_FOR)) {
        if (cur(p)->kind == RS_TOK_LBRACKET) {
            /* Generic/const-generic array trait impl (e.g. impl<T, const N: usize> Trait for [T; N]). */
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
        if (trc > 0 && trait_res.kind == RS_MG_ITEM_TRAIT) {
            trait_name = trait_res.mangled;
            trait_len = trait_res.mlen;
            if (match(&trait_args, RS_TOK_LT) && !impl_tp_count) {
                argument = parse_type(&trait_args, NULL);
                if (argument < RS_TY_BOOL || argument > RS_TY_F128)
                    cf_micro_diag_error_at(itok.span.line, itok.span.col, "expected scalar trait argument");
                expect(&trait_args, RS_TOK_GT);
            }
        } else if (first_path.count > 1 &&
                   (mg_text_eq(first_path.segs[0], first_path.lens[0], "core") ||
                    (mg_text_eq(first_path.segs[0], first_path.lens[0], "alloc") &&
                     !(g_cf.cli_flags & CLI_VERILOG)))) {
            skip_parser_item_tail(p);
            return;
        } else if (first_path.count == 1 &&
                   (mg_text_eq(first_path.segs[0], first_path.lens[0], "Drop") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Clone") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Copy") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Default") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "PartialEq") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Eq") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "PartialOrd") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Ord") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Hash") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Debug") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Display") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Deref") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "DerefMut") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Index") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "IndexMut") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "AsRef") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "AsMut") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Borrow") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "BorrowMut") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "From") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Into") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "TryFrom") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "TryInto") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Iterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "IntoIterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "FromIterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "ExactSizeIterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "DoubleEndedIterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "FusedIterator") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Binary") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "LowerHex") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "UpperHex") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Octal") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "LowerExp") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "UpperExp") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Pointer") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Write") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Send") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Sync") ||
                    mg_text_eq(first_path.segs[0], first_path.lens[0], "Extend"))) {
            trait_name = first_path.segs[0];
            trait_len = first_path.lens[0];
            if (impl_tp_count > 0 &&
                !mg_text_eq(trait_name, trait_len, "Default") &&
                !mg_text_eq(trait_name, trait_len, "Deref") &&
                !mg_text_eq(trait_name, trait_len, "DerefMut")) {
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
        parse_qualified_name(p, &target_path);
        if (impl_tp_count > 0 && cur(p)->kind == RS_TOK_LT) {
            /* Generic user-defined trait impl: impl<T> MyTrait for Pair<T> { ... } */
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
            if (cur(p)->kind == RS_TOK_LBRACE &&
                s_generic_impl_count < sizeof(s_generic_impls) / sizeof(s_generic_impls[0])) {
                RsMgResolved target;
                char err[192];
                err[0] = '\0';
                int gtrc = mg_lookup_path(s_parse_module_id, target_path.segs,
                                          target_path.lens, target_path.count,
                                          &target, err, sizeof(err));
                if (gtrc > 0 && target.kind == RS_MG_ITEM_STRUCT) {
                    int gsid = rs_find_struct(p->mod, target.mangled, target.mlen);
                    if (gsid >= 0 &&
                        p->mod->structs[gsid].type_param_count == impl_tp_count) {
                        RsGenericImplTpl *tpl = &s_generic_impls[s_generic_impl_count++];
                        tpl->struct_id = gsid;
                        tpl->is_unsafe = is_unsafe;
                        tpl->trait_name = trait_name;
                        tpl->trait_len = trait_len;
                        memcpy(tpl->tps, impl_tps, impl_tp_count * sizeof(RsTypeParam));
                        tpl->tp_count = impl_tp_count;
                        tpl->body_start = *p;
                        tpl->module_id = s_parse_module_id;
                        tpl->active = false;
                    }
                }
            }
            skip_parser_item_tail(p);
            return;
        }
    } else {
        target_path = first_path;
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
    if (is_trait_impl && trc == 0 && target_path.count == 1 &&
        rs_parse_type_name(target_path.segs[0], target_path.lens[0]) != RS_TY_INFER) {
        target.kind = RS_MG_ITEM_PRIMITIVE;
        target.mangled = target_path.segs[0];
        target.mlen = target_path.lens[0];
        trc = 1;
    }
    if (!is_trait_impl && !is_unsafe && trc == 0 && target_path.count == 1 &&
        s_mg.crates[mg_module_crate(s_parse_module_id)].coherence_core &&
        rs_parse_type_name(target_path.segs[0], target_path.lens[0]) != RS_TY_INFER) {
        parse_impl_body(p, target_path.segs[0], target_path.lens[0]);
        return;
    }
    if (trc == 0 ||
        (target.kind != RS_MG_ITEM_STRUCT && target.kind != RS_MG_ITEM_ENUM &&
         !(is_trait_impl && target.kind == RS_MG_ITEM_PRIMITIVE)))
        cf_micro_diag_error_at(itok.span.line, itok.span.col,
                               "impl target '%s' is not a struct or enum",
                               raw_target);
    const char *tname_ptr = target.mangled;
    size_t tname_len = target.mlen;
    if (cur(p)->kind == RS_TOK_LT) {
        RsTypeKind args[4];
        int arg_sids[4];
        size_t const_args[4] = {0};
        size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);
        int gsid = rs_find_struct(p->mod, tname_ptr, tname_len);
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
    if (negative && !is_trait_impl)
        cf_micro_diag_error_at(itok.span.line, itok.span.col, "expected negative trait impl");
    if (is_unsafe && !is_trait_impl)
        cf_micro_diag_error_at(itok.span.line, itok.span.col, "unsafe inherent impl");
    char *method_prefix = NULL;
    if (argument != RS_TY_INFER) {
        for (size_t i = 0; i < p->mod->trait_impl_count; i++) {
            const RsTraitImpl *other = &p->mod->trait_impls[i];
            if (other->argument == argument && other->trait_len == trait_len &&
                !memcmp(other->trait_name, trait_name, trait_len) && other->type_len == tname_len &&
                !memcmp(other->type_name, tname_ptr, tname_len))
                cf_micro_diag_error_at(itok.span.line, itok.span.col, "duplicate generic trait implementation");
        }
        method_prefix = rs_alloc(&p->mod->arena, 48);
        snprintf(method_prefix, 48, "__rs_trait_%zu", p->mod->trait_impl_count);
    }
    if (is_trait_impl) {
        push_trait_impl(p->mod, (RsTraitImpl){
            .argument = argument,
            .method_prefix = method_prefix,
            .is_unsafe = is_unsafe,
            .negative = negative,
            .trait_name = trait_name,
            .trait_len = trait_len,
            .type_name = tname_ptr,
            .type_len = tname_len,
            .span = itok.span
        });
    }
    if (negative) {
        expect(p, RS_TOK_LBRACE);
        expect(p, RS_TOK_RBRACE);
        return;
    }
    size_t start = p->mod->fn_count;
    parse_impl_body(p, tname_ptr, tname_len);
    /* Keep Self bound to the receiver while giving each impl distinct symbols. */
    if (method_prefix) {
        size_t len = strlen(method_prefix);
        for (size_t i = start; i < p->mod->fn_count; i++) {
            RsFn *fn = &p->mod->fns[i];
            if (fn->name_len <= tname_len + 2 || memcmp(fn->name, tname_ptr, tname_len) ||
                memcmp(fn->name + tname_len, "__", 2)) continue;
            size_t suffix = fn->name_len - tname_len;
            char *symbol = rs_alloc(&p->mod->arena, len + suffix + 1);
            memcpy(symbol, method_prefix, len);
            memcpy(symbol + len, fn->name + tname_len, suffix);
            symbol[len + suffix] = 0;
            fn->name = symbol;
            fn->name_len = len + suffix;
        }
    }
}

static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len) {
    const char *saved_self_name = s_impl_self_name;
    size_t saved_self_len = s_impl_self_len;
    size_t saved_assoc_count = s_impl_assoc_count;
    s_impl_self_name = tname_ptr;
    s_impl_self_len = tname_len;
    expect(p, RS_TOK_LBRACE);
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        int attr_enabled = 1;
        RsAttr *attrs = parse_attrs(p, &attr_enabled);
        bool is_public = mparse_visibility(&p->lex, s_parse_module_id) == RS_MG_VIS_PUB;
        if (!attr_enabled) {
            skip_disabled_top_item(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 4 &&
            memcmp(cur(p)->text, "type", 4) == 0) {
            advance(p);
            RsTok aname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_EQ);
            int asid = -1, aesid = -1;
            RsTypeKind aety = RS_TY_INFER;
            size_t aalen = 0;
            RsTypeKind aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);
            expect(p, RS_TOK_SEMI);
            if (s_impl_assoc_count < sizeof(s_impl_assoc_types) / sizeof(s_impl_assoc_types[0])) {
                s_impl_assoc_types[s_impl_assoc_count++] = (RsImplAssocType){
                    .self_name = tname_ptr,
                    .self_len = tname_len,
                    .name = aname.text,
                    .name_len = aname.text_len,
                    .type = aty,
                    .struct_id = asid,
                    .elem_type = aety,
                    .elem_struct_id = aesid,
                    .array_len = aalen,
                };
            }
            continue;
        }
        if (cur(p)->kind == RS_TOK_CONST) {
            RsTok ctok = *cur(p);
            advance(p);
            if (cur(p)->kind == RS_TOK_FN || mg_text_eq(cur(p)->text, cur(p)->text_len, "unsafe")) {
                parse_fn_with_prefix(p, attrs, is_public, false, tname_ptr, tname_len);
                continue;
            }
            RsTok cname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int csid = -1;
            RsTypeKind cty = parse_type(p, &csid);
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
                .value = cval,
                .span = ctok.span
            });
            continue;
        }
        parse_fn_with_prefix(p, attrs, is_public, false, tname_ptr, tname_len);
    }
    expect(p, RS_TOK_RBRACE);
    s_impl_self_name = saved_self_name;
    s_impl_self_len = saved_self_len;
    (void)saved_assoc_count;
}

static void parse_impl_body(RsParser *p, const char *tname_ptr, size_t tname_len);
static void instantiate_generic_impls(RsModule *mod, int tpl_sid,
                                      const char *inst_name, size_t inst_len,
                                      const RsTypeKind *args,
                                      const int *arg_sids,
                                      const size_t *const_args,
                                      size_t arg_count) {
    for (size_t i = 0; i < s_generic_impl_count; i++) {
        RsGenericImplTpl *tpl = &s_generic_impls[i];
        if (tpl->struct_id != tpl_sid || tpl->active) continue;
        if (tpl->tp_count != arg_count) continue;
        bool has_infer = false;
        for (size_t k = 0; k < arg_count; k++) {
            if (!tpl->tps[k].is_const && args[k] == RS_TY_INFER) {
                has_infer = true;
                break;
            }
        }
        if (has_infer) continue;

        tpl->active = true;
        const RsTypeParam *saved_tps = s_active_tps;
        size_t saved_tp_count = s_active_tp_count;
        bool saved_subst = s_active_subst;
        RsTypeKind saved_stypes[4];
        int saved_ssids[4];
        size_t saved_sconsts[4];
        size_t saved_salens[4];
        RsTypeKind saved_setypes[4];
        int saved_sesids[4];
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

        s_active_tps = tpl->tps;
        s_active_tp_count = tpl->tp_count;
        s_active_subst = true;
        for (size_t k = 0; k < arg_count; k++) {
            s_active_subst_types[k] = args[k];
            s_active_subst_sids[k] = arg_sids[k];
            s_active_subst_consts[k] = const_args ? const_args[k] : 0;
            s_active_subst_arr_lens[k] = s_last_arg_arr_lens[k];
            s_active_subst_elem_types[k] = s_last_arg_elem_types[k];
            s_active_subst_elem_sids[k] = s_last_arg_elem_sids[k];
        }
        s_parse_module_id = tpl->module_id;
        if (tpl->module_id >= 0 && tpl->module_id < s_mg.module_count) {
            RsMgModule *m = s_mg.modules[tpl->module_id];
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
                .is_unsafe = tpl->is_unsafe,
                .trait_name = tpl->trait_name,
                .trait_len = tpl->trait_len,
                .type_name = inst_name,
                .type_len = inst_len,
                .span = ip.lex.cur.span
            });
        }
        parse_impl_body(&ip, inst_name, inst_len);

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

static void push_fn(RsModule *mod, RsFn fn) {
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

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public, bool foreign,
                                 const char *prefix, size_t prefix_len) {
    bool is_unsafe = munsafe_fn(&p->lex);
    RsTok fn_tok = expect(p, RS_TOK_FN);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = 0;
    if (match(p, RS_TOK_LT)) {
        for (;;) {
            if (match(p, RS_TOK_LABEL)) {
                if (!match(p, RS_TOK_COMMA)) break;
                if (cur(p)->kind == RS_TOK_GT) break;
                continue;
            }
            if (tp_count >= 4) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many type parameters (max 4)");
            }
            RsTok tp = expect(p, RS_TOK_ID);
            const char *tb = NULL;
            size_t tb_len = 0;
            if (match(p, RS_TOK_COLON)) {
                RsTok btok = expect(p, RS_TOK_ID);
                resolve_trait_bound(btok, &tb, &tb_len);
                int adepth = 0;
                while (cur(p)->kind != RS_TOK_EOF) {
                    if (adepth == 0 &&
                        (cur(p)->kind == RS_TOK_COMMA ||
                         cur(p)->kind == RS_TOK_GT))
                        break;
                    if (cur(p)->kind == RS_TOK_LT) adepth++;
                    else if (cur(p)->kind == RS_TOK_GT && adepth > 0) adepth--;
                    else if (cur(p)->kind == RS_TOK_SHR) {
                        if (adepth >= 2) adepth -= 2;
                        else if (adepth == 1) {
                            p->lex.cur.kind = RS_TOK_GT;
                            p->lex.cur.text_len = 1;
                            adepth = 0;
                            break;
                        }
                    }
                    advance(p);
                }
            }
            tps[tp_count++] = (RsTypeParam){ tp.text, tp.text_len, tb, tb_len, false, RS_TY_INFER };
            if (!match(p, RS_TOK_COMMA)) break;
        }
        expect(p, RS_TOK_GT);
    }
    expect(p, RS_TOK_LPAREN);

    const RsTypeParam *saved_fn_tps = s_active_fn_tps;
    size_t saved_fn_tp_count = s_active_fn_tp_count;
    if (tp_count > 0) {
        s_active_fn_tps = tps;
        s_active_fn_tp_count = tp_count;
    }

    RsParam tmp[64];
    size_t param_count = 0;
    if (cur(p)->kind != RS_TOK_RPAREN) {
        for (;;) {
            if (param_count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many parameters (max 64)");
            }
            bool is_ref = match(p, RS_TOK_AMP);
            (void)match(p, RS_TOK_LABEL);
            bool is_mut = match(p, RS_TOK_MUT);
            RsTok pname = expect(p, RS_TOK_ID);
            int psid = -1, pesid = -1;
            RsTypeKind pty = RS_TY_INFER, pety = RS_TY_INFER;
            size_t palen = 0;
            const char *ptp = NULL;
            size_t ptp_len = 0;
            if (prefix && param_count == 0 &&
                pname.text_len == 4 && memcmp(pname.text, "self", 4) == 0) {
                int sid = rs_find_struct(p->mod, prefix, prefix_len);
                int eid = rs_find_enum(p->mod, prefix, prefix_len);
                if (sid >= 0) { pty = RS_TY_STRUCT; psid = sid; }
                else if (eid >= 0) { pty = RS_TY_ENUM; psid = eid; }
                else if ((pty = rs_parse_type_name(prefix, prefix_len)) == RS_TY_INFER) {
                    cf_micro_diag_error_at(pname.span.line, pname.span.col,
                                           "unknown impl type '%.*s'",
                                           (int)prefix_len, prefix);
                }
            } else {
                expect(p, RS_TOK_COLON);
                if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&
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
                    }
                } else {
                    /* A fixed array borrow is one pointer. Preserve the length
                     * in the parameter type, unlike a dynamically sized slice. */
                    RsLexer scan = p->lex;
                    if (mmatch(&scan, RS_TOK_AMP)) {
                        (void)mmatch(&scan, RS_TOK_LABEL);
                        bool mutable = mmatch(&scan, RS_TOK_MUT);
                        RsLexer array = scan;
                        if (mmatch(&scan, RS_TOK_LBRACKET)) {
                            int depth = 1;
                            while (depth && mcur(&scan)->kind != RS_TOK_EOF) {
                                if (depth == 1 && mcur(&scan)->kind == RS_TOK_SEMI) {
                                    p->lex = array;
                                    is_ref = true;
                                    is_mut = mutable;
                                    break;
                                }
                                if (mcur(&scan)->kind == RS_TOK_LBRACKET) depth++;
                                if (mcur(&scan)->kind == RS_TOK_RBRACKET) depth--;
                                madv(&scan);
                            }
                        }
                    }
                    pty = parse_type_full(p, &psid, &pety, &pesid, &palen);
                }
            }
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
                .type_param = ptp,
                .type_param_len = ptp_len,
                .span = pname.span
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
    bool diverges = false;
    if (match(p, RS_TOK_ARROW)) {
        if (match(p, RS_TOK_BANG)) {
            diverges = true;
        } else if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&
            find_type_param(tps, tp_count, cur(p)->text, cur(p)->text_len) >= 0) {
            ret_tp = cur(p)->text;
            ret_tp_len = cur(p)->text_len;
            ret_type = RS_TY_INFER;
            advance(p);
            if (match(p, RS_TOK_COLONCOLON)) {
                ret_tp = NULL;
                ret_tp_len = 0;
                while (cur(p)->kind == RS_TOK_ID) {
                    advance(p);
                    if (!match(p, RS_TOK_COLONCOLON)) break;
                }
            }
        } else {
            ret_type = parse_type(p, &ret_struct_id);
        }
    }

    if (cur(p)->kind == RS_TOK_ID &&
        cur(p)->text_len == 5 && memcmp(cur(p)->text, "where", 5) == 0) {
        advance(p);
        while (cur(p)->kind == RS_TOK_ID) {
            RsTok wtp = *cur(p);
            advance(p);
            bool has_assoc = false;
            while (match(p, RS_TOK_COLONCOLON)) {
                has_assoc = true;
                if (cur(p)->kind == RS_TOK_ID) advance(p);
            }
            expect(p, RS_TOK_COLON);
            for (;;) {
                if (match(p, RS_TOK_LABEL)) {
                    if (!match(p, RS_TOK_PLUS)) break;
                    continue;
                }
                if (cur(p)->kind != RS_TOK_ID) break;
                RsTok wtrait = *cur(p);
                advance(p);
                bool multi_seg = false;
                while (match(p, RS_TOK_COLONCOLON)) {
                    multi_seg = true;
                    if (cur(p)->kind == RS_TOK_ID) advance(p);
                }
                bool is_fn_bound = false;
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
                    int pdepth = 1;
                    advance(p);
                    while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {
                        if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;
                        else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;
                        advance(p);
                    }
                    if (match(p, RS_TOK_ARROW)) {
                        int depth = 0;
                        while (cur(p)->kind != RS_TOK_EOF) {
                            if (depth == 0 &&
                                (cur(p)->kind == RS_TOK_COMMA ||
                                 cur(p)->kind == RS_TOK_PLUS ||
                                 cur(p)->kind == RS_TOK_LBRACE))
                                break;
                            if (cur(p)->kind == RS_TOK_LT ||
                                cur(p)->kind == RS_TOK_LPAREN ||
                                cur(p)->kind == RS_TOK_LBRACKET) depth++;
                            else if ((cur(p)->kind == RS_TOK_GT ||
                                      cur(p)->kind == RS_TOK_RPAREN ||
                                      cur(p)->kind == RS_TOK_RBRACKET) && depth > 0) depth--;
                            advance(p);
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

    bool is_retain_mut = (tp_count > 0 && prefix && prefix_len > 0 && s_active_subst &&
                          name.text_len == 10 && memcmp(name.text, "retain_mut", 10) == 0 &&
                          param_count == 2);
    if (tp_count > 0 && prefix && prefix_len > 0 && s_active_subst &&
        !(name.text_len == 11 && memcmp(name.text, "resize_with", 11) == 0) &&
        !is_retain_mut) {
        skip_parser_braces(p);
        s_active_fn_tps = saved_fn_tps;
        s_active_fn_tp_count = saved_fn_tp_count;
        return;
    }

    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    fn.is_unsafe = is_unsafe;
    if (prefix && prefix_len > 0) {
        size_t full_len = prefix_len + 2 + name.text_len;
        char *mangled = (char *)rs_alloc(&p->mod->arena, full_len + 1);
        memcpy(mangled, prefix, prefix_len);
        mangled[prefix_len] = '_';
        mangled[prefix_len + 1] = '_';
        memcpy(mangled + prefix_len + 2, name.text, name.text_len);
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
    fn.diverges = diverges;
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
        fn.is_public = is_public;
        fn.attrs = attrs;
        fn.span = fn_tok.span;
        push_fn(p->mod, fn);
        s_active_fn_tps = saved_fn_tps;
        s_active_fn_tp_count = saved_fn_tp_count;
        return;
    }
    fn.ret_struct_id = ret_struct_id;
    fn.ret_type_param = ret_tp;
    fn.ret_type_param_len = ret_tp_len;
    fn.is_public = is_public;
    fn.attrs = attrs;
    for (const RsAttr *a = attrs; a; a = a->next) {
        if (a->kind == RS_ATTR_LANG) {
            for (size_t i = 0; i < p->mod->fn_count; i++) {
                for (const RsAttr *old = p->mod->fns[i].attrs; old; old = old->next) {
                    if (old->kind == RS_ATTR_LANG && !strcmp(old->lang_name, a->lang_name))
                        cf_micro_diag_error_at(name.span.line, name.span.col,
                                               "duplicate language item '%s'", a->lang_name);
                }
            }
        }
        if (a->kind == RS_ATTR_TEST) fn.is_test = true;
        if (a->kind == RS_ATTR_SHOULD_PANIC) fn.is_should_panic = true;
    }
    fn.span = fn_tok.span;
    if (foreign) {
        expect(p, RS_TOK_SEMI);
        if (tp_count)
            cf_micro_diag_error_at(name.span.line, name.span.col, "generic foreign function");
        fn.extern_name = mg_arena_copy(&p->mod->arena, name.text, name.text_len);
        push_fn(p->mod, fn);
        s_active_fn_tps = saved_fn_tps;
        s_active_fn_tp_count = saved_fn_tp_count;
        return;
    }
    size_t saved_locals = s_parse_local_count;
    for (size_t i = 0; i < param_count && s_parse_local_count < 128; i++) {
        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
            fn.params[i].name, fn.params[i].name_len,
            fn.params[i].type, fn.params[i].struct_id, RS_TY_INFER, -1
        };
    }
    parse_block(p, &fn.body);
    /* A final braced statement supplies the function result. Return from
     * inside that scope to preserve local bindings and unsafe checks. */
    if (fn.ret_type != RS_TY_VOID && !fn.body.tail) {
        RsBlock *last = &fn.body;
        while (!last->tail && last->count &&
               last->items[last->count - 1]->kind == RS_STMT_BLOCK)
            last = &last->items[last->count - 1]->u.block_s;
        if (last->tail) {
            RsStmt *ret = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, last->tail->span);
            ret->u.ret_expr = last->tail;
            last->tail = NULL;
            rs_block_push(&p->mod->arena, last, ret);
        }
    }
    s_parse_local_count = saved_locals;
    s_active_fn_tps = saved_fn_tps;
    s_active_fn_tp_count = saved_fn_tp_count;
    push_fn(p->mod, fn);
}

static const char *s_parse_path = NULL;

void rs_set_parse_path(const char *path) {
    s_parse_path = path;
}

void rs_set_crate_graph_path(const char *path) {
    s_crate_graph_file = path;
}

static void parse_module_tree(RsModule *mod, int module_id);
static int probe_module = -1;

static void parse_top_items_until(RsParser *p, RsTokKind stop) {
    while (cur(p)->kind != stop && cur(p)->kind != RS_TOK_EOF) {
        int attr_enabled = 1;
        RsAttr *attrs = parse_attrs(p, &attr_enabled);
        bool is_public = mparse_visibility(&p->lex, s_parse_module_id) == RS_MG_VIS_PUB;
        if (!attr_enabled) {
            skip_disabled_top_item(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_USE) {
            while (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_EOF) advance(p);
            expect(p, RS_TOK_SEMI);
            continue;
        }
        bool unsafe_fn;
        RsTok convention;
        if (mextern_fn(&p->lex, &unsafe_fn, &convention)) {
            if (!mg_text_eq(convention.text, convention.text_len, "C"))
                cf_micro_diag_error_at(convention.span.line, convention.span.col,
                                       "unsupported function ABI");
            parse_fn_with_prefix(p, attrs, is_public, false, NULL, 0);
            p->mod->fns[p->mod->fn_count - 1].is_unsafe = unsafe_fn;
            continue;
        }
        RsTok prefix = *cur(p);
        if (masync_fn(&p->lex))
            cf_micro_diag_error_at(prefix.span.line, prefix.span.col,
                                   "async fn requires unsupported Future lowering");
        mconst_trait_or_impl(&p->lex);
        mextern_prefix(&p->lex);
        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&
            memcmp(cur(p)->text, "extern", 6) == 0) {
            advance(p);
            RsTok abi = *cur(p);
            if (match(p, RS_TOK_STR)) {
                expect(p, RS_TOK_LBRACE);
                while (!match(p, RS_TOK_RBRACE)) {
                    int enabled = 1;
                    RsAttr *foreign_attrs = parse_attrs(p, &enabled);
                    (void)mparse_visibility(&p->lex, s_parse_module_id);
                    bool safe = mforeign_safe(&p->lex);
                    if (!enabled) {
                        skip_parser_until_semi(p);
                        continue;
                    }
                    if (mg_text_eq(cur(p)->text, cur(p)->text_len, "type")) {
                        advance(p);
                        RsTok name = expect(p, RS_TOK_ID);
                        expect(p, RS_TOK_SEMI);
                        RsStructDef opaque = {.is_opaque = true, .span = name.span};
                        opaque.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text,
                                                    name.text_len, &opaque.name_len);
                        push_struct(p->mod, opaque);
                        continue;
                    }
                    if (mg_text_eq(cur(p)->text, cur(p)->text_len, "static")) {
                        advance(p);
                        (void)match(p, RS_TOK_MUT);
                        RsTok name = expect(p, RS_TOK_ID);
                        cf_micro_diag_error_at(name.span.line, name.span.col,
                                               "unsupported foreign static '%.*s'",
                                               (int)name.text_len, name.text);
                    }
                    /* Opaque types have no calling convention. Validate
                     * the ABI for each active function before lowering. */
                    if (!mg_text_eq(abi.text, abi.text_len, "C")) {
                        expect(p, RS_TOK_FN);
                        RsTok name = expect(p, RS_TOK_ID);
                        cf_micro_diag_error_at(abi.span.line, abi.span.col,
                                               "unsupported foreign ABI '%.*s' for '%.*s'",
                                               (int)abi.text_len, abi.text,
                                               (int)name.text_len, name.text);
                    }
                    parse_fn_with_prefix(p, foreign_attrs, false, true, NULL, 0);
                    p->mod->fns[p->mod->fn_count - 1].is_unsafe = !safe;
                }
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
        if (cur(p)->kind == RS_TOK_CONST) {
            advance(p);
            if (cur(p)->kind == RS_TOK_FN || mg_text_eq(cur(p)->text, cur(p)->text_len, "unsafe")) {
                parse_fn_with_prefix(p, attrs, is_public, false, NULL, 0);
                continue;
            }
            RsTok cname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int csid = -1;
            RsTypeKind cty = parse_type(p, &csid);
            expect(p, RS_TOK_EQ);
            RsExpr *cval = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            size_t cmlen = 0;
            /* Unnamed constants still participate in checking and folding. */
            const char *cmangled = "";
            if (!mg_text_eq(cname.text, cname.text_len, "_"))
                cmangled = mg_mangle_decl(p->mod, s_parse_module_id, cname.text,
                                          cname.text_len, &cmlen);
            push_const(p->mod, (RsConstDef){
                .name = cmangled, .name_len = cmlen,
                .type = cty, .struct_id = csid, .value = cval, .span = cname.span
            });
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID &&
            cur(p)->text_len == 6 && memcmp(cur(p)->text, "static", 6) == 0) {
            advance(p);
            (void)match(p, RS_TOK_MUT);
            RsTok sname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int ssid = -1;
            RsTypeKind sty = parse_type(p, &ssid);
            expect(p, RS_TOK_EQ);
            RsExpr *sval = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            size_t smlen = 0;
            const char *smangled = mg_mangle_decl(p->mod, s_parse_module_id,
                                                  sname.text, sname.text_len,
                                                  &smlen);
            push_const(p->mod, (RsConstDef){
                .name = smangled, .name_len = smlen,
                .type = sty, .struct_id = ssid, .value = sval, .span = sname.span
            });
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID &&
            cur(p)->text_len == 4 && memcmp(cur(p)->text, "type", 4) == 0) {
            advance(p);
            RsTok aname = expect(p, RS_TOK_ID);
            size_t len = 0;
            const char *name = mg_mangle_decl(p->mod, s_parse_module_id, aname.text,
                                               aname.text_len, &len);
            (void)resolve_alias(p->mod, name, len, aname.span);
            skip_parser_until_semi(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_STRUCT ||
            (cur(p)->kind == RS_TOK_ID && mg_text_eq(cur(p)->text, cur(p)->text_len, "union"))) {
            parse_struct(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_ENUM) {
            parse_enum(p);
            continue;
        }
        bool auto_item = false;
        bool unsafe_item = mtrait_qualifiers(&p->lex, &auto_item);
        if (cur(p)->kind == RS_TOK_TRAIT) {
            parse_trait(p, unsafe_item, auto_item);
            continue;
        }
        if (cur(p)->kind == RS_TOK_IMPL) {
            parse_impl(p, unsafe_item);
            continue;
        }
        if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) {
            if (attrs) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "attribute must be followed by 'fn'");
            }
            break;
        }
        parse_fn_with_prefix(p, attrs, is_public, false, NULL, 0);
    }
}

static void register_prelude_enums(RsModule *mod, const char *src) {
    if (!strstr(src, "enum Option")) {
        RsEnumDef opt;
        memset(&opt, 0, sizeof(opt));
        opt.name = "Option";
        opt.name_len = 6;
        opt.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, RS_TY_INFER };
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
    if (!strstr(src, "enum Result")) {
        RsEnumDef res;
        memset(&res, 0, sizeof(res));
        res.name = "Result";
        res.name_len = 6;
        res.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, RS_TY_INFER };
        res.type_params[1] = (RsTypeParam){ "E", 1, NULL, 0, false, RS_TY_INFER };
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
}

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

static char macro_close(char open) {
    return open == '(' ? ')' : open == '[' ? ']' : open == '{' ? '}' : 0;
}

/* Return the matching delimiter, or a top-level comma for one argument.
 * Comments and strings may contain delimiters that are not tokens. */
static const char *macro_boundary(const char *p, char close, bool argument) {
    size_t depth = 0, angles = 0;
    while (*p) {
        const char *raw_end = rs_raw_string_end(p, NULL, NULL);
        if (raw_end) { p = raw_end; continue; }
        if (!depth && (*p == close || (argument && !angles && *p == ','))) break;
        if (argument && !depth && p[0] == ':' && p[1] == ':' && p[2] == '<') {
            angles++;
            p += 3;
            continue;
        }
        if (!depth && angles) {
            if (*p == '<') angles++;
            if (*p == '>' && p[-1] != '-') angles--;
        }
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p) p++;
        } else if (*p == '\'' && p[1] && p[2] == '\'') {
            p += 3;
        } else if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            size_t comments = 1;
            while (*p && comments) {
                if (p[0] == '/' && p[1] == '*') { comments++; p += 2; }
                else if (p[0] == '*' && p[1] == '/') { comments--; p += 2; }
                else p++;
            }
        } else {
            if (macro_close(*p)) depth++;
            else if (*p == ')' || *p == ']' || *p == '}') {
                if (!depth) break;
                depth--;
            }
            p++;
        }
    }
    return p;
}

/* Match token trees before choosing an arm. Literal tokens, including
 * attribute brackets, must agree even when two arms have the same arity. */
typedef struct {
    const char *name, *value;
    size_t name_len, value_len;
    bool token_tree;
} MacroBinding;

static const char *macro_space(const char *p) {
    for (;;) {
        while (isspace((unsigned char)*p)) p++;
        if (p[0] == '/' && p[1] == '/' && p[2] != '/' && p[2] != '!') {
            while (*p && *p != '\n') p++;
        } else if (p[0] == '/' && p[1] == '*' && p[2] != '*' && p[2] != '!') {
            p += 2;
            size_t depth = 1;
            while (*p && depth) {
                if (p[0] == '/' && p[1] == '*') { depth++; p += 2; }
                else if (p[0] == '*' && p[1] == '/') { depth--; p += 2; }
                else p++;
            }
        } else return p;
    }
}

static bool macro_raw_id(const char *p) {
    return p[0] == 'r' && p[1] == '#' &&
           (isalpha((unsigned char)p[2]) || p[2] == '_');
}

static const char *macro_ident_end(const char *p) {
    while (isalnum((unsigned char)*p) || *p == '_') p++;
    return p;
}

/* A comma within generic arguments belongs to the type, not the
 * surrounding repetition. Keep qualified paths in a single capture. */
static const char *macro_type_end(const char *arg, const char *end) {
    if (arg < end && *arg == '!') return arg + 1;
    const char *p = arg;
    while (p < end && (*p == '&' || *p == '*')) {
        p = macro_space(p + 1);
        if (p < end && *p == '\'') p = macro_space(macro_ident_end(p + 1));
        const char *q = macro_ident_end(p);
        if (mg_text_eq(p, (size_t)(q - p), "mut") || mg_text_eq(p, (size_t)(q - p), "const"))
            p = macro_space(q);
    }
    while (p < end) {
        if (macro_close(*p)) {
            p = macro_boundary(p + 1, macro_close(*p), false);
            if (p >= end) return arg;
            p++;
        } else if (*p == '<') {
            size_t depth = 1;
            p++;
            while (p < end && depth) {
                if (macro_close(*p)) {
                    p = macro_boundary(p + 1, macro_close(*p), false);
                    if (p >= end) return arg;
                } else if (*p == '<') depth++;
                else if (*p == '>' && p[-1] != '-') depth--;
                p++;
            }
            if (depth) return arg;
        } else {
            const char *next = macro_ident_end(p);
            if (next == p) return arg;
            p = next;
        }
        const char *next = macro_space(p);
        if (next < end && *next == '!') {
            const char *open = macro_space(next + 1);
            if (open >= end || !macro_close(*open)) return arg;
            const char *close = macro_boundary(open + 1, macro_close(*open), false);
            return close < end ? close + 1 : arg;
        }
        if (next < end && *next == '<') p = next;
        else if (next < end && next[0] == ':' && next[1] == ':') p = macro_space(next + 2);
        else break;
    }
    return p;
}

typedef struct MacroGroup {
    const char *pattern, *end;
    struct MacroRow *items;
    struct MacroGroup *next;
} MacroGroup;

typedef struct MacroRow {
    struct MacroRow *parent, *next;
    MacroGroup *groups;
    const char *crate_name;
    size_t index;
    size_t count;
    int capacity;
    MacroBinding *bindings;
} MacroRow;

static void macro_bind(RsArena *arena, MacroRow *row, MacroBinding binding) {
    if (row->count == (size_t)row->capacity) {
        if (!row->capacity) {
            row->capacity = 1;
            row->bindings = rs_alloc(arena, sizeof(binding));
        } else {
            row->bindings = mg_grow(arena, row->bindings, &row->capacity,
                                    sizeof(binding), 1, 1);
        }
    }
    row->bindings[row->count++] = binding;
}

static char *macro_write_doc(char *out, const char *start, const char *end) {
    memcpy(out, "doc = \"", 7);
    out += 7;
    for (const char *q = start; q < end; q++) {
        if (*q == '"' || *q == '\\') *out++ = '\\';
        *out++ = *q;
    }
    *out++ = '"';
    return out;
}

/* Rust exposes outer line documentation as #[doc = "..."] to matchers. */
static bool macro_doc_line(RsArena *arena, const char **pattern, const char *stop,
                           const char **cursor, MacroRow *row) {
    const char *p = *pattern;
    if (*p != '#') return false;
    p = macro_space(p + 1);
    if (*p != '[') return false;
    p = macro_space(p + 1);
    bool literal = false;
    if (!strncmp(p, "doc", 3)) {
        p = macro_space(p + 3);
        if (*p != '=') return false;
        p = macro_space(p + 1);
        literal = true;
    }
    if (*p != '$') return false;
    const char *name = ++p;
    p = macro_ident_end(p);
    size_t n = (size_t)(p - name);
    p = macro_space(p);
    if (!n || *p != ':') return false;
    p = macro_space(p + 1);
    const char *suffix = literal ? "literal" : "meta";
    if (strncmp(p, suffix, strlen(suffix))) return false;
    p = macro_space(p + strlen(suffix));
    if (p >= stop || *p != ']') return false;
    const char *start = *cursor + 3;
    const char *end = start + strcspn(start, "\r\n");
    char *value = rs_alloc(arena, 2 * (size_t)(end - start) + 10);
    char *out = value;
    out = macro_write_doc(out, start, end);
    if (literal) value += 6; /* omit the doc = prefix */
    macro_bind(arena, row, (MacroBinding){name, value, n, (size_t)(out - value), false});
    *cursor = end;
    *pattern = p + 1;
    return true;
}

/* Consume one item through its terminating semicolon or outer body.
 * Nested attribute and argument lists can contain their own semicolons. */
static const char *macro_item_end(const char *p, const char *end) {
    const char *start = p;
    while (p < end) {
        p = macro_space(p);
        if (p >= end || strchr(")}]", *p)) return start;
        if (*p == ';') return p + 1;
        if (macro_close(*p)) {
            bool body = *p == '{';
            p = macro_boundary(p + 1, macro_close(*p), false);
            if (p >= end) return start;
            p++;
            if (body) {
                const char *next = macro_space(p);
                return next < end && *next == ';' ? next + 1 : p;
            }
        } else if (*p == '"') {
            p++;
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) p++;
                p++;
            }
            if (p == end) return start;
            p++;
        } else p++;
    }
    return start;
}

static size_t macro_separator(const char *p, const char *end) {
    if (p >= end || strchr("*+?", *p)) return 0;
    if (isalpha((unsigned char)*p) || *p == '_')
        return (size_t)(macro_ident_end(p) - p);
    if (end - p >= 2 && ((!memcmp(p, "&&", 2)) || !memcmp(p, "||", 2))) return 2;
    return 1;
}

/* Captures form a tree. Each iteration can read its enclosing bindings,
 * but nested repetitions must stay local to their own iteration. */
static bool macro_match(RsArena *arena, const char *pat, const char *stop,
                        const char **cursor, const char *end, MacroRow *row,
                        bool repeating) {
    const char *arg = *cursor;
    bool trailing_comma = false;
    if (!repeating) {
        while (stop > pat && isspace((unsigned char)stop[-1])) stop--;
        if (stop - pat >= 5 && !memcmp(stop - 5, "$(,)?", 5)) {
            trailing_comma = true;
            stop -= 5;
            while (stop > pat && isspace((unsigned char)stop[-1])) stop--;
        }
    }
    for (;;) {
        if (pat < stop) pat = macro_space(pat);
        arg = macro_space(arg);
        if (pat == stop) {
            if (trailing_comma && arg < end && *arg == ',') arg = macro_space(arg + 1);
            *cursor = arg;
            return repeating || arg == end;
        }
        if (pat > stop || arg > end) return false;
        if (pat[0] == '$' && pat[1] == '(') {
            const char *close = macro_boundary(pat + 2, ')', false);
            if (close >= stop) return false;
            const char *op = macro_space(close + 1);
            const char *sep = op;
            size_t sep_len = macro_separator(op, stop);
            if (sep_len) op = macro_space(op + sep_len);
            if (op >= stop || !strchr("*+?", *op))
                return false;
            MacroGroup *group = rs_alloc(arena, sizeof(*group));
            group->pattern = pat + 2;
            group->end = close;
            group->next = row->groups;
            row->groups = group;
            MacroRow **tail = &group->items;
            size_t index = 0;
            const char *separator_start = NULL;
            while (arg < end) {
                const char *before = arg;
                MacroRow *item = rs_alloc(arena, sizeof(*item));
                item->parent = row;
                item->crate_name = row->crate_name;
                item->index = index++;
                if (!macro_match(arena, pat + 2, close, &arg, end, item, true)) {
                    arg = separator_start ? separator_start : before;
                    break;
                }
                if (arg == before) return false;
                *tail = item;
                tail = &item->next;
                if (arg == end || *op == '?') break;
                if (sep_len) {
                    if (end - arg < (ptrdiff_t)sep_len || memcmp(arg, sep, sep_len)) break;
                    if (isalpha((unsigned char)*sep) && macro_ident_end(arg) != arg + sep_len) break;
                    separator_start = arg;
                    arg = macro_space(arg + sep_len);
                    if (arg == end && !trailing_comma) return false;
                }
            }
            if (!group->items && *op == '+') return false;
            pat = op + 1;
            continue;
        }
        if (arg == end) return false;
        if (!strncmp(arg, "///", 3) && arg[3] != '/' &&
            macro_doc_line(arena, &pat, stop, &arg, row)) continue;
        if (*pat != '$') {
            const char *next = macro_ident_end(pat);
            if (next == pat) next++;
            size_t n = (size_t)(next - pat);
            if ((size_t)(end - arg) < n || memcmp(arg, pat, n)) return false;
            pat = next;
            arg += n;
            continue;
        }
        const char *name = ++pat;
        pat = macro_ident_end(pat);
        size_t len = (size_t)(pat - name);
        pat = macro_space(pat);
        if (!len || *pat != ':') return false;
        const char *kind = macro_space(pat + 1);
        pat = macro_ident_end(kind);
        if (pat == kind) return false;
        size_t kind_len = (size_t)(pat - kind);
        bool expr = mg_text_eq(kind, kind_len, "expr");
        bool lifetime = mg_text_eq(kind, kind_len, "lifetime");
        bool type_path = mg_text_eq(kind, kind_len, "ty") ||
                         mg_text_eq(kind, kind_len, "path");
        bool token_tree = mg_text_eq(kind, kind_len, "tt");
        const char *value = arg;
        if (pat < stop) pat = macro_space(pat);
        bool visibility = mg_text_eq(kind, kind_len, "vis");
        if (token_tree && repeating && !strncmp(arg, "///", 3) && arg[3] != '/') {
            const char *line = arg + 3;
            arg = line + strcspn(line, "\r\n");
            if (arg > end) return false;
            char *doc = rs_alloc(arena, 2 * (size_t)(arg - line) + 12);
            doc[0] = '#';
            doc[1] = '[';
            char *finish = macro_write_doc(doc + 2, line, arg);
            *finish++ = ']';
            macro_bind(arena, row, (MacroBinding){name, doc, len, (size_t)(finish - doc), true});
            continue;
        }
        if (mg_text_eq(kind, kind_len, "meta") && ((pat == stop && repeating) || *pat == ',' || *pat == ';')) {
            if (!isalpha((unsigned char)*arg) && *arg != '_') return false;
            arg = macro_ident_end(arg);
            const char *next = macro_space(arg);
            if (next < end && *next == '(') {
                arg = macro_boundary(next + 1, ')', false);
                if (arg >= end) return false;
                arg++;
            } else if (next < end && *next == '=') {
                next = macro_space(next + 1);
                if (next >= end || *next != '"') return false;
                arg = next + 1;
                while (arg < end && *arg != '"') {
                    if (*arg == '\\' && arg + 1 < end) arg++;
                    arg++;
                }
                if (arg == end) return false;
                arg++;
            }
        } else if (mg_text_eq(kind, kind_len, "literal") && *arg == '"') {
            arg++;
            while (arg < end && *arg != '"') {
                if (*arg == '\\' && arg + 1 < end) arg++;
                arg++;
            }
            if (arg == end) return false;
            arg++;
        } else if (visibility) {
            if ((size_t)(macro_ident_end(arg) - arg) == 3 && !memcmp(arg, "pub", 3)) {
                arg += 3;
                const char *open = macro_space(arg);
                if (open < end && *open == '(') {
                    const char *scope = macro_space(open + 1);
                    size_t n = (size_t)(macro_ident_end(scope) - scope);
                    if (mg_text_eq(scope, n, "crate") || mg_text_eq(scope, n, "self") ||
                        mg_text_eq(scope, n, "super") || mg_text_eq(scope, n, "in")) {
                        arg = macro_boundary(open + 1, ')', false);
                        if (arg >= end) return false;
                        arg++;
                    }
                }
            }
        } else if (mg_text_eq(kind, kind_len, "ident")) {
            if (macro_raw_id(arg)) arg += 2;
            if (arg >= end || (!isalpha((unsigned char)*arg) && *arg != '_')) return false;
            arg = macro_ident_end(arg);
        } else if (pat == stop && repeating && mg_text_eq(kind, kind_len, "item")) {
            arg = macro_item_end(arg, end);
        } else if (pat == stop && !repeating &&
            mg_text_eq(kind, kind_len, "item")) {
            /* The final item may contain commas in generic headers. */
            arg = end;
        } else if (mg_text_eq(kind, kind_len, "block")) {
            if (*arg != '{') return false;
            arg = macro_boundary(arg + 1, '}', false);
            if (arg >= end) return false;
            arg++;
        } else if (lifetime) {
            if (*arg != '\'' || arg + 1 >= end ||
                (!isalpha((unsigned char)arg[1]) && arg[1] != '_')) return false;
            arg = macro_ident_end(arg + 1);
        } else if (type_path && ((pat == stop && repeating) ||
                                (pat < stop && strchr("$;{=,", *pat)))) {
            arg = macro_type_end(arg, end);
        } else if (expr && pat < stop && *pat == ';') {
            arg = macro_boundary(arg, ';', false);
        } else if (expr && pat == stop && repeating) {
            arg = macro_boundary(arg, *end, true);
        } else if (token_tree || (pat == stop && repeating)) {
            if (macro_close(*arg)) {
                arg = macro_boundary(arg + 1, macro_close(*arg), false);
                if (arg >= end) return false;
                arg++;
            } else if (token_tree) {
                if (strchr(")]}", *arg)) return false;
                if (*arg == '"') {
                    arg++;
                    while (arg < end && *arg != '"') {
                        if (*arg == '\\' && arg + 1 < end) arg++;
                        arg++;
                    }
                    if (arg == end) return false;
                    arg++;
                } else {
                    arg = macro_ident_end(arg);
                    if (arg == value) arg++;
                }
            } else arg = macro_ident_end(arg);
        } else if (type_path && pat == stop && macro_space(macro_type_end(arg, end)) == end) {
            arg = end;
        } else if (pat == stop) {
            arg = macro_boundary(arg, *end, true);
            if (arg != end && !trailing_comma) return false;
        }
        else if (*pat == ',') arg = macro_boundary(arg, *end, true);
        else if (*pat == ']' || *pat == '}' || *pat == ')')
            arg = macro_boundary(arg, *pat, false);
        else arg = macro_ident_end(arg);
        if (arg > end || (!visibility && arg == value)) return false;
        const char *last = arg;
        /* Preserve punctuation jointness and whitespace between adjacent
         * tokens when forwarding a stream through $($token:tt)*. */
        if (token_tree && repeating) last = macro_space(arg);
        else while (last > value && isspace((unsigned char)last[-1])) last--;
        macro_bind(arena, row, (MacroBinding){name, value, len, (size_t)(last - value), token_tree});
    }
}

/* A transcriber may emit sibling groups in any order, including empty
 * groups. Select by the captured name, not the number of matches. */
static const MacroGroup *macro_group(const MacroRow *row, const char *p, const char *end) {
    for (; p < end; p++) {
        if (*p != '$') continue;
        const char *name = p + 1;
        size_t n = (size_t)(macro_ident_end(name) - name);
        if (!n) continue;
        for (const MacroGroup *g = row->groups; g; g = g->next) {
            for (const char *q = g->pattern; q < g->end; q++) {
                if (*q == '$' && (size_t)(g->end - q) > n + 1 &&
                    !memcmp(q + 1, name, n) && *macro_space(q + n + 1) == ':') return g;
            }
        }
    }
    return NULL;
}

static const MacroBinding *macro_lookup(const MacroRow *row, const char *name, size_t n) {
    const MacroBinding *binding = NULL;
    for (const MacroRow *r = row; r; r = r->parent) {
        for (size_t i = 0; i < r->count; i++) {
            const MacroBinding *b = &r->bindings[i];
            if (n == b->name_len && !memcmp(name, b->name, n)) binding = b;
        }
        if (binding) break;
    }
    return binding;
}

/* Handle identifier fragments in ${concat(prefix, $name, suffix)}. */
static const char *macro_concat(char **out, size_t *len, size_t *cap,
                                const char *p, const char *end, const MacroRow *row) {
    size_t saved = *len;
    unsigned parts = 0;
    while (p < end) {
        p = macro_space(p);
        if (p >= end || *p == ')') break;
        bool capture = *p == '$';
        if (capture) p++;
        const char *name = p;
        p = macro_ident_end(p);
        size_t n = (size_t)(p - name);
        if (capture) {
            const MacroBinding *b = macro_lookup(row, name, n);
            if (!b) break;
            name = b->value;
            n = b->value_len;
        }
        if (!n || macro_ident_end(name) != name + n ||
            (!parts && isdigit((unsigned char)*name))) break;
        mb_grow_copy(out, len, cap, name, n);
        parts++;
        p = macro_space(p);
        if (*p != ',') break;
        p++;
    }
    if (parts >= 2 && p < end && *p == ')') {
        p = macro_space(p + 1);
        if (p < end && *p == '}') return p + 1;
    }
    *len = saved;
    return NULL;
}

static void macro_render(char **out, size_t *len, size_t *cap,
                         const char *p, const char *end,
                         const MacroRow *row) {
    while (p < end) {
        if (p + 1 < end && *p == '/' && (p[1] == '/' || p[1] == '*')) {
            const char *q = p + 2;
            if (p[1] == '/') {
                while (q < end && *q != '\n') q++;
            } else {
                size_t depth = 1;
                while (q < end && depth) {
                    if (q + 1 < end && q[0] == '/' && q[1] == '*') { depth++; q += 2; }
                    else if (q + 1 < end && q[0] == '*' && q[1] == '/') { depth--; q += 2; }
                    else q++;
                }
            }
            mb_grow_copy(out, len, cap, p, (size_t)(q - p));
            p = q;
            continue;
        }
        if (*p != '$') {
            mb_grow_copy(out, len, cap, p++, 1);
            continue;
        }
        if (end - p >= 12 && !memcmp(p, "${count($", 9)) {
            const char *after = macro_ident_end(p + 9);
            const MacroGroup *group = macro_group(row, p + 8, after);
            if (group && end - after >= 2 && !memcmp(after, ")}", 2)) {
                size_t count = 0;
                for (const MacroRow *r = group->items; r; r = r->next) count++;
                char number[32];
                int n = snprintf(number, sizeof(number), "%zu", count);
                mb_grow_copy(out, len, cap, number, (size_t)n);
                p = after + 2;
                continue;
            }
        }
        if (row->parent && end - p >= 10 && !memcmp(p, "${index()}", 10)) {
            char number[32];
            int n = snprintf(number, sizeof(number), "%zu", row->index);
            mb_grow_copy(out, len, cap, number, (size_t)n);
            p += 10;
            continue;
        }
        if (end - p >= 12 && !memcmp(p, "${ignore($", 10)) {
            const char *name = p + 10;
            const char *after = macro_ident_end(name);
            if (end - after >= 2 && !memcmp(after, ")}", 2) &&
                macro_lookup(row, name, (size_t)(after - name))) {
                p = after + 2;
                continue;
            }
        }
        if (end - p >= 9 && !memcmp(p, "${concat(", 9)) {
            const char *next = macro_concat(out, len, cap, p + 9, end, row);
            if (next) {
                p = next;
                continue;
            }
        }
        if (row->groups && p[1] == '(') {
            const char *close = macro_boundary(p + 2, ')', false);
            if (close < end) {
                const char *op = macro_space(close + 1);
                const char *sep = op;
                size_t sep_len = macro_separator(op, end);
                if (sep_len) op = macro_space(op + sep_len);
                const MacroGroup *group = macro_group(row, p + 2, close);
                if (group && op < end && strchr("*+?", *op)) {
                    for (const MacroRow *r = group->items; r; r = r->next) {
                        if (r != group->items && sep_len) mb_grow_copy(out, len, cap, sep, sep_len);
                        /* In a pure token stream, preserve the original
                         * spacing instead of splitting joint punctuation. */
                        const char *begin = p + 2, *finish = close;
                        const char *token = macro_space(begin);
                        if (*token == '$' && macro_space(macro_ident_end(token + 1)) == close) {
                            const MacroBinding *binding = macro_lookup(r, token + 1,
                                (size_t)(macro_ident_end(token + 1) - (token + 1)));
                            if (binding && binding->token_tree) {
                                begin = token;
                                finish = macro_ident_end(token + 1);
                            }
                        }
                        macro_render(out, len, cap, begin, finish, r);
                    }
                    p = op + 1;
                    continue;
                }
            }
        }
        const char *name = p + 1;
        p = macro_ident_end(name);
        size_t n = (size_t)(p - name);
        const MacroBinding *binding = macro_lookup(row, name, n);
        if (mg_text_eq(name, n, "crate")) {
            const char *root = row->crate_name ? row->crate_name : "crate";
            mb_grow_copy(out, len, cap, root, strlen(root));
        }
        else if (binding) mb_grow_copy(out, len, cap, binding->value, binding->value_len);
        else mb_grow_copy(out, len, cap, name - 1, n + 1);
    }
}

/* Select before parsing items so inactive branches may contain declarations
 * for other targets. The ordinary cfg evaluator handles each predicate. */
static const char *macro_cfg_select(const char *open, bool items, char **out,
                                    size_t *len, size_t *cap) {
    char close = macro_close(*open);
    const char *p = macro_space(open + 1);
    bool selected = false;
    while (*p && *p != close) {
        RsLexer lex;
        rs_lex_init(&lex, p);
        RsCfgEval eval = {.lex = &lex};
        bool fallback = mg_text_eq(lex.cur.text, lex.cur.text_len, "_");
        if (fallback) madv(&lex);
        bool matches = fallback || cfg_eval_expr(&eval);
        if (lex.cur.kind != RS_TOK_FATARROW)
            cfg_fail_at(&eval, cfg_peek(&eval), "unexpected token before =>");
        p = macro_space(p + lex.pos);
        bool block = *p == '{';
        const char *end = block ? macro_boundary(p + 1, '}', false)
                                : macro_boundary(p, close, true);
        if (!*end || (block && *end != '}'))
            cf_micro_diag_error_at(1, 1, "unterminated cfg_select branch");
        if (matches && !selected) {
            if (block && items) mb_grow_copy(out, len, cap, p + 1, (size_t)(end - p - 1));
            else mb_grow_copy(out, len, cap, p, (size_t)(end - p) + block);
            selected = true;
        }
        p = macro_space(end + block);
        if (*p == ',') p = macro_space(p + 1);
        else if (!block && *p != close)
            cf_micro_diag_error_at(1, 1, "expected comma after cfg_select expression");
    }
    if (!*p) cf_micro_diag_error_at(1, 1, "unterminated cfg_select invocation");
    return p + 1;
}


/* Recognize the declaration prefix without consuming ordinary pub items. */
static const char *macro_decl_name(const char *p) {
    if (!strncmp(p, "pub", 3)) {
        p += 3;
        if (!strncmp(p, "(crate)", 7)) p += 7;
        if (!isspace((unsigned char)*p)) return NULL;
        while (isspace((unsigned char)*p)) p++;
    }
    if (strncmp(p, "macro", 5) || !isspace((unsigned char)p[5])) return NULL;
    p += 5;
    while (isspace((unsigned char)*p)) p++;
    return isalpha((unsigned char)*p) || *p == '_' ? p : NULL;
}

static const char *expand_macro_rules(const char *src, RsArena *arena, RsMacroScope *scope) {
    if (!strstr(src, "macro") && !strstr(src, "cfg_select!") && !strstr(src, "cfg") && ((!scope->count && !strstr(src, "::")) || !strchr(src, '!'))) return src;
    /* Inherited rules are immutable. Allocate a private table on first write. */
    RsMacroRule *rules = scope->rules;
    size_t rule_count = scope->count;
    size_t rule_capacity = rule_count;

    char *out = NULL;
    size_t olen = 0, ocap = 0;
    const char *cur_src = src;
    /* Recursive list macros can require a pass per element. Bound both
     * nesting and total expansion work instead of returning partial text. */
    size_t expanded_bytes = 0;
    for (unsigned pass = 0; ; pass++) {
        if (pass > 128 || expanded_bytes > 64u * 1024u * 1024u) {
            free(out);
            cf_micro_diag_error_at(1, 1, "Rust macro expansion limit exceeded");
        }
        olen = 0;
        if (out) out[0] = '\0';
        bool did_expand = false;
        const char *p = cur_src;
        size_t brace_depth = 0, module_depth = 0;
        bool module_name = false, module_body = false;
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
        const char *raw_end = rs_raw_string_end(p, NULL, NULL);
        if (raw_end) {
            mb_grow_copy(&out, &olen, &ocap, p, (size_t)(raw_end - p));
            p = raw_end;
            continue;
        }
        /* Quotes and delimiters inside character literals are data.
         * Leave lifetime prefixes alone. */
        if (*p == '\'' && p[1]) {
            size_t width = p[1] == '\\' && p[2] ? 4 : 3;
            if (p[width - 1] == '\'') {
                mb_grow_copy(&out, &olen, &ocap, p, width);
                p += width;
                continue;
            }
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
        /* Outer attributes belong to the definition being consumed. Do not
         * leave them on the next item or register a disabled macro. */
        const char *start = p;
        int enabled = 1;
        bool exported = false, builtin = false;
        if (p[0] == '#' && p[1] == '[') {
            RsLexer attrs;
            rs_lex_init(&attrs, p);
            enabled = mskip_attributes(&attrs, NULL, NULL, &builtin, &exported, NULL);
            /* Upstream declares compiler-provided macros with placeholder
             * bodies. They must not replace the frontend implementations. */
            p += mcur(&attrs)->span.pos;
            /* A disabled item macro must disappear before its output can
             * introduce any declarations, including multiple items. */
            if (!enabled && !builtin && brace_depth == module_depth &&
                mcur(&attrs)->kind == RS_TOK_ID) {
                madv(&attrs);
                while (mmatch(&attrs, RS_TOK_COLONCOLON) &&
                       mcur(&attrs)->kind == RS_TOK_ID) madv(&attrs);
                if (mmatch(&attrs, RS_TOK_BANG)) {
                    const char *open = start + mcur(&attrs)->span.pos;
                    if (macro_close(*open)) {
                        const char *end = macro_boundary(open + 1, macro_close(*open), false);
                        if (*end) {
                            p = end + 1;
                            if (*open != '{' && *macro_space(p) == ';') p = macro_space(p) + 1;
                            for (const char *q = start; q < p; q++)
                                if (*q == '\n') mb_grow_copy(&out, &olen, &ocap, q, 1);
                            mb_grow_copy(&out, &olen, &ocap, " ", 1);
                            continue;
                        }
                    }
                }
            }
        }
        const char *decl = macro_decl_name(p);
        if (decl || !strncmp(p, "macro_rules!", 12)) {
            unsigned visibility = RS_MG_VIS_PRIVATE;
            if (decl) {
                RsLexer prefix;
                rs_lex_init(&prefix, p);
                visibility = mparse_visibility(&prefix, scope->module);
            }
            p = decl ? decl : p + 12;
            while (isspace((unsigned char)*p)) p++;
            if (macro_raw_id(p)) p += 2;
            const char *ns = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t nl = (size_t)(p - ns);
            while (isspace((unsigned char)*p)) p++;
            bool single = decl && *p == '(';
            if (!single && *p != '{') {
                mb_grow_copy(&out, &olen, &ocap, start, (size_t)(p - start));
                continue;
            }
            if (!single) p++;
            /* Parse one or more arms: ( $p1:expr, ... ) => { body } ; */
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ';') p++;
                p = macro_space(p);
                if (!*p) break;
                if (*p == '}') { p++; break; }
                char pattern_close = macro_close(*p);
                if (!pattern_close) { p++; continue; }
                p++;
                RsMacroRule r;
                memset(&r, 0, sizeof(r));
                r.exported = exported;
                r.builtin = builtin;
                if (decl) {
                    r.owner = scope->module;
                    r.def_crate = mg_module_crate(scope->module);
                    r.reexport = true;
                    r.visibility = visibility;
                    r.exported = visibility == RS_MG_VIS_PUB;
                }
                r.name = ns;
                r.name_len = nl;
                r.pattern = p;
                r.pattern_end = macro_boundary(p, pattern_close, false);
                p = r.pattern_end;
                if (*p != pattern_close) break;
                p++;
                while (isspace((unsigned char)*p)) p++;
                if (!single && p[0] == '=' && p[1] == '>') p += 2;
                while (isspace((unsigned char)*p)) p++;
                char close = macro_close(*p);
                if (!close) continue;
                r.body = ++p;
                p = macro_boundary(p, close, false);
                r.body_len = (size_t)(p - r.body);
                if (*p == close) p++;
                if (!enabled) {
                    if (single) break;
                    continue;
                }
                if (rule_count == rule_capacity) {
                    rule_capacity = rule_capacity ? rule_capacity * 2 : 16;
                    RsMacroRule *grown = rs_alloc(arena, rule_capacity * sizeof(*rules));
                    if (rule_count) memcpy(grown, rules, rule_count * sizeof(*rules));
                    rules = grown;
                }
                if (exported && !decl) {
                    r.def_crate = mg_module_crate(scope->module);
                    r.owner = mg_crate_root_module(r.def_crate);
                    r.visibility = RS_MG_VIS_PUB;
                    r.reexport = true;
                    if (r.owner != scope->module) {
                        /* Inherited scopes can share the previous array. */
                        RsMacroScope *root = &s_mg.modules[r.owner]->macros;
                        RsMacroRule *copy = rs_alloc(arena, (root->count + 1) * sizeof(*copy));
                        if (root->count) memcpy(copy, root->rules, root->count * sizeof(*copy));
                        copy[root->count++] = r;
                        root->rules = copy;
                    }
                }
                rules[rule_count++] = r;
                if (single) break;
            }
            /* Preserve source lines for diagnostics after a definition. */
            for (const char *q = start; q < p; q++)
                if (*q == '\n') mb_grow_copy(&out, &olen, &ocap, q, 1);
            if (start < p) mb_grow_copy(&out, &olen, &ocap, " ", 1);
            continue;
        }
        if (start != p) {
            mb_grow_copy(&out, &olen, &ocap, start, (size_t)(p - start));
            continue;
        }
        /* A direct constant initializer belongs to the surrounding item,
         * which still needs its own semicolon after expansion. */
        const char *previous = p;
        if (!isspace((unsigned char)*p))
            while (previous > cur_src && isspace((unsigned char)previous[-1])) previous--;
        bool initializer = previous > cur_src && previous[-1] == '=';
        const char *select = p;
        if (!strncmp(p, "crate::", 7)) select += 7;
        else if (!strncmp(p, "core::", 6)) select += 6;
        if (!strncmp(select, "cfg_select!", 11)) {
            const char *open = macro_space(select + 11);
            if (macro_close(*open)) {
                bool item = brace_depth == module_depth && !initializer;
                p = macro_cfg_select(open, item, &out, &olen, &ocap);
                if (item && *open != '{' && *macro_space(p) == ';')
                    p = macro_space(p) + 1;
                did_expand = true;
                continue;
            }
        }
        /* Check if current identifier matches a macro call `name!(...)` */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *original = p;
            if (macro_raw_id(p)) p += 2;
            const char *is = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t il = (size_t)(p - is);
            if (brace_depth == module_depth) {
                module_body = module_name;
                module_name = il == 3 && !memcmp(is, "mod", 3);
            }
            /* Resolve a qualified invocation as a unit, so a local rule
             * with the same final identifier cannot consume its tail. */
            RsMacroRule *candidates = rules;
            size_t candidate_count = rule_count;
            int owner = -1;
            if (p[0] == ':' && p[1] == ':') {
                MgPath path = {0};
                const char *seg = is, *q = p;
                while (q[0] == ':' && q[1] == ':' && path.count < RS_MG_MAX_PATH) {
                    path.segs[path.count] = seg;
                    path.lens[path.count++] = (size_t)(q - seg);
                    seg = q + 2;
                    q = macro_ident_end(seg);
                    if (q == seg) break;
                }
                if (q != seg && *q == '!') {
                    char err[192];
                    RsMgResolved target;
                    p = q;
                    is = seg;
                    il = (size_t)(q - seg);
                    candidate_count = 0;
                    if (mg_lookup_path(scope->module, path.segs, path.lens, path.count,
                                       &target, err, sizeof(err)) == 1 &&
                        target.kind == RS_MG_ITEM_MODULE) {
                        owner = target.target_module;
                        RsMacroScope *source = &s_mg.modules[owner]->macros;
                        candidates = source->rules;
                        candidate_count = source->count;
                    }
                }
            }
            const char *open = p;
            if (*open == '!') {
                open++;
                while (isspace((unsigned char)*open)) open++;
            }
            if (*p == '!' && macro_close(*open)) {
                bool name_known = false;
                for (size_t ri = 0; ri < candidate_count; ri++) {
                    if (candidates[ri].builtin) continue;
                    if (owner >= 0 && (!candidates[ri].reexport || candidates[ri].owner != owner ||
                            !mg_visible(candidates[ri].visibility, owner, scope->module))) continue;
                    if (candidates[ri].name_len == il && memcmp(candidates[ri].name, is, il) == 0) {
                        name_known = true;
                        break;
                    }
                }
                if (name_known) {
                    char close = macro_close(*open);
                    p = open + 1;
                    const char *end = macro_boundary(p, close, false);
                    MacroRow bindings;
                    const RsMacroRule *r = NULL;
                    for (size_t ri = 0; ri < candidate_count && *end == close; ri++) {
                        if (candidates[ri].builtin) continue;
                        if (owner >= 0 && (!candidates[ri].reexport || candidates[ri].owner != owner ||
                            !mg_visible(candidates[ri].visibility, owner, scope->module))) continue;
                        const char *arg = p;
                        bindings = (MacroRow){0};
                        if (candidates[ri].reexport && candidates[ri].def_crate != mg_module_crate(scope->module))
                            bindings.crate_name = s_mg.crates[candidates[ri].def_crate].name;
                        if (candidates[ri].name_len == il && !memcmp(candidates[ri].name, is, il) &&
                            macro_match(arena, candidates[ri].pattern, candidates[ri].pattern_end,
                                        &arg, end, &bindings, false)) {
                            r = &candidates[ri];
                            break;
                        }
                    }
                    p = *end == close ? end + 1 : end;
                    if (!r) {
                        mb_grow_copy(&out, &olen, &ocap, original, (size_t)(p - original));
                        continue;
                    }
                    macro_render(&out, &olen, &ocap, r->body,
                                 r->body + r->body_len, &bindings);
                    /* At module scope the semicolon terminates the macro call,
                     * not the generated item. Keep statement terminators. */
                    if (brace_depth == module_depth && !initializer && close != '}') {
                        const char *end = p;
                        while (isspace((unsigned char)*end)) end++;
                        if (*end == ';') p = end + 1;
                    }
                    did_expand = true;
                    continue;
                }
            }
            mb_grow_copy(&out, &olen, &ocap, original, (size_t)(p - original));
            continue;
        }
        if (*p == '{') {
            if (module_body && brace_depth == module_depth) {
                /* The child owns its declarations, including macro items.
                 * Expand them only when its module scope has been created. */
                const char *end = macro_boundary(p + 1, '}', false);
                if (*end == '}') {
                    mb_grow_copy(&out, &olen, &ocap, p, (size_t)(end + 1 - p));
                    p = end + 1;
                    module_name = module_body = false;
                    continue;
                }
                module_depth++;
            }
            brace_depth++;
        } else if (*p == '}' && brace_depth) {
            if (brace_depth == module_depth) module_depth--;
            brace_depth--;
        }
        if (!isspace((unsigned char)*p)) module_name = module_body = false;
        mb_grow_copy(&out, &olen, &ocap, p, 1);
        p++;
    }
    if (!out) break;
    expanded_bytes += olen;
    char *next_src = (char *)rs_alloc(arena, olen + 1);
    memcpy(next_src, out, olen + 1);
    cur_src = next_src;
    if (!did_expand) break;
    }
    free(out);
    scope->rules = rules;
    scope->count = rule_count;
    return cur_src;
}

static void reset_parse_state(void) {
    s_closure_count = 0;
    s_block_imports = NULL;
    s_block_fns = NULL;
    s_closure_seq = 0;
    s_parse_local_count = 0;
    s_impl_assoc_count = 0;
    s_impl_self_name = NULL;
    s_impl_self_len = 0;
    s_generic_impl_count = 0;
    s_active_subst = false;
}

static void parse_module_tree(RsModule *mod, int module_id) {
    if (module_id < 0 || module_id >= s_mg.module_count) return;
    if (probe_module >= 0 && module_id != probe_module) return;
    RsMgModule *module = s_mg.modules[module_id];
    if (module->parsed) return;
    module->parsed = 1;
    int saved_module = s_parse_module_id;
    const char *prev_diag_path = s_mg_diag_path;
    const char *prev_diag_source = s_mg_diag_source;
    s_parse_module_id = module_id;
    /* A later sibling can supply a macro used inside an already scanned body. */
    if (module->late_macros)
        module->source = expand_macro_rules(module->source, &mod->arena, &module->macros);
    if (module->path && module->source) {
        s_mg_diag_path = module->path;
        s_mg_diag_source = module->source;
        cf_micro_diag_set_source("rust", module->path, module->source);
    }
    RsParser p;
    memset(&p, 0, sizeof(p));
    p.mod = mod;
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
        int parent = s_mg.modules[cur]->parent;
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
        RsMgModule *m = s_mg.modules[chain[i]];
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

/* Diagnostic only. Scan and resolve the complete graph, then parse a
 * single module without treating unparsed code as a checked program. */
static int find_probe_module(const char *path) {
    const char *next = strstr(path, "::");
    size_t n = next ? (size_t)(next - path) : strlen(path);
    int crate = mg_text_eq(path, n, "crate") ? s_mg.root_crate : mg_find_crate(path, n);
    if (crate < 0) return -1;
    int id = mg_crate_root_module(crate);
    while (id >= 0 && next) {
        path = next + 2;
        next = strstr(path, "::");
        n = next ? (size_t)(next - path) : strlen(path);
        if (!n) return -1;
        id = mg_find_child_module(id, path, n);
    }
    return id;
}

static void parse_program_common(const char *source, const char *path,
                                 RsModule *mod) {
    reset_parse_state();
    if (s_crate_graph_file && s_crate_graph_file[0])
        mg_build_graph(mod, s_crate_graph_file, path);
    else
        mg_build_single(mod, source, path);
    mg_resolve_imports(mod);
    const char *root_source = s_mg.modules[s_mg.root_module]->source;
    int core = mg_find_crate("core", 4);
    if (!s_mg.crates[s_mg.root_crate].no_core &&
        (core < 0 || !s_mg.crates[core].no_core))
        register_prelude_enums(mod, root_source ? root_source : "");
    probe_module = -1;
    const char *probe = cf_safe_getenv("CFABRIC_RUST_PROBE");
    if (probe && *probe) {
        probe_module = find_probe_module(probe);
        if (probe_module < 0)
            cf_micro_diag_error_at(1, 1, "unknown Rust probe module '%s'", probe);
        parse_module_tree(mod, probe_module);
        cf_micro_diag_error_at(1, 1, "parsed '%s' only; full check and code generation disabled", probe);
    }
    for (int i = 0; i < s_mg.crate_count; i++)
        parse_module_tree(mod, s_mg.crates[s_mg.order[i]].root_module);
    for (size_t i = 0; i < mod->struct_count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        if (sd->forward_decl)
            cf_micro_diag_error_at(sd->span.line, sd->span.col,
                                   "missing definition of struct '%.*s'", (int)sd->name_len, sd->name);
    }
    for (size_t i = 0; i < mod->enum_count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        if (ed->forward_decl)
            cf_micro_diag_error_at(ed->span.line, ed->span.col,
                                   "missing definition of enum '%.*s'", (int)ed->name_len, ed->name);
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
