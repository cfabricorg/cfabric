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
typedef struct {
    const char *name;
    size_t len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
} RsTypeAlias;

static RsTypeAlias s_type_aliases[1024];
static size_t s_type_alias_count = 0;
static const char *s_impl_self_name = NULL;
static const RsTypeParam *s_active_tps = NULL;
static size_t s_active_tp_count = 0;
static const RsTypeParam *s_active_fn_tps = NULL;
static size_t s_active_fn_tp_count = 0;
static int s_no_pipe_binary = 0;

typedef struct {
    int struct_id;
    const char *trait_name;
    size_t trait_len;
    RsTypeParam tps[4];
    size_t tp_count;
    RsParser body_start;
    int module_id;
    bool active;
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

static bool s_next_fn_async = false;

static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,
                                  RsTypeKind *out_elem_type, int *out_elem_sid,
                                  size_t *out_arr_len);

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

static int instantiate_generic_struct(RsModule *mod, int tpl_sid,
                                      const RsTypeKind *args, const int *arg_sids,
                                      const size_t *const_args,
                                      size_t arg_count, RsSpan span) {
    const RsStructDef *tpl = &mod->structs[tpl_sid];
    if (arg_count != tpl->type_param_count) {
        if (arg_count < tpl->type_param_count) {
            RsTypeKind full_args[4];
            int full_sids[4];
            size_t full_cargs[4] = {0};
            bool ok_defaults = true;
            for (size_t k = 0; k < tpl->type_param_count; k++) {
                if (k < arg_count) {
                    full_args[k] = args[k];
                    full_sids[k] = arg_sids[k];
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
    inst.derive_default = tpl->derive_default;
    inst.derive_props = tpl->derive_props;
    inst.derive_clone = tpl->derive_clone;
    inst.layout_style_props = tpl->layout_style_props;
    inst.span = tpl->span;
    if (tpl->field_count > 0) {
        inst.fields = (RsStructField *)rs_alloc(&mod->arena, tpl->field_count * sizeof(RsStructField));
        for (size_t i = 0; i < tpl->field_count; i++) {
            inst.fields[i] = tpl->fields[i];
            if (tpl->name_len == 3 && memcmp(tpl->name, "Box", 3) == 0 &&
                arg_count == 1 && i == 0) {
                inst.fields[0].elem_type = args[0];
                inst.fields[0].elem_struct_id = arg_sids[0];
                if (args[0] == RS_TY_DYN) {
                    inst.fields[0].type = RS_TY_DYN;
                    inst.fields[0].struct_id = arg_sids[0];
                }
                continue;
            }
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
                        } else if (inst.fields[i].type == RS_TY_PTR) {
                            bool is_mut_pt = (inst.fields[i].struct_id >= 0 &&
                                              (size_t)inst.fields[i].struct_id < mod->ptr_count)
                                             ? mod->ptrs[inst.fields[i].struct_id].is_mut : false;
                            inst.fields[i].struct_id = rs_intern_ptr(mod, args[k], arg_sids[k], is_mut_pt);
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

int rs_intern_generic_struct1(RsModule *mod, int tpl_sid, RsTypeKind arg,
                              int arg_sid, RsSpan span) {
    if (tpl_sid < 0 || (size_t)tpl_sid >= mod->struct_count ||
        mod->structs[tpl_sid].type_param_count != 1)
        return -1;
    for (size_t i = 0; i < 4; i++) {
        s_last_arg_arr_lens[i] = 0;
        s_last_arg_elem_types[i] = RS_TY_INFER;
        s_last_arg_elem_sids[i] = -1;
    }
    size_t const_args[4] = {0};
    return instantiate_generic_struct(mod, tpl_sid, &arg, &arg_sid, const_args, 1, span);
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
    inst.variant_count = tpl->variant_count;
    inst.has_any_payload = tpl->has_any_payload;
    inst.derive_default = tpl->derive_default;
    inst.derive_clone = tpl->derive_clone;
    inst.default_variant = tpl->default_variant;
    inst.span = tpl->span;
    if (tpl->variant_count > 0) {
        inst.variants = (RsEnumVariant *)rs_alloc(&mod->arena, tpl->variant_count * sizeof(RsEnumVariant));
        for (size_t i = 0; i < tpl->variant_count; i++) {
            inst.variants[i] = tpl->variants[i];
            if (tpl->variants[i].payload_type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].len == tpl->variants[i].payload_type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->variants[i].payload_type_param,
                               tpl->variants[i].payload_type_param_len) == 0) {
                        inst.variants[i].payload_type = args[k];
                        inst.variants[i].payload_struct_id = arg_sids[k];
                        if (args[k] == RS_TY_ARRAY) {
                            inst.variants[i].payload_elem_type = s_last_arg_elem_types[k];
                            inst.variants[i].payload_elem_struct_id = s_last_arg_elem_sids[k];
                            inst.variants[i].payload_array_len = s_last_arg_arr_lens[k];
                        }
                        inst.variants[i].payload_type_param = NULL;
                        inst.variants[i].payload_type_param_len = 0;
                        break;
                    }
                }
            }
            if (tpl->variants[i].payload_type == RS_TY_STRUCT &&
                tpl->variants[i].payload_struct_id >= 0 &&
                (size_t)tpl->variants[i].payload_struct_id < mod->struct_count &&
                mod->structs[tpl->variants[i].payload_struct_id].type_param_count > 0) {
                int inst_sid = instantiate_generic_struct(
                    mod, tpl->variants[i].payload_struct_id, args, arg_sids,
                    NULL, arg_count, span);
                inst.variants[i].payload_struct_id = inst_sid;
            }
        }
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

    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&
        memcmp(cur(p)->text, "dyn", 3) == 0) {
        advance(p);
        RsTok tname = expect(p, RS_TOK_ID);
        while (match(p, RS_TOK_COLONCOLON)) (void)expect(p, RS_TOK_ID);
        if (match(p, RS_TOK_LPAREN)) {
            int pdepth = 1;
            while (pdepth > 0 && cur(p)->kind != RS_TOK_EOF) {
                if (cur(p)->kind == RS_TOK_LPAREN) pdepth++;
                else if (cur(p)->kind == RS_TOK_RPAREN) pdepth--;
                advance(p);
            }
            if (match(p, RS_TOK_ARROW)) (void)parse_type_full(p, NULL, NULL, NULL, NULL);
        } else if (cur(p)->kind == RS_TOK_LT) {
            int adepth = 1;
            advance(p);
            while (adepth > 0 && cur(p)->kind != RS_TOK_EOF) {
                if (cur(p)->kind == RS_TOK_LT) adepth++;
                else if (cur(p)->kind == RS_TOK_GT) adepth--;
                else if (cur(p)->kind == RS_TOK_SHR) adepth -= 2;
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
            const char *mname = mg_mangle_decl(p->mod, s_parse_module_id,
                                               tname.text, tname.text_len, &mlen);
            *out_struct_id = rs_intern_dyn(p->mod, mname, mlen, false);
        }
        return RS_TY_DYN;
    }
    if (cur(p)->kind == RS_TOK_IMPL) {
        advance(p);
        bool is_iter = false;
        if (cur(p)->kind == RS_TOK_ID) {
            /* Recognize Iterator or a qualified path ending in Iterator. */
            while (cur(p)->kind == RS_TOK_ID) {
                is_iter = (cur(p)->text_len == 8 &&
                           memcmp(cur(p)->text, "Iterator", 8) == 0);
                advance(p);
                if (!match(p, RS_TOK_COLONCOLON)) break;
            }
        }
        RsTypeKind item_ty = RS_TY_I64;
        int item_sid = -1;
        if (is_iter && match(p, RS_TOK_LT)) {
            while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_SHR &&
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
                RsTypeKind tt[8];
                int ts[8];
                size_t cnt = td->count < 8 ? td->count : 8;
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
        return RS_TY_I64;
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
        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 3 &&
            memcmp(cur(p)->text, "dyn", 3) == 0) {
            advance(p);
            RsTok tname = expect(p, RS_TOK_ID);
            while (match(p, RS_TOK_PLUS)) {
                if (match(p, RS_TOK_LABEL)) continue;
                (void)expect(p, RS_TOK_ID);
            }
            if (out_struct_id) {
                size_t mlen = 0;
                const char *mname = mg_mangle_decl(p->mod, s_parse_module_id,
                                                   tname.text, tname.text_len, &mlen);
                *out_struct_id = rs_intern_dyn(p->mod, mname, mlen, is_mut_slice);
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
            if (res.kind == RS_MG_ITEM_ALIAS ||
                res.kind == RS_MG_ITEM_STRUCT ||
                res.kind == RS_MG_ITEM_ENUM) {
                resolved_name = res.mangled;
                resolved_len = res.mlen;
                resolved_kind = res.kind;
            } else if (res.kind == RS_MG_ITEM_BUILTIN) {
                int sid = rs_find_struct(p->mod, res.mangled, res.mlen);
                if (sid >= 0) {
                    if (p->mod->structs[sid].type_param_count > 0) {
                        RsTypeKind args[4];
                        int arg_sids[4];
                        size_t const_args[4] = {0};
                        int ac = parse_type_arg_list(p, args, arg_sids, const_args);
                        sid = instantiate_generic_struct(p->mod, sid, args,
                                                         arg_sids, const_args,
                                                         ac, id.span);
                    } else if (cur(p)->kind == RS_TOK_LT) {
                        RsTypeKind _t[4];
                        int _s[4];
                        size_t _c[4];
                        (void)parse_type_arg_list(p, _t, _s, _c);
                    }
                    if (out_struct_id) *out_struct_id = sid;
                    return RS_TY_STRUCT;
                }
                int eid = rs_find_enum(p->mod, res.mangled, res.mlen);
                if (eid >= 0) {
                    if (p->mod->enums[eid].type_param_count > 0) {
                        RsTypeKind args[4];
                        int arg_sids[4];
                        int ac = parse_type_arg_list(p, args, arg_sids, NULL);
                        eid = instantiate_generic_enum(p->mod, eid, args,
                                                       arg_sids, ac, id.span);
                    }
                    if (out_struct_id) *out_struct_id = eid;
                    return RS_TY_ENUM;
                }
                if (cur(p)->kind == RS_TOK_LT) {
                    RsTypeKind _t[4];
                    int _s[4];
                    size_t _c[4];
                    (void)parse_type_arg_list(p, _t, _s, _c);
                }
                if (out_struct_id) *out_struct_id = -1;
                return RS_TY_INFER;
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
                if (cur(p)->kind == RS_TOK_LT) {
                    RsTypeKind _t[4];
                    int _s[4];
                    size_t _c[4];
                    (void)parse_type_arg_list(p, _t, _s, _c);
                    if (s_type_aliases[ai].type == RS_TY_INFER) {
                        if (out_struct_id) *out_struct_id = -1;
                        return RS_TY_INFER;
                    }
                }
                if (out_struct_id) *out_struct_id = s_type_aliases[ai].struct_id;
                if (out_elem_type) *out_elem_type = s_type_aliases[ai].elem_type;
                if (out_elem_sid) *out_elem_sid = s_type_aliases[ai].elem_struct_id;
                if (out_arr_len) *out_arr_len = s_type_aliases[ai].array_len;
                return s_type_aliases[ai].type;
            }
        }
        cf_micro_diag_error_at(id.span.line, id.span.col,
                               "type alias '%s' is not defined", raw_path);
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
    if (sid >= 0) {
        if (p->mod->structs[sid].type_param_count > 0) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t const_args[4] = {0};
            size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);
            sid = instantiate_generic_struct(p->mod, sid, args, arg_sids, const_args, ac, id.span);
        }
        if (out_struct_id) *out_struct_id = sid;
        return RS_TY_STRUCT;
    }
    int eid = rs_find_enum(p->mod, resolved_name, resolved_len);
    if (eid >= 0) {
        if (p->mod->enums[eid].type_param_count > 0) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t ac = parse_type_arg_list(p, args, arg_sids, NULL);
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
        RsTok len_tok = expect(p, RS_TOK_INT);
        expect(p, RS_TOK_RBRACKET);
        size_t outer = (size_t)len_tok.int_val;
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
    sh.kind = parse_type_full(p, &sh.sid, &sh.elem_type, &sh.elem_sid, &sh.array_len);
    return sh;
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
                                .type = RS_TY_I64,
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
            if (cur(p)->kind != RS_TOK_RBRACE)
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
        return 0;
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
        }
    }
    RsMgResolved full;
    char err[192];
    err[0] = '\0';
    int rc = mg_lookup_path(s_parse_module_id, path->segs, path->lens,
                            path->count, &full, err, sizeof(err));
    if (rc < 0)
        cf_micro_diag_error_at(span.line, span.col, "%s",
                               err[0] ? err : "invalid path");
    if (rc > 0) {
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
        if (full.kind == RS_MG_ITEM_BUILTIN) {
            if (cur(p)->kind == RS_TOK_LPAREN) {
                advance(p);
                RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, span);
                e->u.call.name = full.mangled;
                e->u.call.name_len = full.mlen;
                parse_call_args_list(p, &e->u.call.args);
                return e;
            }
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

static RsExpr *parse_primary(RsParser *p) {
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
                                    .type = RS_TY_I64,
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
        if (match(p, RS_TOK_RPAREN)) {
            RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, tok.span);
            t->type = RS_TY_VOID;
            t->struct_id = -1;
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
                                    memcmp(tok.text, "cmp", 3) == 0)) ||
             (tok.text_len == 6 && memcmp(tok.text, "marker", 6) == 0)) &&
            cur(p)->kind == RS_TOK_COLONCOLON &&
            !parse_local_shadowed(tok.text, tok.text_len)) {
            return try_parse_core_prelude(p, tok);
        }
        if (tok.text_len == 5 && memcmp(tok.text, "alloc", 5) == 0 &&
            cur(p)->kind == RS_TOK_COLONCOLON) {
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
        if (cur(p)->kind == RS_TOK_BANG &&
            ((tok.text_len == 7 && memcmp(tok.text, "println", 7) == 0) ||
             (tok.text_len == 5 && memcmp(tok.text, "print", 5) == 0))) {
            bool no_nl = (tok.text_len == 5);
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PRINTLN, tok.span);
            e->type = RS_TY_VOID;
            RsTok fmt = expect(p, RS_TOK_STR);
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
            RsMatchPat pats[256];
            size_t pc = 0;
            for (;;) {
                if (pc >= 256) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many patterns in matches! (max 256)");
                }
                if (cur(p)->kind == RS_TOK_ID &&
                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {
                    advance(p);
                    pats[pc++] = (RsMatchPat){ .is_wildcard = true };
                } else {
                    s_no_pipe_binary++;
                    RsExpr *lo = parse_expr(p);
                    if (match(p, RS_TOK_DOTDOTEQ)) {
                        RsExpr *hi = parse_expr(p);
                        s_no_pipe_binary--;
                        pats[pc++] = (RsMatchPat){ .is_range = true, .lo = lo, .hi = hi };
                    } else {
                        s_no_pipe_binary--;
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

static RsExpr *parse_unary_base(RsParser *p) {
    RsTok tok = *cur(p);
    if (tok.kind == RS_TOK_AMP) {
        advance(p);
        bool is_mut = match(p, RS_TOK_MUT);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);
        e->struct_id = -1;
        e->u.borrow.is_mut = is_mut;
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

static void prepend_stmt(RsArena *arena, RsBlock *blk, RsStmt *s) {
    RsBlock nb;
    memset(&nb, 0, sizeof(nb));
    rs_block_push(arena, &nb, s);
    for (size_t i = 0; i < blk->count; i++) rs_block_push(arena, &nb, blk->items[i]);
    nb.tail = blk->tail;
    *blk = nb;
}

static RsExpr *parse_pattern_expr(RsParser *p) {
    RsExpr *pat = parse_primary(p);
    if (!pat) return pat;
    if (pat->kind == RS_EXPR_CALL &&
        ((pat->u.call.name_len == 4 && memcmp(pat->u.call.name, "Some", 4) == 0) ||
         (pat->u.call.name_len == 2 && memcmp(pat->u.call.name, "Ok", 2) == 0) ||
         (pat->u.call.name_len == 3 && memcmp(pat->u.call.name, "Err", 3) == 0))) {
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
        pat->kind = RS_EXPR_PATH;
        pat->u.path.type_name = "Option";
        pat->u.path.type_len = 6;
        pat->u.path.member = "None";
        pat->u.path.member_len = 4;
        pat->u.path.is_call = false;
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

static void collect_pattern_bindings(const RsExpr *e, const char **names,
                                     size_t *lens, size_t *count) {
    if (!e || *count >= 32) return;
    if (e->kind == RS_EXPR_VAR) {
        if (!(e->u.var.len == 1 && e->u.var.name[0] == '_')) {
            names[*count] = e->u.var.name;
            lens[*count] = e->u.var.len;
            (*count)++;
        }
        return;
    }
    if (e->kind == RS_EXPR_PATH) {
        if (e->u.path.is_struct_lit) {
            for (size_t i = 0; i < e->u.path.field_count; i++)
                collect_pattern_bindings(e->u.path.fields[i].value, names, lens, count);
        } else if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count; i++)
                collect_pattern_bindings(e->u.path.args.items[i], names, lens, count);
        } else if (e->u.path.is_struct_lit) {
        }
        return;
    }
    if (e->kind == RS_EXPR_STRUCT_LIT) {
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            collect_pattern_bindings(e->u.struct_lit.fields[i].value, names, lens, count);
        return;
    }
    if (e->kind == RS_EXPR_TUPLE_LIT) {
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            collect_pattern_bindings(e->u.tuple_lit.elems.items[i], names, lens, count);
        return;
    }
    if (e->kind == RS_EXPR_ARRAY_LIT) {
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            collect_pattern_bindings(e->u.array_lit.elems.items[i], names, lens, count);
    }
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
    if (nk == RS_TOK_LBRACE || nk == RS_TOK_COLONCOLON || nk == RS_TOK_LPAREN)
        return true;
    if (nk == RS_TOK_EQ &&
        ((tok.text_len == 4 && (memcmp(tok.text, "Some", 4) == 0 ||
                                memcmp(tok.text, "None", 4) == 0)) ||
         (tok.text_len == 2 && memcmp(tok.text, "Ok", 2) == 0) ||
         (tok.text_len == 3 && memcmp(tok.text, "Err", 3) == 0)))
        return true;
    return false;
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

static void parse_block(RsParser *p, RsBlock *blk) {
    size_t saved_locals = s_parse_local_count;
    expect(p, RS_TOK_LBRACE);
    memset(blk, 0, sizeof(*blk));

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (cur(p)->kind == RS_TOK_HASH) {
            int stmt_enabled = 1;
            (void)parse_attrs(p, &stmt_enabled);
            if (!stmt_enabled) {
                skip_disabled_statement(p);
                continue;
            }
        }
        RsTok tok = *cur(p);
        if (tok.kind == RS_TOK_TRAIT || tok.kind == RS_TOK_IMPL) {
            /* Local trait/impl items (often compile-time assertions inside
             * generic functions) do not affect the emitted IR subset. */
            advance(p);
            skip_parser_item_tail(p);
            continue;
        }
        if (tok.kind == RS_TOK_USE) {
            advance(p);
            const char *hint = NULL;
            size_t hint_len = 0;
            while (cur(p)->kind == RS_TOK_ID) {
                hint = cur(p)->text;
                hint_len = cur(p)->text_len;
                advance(p);
                if (!match(p, RS_TOK_COLONCOLON)) break;
            }
            if (cur(p)->kind == RS_TOK_LBRACE) {
                advance(p);
                while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
                    if (cur(p)->kind == RS_TOK_LBRACE) {
                        int nested = 1;
                        advance(p);
                        while (nested > 0 && cur(p)->kind != RS_TOK_EOF) {
                            if (cur(p)->kind == RS_TOK_LBRACE) nested++;
                            else if (cur(p)->kind == RS_TOK_RBRACE) nested--;
                            advance(p);
                        }
                    } else if (cur(p)->kind == RS_TOK_STAR) {
                        advance(p);
                    } else if (cur(p)->kind == RS_TOK_ID) {
                        RsTok vn = *cur(p);
                        advance(p);
                        RsTok alias = vn;
                        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 2 &&
                            memcmp(cur(p)->text, "as", 2) == 0) {
                            advance(p);
                            alias = expect(p, RS_TOK_ID);
                        }
                        if (p->mod->local_import_count == p->mod->local_import_cap) {
                            size_t ncap = p->mod->local_import_cap
                                              ? p->mod->local_import_cap * 2 : 8;
                            p->mod->local_imports = (RsLocalImport *)realloc(
                                p->mod->local_imports, ncap * sizeof(RsLocalImport));
                            p->mod->local_import_cap = ncap;
                        }
                        p->mod->local_imports[p->mod->local_import_count++] = (RsLocalImport){
                            alias.text, alias.text_len, vn.text, vn.text_len,
                            hint, hint_len
                        };
                    } else {
                        advance(p);
                    }
                    (void)match(p, RS_TOK_COMMA);
                }
                expect(p, RS_TOK_RBRACE);
                (void)match(p, RS_TOK_SEMI);
            } else {
                int depth = 0;
                while (cur(p)->kind != RS_TOK_EOF) {
                    if (cur(p)->kind == RS_TOK_LBRACE) depth++;
                    else if (cur(p)->kind == RS_TOK_RBRACE) depth--;
                    else if (depth == 0 && cur(p)->kind == RS_TOK_SEMI) {
                        advance(p);
                        break;
                    }
                    advance(p);
                }
            }
            continue;
        }
        if (tok.kind == RS_TOK_CONST) {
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
            continue;
        }
        if (tok.kind == RS_TOK_LET) {
            advance(p);
            if (match(p, RS_TOK_LPAREN)) {
                const char *bnames[8];
                size_t blens[8];
                bool bmut[8];
                size_t bcount = 0;
                while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
                    if (bcount >= 8) {
                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                               "too many tuple bindings (max 8)");
                    }
                    bmut[bcount] = match(p, RS_TOK_MUT);
                    RsTok btok = expect(p, RS_TOK_ID);
                    bnames[bcount] = btok.text;
                    blens[bcount] = btok.text_len;
                    bcount++;
                    if (!match(p, RS_TOK_COMMA)) break;
                }
                expect(p, RS_TOK_RPAREN);
                expect(p, RS_TOK_EQ);
                RsExpr *init = parse_expr(p);
                expect(p, RS_TOK_SEMI);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_tup_%zu", ++s_closure_seq);
                RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ts->u.let_s.name = tbuf;
                ts->u.let_s.name_len = (size_t)tlen;
                ts->u.let_s.type = RS_TY_INFER;
                ts->u.let_s.struct_id = -1;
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
                    idx->struct_id = -1;
                    RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                    bs->u.let_s.is_mut = bmut[bi];
                    bs->u.let_s.name = bnames[bi];
                    bs->u.let_s.name_len = blens[bi];
                    bs->u.let_s.type = RS_TY_INFER;
                    bs->u.let_s.struct_id = -1;
                    bs->u.let_s.init = idx;
                    rs_block_push(&p->mod->arena, blk, bs);
                    if (s_parse_local_count < 128) {
                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                            bnames[bi], blens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1
                        };
                    }
                }
                continue;
            }
            if (at_pattern_let(p)) {
                RsParser saved = *p;
                RsExpr *pat_expr = parse_pattern_expr(p);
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
                    ts->u.let_s.type = RS_TY_INFER;
                    ts->u.let_s.struct_id = -1;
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
                    size_t bcount = 0;
                    collect_pattern_bindings(pat_expr, names, lens, &bcount);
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
                        bs->u.let_s.name = names[bi];
                        bs->u.let_s.name_len = lens[bi];
                        bs->u.let_s.type = RS_TY_INFER;
                        bs->u.let_s.struct_id = -1;
                        bs->u.let_s.init = extract;
                        rs_block_push(&p->mod->arena, blk, bs);
                        if (s_parse_local_count < 128) {
                            s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                                names[bi], lens[bi], RS_TY_INFER, -1, RS_TY_INFER, -1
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
                RsExpr *pat_expr = parse_pattern_expr(p);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                RsBlock then_blk;
                parse_block(p, &then_blk);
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
            RsTok var = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_IN);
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
                parse_block(p, &s->u.for_s.body);
                RsExpr *iref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                iref->u.var.name = ibuf;
                iref->u.var.len = (size_t)ilen;
                iref->struct_id = -1;
                RsExpr *idx_e = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, tok.span);
                idx_e->u.index.base = start_e;
                idx_e->u.index.index = iref;
                idx_e->struct_id = -1;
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
            parse_block(p, &s->u.for_s.body);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if ((tok.kind == RS_TOK_ID && tok.text_len == 6 &&
             memcmp(tok.text, "unsafe", 6) == 0) ||
            tok.kind == RS_TOK_LBRACE) {
            if (tok.kind == RS_TOK_ID) advance(p);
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
                RsExpr *pat_expr = parse_pattern_expr(p);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                RsBlock then_blk;
                parse_block(p, &then_blk);
                RsBlock else_blk;
                memset(&else_blk, 0, sizeof(else_blk));
                bool has_else = false;
                if (match(p, RS_TOK_ELSE)) {
                    has_else = true;
                    parse_block(p, &else_blk);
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
        int skip_attr = (out_enabled && !*out_enabled) ||
            cur(p)->kind == RS_TOK_COLONCOLON ||
            (id.text_len == 3 && memcmp(id.text, "doc", 3) == 0) ||
            (id.text_len == 6 && memcmp(id.text, "inline", 6) == 0) ||
            (id.text_len == 5 && memcmp(id.text, "allow", 5) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||
            (id.text_len == 6 && memcmp(id.text, "forbid", 6) == 0) ||
            (id.text_len == 8 && memcmp(id.text, "must_use", 8) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "cold", 4) == 0) ||
            (id.text_len == 12 && memcmp(id.text, "track_caller", 12) == 0) ||
            (id.text_len == 8 && memcmp(id.text, "cfg_attr", 8) == 0) ||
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
            (id.text_len == 14 && memcmp(id.text, "global_allocator", 16) == 0) ||
            (id.text_len == 14 && memcmp(id.text, "target_feature", 14) == 0) ||
            (id.text_len == 15 && memcmp(id.text, "windows_subsystem", 17) == 0) ||
            (id.text_len == 4 && memcmp(id.text, "repr", 4) == 0);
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
                        (cur(p)->kind == RS_TOK_COMMA ||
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
                        (cur(p)->kind == RS_TOK_COMMA ||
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
            if (match(p, RS_TOK_EQ)) {
                int dsid = -1;
                out[count].default_type = parse_type(p, &dsid);
                out[count].default_sid = dsid;
                out[count].has_default = true;
            }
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

static bool attrs_have_kind(const RsAttr *attrs, RsAttrKind kind) {
    for (; attrs; attrs = attrs->next)
        if (attrs->kind == kind) return true;
    return false;
}

static int store_or_replace_struct(RsModule *mod, RsStructDef sd) {
    int existing = rs_find_struct(mod, sd.name, sd.name_len);
    if (existing >= 0 && mod->structs[existing].placeholder) {
        mod->structs[existing] = sd;
        mod->structs[existing].placeholder = false;
        return existing;
    }
    int idx = (int)mod->struct_count;
    push_struct(mod, sd);
    return idx;
}

static int store_or_replace_enum(RsModule *mod, RsEnumDef ed) {
    int existing = rs_find_enum(mod, ed.name, ed.name_len);
    if (existing >= 0 && mod->enums[existing].placeholder) {
        mod->enums[existing] = ed;
        mod->enums[existing].placeholder = false;
        return existing;
    }
    int idx = (int)mod->enum_count;
    push_enum(mod, ed);
    return idx;
}

static void parse_struct(RsParser *p, RsAttr *attrs) {
    RsTok stok = *cur(p);
    if (stok.kind == RS_TOK_STRUCT) {
        advance(p);
    } else if (stok.kind == RS_TOK_ID && stok.text_len == 5 &&
               memcmp(stok.text, "union", 5) == 0) {
        /* Unions are represented as structs with independently stored fields.
         * The IR/subset uses only one active field at a time, so this is
         * sufficient for layout/initialization semantics in this frontend. */
        advance(p);
    } else {
        (void)expect(p, RS_TOK_STRUCT);
    }
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = parse_type_param_list(p, tps);

    RsStructField tmp[64];
    size_t count = 0;
    const RsTypeParam *saved_tps = s_active_tps;
    size_t saved_tp_count = s_active_tp_count;
    s_active_tps = tp_count > 0 ? tps : NULL;
    s_active_tp_count = tp_count;
    if (match(p, RS_TOK_SEMI)) {
        s_active_tps = saved_tps;
        s_active_tp_count = saved_tp_count;
        RsStructDef sd;
        memset(&sd, 0, sizeof(sd));
        sd.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,
                                 &sd.name_len);
        memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));
        sd.type_param_count = tp_count;
        sd.field_count = 0;
        sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);
        sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);
        sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);
        sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);
        sd.span = stok.span;
        (void)store_or_replace_struct(p->mod, sd);
        return;
    }
    if (match(p, RS_TOK_LPAREN)) {
        while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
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
        sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);
        sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);
        sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);
        sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);
        sd.span = stok.span;
        if (count > 0) {
            sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));
            memcpy(sd.fields, tmp, count * sizeof(RsStructField));
        }
        (void)store_or_replace_struct(p->mod, sd);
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
        } else if (cur(p)->kind == RS_TOK_STAR && tp_count > 0) {
            RsLexer save = p->lex;
            advance(p);
            bool is_mut_pt = match(p, RS_TOK_MUT);
            if (!is_mut_pt && !match(p, RS_TOK_CONST)) {
                p->lex = save;
                fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
            } else if (cur(p)->kind == RS_TOK_ID &&
                       is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
                fetp = cur(p)->text;
                fetp_len = cur(p)->text_len;
                advance(p);
                fty = RS_TY_PTR;
                fsid = rs_intern_ptr(p->mod, RS_TY_INFER, -1, is_mut_pt);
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
    sd.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);
    sd.derive_props = attrs_have_kind(attrs, RS_ATTR_DERIVE_PROPS);
    sd.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);
    sd.layout_style_props = attrs_have_kind(attrs, RS_ATTR_WITH_LAYOUT_STYLE_PROPS);
    sd.span = stok.span;
    if (count > 0) {
        sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));
        memcpy(sd.fields, tmp, count * sizeof(RsStructField));
    }
    (void)store_or_replace_struct(p->mod, sd);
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
        if (out_type_param) *out_type_param = cur(p)->text;
        if (out_type_param_len) *out_type_param_len = cur(p)->text_len;
        advance(p);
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
    int default_variant_seen = 0;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        int var_enabled = 1;
        RsAttr *vattrs = parse_attrs(p, &var_enabled);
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
    ed.derive_default = attrs_have_kind(attrs, RS_ATTR_DERIVE_DEFAULT);
    ed.derive_clone = attrs_have_kind(attrs, RS_ATTR_DERIVE_CLONE);
    ed.default_variant = default_variant_seen;
    ed.span = etok.span;
    if (count > 0) {
        ed.variants = (RsEnumVariant *)rs_alloc(&p->mod->arena, count * sizeof(RsEnumVariant));
        memcpy(ed.variants, tmp, count * sizeof(RsEnumVariant));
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

static void parse_trait(RsParser *p) {
    RsTok ttok = expect(p, RS_TOK_TRAIT);
    RsTok name = expect(p, RS_TOK_ID);
    if (match(p, RS_TOK_COLON)) {
        while (cur(p)->kind != RS_TOK_LBRACE && cur(p)->kind != RS_TOK_EOF)
            advance(p);
    }
    expect(p, RS_TOK_LBRACE);

    bool saved_in_trait = s_in_trait_body;
    s_in_trait_body = true;
    RsTraitMethodSig tmp[32];
    size_t count = 0;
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
        RsTok fn_tok = expect(p, RS_TOK_FN);
        RsTok mname = expect(p, RS_TOK_ID);
        RsTypeParam mtps[4];
        size_t mtp_count = parse_type_param_list(p, mtps);
        const RsTypeParam *saved_tps = s_active_tps;
        size_t saved_tp_count = s_active_tp_count;
        if (mtp_count > 0) {
            s_active_tps = mtps;
            s_active_tp_count = mtp_count;
        }
        expect(p, RS_TOK_LPAREN);
        size_t pcount = 0;
        if (cur(p)->kind != RS_TOK_RPAREN) {
            for (;;) {
                (void)match(p, RS_TOK_AMP);
                (void)match(p, RS_TOK_MUT);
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

    RsTraitDef td;
    memset(&td, 0, sizeof(td));
    td.name = mg_mangle_decl(p->mod, s_parse_module_id, name.text, name.text_len,
                             &td.name_len);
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

static bool is_builtin_trait_name(const char *name, size_t len) {
    static const char *const names[] = {
        "Drop", "Clone", "Copy", "Default", "PartialEq", "Eq", "PartialOrd",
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

static void parse_impl(RsParser *p) {
    RsTok itok = expect(p, RS_TOK_IMPL);
    RsTypeParam impl_tps[4];
    size_t impl_tp_count = parse_type_param_list(p, impl_tps);
    (void)impl_tp_count;
    MgPath first_path;
    parse_qualified_name(p, &first_path);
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
    if (match(p, RS_TOK_FOR)) {
        if (cur(p)->kind == RS_TOK_LBRACKET ||
            cur(p)->kind == RS_TOK_AMP ||
            cur(p)->kind == RS_TOK_LPAREN) {
            /* Generic array, reference, or tuple trait impl. */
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
                !mg_text_eq(trait_name, trait_len, "Default") &&
                !mg_text_eq(trait_name, trait_len, "Deref") &&
                !mg_text_eq(trait_name, trait_len, "DerefMut")) {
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
    if (is_trait_impl && impl_tp_count > 0 && target_path.count == 1) {
        for (size_t i = 0; i < impl_tp_count; i++) {
            if (impl_tps[i].len == target_path.lens[0] &&
                memcmp(impl_tps[i].name, target_path.segs[0], target_path.lens[0]) == 0) {
                skip_parser_item_tail(p);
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
    if (trc == 0 ||
        (target.kind != RS_MG_ITEM_STRUCT && target.kind != RS_MG_ITEM_ENUM))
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
        if (ac > 0) {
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
    }
    if (is_trait_impl) {
        push_trait_impl(p->mod, (RsTraitImpl){
            .trait_name = trait_name,
            .trait_len = trait_len,
            .type_name = tname_ptr,
            .type_len = tname_len,
            .span = itok.span
        });
    }
    parse_impl_body(p, tname_ptr, tname_len);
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
        /* Generic trait impls that are reachable only through an inferred
         * type (e.g. DropRawImpl<T> inside a generic constructor) still need
         * a dispatch entry so dyn Trait calls can resolve. Instantiate their
         * bodies with a concrete placeholder type. */
        if (has_infer && (!tpl->trait_name || tpl->trait_len == 0)) continue;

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
            bool infer = !tpl->tps[k].is_const && args[k] == RS_TY_INFER;
            s_active_subst_types[k] = infer ? RS_TY_I64 : args[k];
            s_active_subst_sids[k] = infer ? -1 : arg_sids[k];
            s_active_subst_consts[k] = const_args ? const_args[k] : 0;
            s_active_subst_arr_lens[k] = s_last_arg_arr_lens[k];
            s_active_subst_elem_types[k] = s_last_arg_elem_types[k];
            s_active_subst_elem_sids[k] = s_last_arg_elem_sids[k];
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
        if (tpl->trait_name && tpl->trait_len > 0) {
            push_trait_impl(mod, (RsTraitImpl){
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
    fn.is_async = s_next_fn_async;
    s_next_fn_async = false;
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

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,
                                 const char *prefix, size_t prefix_len) {
    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 6 &&
        memcmp(cur(p)->text, "unsafe", 6) == 0)
        advance(p);
    if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&
        memcmp(cur(p)->text, "async", 5) == 0) {
        s_next_fn_async = true;
        advance(p);
    }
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
            tps[tp_count++] = (RsTypeParam){ tp.text, tp.text_len, tb, tb_len, false,
                                             false, RS_TY_INFER, -1 };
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
    RsStmt *prologue[64];
    size_t prologue_count = 0;
    if (cur(p)->kind != RS_TOK_RPAREN) {
        for (;;) {
            if (param_count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many parameters (max 64)");
            }
            bool is_ref = match(p, RS_TOK_AMP);
            (void)match(p, RS_TOK_LABEL);
            bool is_mut = match(p, RS_TOK_MUT);
            RsSpan pspan = cur(p)->span;
            const char *destr_names[8];
            size_t destr_lens[8];
            bool destr_mut[8];
            size_t destr_count = 0;
            bool is_destr = false;
            if (match(p, RS_TOK_LPAREN)) {
                is_destr = true;
                while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
                    if (destr_count >= 8) {
                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                               "too many tuple pattern bindings (max 8)");
                    }
                    destr_mut[destr_count] = match(p, RS_TOK_MUT);
                    RsTok bt = expect(p, RS_TOK_ID);
                    destr_names[destr_count] = bt.text;
                    destr_lens[destr_count] = bt.text_len;
                    destr_count++;
                    if (!match(p, RS_TOK_COMMA)) break;
                }
                expect(p, RS_TOK_RPAREN);
            }
            RsTok pname;
            if (is_destr) {
                char *pn = (char *)rs_alloc(&p->mod->arena, 32);
                int pnl = snprintf(pn, 32, "_rs_dp_%zu", ++s_closure_seq);
                pname = (RsTok){ .kind = RS_TOK_ID, .span = pspan, .text = pn,
                                 .text_len = (size_t)pnl };
            } else {
                pname = expect(p, RS_TOK_ID);
            }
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
                else {
                    cf_micro_diag_error_at(pname.span.line, pname.span.col,
                                           "unknown impl type '%.*s'",
                                           (int)prefix_len, prefix);
                }
                if (match(p, RS_TOK_COLON)) {
                    int tmp_sid = -1;
                    RsTypeKind tmp_elem = RS_TY_INFER;
                    int tmp_esid = -1;
                    size_t tmp_len = 0;
                    (void)parse_type_full(p, &tmp_sid, &tmp_elem, &tmp_esid,
                                          &tmp_len);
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
                    pty = parse_type_full(p, &psid, &pety, &pesid, &palen);
                }
            }
            if (is_destr) {
                for (size_t di = 0; di < destr_count; di++) {
                    if (destr_lens[di] == 1 && destr_names[di][0] == '_') continue;
                    RsExpr *pref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, pspan);
                    pref->u.var.name = pname.text;
                    pref->u.var.len = pname.text_len;
                    pref->struct_id = -1;
                    RsExpr *idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, pspan);
                    idx->u.tuple_index.base = pref;
                    idx->u.tuple_index.index = di;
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
    if (match(p, RS_TOK_ARROW)) {
        if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&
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
    fn.inferred_ret = inferred_ret;
    fn.is_public = is_public;
    fn.attrs = attrs;
    for (const RsAttr *a = attrs; a; a = a->next) {
        if (a->kind == RS_ATTR_TEST) fn.is_test = true;
        if (a->kind == RS_ATTR_SHOULD_PANIC) fn.is_should_panic = true;
    }
    fn.span = fn_tok.span;
    size_t saved_locals = s_parse_local_count;
    for (size_t i = 0; i < param_count && s_parse_local_count < 128; i++) {
        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
            fn.params[i].name, fn.params[i].name_len,
            fn.params[i].type, fn.params[i].struct_id, RS_TY_INFER, -1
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
        if (!attr_enabled) {
            skip_disabled_top_item(p);
            continue;
        }
        if (match(p, RS_TOK_SEMI)) {
            continue;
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
            if (cur(p)->kind == RS_TOK_STR) advance(p);
            if (cur(p)->kind == RS_TOK_LBRACE) {
                skip_parser_braces(p);
                continue;
            }
            if (cur(p)->kind == RS_TOK_FN) {
                /* Foreign function declaration: skip in the subset; calls are
                 * resolved through the runtime/prelude. */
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
            (void)match(p, RS_TOK_MUT);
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
                .value = sval, .span = sname.span
            });
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID &&
            cur(p)->text_len == 4 && memcmp(cur(p)->text, "type", 4) == 0) {
            advance(p);
            RsTok aname = expect(p, RS_TOK_ID);
            int generic_alias = 0;
            if (cur(p)->kind == RS_TOK_LT) {
                generic_alias = 1;
                int depth = 1;
                advance(p);
                while (depth > 0 && cur(p)->kind != RS_TOK_EOF) {
                    if (cur(p)->kind == RS_TOK_LT) depth++;
                    else if (cur(p)->kind == RS_TOK_GT) depth--;
                    else if (cur(p)->kind == RS_TOK_SHR) depth -= 2;
                    advance(p);
                }
            }
            expect(p, RS_TOK_EQ);
            int asid = -1, aesid = -1;
            RsTypeKind aety = RS_TY_INFER;
            size_t aalen = 0;
            RsTypeKind aty = RS_TY_INFER;
            if (generic_alias) {
                skip_parser_until_semi(p);
            } else {
                aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);
                expect(p, RS_TOK_SEMI);
            }
            if (s_type_alias_count < 1024) {
                size_t amlen = 0;
                const char *amangled = mg_mangle_decl(p->mod, s_parse_module_id,
                                                      aname.text, aname.text_len,
                                                      &amlen);
                s_type_aliases[s_type_alias_count++] = (RsTypeAlias){
                    amangled, amlen, aty, asid, aety, aesid, aalen
                };
            }
            continue;
        }
        if (cur(p)->kind == RS_TOK_STRUCT) {
            parse_struct(p, attrs);
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID && cur(p)->text_len == 5 &&
            memcmp(cur(p)->text, "union", 5) == 0) {
            parse_struct(p, attrs);
            continue;
        }
        if (cur(p)->kind == RS_TOK_ENUM) {
            parse_enum(p, attrs);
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
            advance(p);
            while (match(p, RS_TOK_COLONCOLON)) {
                if (cur(p)->kind != RS_TOK_ID) break;
                advance(p);
            }
            if (match(p, RS_TOK_BANG)) {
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
        sd.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
    if (tp_count >= 2)
        sd.type_params[1] = (RsTypeParam){ "V", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
    sd.field_count = 1;
    sd.fields = (RsStructField *)rs_alloc(&mod->arena, sizeof(RsStructField));
    memset(sd.fields, 0, sizeof(RsStructField));
    sd.fields[0].name = "handle";
    sd.fields[0].name_len = 6;
    sd.fields[0].type = RS_TY_PTR;
    sd.fields[0].struct_id = rs_intern_ptr(mod, RS_TY_U8, -1, true);
    push_struct(mod, sd);
}

static void register_prelude_enums(RsModule *mod, const char *src) {
    if (rs_find_struct(mod, "PhantomData", 11) < 0) {
        RsStructDef pd;
        memset(&pd, 0, sizeof(pd));
        pd.name = "PhantomData";
        pd.name_len = 11;
        pd.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
        pd.type_param_count = 1;
        pd.field_count = 0;
        push_struct(mod, pd);
    }
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        register_prelude_struct(mod, "Box", 1);
        register_prelude_struct(mod, "Vec", 1);
        register_prelude_struct(mod, "String", 0);
        register_prelude_struct(mod, "Arc", 1);
        register_prelude_struct(mod, "Rc", 1);
        register_prelude_struct(mod, "Mutex", 1);
        register_prelude_struct(mod, "RefCell", 1);
        register_prelude_struct(mod, "HashMap", 2);
        register_prelude_struct(mod, "BTreeMap", 2);
        register_prelude_struct(mod, "VecDeque", 1);
    }
    if (!strstr(src, "enum Option")) {
        RsEnumDef opt;
        memset(&opt, 0, sizeof(opt));
        opt.name = "Option";
        opt.name_len = 6;
        opt.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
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
        res.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
        res.type_params[1] = (RsTypeParam){ "E", 1, NULL, 0, false, false, RS_TY_INFER, -1 };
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
            mb_grow_copy(out, olen, ocap, "pub struct ", 11);
            mb_grow_copy(out, olen, ocap, ns, nl);
            mb_grow_copy(out, olen, ocap, " { handle: u64 } ", 19);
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

static const char *expand_macro_rules(const char *src, RsArena *arena) {
    if (!strstr(src, "macro_rules!") && !strstr(src, "concat!") &&
        !strstr(src, "pin_project!") && !strstr(src, "delegate_all!") &&
        !strstr(src, "generate!") && !strstr(src, "new_key_type!") &&
        !strstr(src, "float_const_impl!") && !strstr(src, "cfg_if!") &&
        !strstr(src, "prelude!") && !strstr(src, "s!") &&
        !strstr(src, "s_paren!") && !strstr(src, "s_no_extra_traits!"))
        return src;
    int generate_try_mode = strstr(src, "TryMaybeDone") != NULL;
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
                        while (*p && pdepth > 0 && !(*p == ',' && pdepth == 1)) {
                            if (*p == '(') pdepth++;
                            else if (*p == ')') {
                                pdepth--;
                                if (pdepth == 0) break;
                            }
                            p++;
                        }
                    } else {
                        p++;
                    }
                }
                const char *pat_end = p;
                if (*p == ')') p++;
                r.simple_pattern = mb_macro_pattern_simple(pat_start, pat_end);
                if (r.param_count == 0 && r.rep_param && r.rep_param_len > 0)
                    r.rep_only = true;
                while (*p && *p != '{') p++;
                if (*p == '{') p++;
                const char *bs = p;
                int depth = 1;
                while (*p && depth > 0) {
                    const char *skip = mb_skip_noise(p);
                    if (skip != p) { p = skip; continue; }
                    if (*p == '{') depth++;
                    else if (*p == '}') {
                        depth--;
                        if (depth == 0) break;
                    }
                    p++;
                }
                r.body = bs;
                r.body_len = (size_t)(p - bs);
                if (*p == '}') p++;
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
                    const char *decl = "mod types; mod prelude {}";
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
                    if (*p != '"') { cok = 0; break; }
                    const char *ss = p + 1;
                    p++;
                    while (*p && *p != '"') {
                        if (*p == '\\' && p[1]) p += 2;
                        else p++;
                    }
                    if (*p != '"') { cok = 0; break; }
                    mb_grow_copy(&cbuf, &clen, &ccap, ss, (size_t)(p - ss));
                    p++;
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
                        mb_grow_copy(&out, &olen, &ocap, is, (size_t)(p - is));
                        continue;
                    }
                    const RsMacroRule *r = &rules[matched];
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
                                mb_grow_copy(&out, &olen, &ocap, "$", 1);
                                mb_grow_copy(&out, &olen, &ocap, ps, pl);
                            }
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
    s_closure_count = 0;
    s_closure_seq = 0;
    s_parse_local_count = 0;
    s_type_alias_count = 0;
    s_impl_assoc_count = 0;
    s_impl_self_name = NULL;
    s_impl_self_len = 0;
    s_generic_impl_count = 0;
    s_active_subst = false;
}

static size_t scan_type_param_count(RsLexer *lx) {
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
        if (depth == 0 && k == RS_TOK_COMMA) {
            expect_param = true;
            rs_lex_next(lx);
            continue;
        }
        if (expect_param) {
            if (k == RS_TOK_LABEL) {
                expect_param = false;
                rs_lex_next(lx);
                continue;
            }
            if (k == RS_TOK_ID) {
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
        } else if (k == RS_TOK_SHR && depth > 0) {
            depth = depth > 2 ? depth - 2 : 0;
        }
        rs_lex_next(lx);
    }
    return count;
}

static void predeclare_module_types(RsParser *p, const char *source) {
    RsLexer lx;
    rs_lex_init(&lx, source);
    int brace_depth = 0;
    while (lx.cur.kind != RS_TOK_EOF) {
        RsTok tok = lx.cur;
        if (tok.kind == RS_TOK_LBRACE) {
            brace_depth++;
            rs_lex_next(&lx);
            continue;
        }
        if (tok.kind == RS_TOK_RBRACE) {
            if (brace_depth > 0) brace_depth--;
            rs_lex_next(&lx);
            continue;
        }
        bool is_union_decl = brace_depth == 0 && tok.kind == RS_TOK_ID &&
                             tok.text_len == 5 &&
                             memcmp(tok.text, "union", 5) == 0;
        if (brace_depth == 0 &&
            (tok.kind == RS_TOK_STRUCT || tok.kind == RS_TOK_ENUM ||
             is_union_decl)) {
            bool is_struct = tok.kind == RS_TOK_STRUCT || is_union_decl;
            rs_lex_next(&lx);
            if (lx.cur.kind != RS_TOK_ID) continue;
            RsTok name = lx.cur;
            rs_lex_next(&lx);
            size_t tp_count = 0;
            if (lx.cur.kind == RS_TOK_LT)
                tp_count = scan_type_param_count(&lx);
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
                    ed.placeholder = true;
                    ed.span = name.span;
                    push_enum(p->mod, ed);
                }
            }
            continue;
        }
        rs_lex_next(&lx);
    }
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
    if (s_crate_graph_file && s_crate_graph_file[0])
        mg_build_graph(mod, s_crate_graph_file, path);
    else
        mg_build_single(mod, source, path);
    mg_resolve_imports(mod);
    const char *root_source = s_mg.modules[s_mg.root_module].source;
    register_prelude_enums(mod, root_source ? root_source : "");
    for (int i = 0; i < s_mg.crate_count; i++)
        parse_module_tree(mod, s_mg.crates[s_mg.order[i]].root_module);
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
