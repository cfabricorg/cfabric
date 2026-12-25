static bool any_dyn_method(Lower *l, const RsExpr *e, Value *out) {
    const RsExprList *list = &e->u.method_call.args;
    if (list->count != 0) return false;
    const char *mn = e->u.method_call.name;
    size_t ml = e->u.method_call.name_len;
    Type ret = expr_type(e);
    if (ml == 7 && memcmp(mn, "type_id", 7) == 0) {
        *out = value(scalar(RS_TY_U64), num(0));
        return true;
    }
    if ((ml == 12 && memcmp(mn, "downcast_ref", 12) == 0) ||
        (ml == 12 && memcmp(mn, "downcast_mut", 12) == 0)) {
        if (ret.kind == RS_TY_ENUM) *out = default_value(l, ret);
        else *out = value(ret, num(0));
        return true;
    }
    if ((ml == 22 && memcmp(mn, "downcast_ref_unchecked", 22) == 0) ||
        (ml == 22 && memcmp(mn, "downcast_mut_unchecked", 22) == 0)) {
        *out = value(ret, num(0));
        return true;
    }
    if (ml == 2 && memcmp(mn, "is", 2) == 0 && ret.kind == RS_TY_BOOL) {
        *out = value(ret, num(0));
        return true;
    }
    return false;
}

static bool try_ord_method(Lower *l, Type t, Value a, Value b, Wire *out) {
    const char *tn = NULL;
    size_t tl = 0;
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        tn = l->mod->structs[t.id].name;
        tl = l->mod->structs[t.id].name_len;
    } else if (t.kind == RS_TY_ENUM && t.id >= 0 &&
               (size_t)t.id < l->mod->enum_count) {
        tn = l->mod->enums[t.id].name;
        tl = l->mod->enums[t.id].name_len;
    }
    if (!tn || tl + 5 >= 1024) return false;
    char nm[1024];
    memcpy(nm, tn, tl);
    memcpy(nm + tl, "__cmp", 5);
    for (size_t i = 0; i < l->mod->fn_count; i++) {
        const RsFn *fn = &l->mod->fns[i];
        if (fn->name_len != tl + 5 || memcmp(fn->name, nm, tl + 5) != 0 ||
            fn->param_count != 2)
            continue;
        Wire argv[2] = { a.w, b.w };
        Type ret = type(fn->ret_type, fn->ret_struct_id);
        *out = call_resolved(l, (int)i, ret, argv, 2);
        return true;
    }
    return false;
}

static Wire cmp_values(Lower *l, Value a, Value b, Type t) {
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[t.id];
        Type et = type(pd->elem_type, pd->elem_struct_id);
        if (et.kind == RS_TY_STRUCT || et.kind == RS_TY_ENUM) {
            Wire w;
            if (try_ord_method(l, et, a, b, &w)) return w;
        }
        if (et.kind == RS_TY_STRUCT || et.kind == RS_TY_ENUM ||
            et.kind == RS_TY_TUPLE || et.kind == RS_TY_ARRAY) {
            Value av = record(l, et) ? value(et, a.w) : fetch(l, et, a.w, 0);
            Value bv = record(l, et) ? value(et, b.w) : fetch(l, et, b.w, 0);
            return cmp_values(l, av, bv, et);
        }
        Value av = fetch(l, et, a.w, 0);
        Value bv = fetch(l, et, b.w, 0);
        return cmp_values(l, av, bv, et);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        Wire w;
        if (try_ord_method(l, t, a, b, &w)) return w;
        const RsStructDef *sd = &l->mod->structs[t.id];
        {
            Type sat, sbt;
            Wire ad, al, bd, bl;
            if (lower_slice_view(l, a, &sat, &ad, &al, NULL) &&
                lower_slice_view(l, b, &sbt, &bd, &bl, NULL) &&
                sat.kind == RS_TY_SLICE && sbt.kind == RS_TY_SLICE &&
                (lower_container_name_starts(sd->name, sd->name_len, "String") ||
                 lower_container_name_starts(sd->name, sd->name_len, "Vec"))) {
                Value sa = {sat, ad, al}, sb = {sbt, bd, bl};
                Wire lt = binary(l, RS_BIN_LT, sa, sb).w;
                Wire gt = binary(l, RS_BIN_GT, sa, sb).w;
                return mux(lt, num(0), mux(gt, num(2), num(1)));
            }
        }
        Layout r = layout(l, t);
        Binding slot = temporary(l, scalar(RS_TY_I64));
        set(l, slot, value(scalar(RS_TY_I64), num(1)));
        for (size_t i = 0; i < sd->field_count; i++) {
            unsigned skip = label();
            branch(OP_BRNZ, cmp(CC_NE, get(l, slot).w, num(1)), skip);
            Type ft = field_type(&sd->fields[i]);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            Wire ci = cmp_values(l, fa, fb, ft);
            set(l, slot, value(scalar(RS_TY_I64), ci));
            mark(skip);
        }
        return get(l, slot).w;
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        Wire w;
        if (try_ord_method(l, t, a, b, &w)) return w;
        const RsEnumDef *ed = &l->mod->enums[t.id];
        Wire ta = record(l, t) ? load(scalar(RS_TY_I32), a.w, 0) : a.w;
        Wire tb = record(l, t) ? load(scalar(RS_TY_I32), b.w, 0) : b.w;
        Wire tag_ord = mux(cmp(CC_LT, ta, tb), num(0),
                           mux(cmp(CC_GT, ta, tb), num(2), num(1)));
        if (!ed->has_any_payload) {
            /* Derived Ord for fieldless enums compares discriminant
             * values, not declaration indices (issue-15523). */
            Wire da = num(ed->variant_count ? ed->variants[ed->variant_count - 1].discr : 0);
            Wire db = num(ed->variant_count ? ed->variants[ed->variant_count - 1].discr : 0);
            for (size_t vi = ed->variant_count; vi-- > 0;) {
                da = mux(cmp(CC_EQ, ta, num((int64_t)vi)),
                         num(ed->variants[vi].discr), da);
                db = mux(cmp(CC_EQ, tb, num((int64_t)vi)),
                         num(ed->variants[vi].discr), db);
            }
            bool uns9 = uns(scalar(ed->repr_int_type)) &&
                        !rs_type_is_unresolved(ed->repr_int_type);
            return mux(uns9 ? cmp(CC_LO, da, db) : cmp(CC_LT, da, db), num(0),
                       mux(uns9 ? cmp(CC_HI, da, db) : cmp(CC_GT, da, db),
                           num(2), num(1)));
        }
        if (!record(l, t)) return tag_ord;
        /* Same variant: order by payload (derived Ord semantics).
         * Guarded per variant like equal_values_if_tag so payload
         * slots of other variants are never interpreted. */
        Layout r = layout(l, t);
        Binding slot = temporary(l, scalar(RS_TY_I64));
        set(l, slot, value(scalar(RS_TY_I64), tag_ord));
        unsigned done = label();
        branch(OP_BRNZ, cmp(CC_NE, ta, tb), done);
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *ev = &ed->variants[i];
            if (!ev->has_payload) continue;
            Type pt = variant_type(ev);
            unsigned nextv = label();
            branch(OP_BRNZ, cmp(CC_NE, ta, num((int64_t)i)), nextv);
            /* Only compare payloads while still tied. */
            unsigned skip2 = label();
            branch(OP_BRNZ, cmp(CC_NE, get(l, slot).w, num(1)), skip2);
            Value pa = fetch(l, pt, a.w, (int)r.offsets[0]);
            Value pb = fetch(l, pt, b.w, (int)r.offsets[0]);
            Wire ci = cmp_values(l, pa, pb, pt);
            set(l, slot, value(scalar(RS_TY_I64), ci));
            mark(skip2);
            mark(nextv);
        }
        mark(done);
        return get(l, slot).w;
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        const RsTupleDef *td = &l->mod->tuples[t.id];
        Layout r = layout(l, t);
        Binding slot = temporary(l, scalar(RS_TY_I64));
        set(l, slot, value(scalar(RS_TY_I64), num(1)));
        for (size_t i = 0; i < td->count; i++) {
            unsigned skip = label();
            branch(OP_BRNZ, cmp(CC_NE, get(l, slot).w, num(1)), skip);
            Type ft = tuple_elem_type(td, i);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            Wire ci = cmp_values(l, fa, fb, ft);
            set(l, slot, value(scalar(RS_TY_I64), ci));
            mark(skip);
        }
        return get(l, slot).w;
    }
    if (t.kind == RS_TY_ARRAY) {
        Type el = element(l, t);
        unsigned esz = layout(l, el).size;
        Binding slot = temporary(l, scalar(RS_TY_I64));
        set(l, slot, value(scalar(RS_TY_I64), num(1)));
        for (size_t i = 0; i < t.len; i++) {
            unsigned skip = label();
            branch(OP_BRNZ, cmp(CC_NE, get(l, slot).w, num(1)), skip);
            Value fa = fetch(l, el, a.w, (int)(i * esz));
            Value fb = fetch(l, el, b.w, (int)(i * esz));
            Wire ci = cmp_values(l, fa, fb, el);
            set(l, slot, value(scalar(RS_TY_I64), ci));
            mark(skip);
        }
        return get(l, slot).w;
    }
    if (b.type.kind == RS_TY_PTR && b.type.id >= 0 &&
        (size_t)b.type.id < l->mod->ptr_count &&
        l->mod->ptrs[b.type.id].elem_type == t.kind &&
        l->mod->ptrs[b.type.id].elem_struct_id == t.id)
        b = fetch(l, t, b.w, 0);
    if (a.type.kind == RS_TY_PTR && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->ptr_count &&
        l->mod->ptrs[a.type.id].elem_type == t.kind &&
        l->mod->ptrs[a.type.id].elem_struct_id == t.id)
        a = fetch(l, t, a.w, 0);
    if (a.type.kind != t.kind || a.type.id != t.id)
        a = convert(l, t, a);
    if (b.type.kind != t.kind || b.type.id != t.id)
        b = convert(l, t, b);
    if (fp(t)) {
        Wire lt = node(OP_FCMP, FLAG_PURE | FLAG_BOOL |
                       (t.kind == RS_TY_F32 ? FLAG_F32 : 0),
                       CC_LT, a.w, b.w, WIRE_NONE, 0);
        Wire gt = node(OP_FCMP, FLAG_PURE | FLAG_BOOL |
                       (t.kind == RS_TY_F32 ? FLAG_F32 : 0),
                       CC_GT, a.w, b.w, WIRE_NONE, 0);
        return mux(lt, num(0), mux(gt, num(2), num(1)));
    }
    int lt_cc = uns(t) ? CC_LO : CC_LT;
    int gt_cc = uns(t) ? CC_HI : CC_GT;
    return mux(cmp(lt_cc, a.w, b.w), num(0),
               mux(cmp(gt_cc, a.w, b.w), num(2), num(1)));
}

