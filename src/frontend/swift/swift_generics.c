#include "swift_internal.h"



/* S10b: generic type arguments inferred from array literals use the bare
 * [Int] type so field/method substitutions accept any bounded count. */
int sw_generic_infer_actual(SwiftParser *p, int actual) {
    if (sw_is_array(p, actual))
        return sw_type_intern(p, SW_T_ARRAY, p->types[actual].ref, 0);
    return actual;
}



int sw_type_has_param(SwiftParser *p, int type) {
    if (type < 0) return 0;
    if (sw_is_param(p, type) || p->types[type].kind == SW_T_APPLICATION) return 1;
    if (p->types[type].kind == SW_T_DICT) return sw_type_has_param(p, p->types[type].inner);
    if (p->types[type].kind == SW_T_KEY_PATH)
        return sw_type_has_param(p, p->types[type].ref) || sw_type_has_param(p, p->types[type].inner);
    if (p->types[type].kind == SW_T_ASSOC ||
        p->types[type].kind == SW_T_ASSOC_PARAM) return 1;
    if (p->types[type].kind == SW_T_VALUE_ARRAY || p->types[type].kind == SW_T_OPTIONAL ||
        p->types[type].kind == SW_T_KEYED_DECODING ||
        p->types[type].kind == SW_T_METATYPE)
        return sw_type_has_param(p, p->types[type].inner);
    return 0;
}



void sw_reject_generic_suffix(SwiftParser *p, const char *what, int line) {
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        sw_die(line,
               "generic %s are only supported on structs, enums and classes in the S8c subset",
               what);
}



int sw_collection_element(SwiftParser *p, int type) {
    SwType *ty = &p->types[type];
    switch (ty->kind) {
    case SW_T_ARRAY: return SW_TYPE_INT;
    case SW_T_RAW_BUFFER: case SW_T_DATA: return sw_type_intern(p, SW_T_UINT8, 0, 0);
    case SW_T_KEYS: return ty->ref;
    case SW_T_VALUE_SLICE: case SW_T_VALUES: case SW_T_VALUE_ARRAY: case SW_T_SET: return ty->inner;
    case SW_T_STRING: return sw_type_intern(p, SW_T_CHARACTER, 0, 0);
    default: return -1;
    }
}

int sw_find_alias_type(SwiftParser *p, int type_id, const char *name) {
    if (type_id < 0) return -1;
    if (!strcmp(name, "Element")) {
        int elem = sw_collection_element(p, type_id);
        if (elem >= 0) return elem;
    }
    SwType *ty = &p->types[type_id];
    if (ty->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[ty->ref];
        for (int i = 0; i < sd->naliases; i++)
            if (!strcmp(sd->alias_names[i], name)) return sd->alias_types[i];
    } else if (ty->kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[ty->ref];
        for (int i = 0; i < en->naliases; i++)
            if (!strcmp(en->alias_names[i], name)) return en->alias_types[i];
    } else if (ty->kind == SW_T_ACTOR) {
        SwActor *ac = &p->actors[ty->ref];
        for (int i = 0; i < ac->naliases; i++)
            if (!strcmp(ac->alias_names[i], name)) return ac->alias_types[i];
    } else if (ty->kind == SW_T_CLASS) {
        SwClass *cd = &p->classes[ty->ref];
        for (int i = 0; i < cd->naliases; i++)
            if (!strcmp(cd->alias_names[i], name)) return cd->alias_types[i];
    }
    return -1;
}



/* Generic signatures can use a parent requirement before inheritance
 * is flattened. Visit each declaration at most once, even in a cycle. */
static int sw_find_inherited_assoc(SwiftParser *p, int index, const char *name,
                                   int *proto, int *assoc, unsigned char *seen) {
    if (seen[index]) return 0;
    seen[index] = 1;
    SwProtocol *pr = &p->protocols[index];
    for (int i = 0; i < pr->nassocs; i++) {
        if (strcmp(pr->assoc_names[i], name)) continue;
        *proto = index;
        *assoc = i;
        return 1;
    }
    for (int i = 0; i < pr->nparents; i++)
        if (sw_find_inherited_assoc(p, pr->parents[i], name, proto, assoc, seen)) return 1;
    return 0;
}

int sw_find_param_assoc(SwiftParser *p, int ncon,
                        const int *constraints, const char *aname,
                        int *out_proto, int *out_assoc) {
    unsigned char seen[SW_MAX_PROTOCOLS] = {0};
    for (int c = 0; c < ncon; c++)
        if (sw_find_inherited_assoc(p, constraints[c], aname, out_proto, out_assoc, seen)) return 1;
    return 0;
}

/* Generic aliases can be instantiated before protocol layouts and their
 * transitive inheritance tables have been resolved. Walk the declarations
 * once without marking them resolved or suppressing later cycle checks. */
static int sw_refines(SwiftParser *p, int index, int target, unsigned char *seen) {
    if (index == target) return 1;
    if (seen[index]) return 0;
    seen[index] = 1;
    SwProtocol *pr = &p->protocols[index];
    if (pr->resolution == 2) return pr->inherits[target];
    for (int i = 0; i < pr->nparents; i++)
        if (sw_refines(p, pr->parents[i], target, seen)) return 1;
    return 0;
}

int sw_type_conforms(SwiftParser *p, int type_id, int proto_idx) {
    if (type_id < 0) return 0;
    const char *name = p->protocols[proto_idx].name;
    SwTKind kind = p->types[type_id].kind;
    if (!strcmp(name, "Hashable")) return sw_hashable_field(p, type_id);
    if (!strcmp(name, "StringProtocol") && (kind == SW_T_STRING || kind == SW_T_SUBSTRING))
        return 1;
    if (!strcmp(name, "FixedWidthInteger") && (kind == SW_T_INT || kind == SW_T_UINT8 ||
        kind == SW_T_INT64 || kind == SW_T_INT32 || kind == SW_T_UINT16 || kind == SW_T_UINT32 || kind == SW_T_UINT64)) return 1;
    if (!strcmp(name, "Sendable")) {
        if (kind == SW_T_PROTOCOL) {
            unsigned char seen[SW_MAX_PROTOCOLS] = {0};
            return sw_refines(p, p->types[type_id].ref, proto_idx, seen);
        }
        switch (p->types[type_id].kind) {
        case SW_T_INT: case SW_T_BOOL: case SW_T_STRING: case SW_T_UINT8: case SW_T_INT64: case SW_T_INT32: case SW_T_UINT16: case SW_T_UINT32: case SW_T_UINT64:
        case SW_T_DOUBLE: case SW_T_FLOAT: case SW_T_CHARACTER: case SW_T_UUID: case SW_T_ACTOR:
            return 1;
        default: break;
        }
    }
    if (!strcmp(name, "DataProtocol") || !strcmp(name, "ContiguousBytes")) {
        SwType data = p->types[type_id];
        if (data.kind == SW_T_DATA || (data.kind == SW_T_VALUE_ARRAY && p->types[data.inner].kind == SW_T_UINT8))
            return 1;
    }
    if (!strcmp(name, "RandomAccessCollection")) {
        SwTKind kind = p->types[type_id].kind;
        if (kind == SW_T_ARRAY || kind == SW_T_VALUE_ARRAY || kind == SW_T_VALUE_SLICE ||
            kind == SW_T_DATA || kind == SW_T_RAW_BUFFER) return 1;
    }
    if ((!strcmp(name, "Sequence") || !strcmp(name, "Collection")) &&
        sw_collection_element(p, type_id) >= 0) return 1;
    if (!strcmp(p->protocols[proto_idx].name, "CodingKey") && sw_is_enum(p, type_id) &&
        p->enums[p->types[type_id].ref].coding_key) return 1;
    if (!strcmp(name, "Decodable")) return sw_derivable_field(p, type_id, SW_DERIVE_DECODE);
    if (!strcmp(p->protocols[proto_idx].name, "Encodable"))
        return sw_derivable_field(p, type_id, 1);
    SwType *ty = &p->types[type_id];
    int *protos = NULL;
    int nproto = 0;
    if (ty->kind == SW_T_STRUCT) {
        protos = p->structs[ty->ref].protos;
        nproto = p->structs[ty->ref].nproto;
    } else if (ty->kind == SW_T_ENUM) {
        protos = p->enums[ty->ref].protos;
        nproto = p->enums[ty->ref].nproto;
    } else if (ty->kind == SW_T_CLASS) {
        protos = p->classes[ty->ref].protos;
        nproto = p->classes[ty->ref].nproto;
    } else {
        return 0;
    }
    unsigned char seen[SW_MAX_PROTOCOLS] = {0};
    for (int i = 0; i < nproto; i++)
        if (sw_refines(p, protos[i], proto_idx, seen)) return 1;
    return 0;
}



/* S8c: substitute type parameters in a generic type template pattern. */
int sw_subst_type(SwiftParser *p, int t, const int *args, int nargs) {
    if (t < 0) return t;
    if (sw_is_param(p, t)) {
        int k = p->types[t].ref;
        if (k < 0 || k >= nargs)
            sw_die(0, "internal: generic type parameter out of range");
        return args[k];
    }
    if (p->types[t].kind == SW_T_ASSOC_PARAM) {
        int k = p->types[t].ref;
        int packed = p->types[t].inner;
        int proto = packed / 32;
        int ai = packed % 32;
        if (k < 0 || k >= nargs || proto < 0 || proto >= p->protocol_count)
            sw_die(0, "internal: associated type projection out of range");
        const char *aname = p->protocols[proto].assoc_names[ai];
        int at = sw_find_alias_type(p, args[k], aname);
        if (at < 0)
            sw_die(0, "type does not provide associated type '%s'", aname);
        return at;
    }
    if (p->types[t].kind == SW_T_APPLICATION) {
        SwGenericType *gt = &p->gen_types[p->types[t].ref];
        int list = p->types[t].inner, concrete[SW_MAX_GEN_PARAMS];
        for (int i = 0; i < gt->ntypes; i++) {
            int pattern = i + 1 == gt->ntypes ? list : p->types[list].ref;
            concrete[i] = sw_subst_type(p, pattern, args, nargs);
            if (i + 1 < gt->ntypes) list = p->types[list].inner;
        }
        return sw_instantiate_generic_type(p, gt, concrete, gt->ntypes, p->lex.t.line);
    }
    if (p->types[t].kind == SW_T_DICT && sw_type_has_param(p, p->types[t].inner)) {
        int value = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_dict_type(p, p->types[t].ref, value, p->lex.t.line);
    }
    if (p->types[t].kind == SW_T_KEY_PATH) {
        int root = sw_subst_type(p, p->types[t].ref, args, nargs);
        int value = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_type_intern(p, SW_T_KEY_PATH, root, value);
    }
    if (p->types[t].kind == SW_T_SET && sw_is_param(p, p->types[t].inner)) {
        int elem = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_set_type(p, elem, p->lex.t.line);
    }
    if (p->types[t].kind == SW_T_VALUE_ARRAY && sw_is_param(p, p->types[t].inner)) {
        int elem = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_array_type(p, elem, 0);
    }
    if (p->types[t].kind == SW_T_KEYED_DECODING || p->types[t].kind == SW_T_METATYPE ||
        p->types[t].kind == SW_T_CALLBACK || p->types[t].kind == SW_T_INOUT_CALLBACK ||
        p->types[t].kind == SW_T_EFFECT_RESULT) {
        SwType pattern = p->types[t];
        int inner = sw_subst_type(p, pattern.inner, args, nargs);
        return sw_type_intern(p, pattern.kind, pattern.ref, inner);
    }
    if (p->types[t].kind == SW_T_OPTIONAL) {
        int inner = sw_subst_type(p, p->types[t].inner, args, nargs);
        return sw_type_intern(p, SW_T_OPTIONAL, 0, inner);
    }
    return t;
}



void sw_check_generic_constraints(SwiftParser *p, const char *gname,
                                         char tnames[SW_MAX_GEN_PARAMS][48],
                                         int ntypes,
                                         int nconstraints[SW_MAX_GEN_PARAMS],
                                         int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS],
                                         const int *args, int line) {
    for (int k = 0; k < ntypes; k++) {
        for (int c = 0; c < nconstraints[k]; c++) {
            int pi = constraints[k][c];
            if (!sw_type_conforms(p, args[k], pi))
                sw_die(line,
                       "type does not conform to protocol '%s' required by generic parameter '%s' of '%s'",
                       p->protocols[pi].name, tnames[k], gname);
        }
    }
}



void sw_check_generic_equalities(SwiftParser *p, const char *gname,
                                        int neq, const int *eq_lhs,
                                        const int *eq_rhs, const int *args,
                                        int nargs, int line) {
    for (int i = 0; i < neq; i++) {
        int lt = sw_subst_type(p, eq_lhs[i], args, nargs);
        int rt = sw_subst_type(p, eq_rhs[i], args, nargs);
        if (lt != rt) {
            char ls[48], rs[48];
            sw_type_display(p, lt, ls, sizeof(ls));
            sw_type_display(p, rt, rs, sizeof(rs));
            sw_die(line,
                   "where equality constraint is not satisfied for '%s' (%s == %s)",
                   gname, ls, rs);
        }
    }
}



/* Only add the member to matching specializations. The extension's
 * requirement must never constrain construction of the underlying type. */
void sw_attach_extension_method(SwiftParser *p, SwStruct *sd, SwGenMethod *gm) {
    int actual = sd->gen_types[gm->extension_param - 1];
    if (gm->extension_protocol >= 0) {
        if (!sw_type_conforms(p, actual, gm->extension_protocol)) return;
    } else if (gm->extension_type != actual) return;
    if (sw_struct_method_index(sd, gm->name) >= 0)
        sw_die(gm->line, "duplicate extension method '%s'", gm->name);
    if (sd->nmethods == SW_MAX_STRUCT_METHODS) sw_die(gm->line, "too many struct methods");
    memcpy(sd->method_labels[sd->nmethods], gm->labels, sizeof(gm->labels));
    sw_gen_method_to_func(p, gm, sd->gen_types, p->gen_types[sd->gen_tpl].ntypes,
                          &sd->methods[sd->nmethods++], gm->line);
}

void sw_gen_method_to_func(SwiftParser *p, const SwGenMethod *gm,
                                  const int *args, int nargs, SwFunc *f,
                                  int line) {
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", gm->name);
    f->nparams = gm->nparams;
    int flat = 0, operands = 0;
    for (int i = 0; i < gm->nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", gm->pnames[i]);
        f->ptypes[i] = sw_subst_type(p, gm->ptypes[i], args, nargs);
        if ((gm->inout_mask & (1u << i)) && !sw_inout_type(p, f->ptypes[i]))
            sw_die(line, "unsupported specialized inout parameter in '%s'", gm->name);
        int width = sw_type_nvals(p, f->ptypes[i]);
        flat += width;
        operands += sw_value_arg_count(width);
    }
    f->ret_type = sw_subst_type(p, gm->ret_type, args, nargs);
    if (sw_type_nvals(p, f->ret_type) > SW_MAX_WIRES)
        sw_die(line, "generic method result exceeds the wire limit");
    if (operands > MAX_CALL_ARGS || (gm->name[0] == '$' && flat > MAX_CALL_ARGS))
        sw_die(line, "too many flattened parameters in generic type method");
    f->flat_arity = flat;
    f->is_mutating = gm->is_mutating;
    f->has_result = gm->has_result;
    f->is_getter = gm->is_getter;
    f->inout_mask = gm->inout_mask;
    f->default_mask = gm->default_mask;
    f->enum_literal_mask = gm->enum_literal_mask;
    memcpy(f->default_int, gm->default_int, sizeof(f->default_int));
    if (g_cf.core_count >= MAX_CORES)
        sw_die(line, "too many functions for generic type");
    f->core = g_cf.core_count++;
    f->body_pos = gm->body_pos;
    f->body_line = gm->body_line;
    f->body_tok = gm->body_tok;
    f->is_emitted = 0;
}



void sw_instantiate_generic_type_method(SwiftParser *p, int tpl,
                                               const SwGenMethod *gm,
                                               const int *args, int nargs,
                                               int owner_kind, int owner_index,
                                               int method_index, SwFunc *m,
                                               int line) {
    (void)line;
    SwSave saved = {p->lex.pos, p->lex.line, p->lex.t};
    int saved_tpl = p->type_gen_active;
    int saved_gen = p->generic_decl;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = k < nargs ? args[k] : 0;
    p->lex.pos = gm->sig_pos;
    p->lex.line = gm->sig_line;
    p->lex.t = gm->sig_tok;
    sw_declare_generic_method(p, m, gm->name, owner_kind, owner_index,
                              method_index, gm->is_mutating, gm->line);
    m->is_emitted = 1;
    p->lex.pos = saved.pos;
    p->lex.line = saved.line;
    p->lex.t = saved.t;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    p->generic_decl = saved_gen;
}



/* S13a: replay a generic class initializer header against the concrete
 * enclosing type arguments, leaving only its own <U> parameters generic. */
void sw_instantiate_generic_type_init(SwiftParser *p, int tpl,
                                             const SwGenMethod *gm,
                                             const int *args, int nargs,
                                             int owner_index, SwFunc *m,
                                             int line) {
    (void)line;
    SwSave saved = {p->lex.pos, p->lex.line, p->lex.t};
    int saved_tpl = p->type_gen_active;
    int saved_gen = p->generic_decl;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = k < nargs ? args[k] : 0;
    p->lex.pos = gm->sig_pos;
    p->lex.line = gm->sig_line;
    p->lex.t = gm->sig_tok;
    sw_declare_generic_method(p, m, "init", 3, owner_index, -1, 0, gm->line);
    m->is_generic = 1;
    p->lex.pos = saved.pos;
    p->lex.line = saved.line;
    p->lex.t = saved.t;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    p->generic_decl = saved_gen;
}



void sw_resolve_generic_fields(SwiftParser *p, SwGenericType *gt) {
    int scope = p->type_scope;
    p->type_scope = gt->outer_scope;
    for (int i = 0; i < gt->naliases; i++) {
        if (gt->alias_types[i] >= 0) continue;
        SwSave rhs = gt->alias_rhs[i];
        if (rhs.line < 0) sw_die(rhs.t.line, "recursive generic typealias '%s'", gt->alias_names[i]);
        gt->alias_rhs[i].line = -1;
        SwLexer saved = p->lex;
        int outer = p->generic_type_decl;
        p->generic_type_decl = (int)(gt - p->gen_types);
        p->lex.pos = rhs.pos;
        p->lex.line = rhs.line;
        p->lex.t = rhs.t;
        gt->alias_types[i] = sw_parse_type(p);
        p->generic_type_decl = outer;
        p->lex = saved;
    }
    for (int i = 0; i < gt->nfields + gt->nmethods; i++) {
        SwGenMethod *getter = i < gt->nfields ? NULL : &gt->methods[i - gt->nfields];
        if (getter && (!getter->is_getter || getter->ret_type >= 0)) continue;
        SwGenField *field = getter ? &getter->result_field : &gt->fields[i];
        if (field->ftype >= 0) continue;
        if (!field->application.line) {
            field->ftype = sw_resolve_stored_type(p, &field->deferred);
            if (getter) getter->ret_type = field->ftype;
            continue;
        }
        if (field->application.line < 0) sw_die(field->application.t.line, "recursive generic field type");
        SwLexer saved = p->lex;
        int outer = p->generic_type_decl;
        p->generic_type_decl = (int)(gt - p->gen_types);
        p->lex.pos = field->application.pos;
        p->lex.line = field->application.line;
        p->lex.t = field->application.t;
        field->application.line = -1;
        field->ftype = sw_parse_type(p);
        if (getter) getter->ret_type = field->ftype;
        p->generic_type_decl = outer;
        p->lex = saved;
    }
    /* Resolve method signatures after forward nominal types have been declared. */
    for (int index = 0; index < gt->nmethods; index++) {
        SwGenMethod *gm = &gt->methods[index];
        if (!gm->pending_signature) continue;
        SwLexer saved = p->lex;
        int outer = p->generic_type_decl;
        p->generic_type_decl = (int)(gt - p->gen_types);
        p->lex.pos = gm->sig_pos;
        p->lex.line = gm->sig_line;
        p->lex.t = gm->sig_tok;
        char mname[48];
        cf_str_copy(mname, sizeof(mname), gm->name);
        int mline = gm->line;
        sw_parse_gen_method(p, gm, mname, gm->is_mutating, mline);
        p->generic_type_decl = outer;
        p->lex = saved;
        for (int i = 0; i < index; i++) {
            SwGenMethod *other = &gt->methods[i];
            if (strcmp(other->name, mname)) continue;
            if (mname[0] == '$' && gm->is_generic != other->is_generic) continue;
            if (gt->kind == 1 && !gm->is_generic && !other->is_generic) {
                if (gm->nparams != other->nparams) continue;
                int j = 0;
                while (j < gm->nparams && gm->ptypes[j] == other->ptypes[j] &&
                       !strcmp(gm->labels[j], other->labels[j])) j++;
                if (j < gm->nparams) continue;
            }
            sw_die(mline, "duplicate method '%s'", mname);
        }
    }
    p->type_scope = scope;
}

/* S8c: monomorphize a generic struct/enum/class declaration for one type
 * argument vector, reusing existing concrete type/method paths. */
int sw_instantiate_generic_type(SwiftParser *p, SwGenericType *gt,
                                       const int *args, int nargs, int line) {
    /* A signature may request a specialization during declaration collection. */
    sw_resolve_generic_fields(p, gt);
    if (nargs != gt->ntypes)
        sw_die(line, "generic type '%s' expects %d type arguments, got %d",
               gt->name, gt->ntypes, nargs);
    sw_check_generic_constraints(p, gt->name, gt->tnames, gt->ntypes,
                                 gt->nconstraints, gt->constraints, args, line);
    sw_check_generic_equalities(p, gt->name, gt->neq, gt->eq_lhs, gt->eq_rhs,
                                args, nargs, line);
    int tpl = (int)(gt - p->gen_types);
    for (int i = 0; i < p->gen_type_inst_count; i++) {
        if (p->gen_type_inst_tpl[i] != tpl) continue;
        int same = 1;
        for (int k = 0; k < nargs; k++)
            if (p->gen_type_inst_args[i][k] != args[k]) { same = 0; break; }
        if (same) return p->gen_type_inst_type[i];
    }
    if (p->gen_type_inst_count == SW_MAX_GEN_TYPE_INST)
        sw_die(line,
               "too many generic type instances (limit %d) in the S8c subset",
               SW_MAX_GEN_TYPE_INST);
    for (int i = 0; i < p->gen_type_build_count; i++) {
        if (p->gen_type_build_tpl[i] != tpl) continue;
        int same = 1;
        for (int k = 0; k < nargs; k++)
            if (p->gen_type_build_args[i][k] != args[k]) { same = 0; break; }
        if (same)
            sw_die(line, "recursive generic types are not in the S8c subset");
    }
    if (p->gen_type_build_count == SW_MAX_GEN_TYPE_INST)
        sw_die(line, "generic type instantiation nesting too deep");
    int bidx = p->gen_type_build_count++;
    p->gen_type_build_tpl[bidx] = tpl;
    p->gen_type_build_nargs[bidx] = nargs;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_type_build_args[bidx][k] = k < nargs ? args[k] : 0;

    /* Nested field specialization must not publish into our cache slot. */
    int iid = p->gen_type_inst_count++;
    p->gen_type_inst_tpl[iid] = -1;
    p->gen_type_inst_nargs[iid] = nargs;
    memcpy(p->gen_type_inst_args[iid], args, nargs * sizeof(*args));
    char tname[48];
    if (snprintf(tname, sizeof(tname), "%s__g%d", gt->name, iid) >= (int)sizeof(tname))
        sw_die(line, "generic type name too long");
    int type_id = 0;

    if (gt->kind == 1) {
        if (p->struct_count == SW_MAX_STRUCTS)
            sw_die(line, "too many structs");
        int idx = p->struct_count++;
        SwStruct *sd = &p->structs[idx];
        memset(sd, 0, sizeof(*sd));
        snprintf(sd->name, sizeof(sd->name), "%s", tname);
        {
            char disp[64];
            int pos = snprintf(disp, sizeof(disp), "%s<", gt->name);
            for (int k = 0; k < nargs && pos < (int)sizeof(disp) - 1; k++) {
                char an[48];
                sw_type_display(p, args[k], an, sizeof(an));
                pos += snprintf(disp + pos, sizeof(disp) - (size_t)pos,
                                "%s%s", k ? ", " : "", an);
            }
            if (pos < (int)sizeof(disp) - 1)
                snprintf(disp + pos, sizeof(disp) - (size_t)pos, ">");
            snprintf(sd->display_name, sizeof(sd->display_name), "%s", disp);
        }
        sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
        sd->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) sd->protos[i] = gt->protos[i];
        sd->from_generic = 1;
        sd->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            sd->gen_types[k] = k < nargs ? args[k] : 0;
        int off = 0;
        for (int i = 0; i < gt->nfields; i++) {
            int ft = sw_subst_type(p, gt->fields[i].ftype, args, nargs);
            int fn = sw_type_nvals(p, ft);
            if (fn > SW_MAX_WIRES || off + fn > SW_MAX_WIRES)
                sw_die(line, "generic type '%s' exceeds the flattened wire limit",
                       gt->name);
            int fi = sd->nfields++;
            snprintf(sd->fields[fi].name, sizeof(sd->fields[fi].name), "%s",
                     gt->fields[i].name);
            sd->fields[fi].type = ft;
            sd->fields[fi].is_let = gt->fields[i].is_let;
            sd->fields[fi].private_set = gt->fields[i].private_set;
            sd->fields[fi].setter_file = gt->fields[i].setter_file;
            sd->defaults[fi].kind = gt->fields[i].default_kind;
            sd->defaults[fi].value = gt->fields[i].default_value;
            sd->field_off[fi] = off;
            off += fn;
        }
        sd->total_nvals = off;
        /* Self is safe in method signatures once the value layout is known. */
        p->gen_type_inst_tpl[iid] = tpl;
        p->gen_type_inst_type[iid] = sd->type_id;
        sd->decl_line = gt->line;
        for (int i = 0; i < sd->nproto; i++) {
            const char *name = p->protocols[sd->protos[i]].name;
            if (!strcmp(name, "Encodable") || !strcmp(name, "Codable")) sd->codable = 1;
            if (!strcmp(name, "Decodable") || !strcmp(name, "Codable")) sd->decodable = 1;
            if (!strcmp(name, "Equatable")) sd->equatable = 1;
        }
        if (sd->codable || sd->decodable || sd->equatable) sw_derive_struct(p, sd);
        if (gt->nmethods > SW_MAX_STRUCT_METHODS)
            sw_die(line, "too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            if (gt->methods[i].extension_param) {
                sw_attach_extension_method(p, sd, &gt->methods[i]);
            } else if (gt->methods[i].is_generic) {
                SwFunc *m = &sd->methods[sd->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 1, idx,
                                                   sd->nmethods, m, line);
                sd->nmethods++;
            } else {
                memcpy(sd->method_labels[sd->nmethods], gt->methods[i].labels, sizeof(gt->methods[i].labels));
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs,
                                      &sd->methods[sd->nmethods++], line);
            }
        }
        sd->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(sd->alias_names[i], sizeof(sd->alias_names[i]), "%s",
                     gt->alias_names[i]);
            sd->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "struct", sd->name, sd->methods, sd->method_labels,
                                        sd->nmethods, sd->fields, sd->nfields,
                                        sd->protos, sd->nproto, &sd->naliases,
                                        sd->alias_names, sd->alias_types, line);
        type_id = sd->type_id;
    } else if (gt->kind == 2) {
        if (p->enum_count == SW_MAX_ENUMS)
            sw_die(line, "too many enums");
        int idx = p->enum_count++;
        SwEnum *en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        snprintf(en->name, sizeof(en->name), "%s", tname);
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) en->protos[i] = gt->protos[i];
        en->from_generic = 1;
        en->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            en->gen_types[k] = k < nargs ? args[k] : 0;
        for (int ci = 0; ci < gt->ncases; ci++) {
            SwGenCase *gc = &gt->cases[ci];
            if (en->ncases == SW_MAX_ENUM_CASES)
                sw_die(line, "too many enum cases");
            SwEnumCase *ec = &en->cases[en->ncases++];
            memset(ec, 0, sizeof(*ec));
            snprintf(ec->name, sizeof(ec->name), "%s", gc->name);
            ec->value = gc->value;
            ec->nfields = gc->nfields;
            int off = 0;
            for (int fi = 0; fi < gc->nfields; fi++) {
                int ft = sw_subst_type(p, gc->field_types[fi], args, nargs);
                snprintf(ec->field_names[fi], sizeof(ec->field_names[fi]), "%s",
                         gc->field_names[fi]);
                ec->field_types[fi] = ft;
                ec->field_off[fi] = off;
                off += sw_type_nvals(p, ft);
                if (off > SW_MAX_WIRES - 1)
                    sw_die(line, "enum payload exceeds the wire limit");
            }
            ec->total_nvals = off;
            if (gc->nfields > 0) {
                en->has_payload = 1;
                if (off > en->payload_nvals) en->payload_nvals = off;
            }
        }
        /* Self is safe in method signatures once the value layout is known. */
        p->gen_type_inst_tpl[iid] = tpl;
        p->gen_type_inst_type[iid] = en->type_id;
        if (gt->nmethods > SW_MAX_METHODS)
            sw_die(line, "too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            if (gt->methods[i].is_generic) {
                SwFunc *m = &en->methods[en->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 2, idx,
                                                   en->nmethods, m, line);
                en->nmethods++;
            } else {
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs,
                                      &en->methods[en->nmethods++], line);
            }
        }
        en->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(en->alias_names[i], sizeof(en->alias_names[i]), "%s",
                     gt->alias_names[i]);
            en->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "enum", en->name, en->methods, en->method_labels,
                                        en->nmethods, NULL, 0, en->protos,
                                        en->nproto, &en->naliases,
                                        en->alias_names, en->alias_types, line);
        type_id = en->type_id;
    } else if (gt->kind == 3) {
        if (p->class_count == SW_MAX_CLASSES)
            sw_die(line, "too many classes");
        int idx = p->class_count++;
        SwClass *cd = &p->classes[idx];
        memset(cd, 0, sizeof(*cd));
        snprintf(cd->name, sizeof(cd->name), "%s", tname);
        cd->type_id = sw_type_intern(p, SW_T_CLASS, idx, 0);
        /* Class references have a fixed layout. Publish identity before
         * substituting the class's own name into field and init signatures. */
        p->gen_type_inst_tpl[iid] = tpl;
        p->gen_type_inst_type[iid] = cd->type_id;
        cd->nproto = gt->nproto;
        for (int i = 0; i < gt->nproto; i++) cd->protos[i] = gt->protos[i];
        cd->from_generic = 1;
        cd->gen_tpl = tpl;
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
            cd->gen_types[k] = k < nargs ? args[k] : 0;
        int off = 0;
        for (int i = 0; i < gt->nfields; i++) {
            int ft = sw_subst_type(p, gt->fields[i].ftype, args, nargs);
            int fn = sw_type_nvals(p, ft);
            if (fn > SW_MAX_WIRES || off + fn > SW_MAX_WIRES)
                sw_die(line, "class '%s' exceeds the flattened field limit",
                       gt->name);
            int fi = cd->nfields++;
            snprintf(cd->fields[fi].name, sizeof(cd->fields[fi].name), "%s",
                     gt->fields[i].name);
            cd->fields[fi].type = ft;
            cd->fields[fi].is_let = gt->fields[i].is_let;
            cd->fields[fi].private_set = gt->fields[i].private_set;
            cd->fields[fi].setter_file = gt->fields[i].setter_file;
            if (gt->fields[i].default_kind) {
                if (gt->fields[i].default_kind == SW_ID && !sw_is_optional(p, ft))
                    sw_die(line, "nil requires an optional field '%s'", gt->fields[i].name);
                sw_default_field(cd, fi);
            }
            cd->field_off[fi] = off;
            off += fn;
        }
        cd->total_nvals = off;
        if (gt->deinit_body.line) {
            if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many class deinitializers");
            sw_store_callable(&cd->deinit, "deinit", g_cf.core_count++, NULL, NULL, 0, SW_TYPE_VOID, 0);
            cd->deinit.body_tok = gt->deinit_body.t;
            cd->deinit.body_pos = gt->deinit_body.pos;
            cd->deinit.body_line = gt->deinit_body.line;
        }
        if (gt->has_init) {
            if (gt->init.is_generic) {
                sw_instantiate_generic_type_init(p, tpl, &gt->init, args, nargs,
                                                 idx, &cd->init, line);
                cd->has_init = 1;
            } else {
                sw_gen_method_to_func(p, &gt->init, args, nargs, &cd->init, line);
                cd->has_init = 1;
            }
        }
        if (gt->nmethods > SW_MAX_METHODS)
            sw_die(line, "too many methods in generic type '%s'", gt->name);
        for (int i = 0; i < gt->nmethods; i++) {
            sw_reserve_class_method(cd, line);
            if (gt->methods[i].is_generic) {
                SwFunc *m = &cd->methods[cd->nmethods];
                sw_instantiate_generic_type_method(p, tpl, &gt->methods[i],
                                                   args, nargs, 3, idx,
                                                   cd->nmethods, m, line);
                cd->nmethods++;
            } else {
                SwFunc *m = &cd->methods[cd->nmethods++];
                sw_gen_method_to_func(p, &gt->methods[i], args, nargs, m, line);
                if (!strcmp(m->name, "[]")) sw_prepare_class_subscript(p, m, gt->methods[i].labels);
            }
        }
        if (cd->nfields > 0 && !cd->has_init)
            sw_die(line, "class '%s' requires an explicit init", gt->name);
        cd->naliases = gt->naliases;
        for (int i = 0; i < gt->naliases && i < SW_MAX_TYPEALIASES; i++) {
            snprintf(cd->alias_names[i], sizeof(cd->alias_names[i]), "%s",
                     gt->alias_names[i]);
            cd->alias_types[i] = sw_subst_type(p, gt->alias_types[i], args, nargs);
        }
        sw_infer_conformer_associatives(p, "class", cd->name, cd->methods, cd->method_labels,
                                        cd->nmethods, cd->fields, cd->nfields,
                                        cd->protos, cd->nproto, &cd->naliases,
                                        cd->alias_names, cd->alias_types, line);
        type_id = cd->type_id;
    } else {
        sw_die(line, "internal: unknown generic type kind");
    }

    p->gen_type_build_count--;
    return type_id;
}



SwGeneric *sw_generic(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->generic_count; i++)
        if (p->generics[i].owner_kind == 0 &&
            strcmp(p->generics[i].name, name) == 0)
            return &p->generics[i];
    return NULL;
}



SwGenericType *sw_gen_type_find(SwiftParser *p, const char *name) {
    /* Follow bare template aliases without instantiating the target.
     * Bound traversal so a cyclic alias cannot recurse indefinitely. */
    for (int depth = 0; depth < p->module_alias_count; depth++) {
        int i = 0;
        while (i < p->module_alias_count && (!p->module_alias_bare[i] || strcmp(p->module_alias_names[i], name))) i++;
        if (i == p->module_alias_count) break;
        name = p->module_alias_rhs[i].t.text;
    }
    for (int i = 0; i < p->gen_type_count; i++)
        if (!strcmp(p->gen_types[i].name, name)) return &p->gen_types[i];
    return NULL;
}



/* S8a/S13b: infer and validate generic arguments for a call without creating
 * an instance (protocol requirements use this to specialize their signature,
 * then each conformer/default instantiates its own body). */
int sw_inference_pattern(SwiftParser *p, int type) {
    if (type >= 0 && (p->types[type].kind == SW_T_VALUE_ARRAY || sw_is_array(p, type)))
        return sw_collection_element(p, type);
    if (type >= 0 && p->types[type].kind == SW_T_OPTIONAL) return p->types[type].inner;
    if (type >= 0 && (p->types[type].kind == SW_T_METATYPE || p->types[type].kind == SW_T_KEYED_DECODING))
        return p->types[type].inner;
    if (type < 0 || (p->types[type].kind != SW_T_CALLBACK &&
                     p->types[type].kind != SW_T_INOUT_CALLBACK)) return type;
    int result = p->types[type].inner;
    if (p->types[result].kind == SW_T_EFFECT_RESULT) result = p->types[result].inner;
    return result;
}

static int sw_infers_parameter(SwiftParser *p, int type, int k) {
    if (type >= 0 && p->types[type].kind == SW_T_KEY_PATH)
        return sw_infers_parameter(p, p->types[type].ref, k) ||
               sw_infers_parameter(p, p->types[type].inner, k);
    int pat = sw_inference_pattern(p, type);
    return sw_is_param(p, pat) && p->types[pat].ref == k;
}

static int sw_generic_result_parameter(SwiftParser *p, int type) {
    if (type >= 0 && p->types[type].kind == SW_T_EFFECT_RESULT) type = p->types[type].inner;
    return sw_is_param(p, type) ? p->types[type].ref : -1;
}

void sw_generic_infer_types(SwiftParser *p, SwGeneric *g, SwVal *args,
                                   unsigned nargs, int line, int *types) {
    if ((int)nargs != g->nparams)
        sw_die(line, "'%s' expects %d arguments, got %u", g->name,
               g->nparams, nargs);
    int bound[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) {
        types[k] = 0;
        bound[k] = 0;
    }
    for (int i = 0; i < g->nparams; i++) {
        int pat = sw_inference_pattern(p, g->ptypes[i]);
        if (pat >= 0 && p->types[pat].kind == SW_T_KEY_PATH) {
            sw_infer_bind(p, pat, args[i].type, bound, types, g->ntypes, g->tnames, g->name, line);
            continue;
        }
        if (!sw_is_param(p, pat)) continue;
        int k = p->types[pat].ref;
        int actual = args[i].type;
        if (sw_is_optional(p, g->ptypes[i])) {
            if (actual == -1) continue; /* nil leaves inference to another argument. */
            if (sw_is_optional(p, actual)) actual = p->types[actual].inner;
        } else if (pat != g->ptypes[i]) actual = sw_inference_pattern(p, actual);
        if (actual < 0 || actual == SW_TYPE_VOID)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
        int at = sw_generic_infer_actual(p, actual);
        if (!bound[k]) {
            types[k] = at;
            bound[k] = 1;
        } else if (types[k] != at) {
            sw_die(line,
                   "conflicting inferred types for generic parameter '%s' of '%s'",
                   g->tnames[k], g->name);
        }
    }
    /* An explicit result context can bind T in a factory returning T.
     * Argument inference takes precedence over contextual conversions. */
    int result = sw_generic_result_parameter(p, g->ret_type);
    int expected = p->expression_type;
    if (result >= 0 && result < g->ntypes && !bound[result] && expected >= 0 &&
        !sw_type_has_param(p, expected)) {
        if (p->types[expected].kind == SW_T_EFFECT_RESULT) expected = p->types[expected].inner;
        types[result] = expected;
        bound[result] = 1;
    }
    for (int k = 0; k < g->ntypes; k++)
        if (!bound[k])
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
    sw_check_generic_constraints(p, g->name, g->tnames, g->ntypes,
                                 g->nconstraints, g->constraints, types, line);
    sw_check_generic_equalities(p, g->name, g->neq, g->eq_lhs, g->eq_rhs,
                                types, g->ntypes, line);
}



/* S8a: infer type arguments from the concrete argument types and return the
 * memoized monomorphized instance, creating its core id on first use. */
SwFunc *sw_generic_instantiate(SwiftParser *p, SwGeneric *g, SwVal *args,
                                      unsigned nargs, int line) {
    int types[SW_MAX_GEN_PARAMS];
    sw_generic_infer_types(p, g, args, nargs, line, types);
    /* The callback ABI and success tag both depend on whether this
     * invocation can throw, even for identical generic result types. */
    int callback = g->rethrows_param - 1;
    int plain = -1;
    if (callback >= 0) {
        int expected = sw_subst_type(p, g->ptypes[callback], types, g->ntypes);
        SwType cb = p->types[expected];
        int ordinary = sw_type_intern(p, SW_T_CALLBACK, cb.ref, p->types[cb.inner].inner);
        if (args[callback].type == ordinary) plain = ordinary;
        else if (args[callback].type != expected) sw_die(line, "incompatible rethrows callback");
    }
    int gi = (int)(g - p->generics);
    for (int i = 0; i < p->gen_inst_count; i++) {
        if (p->gen_inst_generic[i] != gi) continue;
        if (callback >= 0 && p->gen_inst[i].ptypes[callback] != args[callback].type) continue;
        int same = 1;
        for (int k = 0; k < g->ntypes; k++)
            if (p->gen_inst_types[i][k] != types[k]) { same = 0; break; }
        if (same) return &p->gen_inst[i];
    }
    if (p->gen_inst_count == SW_MAX_GEN_INSTANCES)
        sw_die(line, "too many generic function instances (limit %d) in the S8a subset",
               SW_MAX_GEN_INSTANCES);
    if (g_cf.core_count >= MAX_CORES)
        sw_die(line, "too many functions for generic instantiation");
    int idx = p->gen_inst_count++;
    SwFunc *f = &p->gen_inst[idx];
    memset(f, 0, sizeof(*f));
    f->is_convenience = g->is_convenience;
    snprintf(f->name, sizeof(f->name), "%s", g->name);
    f->core = g_cf.core_count++;
    f->nparams = g->nparams;
    int flat = 0;
    for (int i = 0; i < g->nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", g->pnames[i]);
        int t = sw_subst_type(p, g->ptypes[i], types, g->ntypes);
        if (i == callback && plain >= 0) t = plain;
        f->ptypes[i] = t;
        flat += sw_value_arg_count(sw_type_nvals(p, t));
    }
    f->ret_type = sw_subst_type(p, g->ret_type, types, g->ntypes);
    if (plain >= 0) f->ret_type = p->types[f->ret_type].inner;
    f->flat_arity = flat;
    f->has_result = g->has_result;
    f->inout_mask = g->inout_mask;
    f->is_mutating = g->is_mutating;
    if (flat > MAX_CALL_ARGS)
        sw_die(line, "generic instance '%s' has too many flattened parameters",
               g->name);
    p->gen_inst_generic[idx] = gi;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_inst_types[idx][k] = k < g->ntypes ? types[k] : 0;
    return f;
}



int sw_parse_generic_type_args(SwiftParser *p, SwGenericType *gt,
                                      int line) {
    /* p->lex.t is '<'. */
    sw_next(&p->lex);
    int args[SW_MAX_GEN_PARAMS];
    int nargs = 0;
    for (;;) {
        if (nargs == SW_MAX_GEN_PARAMS)
            sw_die(line, "too many type arguments");
        int t = sw_parse_type(p);
        if (sw_type_has_param(p, t))
            sw_die(line,
                   "generic type argument containing a type parameter is not in the S8c subset");
        args[nargs++] = t;
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ">");
    if (nargs != gt->ntypes)
        sw_die(line, "generic type '%s' expects %d type arguments, got %d",
               gt->name, gt->ntypes, nargs);
    return sw_instantiate_generic_type(p, gt, args, nargs, line);
}



void sw_infer_bind(SwiftParser *p, int pat, int actual, int *bound,
                          int *types, int ntypes,
                          char tnames[SW_MAX_GEN_PARAMS][48],
                          const char *name, int line) {
    if (pat < 0) return;
    if (sw_is_param(p, pat)) {
        int k = p->types[pat].ref;
        if (k < 0 || k >= ntypes) return;
        if (actual < 0 || actual == SW_TYPE_VOID)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   tnames[k], name);
        actual = sw_generic_infer_actual(p, actual);
        if (!bound[k]) {
            types[k] = actual;
            bound[k] = 1;
        } else if (types[k] != actual) {
            sw_die(line,
                   "conflicting inferred types for generic parameter '%s' of '%s'",
                   tnames[k], name);
        }
        return;
    }
    if (p->types[pat].kind == SW_T_KEY_PATH && actual >= 0 && p->types[actual].kind == SW_T_KEY_PATH) {
        sw_infer_bind(p, p->types[pat].ref, p->types[actual].ref, bound, types, ntypes, tnames, name, line);
        sw_infer_bind(p, p->types[pat].inner, p->types[actual].inner, bound, types, ntypes, tnames, name, line);
        return;
    }
    if (p->types[pat].kind == SW_T_VALUE_ARRAY && actual >= 0 &&
        (sw_is_array(p, actual) || p->types[actual].kind == SW_T_VALUE_ARRAY))
        sw_infer_bind(p, p->types[pat].inner, sw_collection_element(p, actual), bound, types, ntypes, tnames, name, line);
    if ((p->types[pat].kind == SW_T_METATYPE || p->types[pat].kind == SW_T_KEYED_DECODING) &&
        actual >= 0 && p->types[actual].kind == p->types[pat].kind)
        sw_infer_bind(p, p->types[pat].inner, p->types[actual].inner, bound, types, ntypes, tnames, name, line);
    if (p->types[pat].kind == SW_T_OPTIONAL) {
        int inner_pat = p->types[pat].inner;
        if (sw_is_param(p, inner_pat)) {
            if (actual < 0 || actual == SW_TYPE_VOID)
                sw_die(line, "cannot infer generic type parameter for '%s'",
                       name);
            int actual_inner = sw_is_optional(p, actual)
                ? p->types[actual].inner : actual;
            actual_inner = sw_generic_infer_actual(p, actual_inner);
            sw_infer_bind(p, inner_pat, actual_inner, bound, types,
                          ntypes, tnames, name, line);
        }
    }
}



SwVal sw_generic_struct_construct(SwiftParser *p, SwGenericType *gt,
                                         int explicit_tid, int line) {
    if (gt->has_init) {
        if (explicit_tid < 0)
            sw_die(line, "explicit type arguments required for custom initializer of '%s'", gt->name);
        SwStruct *sd = &p->structs[p->types[explicit_tid].ref];
        if (!sd->initializers) sw_specialize_initializer(p, sd, gt, line);
        sw_expect_sym(p, "(");
        return sw_explicit_init(p, explicit_tid, 0, line);
    }
    SwVal args[SW_MAX_FIELDS];
    int has[SW_MAX_FIELDS];
    memset(has, 0, sizeof(has));
    memset(args, 0, sizeof(args));
    int next_field = 0;
    int nargs = 0;
    sw_expect_sym(p, "(");
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        for (;;) {
            if (nargs == SW_MAX_FIELDS)
                sw_die(line, "too many arguments to '%s'", gt->name);
            int idx = -1;
            SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
            if (p->lex.t.kind == SW_ID) {
                SwToken lab = p->lex.t;
                sw_next(&p->lex);
                if (sw_accept_sym(p, ":")) {
                    for (int f = 0; f < gt->nfields; f++)
                        if (!strcmp(gt->fields[f].name, lab.text)) { idx = f; break; }
                    if (idx < 0)
                        sw_die(lab.line, "struct '%s' has no field '%s'",
                               gt->name, lab.text);
                } else {
                    p->lex.pos = save.pos;
                    p->lex.line = save.line;
                    p->lex.t = save.t;
                }
            }
            if (idx < 0) idx = next_field;
            if (idx >= gt->nfields)
                sw_die(p->lex.t.line, "too many arguments to '%s'", gt->name);
            if (gt->fields[idx].is_let && gt->fields[idx].default_kind)
                sw_die(line, "cannot override constant field '%s'", gt->fields[idx].name);
            next_field = idx + 1;
            args[idx] = sw_expr(p, 1);
            has[idx] = 1;
            nargs++;
            if (!sw_accept_sym(p, ",")) break;
        }
    }
    sw_expect_sym(p, ")");
    for (int f = 0; f < gt->nfields; f++)
        if (!has[f] && !gt->fields[f].default_kind &&
            (gt->fields[f].is_let || !sw_is_optional(p, gt->fields[f].ftype)))
            sw_die(line, "missing field '%s' in '%s' initializer",
                   gt->fields[f].name, gt->name);
    int tid = explicit_tid;
    if (tid < 0) {
        int types[SW_MAX_GEN_PARAMS];
        int bound[SW_MAX_GEN_PARAMS];
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) { types[k] = 0; bound[k] = 0; }
        for (int f = 0; f < gt->nfields; f++)
            if (has[f]) sw_infer_bind(p, gt->fields[f].ftype, args[f].type, bound, types,
                          gt->ntypes, gt->tnames, gt->name, line);
        for (int k = 0; k < gt->ntypes; k++)
            if (!bound[k])
                sw_die(line,
                       "cannot infer generic type parameter '%s' for '%s'",
                       gt->tnames[k], gt->name);
        tid = sw_instantiate_generic_type(p, gt, types, gt->ntypes, line);
    }
    SwStruct *sd = &p->structs[p->types[tid].ref];
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = sd->type_id;
    out.n = sd->total_nvals;
    for (int f = 0; f < sd->nfields; f++) {
        SwVal cv = has[f] ? sw_convert(p, args[f], sd->fields[f].type, line)
                          : sw_struct_default(p, sd, f, line);
        int fn = sw_type_nvals(p, sd->fields[f].type);
        if (cv.n != fn)
            sw_die(line, "struct field has the wrong shape");
        cv = sw_copy_aggregate_field(p, cv, sd->fields[f].type, line);
        for (int j = 0; j < fn; j++)
            out.w[sd->field_off[f] + j] = cv.w[j];
    }
    return out;
}



SwVal sw_generic_class_construct(SwiftParser *p, SwGenericType *gt,
                                        int explicit_tid, int line) {
    SwVal args[64];
    unsigned nargs = 0;
    char labels[16][48] = {0};
    sw_labeled_args(p, args, &nargs, line, labels);
    SwGenMethod *chosen = &gt->init;
    int overload = -1;
    if (gt->has_init) {
        for (int i = -1; i < gt->nmethods; i++) {
            SwGenMethod *candidate = i < 0 ? &gt->init : &gt->methods[i];
            if (strcmp(candidate->name, "init") || candidate->nparams != (int)nargs) continue;
            unsigned j = 0;
            while (j < nargs && !strcmp(candidate->labels[j], labels[j])) j++;
            if (j == nargs) { chosen = candidate; overload = i; break; }
        }
        if (overload < 0 && chosen->nparams == (int)nargs)
            for (unsigned j = 0; j < nargs; j++)
                if (strcmp(chosen->labels[j], labels[j])) sw_die(line, "incorrect initializer label for '%s'", gt->name);
    }
    int tid = explicit_tid;
    if (tid < 0) {
        if (!gt->has_init) {
            if (nargs != 0)
                sw_die(line, "class '%s' has no init taking arguments", gt->name);
            sw_die(line, "cannot infer generic type arguments for '%s'",
                   gt->name);
        }
        int types[SW_MAX_GEN_PARAMS];
        int bound[SW_MAX_GEN_PARAMS];
        for (int k = 0; k < SW_MAX_GEN_PARAMS; k++) { types[k] = 0; bound[k] = 0; }
        if (chosen->is_generic) {
            SwGeneric *tg = &p->generics[chosen->gen_index];
            if ((int)nargs != tg->nparams)
                sw_die(line, "class '%s' init expects %d arguments, got %u",
                       gt->name, tg->nparams, nargs);
            for (unsigned i = 0; i < nargs; i++)
                sw_infer_bind(p, tg->ptypes[i], args[i].type, bound, types,
                              tg->ntypes, tg->tnames, "init", line);
            for (int k = 0; k < tg->ntypes; k++)
                if (!bound[k])
                    sw_die(line,
                           "cannot infer generic type parameter '%s' for '%s'",
                           tg->tnames[k], gt->name);
            sw_check_generic_constraints(p, "init", tg->tnames, tg->ntypes,
                                         tg->nconstraints, tg->constraints,
                                         types, line);
            sw_check_generic_equalities(p, "init", tg->neq, tg->eq_lhs,
                                        tg->eq_rhs, types, tg->ntypes, line);
        } else {
            if ((int)nargs != chosen->nparams)
                sw_die(line, "class '%s' init expects %d arguments, got %u",
                       gt->name, chosen->nparams, nargs);
            for (unsigned i = 0; i < nargs; i++)
                sw_infer_bind(p, chosen->ptypes[i], args[i].type, bound, types,
                              gt->ntypes, gt->tnames, gt->name, line);
            for (int k = 0; k < gt->ntypes; k++)
                if (!bound[k])
                    sw_die(line,
                           "cannot infer generic type parameter '%s' for '%s'",
                           gt->tnames[k], gt->name);
        }
        tid = sw_instantiate_generic_type(p, gt, types, gt->ntypes, line);
    }
    SwClass *cd = &p->classes[p->types[tid].ref];
    SwFunc *init = overload >= 0 ? &cd->methods[overload] : cd->has_init ? &cd->init : NULL;
    return sw_make_class_with_init(p, cd, init, args, nargs, line);
}



void sw_parse_protocol_constraints(SwiftParser *p, int *ncon,
                                          int constraints[SW_MAX_CONSTRAINTS],
                                          int line) {
    (void)line;
    for (;;) {
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected a protocol name in generic constraint");
        char pn[48];
        int pline = p->lex.t.line;
        cf_str_copy(pn, sizeof(pn), p->lex.t.text);
        sw_next(&p->lex);
        SwProtocol *pr = sw_protocol_requirement(p, pn, pline);
        if (!pr && (!strcmp(pn, "CodingKey") || !strcmp(pn, "Decodable") || !strcmp(pn, "Encodable") || !strcmp(pn, "Error") ||
                    !strcmp(pn, "StringProtocol") || !strcmp(pn, "FixedWidthInteger") || !strcmp(pn, "Sendable") || !strcmp(pn, "Hashable"))) {
            /* The first use may be a constraint before any conformances. */
            pr = sw_new_protocol(p, pn, pline);
        }
        if (!pr)
            sw_die(pline, "unknown protocol '%s' in generic constraint", pn);
        if (*ncon == SW_MAX_CONSTRAINTS)
            sw_die(pline, "too many protocol constraints");
        int pi = (int)(pr - p->protocols);
        int dup = 0;
        for (int i = 0; i < *ncon; i++)
            if (constraints[i] == pi) dup = 1;
        if (!dup) constraints[(*ncon)++] = pi;
        if (!sw_accept_sym(p, "&")) break;
    }
}



/* S8d: parse `<T, U, ...>` with optional `: P & Q` constraints. */
void sw_parse_type_param_list(SwiftParser *p, SwGeneric *g,
                                     const char *name, int line) {
    (void)name;
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ">"))
        sw_die(line, "generic function requires at least one type parameter");
    for (;;) {
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected a generic type parameter name");
        char tn[48];
        cf_str_copy(tn, sizeof(tn), p->lex.t.text);
        int tline = p->lex.t.line;
        sw_next(&p->lex);
        int ncon = 0;
        int con[SW_MAX_CONSTRAINTS];
        if (sw_accept_sym(p, ":"))
            sw_parse_protocol_constraints(p, &ncon, con, tline);
        if (g->ntypes == SW_MAX_GEN_PARAMS)
            sw_die(tline,
                   "generic functions support at most %d type parameters in the S8a subset",
                   SW_MAX_GEN_PARAMS);
        for (int i = 0; i < g->ntypes; i++)
            if (!strcmp(g->tnames[i], tn))
                sw_die(tline, "duplicate generic type parameter '%s'", tn);
        int idx = g->ntypes++;
        snprintf(g->tnames[idx], sizeof(g->tnames[0]), "%s", tn);
        g->nconstraints[idx] = ncon;
        for (int i = 0; i < ncon; i++) g->constraints[idx][i] = con[i];
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ">");
}



static void sw_parse_where_clause(SwiftParser *p, int ntypes, int first_new,
                                  int nconstraints[SW_MAX_GEN_PARAMS],
                                  int constraints[SW_MAX_GEN_PARAMS][SW_MAX_CONSTRAINTS],
                                  int *neq, int *eq_lhs, int *eq_rhs, int line) {
    if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")))
        return;
    sw_next(&p->lex);
    for (;;) {
        if (!(p->lex.t.kind == SW_ID ||
              (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "["))))
            sw_die(p->lex.t.line,
                   "expected a generic type pattern after 'where'");
        int lhs = sw_parse_type(p);
        if (sw_accept_sym(p, ":")) {
            if (p->types[lhs].kind != SW_T_PARAM ||
                p->types[lhs].ref < 0 || p->types[lhs].ref >= ntypes)
                sw_die(line,
                       "where protocol constraints must start with a generic type parameter");
            int k = p->types[lhs].ref;
            sw_parse_protocol_constraints(p, &nconstraints[k], constraints[k], line);
        } else if (sw_accept_sym(p, "==")) {
            if (*neq == SW_MAX_GEN_EQS)
                sw_die(line, "too many where equality constraints");
            int rhs = sw_parse_type(p);
            /* Members may specialize enclosing parameters, but a new
             * parameter must remain independently generic in Swift 6. */
            int left = sw_is_param(p, lhs) && p->types[lhs].ref >= first_new;
            int right = sw_is_param(p, rhs) && p->types[rhs].ref >= first_new;
            if (lhs != rhs && (left || right) &&
                sw_is_param(p, lhs) && sw_is_param(p, rhs))
                sw_die(line, "same-type requirement makes generic parameters equivalent");
            if ((left && !sw_type_has_param(p, rhs)) ||
                (right && !sw_type_has_param(p, lhs)))
                sw_die(line, "same-type requirement makes generic parameter non-generic");
            eq_lhs[*neq] = lhs;
            eq_rhs[*neq] = rhs;
            (*neq)++;
        } else {
            sw_die(line,
                   "where clauses support 'T: P' or 'T.Assoc == Type' constraints");
        }
        if (!sw_accept_sym(p, ",")) break;
    }
}



void sw_declare_generic_method(SwiftParser *p, SwFunc *m,
                                      const char *name, int owner_kind,
                                      int owner_index, int method_index,
                                      int is_mutating, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        sw_die(line, "too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", name);
    g->line = line;
    g->owner_kind = owner_kind;
    g->owner_index = owner_index;
    g->method_index = method_index;
    g->is_mutating = is_mutating;
    if (owner_kind == 1 && name[0] == '$') {
        g->owner_kind = 0;
        g->static_owner = p->structs[owner_index].type_id;
    }
    sw_parse_type_param_list(p, g, name, line);
    p->generic_decl = gi;
    int allowed = p->inout_allowed;
    p->inout_allowed = owner_kind == SW_GENERIC_ACTOR && !(g_cf.cli_flags & CLI_VERILOG) ? 2 : 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    p->inout_allowed = allowed;
    sw_parse_where_clause(p, g->ntypes, 0, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++) {
            if (sw_infers_parameter(p, ptypes[i], k)) used = 1;
        }
        if (!used)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], name);
    }
    sw_store_callable(m, name, 0, params, ptypes, nparams, ret_type, 0);
    m->is_generic = 1;
    m->gen_index = gi;
    m->is_mutating = is_mutating;
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->has_result = p->sig_has_result;
    g->inout_mask = p->sig_inout_mask;
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    p->generic_count++;
}



void sw_parse_gen_method(SwiftParser *p, SwGenMethod *gm,
                                const char *mname, int is_mutating, int line) {
    memset(gm, 0, sizeof(*gm));
    snprintf(gm->name, sizeof(gm->name), "%s", mname);
    gm->is_mutating = is_mutating;
    gm->line = line;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        /* S11b: replay this header when the enclosing generic type is
         * instantiated so outer parameters resolve to concrete types. */
        gm->is_generic = 1;
        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
        gm->sig_pos = save.pos;
        gm->sig_line = save.line;
        gm->sig_tok = save.t;
        while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{"))) {
            if (p->lex.t.kind == SW_EOF)
                sw_die(line, "unterminated generic method '%s'", mname);
            sw_next(&p->lex);
        }
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    sw_template_signature(p, gm, line);
    if (p->generic_type_decl >= 0) {
        SwGenericType *gt = &p->gen_types[p->generic_type_decl];
        sw_parse_where_clause(p, gt->ntypes, gt->ntypes, gt->nconstraints,
                              gt->constraints, &gt->neq, gt->eq_lhs, gt->eq_rhs,
                              line);
    } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
        sw_die(p->lex.t.line, "generic constraints are not in the S8a subset");
    }
    if (is_mutating && p->types[gm->ret_type].kind == SW_T_EFFECT_RESULT)
        sw_die(line, "effectful mutating generic methods are unsupported");
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    gm->body_pos = body.pos;
    gm->body_line = body.line;
    gm->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}



/* S13a: parse a generic initializer inside a generic class template. The
 * initializer's own parameters are appended after the enclosing type's
 * parameters, so constructor calls can infer both groups together before
 * replaying the header against the concrete outer arguments. */
void sw_declare_generic_init_template(SwiftParser *p, SwGenericType *gt,
                                             SwGenMethod *gm, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        sw_die(line, "too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "init");
    g->line = line;
    g->owner_kind = 4;
    g->owner_index = p->generic_type_decl;
    g->method_index = -1;
    g->ntypes = gt->ntypes;
    for (int k = 0; k < gt->ntypes; k++) {
        snprintf(g->tnames[k], sizeof(g->tnames[k]), "%s", gt->tnames[k]);
        g->nconstraints[k] = gt->nconstraints[k];
        for (int c = 0; c < gt->nconstraints[k]; c++)
            g->constraints[k][c] = gt->constraints[k][c];
    }
    SwSave sig = {p->lex.pos, p->lex.line, p->lex.t};
    sw_parse_type_param_list(p, g, "init", line);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, gt->ntypes, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = gt->ntypes; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++) {
            if (sw_infers_parameter(p, ptypes[i], k)) used = 1;
        }
        if (!used)
            sw_die(line, "cannot infer generic type parameter '%s' for 'init'",
                   g->tnames[k]);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->has_result = p->sig_has_result;
    g->inout_mask = p->sig_inout_mask;
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    memset(gm, 0, sizeof(*gm));
    snprintf(gm->name, sizeof(gm->name), "init");
    gm->is_generic = 1;
    gm->gen_index = gi;
    gm->nparams = g->nparams;
    memcpy(gm->labels, g->param_labels, sizeof(gm->labels));
    if (g->has_result) sw_die(line, "init cannot declare a return type");
    if (p->types[ret_type].kind == SW_T_EFFECT_RESULT && (p->types[ret_type].ref & SW_ASYNC))
        sw_die(line, "async class initializers are unsupported");
    gm->nouter = gt->ntypes;
    gm->line = line;
    gm->sig_pos = sig.pos;
    gm->sig_line = sig.line;
    gm->sig_tok = sig.t;
    p->generic_count++;
}



static void sw_defer_template_method(SwiftParser *p, SwGenMethod *gm, int line) {
    gm->pending_signature = 1;
    gm->line = line;
    gm->sig_pos = p->lex.pos;
    gm->sig_line = p->lex.line;
    gm->sig_tok = p->lex.t;
    sw_parse_generic_skip(p);
}

void sw_parse_generic_type_body(SwiftParser *p, SwGenericType *gt) {
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int setter = sw_member_access(p);
        if (p->lex.t.kind == SW_EOF)
            sw_die(gt->line, "unterminated generic type '%s'", gt->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &gt->naliases, gt->alias_names,
                               gt->alias_types, SW_MAX_TYPEALIASES);
            continue;
        }
        if (gt->kind == 1 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "static")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            int function = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func");
            if (!function && (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")))
                sw_die(line, "expected static func or computed var in generic struct");
            sw_next(&p->lex);
            if (gt->nmethods == SW_MAX_STRUCT_METHODS) sw_die(line, "too many generic struct members");
            SwGenMethod *gm = &gt->methods[gt->nmethods];
            /* Keep static members out of instance and protocol lookup. */
            if (p->lex.t.kind != SW_ID ||
                snprintf(gm->name, sizeof(gm->name), "$%s", p->lex.t.text) >= (int)sizeof(gm->name))
                sw_die(line, "expected a static member name");
            for (int j = 0; j < gt->nmethods; j++)
                if (!strcmp(gt->methods[j].name, gm->name) && (!function || gt->methods[j].is_getter))
                    sw_die(line, "duplicate static member '%s'", p->lex.t.text);
            gt->nmethods++;
            gm->line = line;
            sw_next(&p->lex);
            if (function) {
                sw_defer_template_method(p, gm, line);
                continue;
            } else {
                gm->is_getter = 1;
                sw_expect_sym(p, ":");
                gm->ret_type = sw_parse_type(p);
                gm->has_result = 1;
            }
            gm->body_pos = p->lex.pos;
            gm->body_line = p->lex.line;
            gm->body_tok = p->lex.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (gt->kind == 2) {
            int is_mutating = 0;
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
                is_mutating = 1;
                sw_next(&p->lex);
                if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                    sw_die(p->lex.t.line,
                           "expected 'func' after 'mutating' in generic enum '%s'",
                           gt->name);
            }
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
                int mline = p->lex.t.line;
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    sw_die(mline, "expected a generic enum method name");
                char mname[48];
                cf_str_copy(mname, sizeof(mname), p->lex.t.text);
                sw_next(&p->lex);
                for (int i = 0; i < gt->nmethods; i++)
                    if (!strcmp(gt->methods[i].name, mname))
                        sw_die(mline, "duplicate method '%s'", mname);
                if (gt->nmethods == SW_MAX_METHODS)
                    sw_die(mline, "too many methods in generic type '%s'", gt->name);
                SwGenMethod *gm = &gt->methods[gt->nmethods++];
                sw_parse_gen_method(p, gm, mname, is_mutating, mline);
                continue;
            }
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")))
                sw_die(p->lex.t.line, "expected case or func in generic enum '%s'",
                       gt->name);
            sw_next(&p->lex);
            for (;;) {
                if (p->lex.t.kind != SW_ID)
                    sw_die(p->lex.t.line, "expected an enum case name");
                char cname[48];
                cf_str_copy(cname, sizeof(cname), p->lex.t.text);
                int cline = p->lex.t.line;
                sw_next(&p->lex);
                for (int i = 0; i < gt->ncases; i++)
                    if (!strcmp(gt->cases[i].name, cname))
                        sw_die(cline, "duplicate enum case '%s'", cname);
                if (gt->ncases == SW_MAX_ENUM_CASES)
                    sw_die(cline, "too many enum cases");
                SwGenCase *gc = &gt->cases[gt->ncases];
                memset(gc, 0, sizeof(*gc));
                gc->value = gt->ncases;
                snprintf(gc->name, sizeof(gc->name), "%s", cname);
                gt->ncases++;
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                    sw_next(&p->lex);
                    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                        if (gc->nfields == SW_MAX_FIELDS)
                            sw_die(cline, "too many payload fields in '%s'", cname);
                        SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                        char label[32] = "";
                        if (p->lex.t.kind == SW_ID) {
                            SwToken lab = p->lex.t;
                            sw_next(&p->lex);
                            if (sw_accept_sym(p, ":")) {
                                if (strcmp(lab.text, "_") != 0)
                                    cf_str_copy(label, sizeof(label), lab.text);
                            } else {
                                p->lex.pos = save.pos;
                                p->lex.line = save.line;
                                p->lex.t = save.t;
                            }
                        }
                        int ft = sw_parse_type(p);
                        int fi = gc->nfields++;
                        snprintf(gc->field_names[fi], sizeof(gc->field_names[fi]), "%s", label);
                        gc->field_types[fi] = ft;
                        if (!sw_accept_sym(p, ",")) break;
                    }
                    sw_expect_sym(p, ")");
                }
                if (!sw_accept_sym(p, ",")) break;
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (gt->kind == 1 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            if (gt->nstruct_inits == SW_MAX_STRUCT_METHODS) sw_die(p->lex.line, "too many struct initializers");
            gt->struct_inits[gt->nstruct_inits++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            gt->has_init = 1;
            sw_skip_definition(p);
            continue;
        }
        if (gt->kind == 3 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "deinit")) {
            if (gt->deinit_body.line) sw_die(p->lex.line, "duplicate deinit in generic class '%s'", gt->name);
            sw_next(&p->lex);
            gt->deinit_body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            p->has_deinit = 1;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (gt->kind == 3 && p->lex.t.kind == SW_ID &&
            !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            sw_next(&p->lex);
            if (gt->has_init && gt->nmethods == SW_MAX_METHODS)
                sw_die(iline, "too many initializers in generic class '%s'", gt->name);
            SwGenMethod *gm = gt->has_init ? &gt->methods[gt->nmethods] : &gt->init;
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                sw_declare_generic_init_template(p, gt, gm, iline);
            } else {
                memset(gm, 0, sizeof(*gm));
                strcpy(gm->name, "init");
                gm->line = iline;
                sw_template_signature(p, gm, iline);
                if (gm->has_result) sw_die(iline, "init cannot declare a return type");
                if (p->types[gm->ret_type].kind == SW_T_EFFECT_RESULT &&
                    (p->types[gm->ret_type].ref & SW_ASYNC))
                    sw_die(iline, "async class initializers are unsupported");
                SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
                gm->body_pos = body.pos;
                gm->body_line = body.line;
                gm->body_tok = body.t;
                sw_skip_block(p);
                (void)sw_accept_sym(p, ";");
            }
            if (gt->has_init) {
                for (int i = -1; i < gt->nmethods; i++) {
                    SwGenMethod *other = i < 0 ? &gt->init : &gt->methods[i];
                    if (!strcmp(other->name, "init") && other->nparams == gm->nparams &&
                        !memcmp(other->labels, gm->labels, gm->nparams * sizeof(gm->labels[0])))
                        sw_die(iline, "duplicate init in generic class '%s'", gt->name);
                }
                gt->nmethods++;
            }
            gt->has_init = 1;
            continue;
        }
        int is_mutating = 0;
        if (gt->kind != 3 && p->lex.t.kind == SW_ID &&
            !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                sw_die(p->lex.t.line,
                       "expected 'func' after 'mutating' in generic type '%s'",
                       gt->name);
        }
        if (gt->kind == 3 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "subscript")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (gt->nmethods == SW_MAX_METHODS || strcmp(p->lex.t.text, "(") || setter != SW_SET_DEFAULT)
                sw_die(line, "unsupported generic class subscript");
            for (int i = 0; i < gt->nmethods; i++)
                if (!strcmp(gt->methods[i].name, "[]")) sw_die(line, "duplicate class subscript");
            SwGenMethod *gm = &gt->methods[gt->nmethods++];
            strcpy(gm->name, "[]");
            sw_defer_template_method(p, gm, line);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(mline, "expected a generic type method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            if (gt->nmethods == (gt->kind == 1 ? SW_MAX_STRUCT_METHODS : SW_MAX_METHODS))
                sw_die(mline, "too many methods in generic type '%s'", gt->name);
            SwGenMethod *gm = &gt->methods[gt->nmethods++];
            cf_str_copy(gm->name, sizeof(gm->name), mname);
            gm->is_mutating = is_mutating;
            sw_defer_template_method(p, gm, mline);
            continue;
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            int is_let = !strcmp(p->lex.t.text, "let");
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(fline, "expected a field name");
            char fname[48];
            cf_str_copy(fname, sizeof(fname), p->lex.t.text);
            sw_next(&p->lex);
            for (int i = 0; i < gt->nfields; i++)
                if (!strcmp(gt->fields[i].name, fname))
                    sw_die(fline, "duplicate field '%s'", fname);
            if (gt->nfields == SW_MAX_FIELDS)
                sw_die(fline, "too many fields in generic type '%s'", gt->name);
            if (gt->kind == 3 && p->imports_foundation && sw_accept_sym(p, "=")) {
                if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "NSLock") &&
                    strcmp(p->lex.t.text, "NSRecursiveLock")))
                    sw_die(fline, "expected a lock constructor or an explicit generic field type");
                SwGenField *field = &gt->fields[gt->nfields++];
                strcpy(field->name, fname);
                field->ftype = sw_named_type(p, p->lex.t.text);
                field->is_let = is_let;
                field->private_set = setter == SW_SET_PRIVATE;
                if (setter == SW_SET_FILE) field->setter_file = sw_source_file(fline);
                field->default_kind = SW_FIELD_INIT;
                sw_next(&p->lex);
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
                (void)sw_accept_sym(p, ";");
                continue;
            }
            sw_expect_sym(p, ":");
            SwGenField *field = &gt->fields[gt->nfields];
            SwLexer look = p->lex;
            if (look.t.kind == SW_ID) sw_next(&look);
            int ftype = -1;
            if (p->lex.t.kind == SW_ID && look.t.kind == SW_SYM && !strcmp(look.t.text, "<") &&
                !sw_gen_type_find(p, p->lex.t.text) && sw_named_type(p, p->lex.t.text) < 0) {
                /* A generic field may use a template declared in a later file. */
                field->application = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
                p->lex = look;
                int depth = 1;
                sw_next(&p->lex);
                while (depth) {
                    if (p->lex.t.kind == SW_EOF) sw_die(fline, "unterminated type application");
                    if (sw_accept_sym(p, "<")) depth++;
                    else if (sw_accept_sym(p, ">")) depth--;
                    else sw_next(&p->lex);
                }
                while (sw_accept_sym(p, "?") || sw_accept_sym(p, "!")) {}
            } else ftype = sw_stored_type(p, &field->deferred, fname);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
                if (setter != SW_SET_DEFAULT) sw_die(fline, "read-only property has no setter");
                if (is_let) sw_die(fline, "computed property requires var");
                if (gt->nmethods == (gt->kind == 1 ? SW_MAX_STRUCT_METHODS : SW_MAX_METHODS))
                    sw_die(fline, "too many generic type methods");
                for (int j = 0; j < gt->nmethods; j++)
                    if (!strcmp(gt->methods[j].name, fname)) sw_die(fline, "duplicate member '%s'", fname);
                SwGenMethod *gm = &gt->methods[gt->nmethods++];
                strcpy(gm->name, fname);
                gm->is_getter = gm->has_result = 1;
                gm->line = fline;
                gm->ret_type = ftype;
                if (ftype < 0) gm->result_field = *field;
                memset(field, 0, sizeof(*field));
                gm->body_pos = p->lex.pos;
                gm->body_line = p->lex.line;
                gm->body_tok = p->lex.t;
                sw_skip_block(p);
                (void)sw_accept_sym(p, ";");
                continue;
            }
            if (gt->kind == 3 && sw_accept_sym(p, "=")) {
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "nil"))
                    sw_die(fline, "expected nil as generic class field default");
                field->default_kind = SW_ID;
                sw_next(&p->lex);
            }
            int fi = gt->nfields++;
            snprintf(gt->fields[fi].name, sizeof(gt->fields[fi].name), "%s", fname);
            gt->fields[fi].ftype = ftype;
            gt->fields[fi].is_let = is_let;
            field->private_set = setter == SW_SET_PRIVATE;
            if (setter == SW_SET_FILE) field->setter_file = sw_source_file(fline);
            if (gt->kind == 1 && sw_accept_sym(p, "=")) {
                if (field->application.line && !strcmp(field->application.t.text, "Set") &&
                    sw_accept_sym(p, "[")) {
                    sw_expect_sym(p, "]");
                    field->default_kind = SW_SYM;
                    (void)sw_accept_sym(p, ";");
                    continue;
                }
                sw_contextual_number(&p->lex.t, ftype);
                if (!((ftype == SW_TYPE_DOUBLE && p->lex.t.kind == SW_DOUBLE) ||
                      (ftype == SW_TYPE_INT && p->lex.t.kind == SW_INT)))
                    sw_die(fline, "expected a numeric literal matching the generic field type");
                field->default_kind = p->lex.t.kind;
                field->default_value = p->lex.t.value;
                sw_next(&p->lex);
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        sw_die(p->lex.t.line, "expected a field, init or func in generic type '%s'",
               gt->name);
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    if (gt->kind == 3 && gt->nfields > 0 && !gt->has_init)
        sw_die(gt->line, "class '%s' requires an explicit init", gt->name);
}



void sw_declare_generic_type(SwiftParser *p, int kind, const char *name,
                                    int line) {
    if (p->gen_type_count == SW_MAX_GEN_TYPES)
        sw_die(line, "too many generic types");
    if (sw_gen_type_find(p, name))
        sw_die(line, "duplicate type '%s'", name);
    int gi = p->gen_type_count;
    SwGenericType *gt = &p->gen_types[gi];
    memset(gt, 0, sizeof(*gt));
    snprintf(gt->name, sizeof(gt->name), "%s", name);
    gt->outer_scope = p->type_scope;
    gt->kind = kind;
    gt->line = line;
    SwGeneric tmp;
    memset(&tmp, 0, sizeof(tmp));
    sw_parse_type_param_list(p, &tmp, name, line);
    const char *kind_name = kind == 1 ? "struct" : kind == 2 ? "enum" : "class";
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, gt->protos, &gt->nproto, kind_name, name, line);
    for (int i = 0; i < gt->nproto; i++) {
        const char *proto = p->protocols[gt->protos[i]].name;
        if (!strcmp(proto, "AsyncSequence") || !strcmp(proto, "AsyncIteratorProtocol"))
            sw_die(line, "%s requires a concrete struct in this subset", proto);
    }
    gt->ntypes = tmp.ntypes;
    for (int i = 0; i < tmp.ntypes; i++) {
        snprintf(gt->tnames[i], sizeof(gt->tnames[i]), "%s", tmp.tnames[i]);
        gt->nconstraints[i] = tmp.nconstraints[i];
        for (int k = 0; k < tmp.nconstraints[i]; k++)
            gt->constraints[i][k] = tmp.constraints[i][k];
    }
    p->gen_type_count++;
    p->generic_type_decl = gi;
    sw_parse_where_clause(p, gt->ntypes, 0, gt->nconstraints,
                          gt->constraints, &gt->neq, gt->eq_lhs, gt->eq_rhs,
                          line);
    sw_parse_generic_type_body(p, gt);
    p->generic_type_decl = -1;
}



int sw_subst_protocol_type(SwiftParser *p, int t, int naliases,
                                  char alias_names[SW_MAX_TYPEALIASES][48],
                                  int *alias_types, int line) {
    if (t < 0) return t;
    if (p->types[t].kind == SW_T_EFFECT_RESULT) {
        int inner = sw_subst_protocol_type(p, p->types[t].inner, naliases, alias_names, alias_types, line);
        return sw_type_intern(p, SW_T_EFFECT_RESULT, p->types[t].ref, inner);
    }
    if (p->types[t].kind == SW_T_OPTIONAL) {
        int inner = sw_subst_protocol_type(p, p->types[t].inner, naliases,
                                           alias_names, alias_types, line);
        return sw_type_intern(p, SW_T_OPTIONAL, 0, inner);
    }
    if (p->types[t].kind == SW_T_ASSOC) {
        int proto = p->types[t].ref;
        int ai = p->types[t].inner;
        if (proto < 0 || proto >= p->protocol_count)
            sw_die(line, "internal: bad associated type reference");
        const char *aname = p->protocols[proto].assoc_names[ai];
        for (int i = 0; i < naliases; i++)
            if (!strcmp(alias_names[i], aname)) return alias_types[i];
        sw_die(line, "missing implementation of associated type '%s'", aname);
    }
    return t;
}



int sw_assoc_pattern_candidate(SwiftParser *p, int pat, int proto,
                                      int ai, int actual, int *out) {
    if (pat < 0) return 0;
    SwType *pt = &p->types[pat];
    if (pt->kind == SW_T_ASSOC) {
        if (pt->ref == proto && pt->inner == ai) {
            *out = actual;
            return 1;
        }
        return 0;
    }
    if (pt->kind == SW_T_OPTIONAL && actual >= 0 &&
        p->types[actual].kind == SW_T_OPTIONAL)
        return sw_assoc_pattern_candidate(p, pt->inner, proto, ai,
                                          p->types[actual].inner, out);
    return 0;
}



/* S11b: infer missing associatedtype aliases for a conformer from protocol
 * property and method requirement signatures before conformance validation. */
SwFunc *sw_find_getter(SwFunc *methods, int count, const char *name) {
    for (int i = 0; i < count; i++)
        if (methods[i].is_getter && !strcmp(methods[i].name, name)) return &methods[i];
    return NULL;
}

void sw_infer_conformer_associatives(SwiftParser *p, const char *kind,
                                            const char *name, SwFunc *methods, char (*labels)[16][48],
                                            int nmethods, SwField *fields,
                                            int nfields, int *protos,
                                            int nproto, int *naliases,
                                            char alias_names[SW_MAX_TYPEALIASES][48],
                                            int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        int proto = protos[pi];
        SwProtocol *pr = &p->protocols[proto];
        for (int ai = 0; ai < pr->nassocs; ai++) {
            const char *aname = pr->assoc_names[ai];
            int have = 0;
            for (int k = 0; k < *naliases; k++)
                if (!strcmp(alias_names[k], aname)) { have = 1; break; }
            if (have) continue;
            int inferred = -1;
            for (int ri = 0; ri < pr->nmethods; ri++) {
                SwFunc *req = &pr->methods[ri];
                if (req->extension_only) continue;
                if (req->is_generic) continue;
                int mi = sw_protocol_witness(pr, req, methods, labels, nmethods);
                if (mi < 0) continue;
                SwFunc *got = &methods[mi];
                if (got->is_generic) continue;
                for (int k = 0; k < req->nparams; k++) {
                    int cand;
                    if (sw_assoc_pattern_candidate(p, req->ptypes[k], proto,
                                                   ai, got->ptypes[k], &cand)) {
                        if (inferred >= 0 && inferred != cand)
                            sw_die(line,
                                   "associated type '%s' is inferred inconsistently for %s '%s'",
                                   aname, kind, name);
                        inferred = cand;
                    }
                }
                int cand;
                if (sw_assoc_pattern_candidate(p, req->ret_type, proto, ai,
                                               got->ret_type, &cand)) {
                    if (inferred >= 0 && inferred != cand)
                        sw_die(line,
                               "associated type '%s' is inferred inconsistently for %s '%s'",
                               aname, kind, name);
                    inferred = cand;
                }
            }
            for (int ri = 0; ri < pr->nprops; ri++) {
                SwProtoProp *req = &pr->props[ri];
                if (req->extension_only) continue;
                int fi = -1;
                for (int k = 0; k < nfields; k++)
                    if (!strcmp(fields[k].name, req->name)) { fi = k; break; }
                SwFunc *getter = sw_find_getter(methods, nmethods, req->name);
                if (fi < 0 && !getter) continue;
                int witness = fi >= 0 ? fields[fi].type : getter->ret_type;
                int cand;
                if (sw_assoc_pattern_candidate(p, req->type, proto, ai, witness, &cand)) {
                    if (inferred >= 0 && inferred != cand)
                        sw_die(line,
                               "associated type '%s' is inferred inconsistently for %s '%s'",
                               aname, kind, name);
                    inferred = cand;
                }
            }
            if (inferred >= 0) {
                if (*naliases == SW_MAX_TYPEALIASES)
                    sw_die(line, "too many typealiases");
                snprintf(alias_names[*naliases], sizeof(alias_names[0]), "%s",
                         aname);
                alias_types[*naliases] = inferred;
                (*naliases)++;
            }
        }
    }
}



int sw_generic_constraints_equal(const SwGeneric *a, const SwGeneric *b,
                                        int k) {
    if (a->nconstraints[k] != b->nconstraints[k]) return 0;
    for (int i = 0; i < a->nconstraints[k]; i++) {
        int found = 0;
        for (int j = 0; j < b->nconstraints[k]; j++)
            if (a->constraints[k][i] == b->constraints[k][j]) found = 1;
        if (!found) return 0;
    }
    return 1;
}



/* S13b: compare a protocol extension default's generic signature directly
 * with the generic requirement template. */
int sw_generic_templates_equal(const SwGeneric *a, const SwGeneric *b) {
    if (a->ntypes != b->ntypes || a->nparams != b->nparams ||
        a->ret_type != b->ret_type || a->inout_mask != b->inout_mask)
        return 0;
    for (int k = 0; k < a->nparams; k++)
        if (a->ptypes[k] != b->ptypes[k]) return 0;
    for (int k = 0; k < a->ntypes; k++)
        if (!sw_generic_constraints_equal(a, b, k)) return 0;
    if (a->neq != b->neq) return 0;
    for (int i = 0; i < a->neq; i++)
        if (a->eq_lhs[i] != b->eq_lhs[i] || a->eq_rhs[i] != b->eq_rhs[i])
            return 0;
    return 1;
}



/* S13b: check that a conformer's generic method matches a generic protocol
 * requirement after substituting the protocol's associated-type aliases. */
int sw_generic_requirement_matches(SwiftParser *p, const SwGeneric *req,
                                          const SwGeneric *got, int naliases,
                                          char alias_names[SW_MAX_TYPEALIASES][48],
                                          int *alias_types, int line) {
    if (req->ntypes != got->ntypes || req->nparams != got->nparams ||
        req->inout_mask != got->inout_mask)
        return 0;
    int rret = sw_subst_protocol_type(p, req->ret_type, naliases, alias_names,
                                      alias_types, line);
    if (got->ret_type != rret) return 0;
    for (int k = 0; k < req->nparams; k++) {
        int rpt = sw_subst_protocol_type(p, req->ptypes[k], naliases,
                                         alias_names, alias_types, line);
        if (got->ptypes[k] != rpt) return 0;
    }
    for (int k = 0; k < req->ntypes; k++)
        if (!sw_generic_constraints_equal(req, got, k)) return 0;
    if (req->neq != got->neq) return 0;
    for (int i = 0; i < req->neq; i++) {
        int rl = sw_subst_protocol_type(p, req->eq_lhs[i], naliases,
                                        alias_names, alias_types, line);
        int rr = sw_subst_protocol_type(p, req->eq_rhs[i], naliases,
                                        alias_names, alias_types, line);
        if (got->eq_lhs[i] != rl || got->eq_rhs[i] != rr) return 0;
    }
    return 1;
}



void sw_validate_conformance(SwiftParser *p, const char *kind,
                                    const char *name, SwFunc *methods, char (*labels)[16][48], int nmethods,
                                    int *protos, int nproto, int naliases,
                                    char alias_names[SW_MAX_TYPEALIASES][48],
                                    int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        SwProtocol *pr = &p->protocols[protos[pi]];
        for (int k = 0; k < pr->nbindings; k++) {
            /* Refinements retain an associated type and are checked below. */
            if (p->types[pr->binding_types[k]].kind == SW_T_ASSOC) continue;
            int j = 0;
            while (j < naliases && strcmp(alias_names[j], pr->binding_names[k])) j++;
            if (j == naliases || alias_types[j] != pr->binding_types[k])
                sw_die(line, "%s '%s' violates same-type constraint for '%s'",
                       kind, name, pr->binding_names[k]);
        }
        for (int ai = 0; ai < pr->nassocs; ai++) {
            int found = -1;
            for (int k = 0; k < naliases; k++)
                if (!strcmp(alias_names[k], pr->assoc_names[ai])) { found = k; break; }
            if (found < 0)
                sw_die(line,
                       "%s '%s' does not implement protocol '%s' associated type '%s'",
                       kind, name, pr->name, pr->assoc_names[ai]);
            if (!strcmp(pr->name, "Identifiable") && !strcmp(pr->assoc_names[ai], "ID") &&
                !sw_hashable_field(p, alias_types[found]))
                sw_die(line, "Identifiable requires a supported Hashable ID");
            if (pr->projections[ai].member[0]) {
                const char *member = pr->projections[ai].member;
                int expected = pr->projections[ai].type - 1;
                if (expected < 0) {
                    for (int j = 0; j < naliases; j++)
                        if (!strcmp(alias_names[j], pr->projections[ai].target)) expected = alias_types[j];
                }
                if (expected < 0 || sw_find_alias_type(p, alias_types[found], member) != expected)
                    sw_die(line, "associated type '%s' has the wrong %s type", pr->assoc_names[ai], member);
            }
            for (int c = 0; c < pr->assoc_count[ai]; c++) {
                int constraint = pr->assoc_proto[ai][c];
                if (!sw_type_conforms(p, alias_types[found], constraint))
                    sw_die(line, "%s '%s' associated type '%s' does not conform to protocol '%s'",
                           kind, name, pr->assoc_names[ai], p->protocols[constraint].name);
            }
        }
        for (int ri = 0; ri < pr->nself_projections; ri++) {
            const char *base = pr->self_projections[ri].base, *member = pr->self_projections[ri].member;
            int j = 0;
            while (j < naliases && strcmp(alias_names[j], base)) j++;
            int projected = j == naliases ? -1 : sw_find_alias_type(p, alias_types[j], member);
            if (projected < 0 || projected != sw_named_type(p, name))
                sw_die(line, "'%s' requires %s.%s == Self", pr->name, base, member);
        }
        for (SwInitializer *req = pr->init_requirements; req; req = req->next) {
            SwStruct *sd = sw_struct_find(p, name);
            SwEnum *en = sw_enum_find(p, name);
            SwInitializer *impl = sd ? sd->initializers : en ? en->initializers : NULL;
            for (; impl; impl = impl->next) {
                if (req->nparams != impl->nparams || (impl->failable && !req->failable) ||
                    (impl->throwing && (!req->throwing || (req->error_type && req->error_type != impl->error_type))))
                    continue;
                int j = 0;
                for (; j < req->nparams; j++) {
                    int type = sw_subst_protocol_type(p, req->types[j], naliases, alias_names, alias_types, line);
                    if (type != impl->types[j] || strcmp(req->labels[j], impl->labels[j])) break;
                }
                if (j == req->nparams) break;
            }
            if (!impl) sw_die(line, "%s '%s' lacks matching initializer for '%s'", kind, name, pr->name);
        }
        for (int ri = 0; ri < pr->nstatic_requirements; ri++) {
            char qualified[SW_FUNCTION_NAME_SIZE];
            sw_static_name(qualified, sizeof(qualified), name, &pr->static_requirements[ri].t);
            if (pr->static_property[ri]) {
                int type = sw_subst_protocol_type(p, pr->static_property[ri] - 1, naliases, alias_names, alias_types, line);
                int owner = sw_named_type(p, name);
                SwStaticLet *item = sw_static_let(p, owner, pr->static_requirements[ri].t.text);
                if (item && item->type == type) continue;
                unsigned k = 0;
                for (; k < p->func_count; k++) {
                    SwFunc *getter = &p->funcs[k];
                    if (getter->is_getter && getter->ret_type == type && !strcmp(getter->name, qualified)) break;
                }
                if (k == p->func_count) sw_die(line, "missing static property '%s' for '%s'", qualified, pr->name);
                continue;
            }
            SwGeneric *req = &p->generics[pr->static_generic[ri]];
            int found = 0;
            if (!req->ntypes) {
                int result = sw_subst_protocol_type(p, req->ret_type, naliases, alias_names, alias_types, line);
                for (unsigned fi = 0; fi < p->func_count; fi++) {
                    SwFunc *impl = &p->funcs[fi];
                    if (impl->is_getter || strcmp(impl->name, qualified) || req->nparams != impl->nparams ||
                        req->has_result != impl->has_result || impl->ret_type != result ||
                        req->inout_mask != impl->inout_mask ||
                        (req->error_type && req->error_type != impl->error_type)) continue;
                    int j = 0;
                    for (; j < req->nparams; j++) {
                        int type = sw_subst_protocol_type(p, req->ptypes[j], naliases, alias_names, alias_types, line);
                        if (impl->ptypes[j] != type || strcmp(req->param_labels[j], p->function_labels[fi][j])) break;
                    }
                    if (j == req->nparams) {
                        if (impl->main_actor && !pr->static_main_actor[ri])
                            sw_die(line, "isolated static method '%s' cannot satisfy a nonisolated requirement", qualified);
                        found = 1;
                        break;
                    }
                }
            }
            for (int gi = 0; gi < p->generic_count; gi++) {
                SwGeneric *got = &p->generics[gi];
                if (!got->static_owner || strcmp(got->name, qualified) ||
                    memcmp(req->param_labels, got->param_labels, sizeof(req->param_labels)) ||
                    (req->error_type && req->error_type != got->error_type)) continue;
                if (sw_generic_requirement_matches(p, req, got, naliases, alias_names, alias_types, line)) {
                    found = 1;
                    break;
                }
            }
            if (!found) sw_die(line, "missing static requirement '%s' for '%s'", qualified, pr->name);
        }
        for (int ri = 0; ri < pr->ngeneric_inits; ri++) {
            SwClass *cd = !strcmp(kind, "class") ? sw_class_find(p, name) : NULL;
            SwGeneric *got = cd && cd->init.is_generic ? &p->generics[cd->init.gen_index] : NULL;
            SwGeneric req = p->generics[pr->generic_init[ri]];
            /* A nonthrowing initializer can witness a throwing requirement. */
            if (got && p->types[req.ret_type].kind == SW_T_EFFECT_RESULT &&
                p->types[req.ret_type].ref == SW_THROWS && !got->has_result &&
                p->types[got->ret_type].kind != SW_T_EFFECT_RESULT) req.ret_type = got->ret_type;
            if (!got || memcmp(req.param_labels, got->param_labels, sizeof(req.param_labels)) ||
                !sw_generic_requirement_matches(p, &req, got, naliases, alias_names, alias_types, line))
                sw_die(line, "%s '%s' lacks matching generic initializer for '%s'", kind, name, pr->name);
        }
        for (int ri = 0; ri < pr->nmethods; ri++) {
            SwFunc *req = &pr->methods[ri];
            if (req->extension_only) continue;
            int mi = sw_protocol_witness(pr, req, methods, labels, nmethods);
            if (mi < 0) {
                if (req->has_default) continue;
                for (int j = 0; j < nmethods; j++)
                    if (!strcmp(methods[j].name, req->name))
                        sw_die(line, "%s '%s' method '%s' does not match protocol '%s'",
                               kind, name, req->name, pr->name);
                sw_die(line, "%s '%s' does not implement protocol '%s' method '%s'",
                       kind, name, pr->name, req->name);
            }
            SwFunc *got = &methods[mi];
            if (got->is_getter)
                sw_die(line, "computed property '%s' cannot implement protocol method '%s.%s'",
                       got->name, pr->name, req->name);
            if (req->is_generic) {
                if (!got->is_generic || !sw_generic_requirement_matches(
                        p, &p->generics[req->gen_index],
                        &p->generics[got->gen_index], naliases, alias_names,
                        alias_types, line))
                    sw_die(line,
                           "%s '%s' method '%s' does not match protocol '%s'",
                           kind, name, req->name, pr->name);
                if (strcmp(kind, "class") != 0 &&
                    got->is_mutating != req->is_mutating)
                    sw_die(line,
                           "%s '%s' method '%s' does not match protocol '%s' mutating requirement",
                           kind, name, req->name, pr->name);
                continue;
            }
            int req_ptypes[16];
            int req_flat = 0;
            for (int k = 0; k < req->nparams; k++) {
                req_ptypes[k] = sw_subst_protocol_type(p, req->ptypes[k],
                                                       naliases, alias_names,
                                                       alias_types, line);
                req_flat += sw_type_nvals(p, req_ptypes[k]);
            }
            int req_ret = sw_subst_protocol_type(p, req->ret_type, naliases,
                                                 alias_names, alias_types, line);
            bool ok = got->nparams == req->nparams &&
                      got->inout_mask == req->inout_mask &&
                      (!req->error_type || req->error_type == got->error_type) &&
                      got->ret_type == req_ret &&
                      got->flat_arity == req_flat;
            for (int k = 0; ok && k < req->nparams; k++)
                if (got->ptypes[k] != req_ptypes[k]) ok = false;
            if (!ok)
                sw_die(line, "%s '%s' method '%s' does not match protocol '%s'",
                       kind, name, req->name, pr->name);
            if (strcmp(kind, "class") != 0 && got->is_mutating != req->is_mutating)
                sw_die(line,
                       "%s '%s' method '%s' does not match protocol '%s' mutating requirement",
                       kind, name, req->name, pr->name);
        }
    }
}



static void sw_validate_properties(SwiftParser *p, const char *kind, const char *name,
                                   SwFunc *methods, int nmethods,
                                   SwField *fields, int nfields,
                                   int *protos, int nproto, int naliases,
                                   char alias_names[SW_MAX_TYPEALIASES][48],
                                   int *alias_types, int line) {
    for (int pi = 0; pi < nproto; pi++) {
        SwProtocol *pr = &p->protocols[protos[pi]];
        for (int ri = 0; ri < pr->nprops; ri++) {
            SwProtoProp *req = &pr->props[ri];
            if (req->extension_only) continue;
            int fi = -1;
            for (int k = 0; k < nfields; k++)
                if (!strcmp(fields[k].name, req->name)) { fi = k; break; }
            SwFunc *getter = sw_find_getter(methods, nmethods, req->name);
            if (req->nonisolated) {
                SwProtocol *sendable = sw_protocol_find(p, "Sendable");
                if (fi < 0 || !fields[fi].is_let || !sendable ||
                    !sw_type_conforms(p, fields[fi].type, (int)(sendable - p->protocols)))
                    sw_die(line, "nonisolated property '%s' requires an immutable Sendable field", req->name);
            }
            if (fi < 0 && !getter && (req->default_nil || req->default_core)) continue;
            if (fi < 0 && !getter)
                sw_die(line,
                       "%s '%s' does not implement protocol '%s' property '%s'",
                       kind, name, pr->name, req->name);
            int req_type = sw_subst_protocol_type(p, req->type, naliases,
                                                  alias_names, alias_types, line);
            if ((fi >= 0 ? fields[fi].type : getter->ret_type) != req_type)
                sw_die(line,
                       "%s '%s' property '%s' does not match protocol '%s' type",
                       kind, name, req->name, pr->name);
            if (req->is_settable && (fi < 0 || fields[fi].is_let || fields[fi].private_set))
                sw_die(line,
                       "%s '%s' property '%s' is read-only but protocol '%s' requires get set",
                       kind, name, req->name, pr->name);
        }
    }
}



void sw_validate_all_conformers(SwiftParser *p) {
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        sw_infer_conformer_associatives(p, "enum", en->name, en->methods, en->method_labels,
                                        en->nmethods, NULL, 0, en->protos,
                                        en->nproto, &en->naliases,
                                        en->alias_names, en->alias_types, 0);
        sw_validate_conformance(p, "enum", en->name, en->methods, en->method_labels, en->nmethods,
                                en->protos, en->nproto, en->naliases,
                                en->alias_names, en->alias_types, 0);
        sw_validate_properties(p, "enum", en->name, en->methods, en->nmethods, NULL, 0,
                               en->protos, en->nproto, en->naliases,
                               en->alias_names, en->alias_types, 0);
    }
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (sd->is_tuple) continue;
        sw_infer_conformer_associatives(p, "struct", sd->name, sd->methods, sd->method_labels,
                                        sd->nmethods, sd->fields, sd->nfields,
                                        sd->protos, sd->nproto, &sd->naliases,
                                        sd->alias_names, sd->alias_types, 0);
        sw_validate_conformance(p, "struct", sd->name, sd->methods, sd->method_labels, sd->nmethods,
                                sd->protos, sd->nproto, sd->naliases,
                                sd->alias_names, sd->alias_types, 0);
        sw_validate_properties(p, "struct", sd->name, sd->methods, sd->nmethods, sd->fields, sd->nfields,
                               sd->protos, sd->nproto, sd->naliases,
                               sd->alias_names, sd->alias_types, 0);
    }
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        sw_infer_conformer_associatives(p, "class", cd->name, cd->methods, cd->method_labels,
                                        cd->nmethods, cd->fields, cd->nfields,
                                        cd->protos, cd->nproto, &cd->naliases,
                                        cd->alias_names, cd->alias_types, 0);
        sw_validate_conformance(p, "class", cd->name, cd->methods, cd->method_labels, cd->nmethods,
                                cd->protos, cd->nproto, cd->naliases,
                                cd->alias_names, cd->alias_types, 0);
        sw_validate_properties(p, "class", cd->name, cd->methods, cd->nmethods, cd->fields, cd->nfields,
                               cd->protos, cd->nproto, cd->naliases,
                               cd->alias_names, cd->alias_types, 0);
    }
}



int sw_current_def_is_generic_type(SwiftParser *p) {
    SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
    sw_next(&p->lex);
    int is_generic = 0;
    if (p->lex.t.kind == SW_ID) {
        char name[64];
        cf_str_copy(name, sizeof(name), p->lex.t.text);
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") &&
            sw_gen_type_find(p, name))
            is_generic = 1;
    }
    p->lex.pos = save.pos;
    p->lex.line = save.line;
    p->lex.t = save.t;
    return is_generic;
}



void sw_parse_generic_skip(SwiftParser *p) {
    while (p->lex.t.kind != SW_EOF &&
           !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_next(&p->lex);
    if (p->lex.t.kind == SW_EOF)
        sw_die(p->lex.t.line, "unterminated definition");
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}



/* S13b: parse a generic protocol requirement (`func name<T...>(...) -> R`).
 * The requirement keeps a SwGeneric signature pattern for argument inference;
 * conforming implementations supply the instantiated bodies. */
void sw_declare_generic_protocol_requirement(
        SwiftParser *p, SwProtocol *pr, SwFunc *req, const char *mname,
        int method_index, int is_mutating, int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        sw_die(line, "too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", mname);
    g->line = line;
    g->owner_kind = 5;
    g->owner_index = (int)(pr - p->protocols);
    g->method_index = method_index;
    g->is_mutating = is_mutating;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        sw_parse_type_param_list(p, g, mname, line);
    p->generic_decl = gi;
    int allowed = p->inout_allowed;
    p->inout_allowed = !is_mutating && method_index < 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    p->inout_allowed = allowed;
    sw_parse_where_clause(p, g->ntypes, 0, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++) {
            if (sw_infers_parameter(p, ptypes[i], k)) used = 1;
        }
        if (!used)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], mname);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->has_result = p->sig_has_result;
    g->inout_mask = p->sig_inout_mask;
    sw_store_callable(req, mname, 0, params, ptypes, nparams, ret_type, 0);
    req->is_generic = 1;
    req->gen_index = gi;
    req->is_mutating = is_mutating;
    req->inout_mask = g->inout_mask;
    p->generic_count++;
}



/* S13b: parse the generic header of a protocol extension default and verify
 * that it matches the generic requirement template. */
int sw_parse_generic_protocol_default(SwiftParser *p, SwProtocol *pr,
                                             SwFunc *req, const char *mname,
                                             int line) {
    if (p->generic_count == SW_MAX_GENERICS)
        sw_die(line, "too many generic methods");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", mname);
    g->line = line;
    g->owner_kind = 6;
    g->owner_index = (int)(pr - p->protocols);
    g->method_index = req->gen_index;
    g->is_mutating = req->is_mutating;
    sw_parse_type_param_list(p, g, mname, line);
    int saved_pd = p->protocol_decl;
    p->protocol_decl = (int)(pr - p->protocols);
    p->generic_decl = gi;
    p->inout_allowed = 0;
    char params[16][48];
    int ptypes[16];
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, params, ptypes, &nparams, &ret_type, line);
    sw_parse_where_clause(p, g->ntypes, 0, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs,
                          line);
    p->generic_decl = -1;
    p->protocol_decl = saved_pd;
    for (int k = 0; k < g->ntypes; k++) {
        int used = 0;
        for (unsigned i = 0; i < nparams; i++) {
            if (sw_infers_parameter(p, ptypes[i], k)) used = 1;
        }
        if (!used)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], mname);
    }
    g->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(g->pnames[i], sizeof(g->pnames[0]), "%s", params[i]);
        g->ptypes[i] = ptypes[i];
    }
    g->ret_type = ret_type;
    g->has_result = p->sig_has_result;
    g->inout_mask = p->sig_inout_mask;
    if (!req->is_generic ||
        !sw_generic_templates_equal(&p->generics[req->gen_index], g))
        sw_die(line, "default method '%s.%s' does not match the requirement",
               pr->name, mname);
    req->has_default = 1;
    req->default_gen_index = gi;
    p->generic_count++;
    return gi;
}



void sw_declare_generic_function(SwiftParser *p, SwToken name, int line) {
    if (!strcmp(name.text, "main"))
        sw_die(line, "define functions other than main; top-level code is the entry");
    if (p->generic_count == SW_MAX_GENERICS)
        sw_die(line, "too many generic functions");
    int gi = p->generic_count;
    SwGeneric *g = &p->generics[gi];
    memset(g, 0, sizeof(*g));
    snprintf(g->name, sizeof(g->name), "%s", name.text);
    g->line = line;

    if (strchr(name.text, '.')) g->static_owner = p->type_scope;
    /* Register the name immediately for duplicate detection. Like ordinary
     * static functions, the signature can refer to types in later files. */
    g->body_pos = p->lex.pos;
    g->body_line = p->lex.line;
    g->body_tok = p->lex.t;
    p->generic_count++;
    sw_parse_generic_skip(p);
}

static void sw_resolve_generic_function(SwiftParser *p, int gi) {
    SwGeneric *g = &p->generics[gi];
    int line = g->line;
    p->type_scope = g->static_owner;
    p->lex.pos = g->body_pos;
    p->lex.line = g->body_line;
    p->lex.t = g->body_tok;
    sw_parse_type_param_list(p, g, g->name, line);
    p->generic_decl = gi;
    p->inout_allowed = 1;
    unsigned nparams = 0;
    int ret_type = 0;
    (void)sw_parse_signature(p, g->pnames, g->ptypes, &nparams, &ret_type, line);
    p->inout_allowed = 0;
    sw_parse_where_clause(p, g->ntypes, 0, g->nconstraints,
                          g->constraints, &g->neq, g->eq_lhs, g->eq_rhs, line);
    p->generic_decl = -1;
    for (int i = 0; i < gi; i++) {
        SwGeneric *prev = &p->generics[i];
        if (!prev->owner_kind && !strcmp(g->name, prev->name) && prev->nparams == (int)nparams &&
            !memcmp(g->param_labels, prev->param_labels, nparams * sizeof(g->param_labels[0])))
            sw_die(line, "duplicate generic signature '%s'", g->name);
    }
    g->nparams = (int)nparams;
    g->ret_type = ret_type;
    g->has_result = p->sig_has_result;
    g->inout_mask = p->sig_inout_mask;
    for (int k = 0; k < g->ntypes; k++) {
        int used = sw_generic_result_parameter(p, ret_type) == k;
        for (int i = 0; i < g->nparams; i++) {
            if (sw_infers_parameter(p, g->ptypes[i], k)) used = 1;
        }
        if (!used)
            sw_die(line, "cannot infer generic type parameter '%s' for '%s'",
                   g->tnames[k], g->name);
    }
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    g->body_pos = body.pos;
    g->body_line = body.line;
    g->body_tok = body.t;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

void sw_resolve_generic_functions(SwiftParser *p) {
    SwLexer saved = p->lex;
    int scope = p->type_scope, allowed = p->inout_allowed;
    for (int i = 0; i < p->generic_count; i++) {
        SwGeneric *g = &p->generics[i];
        if (!g->owner_kind && g->body_tok.kind == SW_SYM && !strcmp(g->body_tok.text, "<"))
            sw_resolve_generic_function(p, i);
    }
    p->type_scope = scope;
    p->inout_allowed = allowed;
    p->lex = saved;
}



int sw_emit_generic_type_pending(SwiftParser *p) {
    int did = 0, saved_scope = p->type_scope;
    int saved_gen = p->gen_active_generic;
    int saved_tpl = p->type_gen_active;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->type_gen_active_types[k];
    p->gen_active_generic = -1;
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (!sd->from_generic) continue;
        p->type_scope = sd->type_id;
        if (sd->initializers && !g_cf.cores[sd->initializers->core].is_defined) {
            p->type_gen_active = sd->gen_tpl;
            memcpy(p->type_gen_active_types, sd->gen_types, sizeof(sd->gen_types));
            sw_emit_specialized_initializer(p, sd);
            did++;
        }
        for (int mi = 0; mi < sd->nmethods; mi++) {
            SwFunc *m = &sd->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = sd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = sd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            if (m->name[0] == '$') {
                char name[48];
                snprintf(name, sizeof(name), "__swift_static_method_%u", m->core);
                int saved_owner = p->static_owner;
                p->static_owner = sd->type_id;
                sw_emit_free_function_body(p, name, name, m->core, m->pnames, m->ptypes,
                                           m->nparams, m->ret_type, m->flat_arity, 0, m->has_result, m->body_line, NULL);
                p->static_owner = saved_owner;
            } else {
                sw_emit_value_callable(p, sd->name, sd->type_id, m, m->pnames,
                                       m->ptypes, (unsigned)m->nparams, m->body_line, -1);
            }
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        if (!en->from_generic) continue;
        p->type_scope = en->type_id;
        for (int mi = 0; mi < en->nmethods; mi++) {
            SwFunc *m = &en->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = en->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = en->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_value_callable(p, en->name, en->type_id, m, m->pnames,
                                   m->ptypes, (unsigned)m->nparams,
                                   m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        if (!cd->from_generic) continue;
        p->type_scope = cd->type_id;
        SwFunc *lifecycle[] = {&cd->init, &cd->deinit};
        for (int k = 0; k < 2; k++) {
            SwFunc *m = lifecycle[k];
            if (!m->name[0] || m->is_generic || m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = cd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = cd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes,
                                   (unsigned)m->nparams, m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
        for (int mi = 0; mi < cd->nmethods; mi++) {
            SwFunc *m = &cd->methods[mi];
            if (m->is_emitted) continue;
            SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
            p->type_gen_active = cd->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = cd->gen_types[k];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            if (!strcmp(m->name, "[]")) sw_emit_class_subscript(p, cd, m, m->body_line);
            else sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes,
                                        (unsigned)m->nparams, m->body_line, -1);
            m->is_emitted = 1;
            p->lex.pos = saved_lex.pos;
            p->lex.line = saved_lex.line;
            p->lex.t = saved_lex.t;
            did++;
        }
    }
    p->gen_active_generic = saved_gen;
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_types[k];
    p->type_scope = saved_scope;
    return did;
}



void sw_emit_generic_instance(SwiftParser *p, int idx) {
    SwFunc *f = &p->gen_inst[idx];
    int gi = p->gen_inst_generic[idx];
    SwGeneric *g = &p->generics[gi];
    int owner_scope = p->type_scope;
    int saved_gen = p->gen_active_generic;
    int saved_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_types[k] = p->gen_active_types[k];
    int saved_tpl = p->type_gen_active;
    int saved_tpl_types[SW_MAX_GEN_PARAMS];
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        saved_tpl_types[k] = p->type_gen_active_types[k];
    p->type_gen_active = -1;
    if (g->owner_kind == 1 || (g->static_owner && sw_is_struct(p, g->static_owner))) {
        SwStruct *owner = &p->structs[g->static_owner ? p->types[g->static_owner].ref : g->owner_index];
        p->type_scope = owner->type_id;
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    } else if (g->owner_kind == 2) {
        SwEnum *owner = &p->enums[g->owner_index];
        p->type_scope = owner->type_id;
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    } else if (g->owner_kind == 3) {
        SwClass *owner = &p->classes[g->owner_index];
        p->type_scope = owner->type_id;
        if (owner->from_generic) {
            p->type_gen_active = owner->gen_tpl;
            for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
                p->type_gen_active_types[k] = owner->gen_types[k];
        }
    }
    p->gen_active_generic = gi;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_active_types[k] = k < g->ntypes ? p->gen_inst_types[idx][k] : 0;
    SwSave saved_lex = {p->lex.pos, p->lex.line, p->lex.t};
    p->lex.pos = g->body_pos;
    p->lex.line = g->body_line;
    p->lex.t = g->body_tok;
    if (g->owner_kind == 0) {
        char core_name[96];
        snprintf(core_name, sizeof(core_name), "__generic_%d_%.40s", idx, g->name);
        int saved_owner = p->static_owner, saved_scope = p->type_scope;
        if (g->static_owner) p->static_owner = p->type_scope = g->static_owner;
        sw_emit_free_function_body(p, g->name, core_name, f->core, g->pnames,
                                   f->ptypes, (unsigned)g->nparams, f->ret_type,
                                   f->flat_arity, f->inout_mask, g->has_result, g->line, NULL);
        p->static_owner = saved_owner;
        p->type_scope = saved_scope;
    } else if (g->owner_kind == 1) {
        SwStruct *sd = &p->structs[g->owner_index];
        sw_emit_value_callable(p, sd->name, sd->type_id, f, g->pnames,
                               f->ptypes, (unsigned)g->nparams, g->line, idx);
    } else if (g->owner_kind == 2) {
        SwEnum *en = &p->enums[g->owner_index];
        sw_emit_value_callable(p, en->name, en->type_id, f, g->pnames,
                               f->ptypes, (unsigned)g->nparams, g->line, idx);
    } else if (g->owner_kind == 6) {
        SwProtocol *pr = &p->protocols[g->owner_index];
        sw_emit_default_callable(p, pr, f, g->pnames, f->ptypes,
                                 (unsigned)g->nparams, g->line);
    } else {
        SwClass *cd = &p->classes[g->owner_index];
        sw_emit_class_callable(p, cd, f, g->pnames, f->ptypes,
                               (unsigned)g->nparams, g->line, idx);
    }
    p->lex.pos = saved_lex.pos;
    p->lex.line = saved_lex.line;
    p->lex.t = saved_lex.t;
    p->type_scope = owner_scope;
    p->gen_active_generic = saved_gen;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->gen_active_types[k] = saved_types[k];
    p->type_gen_active = saved_tpl;
    for (int k = 0; k < SW_MAX_GEN_PARAMS; k++)
        p->type_gen_active_types[k] = saved_tpl_types[k];
}

