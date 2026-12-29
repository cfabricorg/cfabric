static bool lower_vec_info(Lower *l, Type t, Type *et_out) {
    if (t.kind != RS_TY_STRUCT || t.id < 0 ||
        (size_t)t.id >= l->mod->struct_count)
        return false;
    const RsStructDef *sd = &l->mod->structs[t.id];
    if (!(lower_container_name_starts(sd->name, sd->name_len, "Vec") ||
          lower_container_name_starts(sd->name, sd->name_len, "VecDeque")))
        return false;
    if (sd->template_arg_count < 1) return false;
    RsTypeKind ek = sd->template_args[0];
    int esid = sd->template_arg_sids[0];
    if (rs_type_is_unresolved(ek)) return false;
    if (et_out) *et_out = type(ek, esid);
    return true;
}

static Wire vec_cfrt_call(Lower *l, const char *name, Type ret,
                          Wire *args, unsigned n) {
    Type ptypes[6];
    for (unsigned i = 0; i < n && i < 6; i++) ptypes[i] = scalar(RS_TY_PTR);
    if (!strcmp(name, "cfrt_buf_new")) {
        ptypes[0] = scalar(RS_TY_USIZE);
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cfrt_buf_get")) {
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cfrt_buf_push_bytes")) {
        ptypes[2] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_init")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_push")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_PTR);
    } else if (!strcmp(name, "cf_box_clone_slice")) {
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_get") ||
               !strcmp(name, "cf_vec_truncate")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_resize")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_PTR);
    } else if (!strcmp(name, "cf_vec_extend_slice")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_PTR);
        ptypes[3] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_append") ||
               !strcmp(name, "cf_vec_clone")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_PTR);
        ptypes[2] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_insert")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_PTR);
    } else if (!strcmp(name, "cf_vec_remove")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_PTR);
        ptypes[4] = scalar(RS_TY_I32);
    } else if (!strcmp(name, "cf_vec_reverse")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_vec_contains")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_PTR);
    } else if (!strcmp(name, "cf_vec_handle")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
    } else if (!strcmp(name, "cf_map_key_at") ||
               !strcmp(name, "cf_map_val_at")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        if (!strcmp(name, "cf_map_key_at")) ptypes[2] = scalar(RS_TY_PTR);
    } else if (!strcmp(name, "cf_map_set_order")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_I32);
    } else if (!strcmp(name, "cf_map_bound")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_PTR);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_I32);
    } else if (!strcmp(name, "cf_map_add_order_field")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_I32);
        ptypes[2] = scalar(RS_TY_I32);
        ptypes[3] = scalar(RS_TY_I32);
    } else if (!strcmp(name, "cf_vec_push_bits")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_U64);
    } else if (!strcmp(name, "cf_vec_repeat_bits")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_U64);
    } else if (!strcmp(name, "cf_vec_repeat")) {
        ptypes[0] = scalar(RS_TY_PTR);
        ptypes[1] = scalar(RS_TY_USIZE);
        ptypes[2] = scalar(RS_TY_USIZE);
        ptypes[3] = scalar(RS_TY_PTR);
    }
    int id = runtime_cfrt_fn(l, name, ret, ptypes, n);
    return call(l, true, id, ret, args, n);
}

/* Read a CfRtBuf field through a handle, preserving the runtime helper's
 * null-handle behaviour without an external call.  The descriptor layout is
 * fixed by the embedded buf runtime: [0]=data, [8]=len, [16]=cap. */
static Wire vec_buf_field(Lower *l, Wire h, unsigned off, Type ty) {
    if (h == WIRE_NONE) return num(0);
    Binding res = temporary(l, ty);
    set(l, res, value(ty, num(0)));
    unsigned done = label();
    branch(OP_BRZ, h, done);
    set(l, res, value(ty, load(ty, h, (int)off)));
    mark(done);
    return get(l, res).w;
}
static Wire vec_len_of(Lower *l, Wire h) {
    return vec_buf_field(l, h, 8, scalar(RS_TY_USIZE));
}
static Wire vec_data_of(Lower *l, Wire h) {
    return vec_buf_field(l, h, 0, scalar(RS_TY_PTR));
}

static void vec_init_field(Lower *l, Wire field, Type et, Wire cap) {
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    store(scalar(RS_TY_PTR), field, 0, num(0));
    Wire args[3] = { field, num(esz), cap };
    (void)vec_cfrt_call(l, "cf_vec_init", scalar(RS_TY_VOID), args, 3);
}

/* Build a fresh Vec initialized with count copies of val in one runtime call
 * instead of a per-element push loop. */
static void vec_repeat_field(Lower *l, Wire field, Type et, Value val, Wire count) {
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    store(scalar(RS_TY_PTR), field, 0, num(0));
    if (!record(l, et) && !pair(et)) {
        Wire bits;
        if (et.kind == RS_TY_VOID) {
            bits = num(0);
        } else {
            Value cv = convert(l, et, val);
            bits = convert(l, scalar(RS_TY_U64), cv).w;
        }
        Wire args[4] = { field, num(esz), count, bits };
        (void)vec_cfrt_call(l, "cf_vec_repeat_bits", scalar(RS_TY_VOID), args, 4);
    } else {
        Wire tmp = frame(l, et);
        put(l, tmp, 0, convert(l, et, val));
        Wire args[4] = { field, num(esz), count, tmp };
        (void)vec_cfrt_call(l, "cf_vec_repeat", scalar(RS_TY_VOID), args, 4);
    }
}

static void vec_push_field(Lower *l, Wire field, Type et, Value val) {
    /* Unit elements are VOID-typed values; they still count. */
    if (val.type.kind == RS_TY_VOID && et.kind != RS_TY_VOID) return;
    unsigned esz = layout(l, et).size;
    if (!esz) esz = 1;
    if (!record(l, et) && !pair(et)) {
        Wire bits;
        if (et.kind == RS_TY_VOID) {
            bits = num(0);
        } else {
            Value cv = convert(l, et, val);
            bits = convert(l, scalar(RS_TY_U64), cv).w;
        }
        Wire args[3] = { field, num(esz), bits };
        (void)vec_cfrt_call(l, "cf_vec_push_bits", scalar(RS_TY_VOID), args, 3);
        return;
    }
    Wire tmp = frame(l, et);
    put(l, tmp, 0, convert(l, et, val));
    Wire args[3] = { field, num(esz), tmp };
    (void)vec_cfrt_call(l, "cf_vec_push", scalar(RS_TY_VOID), args, 3);
}

static Wire vec_len_field(Lower *l, Wire field) {
    return vec_buf_field(l, load(scalar(RS_TY_PTR), field, 0), 8,
                         scalar(RS_TY_USIZE));
}

static Wire vec_cap_field(Lower *l, Wire field) {
    return vec_buf_field(l, load(scalar(RS_TY_PTR), field, 0), 16,
                         scalar(RS_TY_USIZE));
}

static Wire vec_data_field(Lower *l, Wire field) {
    return vec_buf_field(l, load(scalar(RS_TY_PTR), field, 0), 0,
                         scalar(RS_TY_PTR));
}

static Wire vec_pop_field(Lower *l, Wire field, Wire out) {
    Wire args[2] = { field, out };
    return vec_cfrt_call(l, "cf_vec_pop", scalar(RS_TY_I32), args, 2);
}

static Value vec_option_ptr(Lower *l, Type rt, Wire cond, Wire ptr) {
    const RsEnumDef *ed = &l->mod->enums[rt.id];
    int none_v = rs_find_enum_variant(ed, "None", 4);
    int some_v = rs_find_enum_variant(ed, "Some", 4);
    Wire dest = frame(l, rt);
    tag_store(l, dest, rt, num(none_v));
    unsigned done = label();
    branch(OP_BRZ, cond, done);
    tag_store(l, dest, rt, num(some_v));
    if (some_v >= 0 && ed->variants[some_v].has_payload) {
        Type pt = variant_type(&ed->variants[some_v]);
        put(l, dest, layout(l, rt).offsets[0], convert(l, pt, value(scalar(RS_TY_PTR), ptr)));
    }
    mark(done);
    return value(rt, dest);
}

static Value vec_literal(Lower *l, const RsExpr *e, Type t) {
    if (t.kind != RS_TY_STRUCT || t.id < 0 ||
        (size_t)t.id >= l->mod->struct_count) {
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "vec! requires a Vec type");
        return default_value(l, t);
    }
    const RsStructDef *sd = &l->mod->structs[t.id];
    Type et = scalar(RS_TY_I64);
    if (sd->template_arg_count >= 1)
        et = type(sd->template_args[0], sd->template_arg_sids[0]);
    if (rs_type_is_unresolved(et.kind) && !e->u.vec_lit.is_repeat &&
        e->u.vec_lit.elems.count == 0) {
        /* Empty vec! with a placeholder element type: still
         * initialize the frame so the binding is memory-backed
         * (pushes through captures must alias the same buffer). */
        Wire dest = frame(l, t);

        vec_init_field(l, dest, scalar(RS_TY_I64), num(0));
        temp_register(l, dest, t);
        return value(t, dest);
    }

    if (rs_type_is_unresolved(et.kind)) {
        /* Recover the element type from the first element expression
         * (e.g. Vec<()> where the checker left the argument INFER). */
        const RsExpr *fe = e->u.vec_lit.is_repeat
                               ? e->u.vec_lit.repeat_val
                               : (e->u.vec_lit.elems.count
                                      ? e->u.vec_lit.elems.items[0]
                                      : NULL);
        if (fe) et = expr_type(fe);
    }
    if (rs_type_is_unresolved(et.kind)) {
        if (e->u.vec_lit.is_repeat) {
            (void)expression(l, e->u.vec_lit.repeat_count);
            (void)expression(l, e->u.vec_lit.repeat_val);
        } else {
            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
                (void)expression(l, e->u.vec_lit.elems.items[i]);
        }
        return default_value(l, t);
    }
    Wire dest = frame(l, t);
    if (e->u.vec_lit.is_repeat) {
        Value count = convert(l, scalar(RS_TY_USIZE),
                              expression(l, e->u.vec_lit.repeat_count));
        Value val = typed_expr(l, e->u.vec_lit.repeat_val, et);
        vec_repeat_field(l, dest, et, val, count.w);
        temp_register(l, dest, t);
    } else {
        size_t count = e->u.vec_lit.elems.count;
        vec_init_field(l, dest, et, num((int64_t)count));
        temp_register(l, dest, t);
        for (size_t i = 0; i < count; i++) {
            Value v = typed_expr(l, e->u.vec_lit.elems.items[i], et);
            vec_push_field(l, dest, et, v);
            /* Record elements move into the vec: their temps must
             * not drop again at statement end (the vec drop owns
             * the bytes now). */
            if (record(l, et))
                temp_unregister(l, v.w);
        }
    }
    return value(t, dest);
}

