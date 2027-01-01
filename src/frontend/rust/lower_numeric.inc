/* Defined later in lower_expr.inc / lower_calls.inc. */
static bool lower_vec_info(Lower *l, Type t, Type *et_out);
static Wire vec_data_field(Lower *l, Wire field);
static Wire vec_len_field(Lower *l, Wire field);
static int runtime_strlen(void);
static int runtime_alloc_fn(const char *name, unsigned nparams, bool returns_ptr);
static Wire call(Lower *l, bool external, int id, Type ret, Wire *args,
                 unsigned n);
static bool lower_slice_view(Lower *l, Value v, Type *st_out, Wire *data,
                             Wire *len, Type *et_out);

static Value call_fn_value(Lower *l, int fid, Type ret, Wire *argv, unsigned n);
static bool lower_container_name_starts(const char *name, size_t len,
                                        const char *prefix);
static Value default_value(Lower *l, Type t);
static Value iter_collect_value(Lower *l, Value recv, Type vt);
static Value iter_slice_from_value_ex(Lower *l, Value s, int want_ptr_item);
static Value array_collect_value(Lower *l, Value arr, Type vt);
static Value convert_from_fn(Lower *l, Type t, Value v);
static Wire vec_data_of(Lower *l, Wire h);
static Wire vec_len_of(Lower *l, Wire h);
static Wire vec_cfrt_call(Lower *l, const char *name, Type ret,
                          Wire *args, unsigned n);
static Value vec_from_value(Lower *l, Type t, Type et, Value src);

/* Integer extension is explicit at typed boundaries. The frontend permits
 * promoted arithmetic on bytes and halfwords (e.g. summing RGB components). */
static Wire narrow(Type t, Wire w) {
    if (fp(t)) return w;
    unsigned bits = width(t);
    if (bits == 64) return w;
    const Node *input = &g_cf.nodes[w];
    if (input->op == OP_CONST) {
        uint64_t x = g_cf.consts[input->imm];
        uint64_t y = bits == 1 ? x != 0 : x & (UINT64_MAX >> (64 - bits));
        if (!uns(t) && (y >> (bits - 1))) y |= UINT64_MAX << bits;
        return x == y ? w : num(y);
    }
    if (input->op == OP_MEM_LD && MEM_AUX_KIND(input->aux) == mem_kind(t)) return w;
    if (bits == 1) return g_cf.nodes[w].flags & FLAG_BOOL ? w : cmp(CC_NE, w, num(0));
    uint8_t op = bits == 8 ? OP_SXTB : bits == 16 ? OP_SXTH : OP_SXTW;
    if (uns(t)) op += OP_UXTB - OP_SXTB;
    if (g_cf.nodes[w].op == op) return w;
    Wire r = node(op, FLAG_PURE | flags(t), 0, w, WIRE_NONE, WIRE_NONE, 0);
    cf_ir_set_node_bits(r, bits, uns(t));
    return r;
}

static uint64_t lower_type_hash(const char *name, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)name[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

/* Trait names may be plain (annotation parse) or module-mangled
 * (prelude impl parse); compare final segments. */
static bool lower_trait_name_eq(const char *a, size_t alen,
                                const char *b, size_t blen) {
    if (rs_slice_eq(a, alen, b, blen)) return true;
    const char *as = a, *bs = b;
    size_t asl = alen, bsl = blen;
    for (size_t i = 1; i + 1 < alen; i++)
        if (a[i] == '_' && a[i + 1] == '_') { as = a + i + 2; asl = alen - i - 2; }
    for (size_t i = 1; i + 1 < blen; i++)
        if (b[i] == '_' && b[i + 1] == '_') { bs = b + i + 2; bsl = blen - i - 2; }
    return rs_slice_eq(as, asl, bs, bsl);
}

static bool lower_dyn_impl_matches(const Lower *l, const RsDynDef *dd,
                                   const RsTraitImpl *ti, int depth) {
    if (lower_trait_name_eq(ti->trait_name, ti->trait_len,
                            dd->trait_name, dd->trait_len))
        return true;
    if (depth > 6) return false;
    int tid = rs_find_trait(l->mod, dd->trait_name, dd->trait_len);
    if (tid < 0 || (size_t)tid >= l->mod->trait_count) return false;
    const RsTraitDef *td = &l->mod->traits[tid];
    for (size_t si = 0; si < td->supertrait_count; si++) {
        const char *sn = td->supertraits[si];
        size_t sl = td->supertrait_lens[si];
        if (rs_slice_eq(ti->trait_name, ti->trait_len, sn, sl))
            return true;
        RsDynDef sd;
        memset(&sd, 0, sizeof(sd));
        sd.trait_name = sn;
        sd.trait_len = sl;
        if (lower_dyn_impl_matches(l, &sd, ti, depth + 1)) return true;
    }
    return false;
}

/* Structural compatibility for aggregate metadata. Distinct interning
 * paths can produce equal types under different ids (scalar tuple fields,
 * duplicated nominal definitions); compare the structure before rejecting. */
static bool lower_types_compatible(const RsModule *mod, RsTypeKind a, int asid,
                                   RsTypeKind b, int bsid, int depth) {
    if (depth > 8) return true;
    if (a == b && a != RS_TY_STRUCT && a != RS_TY_ENUM && a != RS_TY_PTR &&
        a != RS_TY_SLICE && a != RS_TY_TUPLE && a != RS_TY_ARRAY)
        return true;
    if (rs_type_is_unresolved(a) || rs_type_is_unresolved(b)) return true;
    if (a != b) {
        /* Same-width integer aliases (i64/isize, u64/usize on all
         * targets) are layout-compatible; literal inference defaults
         * to i64 while annotations often say isize. */
        if (rs_int_type_alias(a, b))
            return true;
        return false;
    }
    if (a == RS_TY_TUPLE && asid >= 0 && bsid >= 0 &&
        (size_t)asid < mod->tuple_count && (size_t)bsid < mod->tuple_count) {
        /* Tuple ids can differ only through interned element metadata; the
         * runtime layout is determined by the count and element layouts. */
        return mod->tuples[asid].count == mod->tuples[bsid].count;
    }
    if (a == RS_TY_PTR && asid >= 0 && bsid >= 0 &&
        (size_t)asid < mod->ptr_count && (size_t)bsid < mod->ptr_count) {
        const RsPtrDef *pa = &mod->ptrs[asid], *pb = &mod->ptrs[bsid];
        if (pa->elem_type != pb->elem_type) return false;
        return pa->elem_type != RS_TY_STRUCT && pa->elem_type != RS_TY_ENUM
                   ? true
                   : pa->elem_struct_id == pb->elem_struct_id ||
                     lower_types_compatible(mod, pa->elem_type,
                                            pa->elem_struct_id, pb->elem_type,
                                            pb->elem_struct_id, depth + 1);
    }
    if (a == RS_TY_SLICE && asid >= 0 && bsid >= 0 &&
        (size_t)asid < mod->slice_count && (size_t)bsid < mod->slice_count) {
        const RsSliceDef *sa = &mod->slices[asid], *sb = &mod->slices[bsid];
        return lower_types_compatible(mod, sa->elem_type, sa->elem_struct_id,
                                      sb->elem_type, sb->elem_struct_id,
                                      depth + 1);
    }
    if ((a == RS_TY_STRUCT || a == RS_TY_ENUM) && asid >= 0 && bsid >= 0) {
        const char *an = NULL, *bn = NULL;
        if (a == RS_TY_STRUCT && (size_t)asid < mod->struct_count &&
            (size_t)bsid < mod->struct_count) {
            an = mod->structs[asid].name;
            bn = mod->structs[bsid].name;
        } else if (a == RS_TY_ENUM && (size_t)asid < mod->enum_count &&
                   (size_t)bsid < mod->enum_count) {
            an = mod->enums[asid].name;
            bn = mod->enums[bsid].name;
        }
        if (an && bn && strcmp(an, bn) == 0) return true;
    }
    return asid == bsid;
}

static Value convert(Lower *l, Type t, Value v);
/* Defined in lower_expr.inc; declared here so convert() can build
 * owned string-like values (String/OsString/PathBuf) from byte views. */
static Value lower_string_from_bytes(Lower *l, Type rt, Wire d, Wire n);

/* DST unsizing between instances of one generic struct: the

 * destination instance has a SLICE (or DYN) trailing field

 * where the source instance has a sized array (or the concrete

 * trailing type). Returns the trailing field index when the

 * pair (dst_sid, src_sid) is such a conversion. */

static bool dst_unsizing_fields(Lower *l, int dst_sid, int src_sid,

                            size_t *out_last) {

    if (dst_sid < 0 || src_sid < 0 || dst_sid == src_sid ||

        (size_t)dst_sid >= l->mod->struct_count ||

        (size_t)src_sid >= l->mod->struct_count)

        return false;

    const RsStructDef *dsd = &l->mod->structs[dst_sid];

    const RsStructDef *ssd = &l->mod->structs[src_sid];


    if (!dsd->is_instance || !ssd->is_instance ||

        dsd->template_sid < 0 || dsd->template_sid != ssd->template_sid ||

        dsd->field_count != ssd->field_count || !dsd->field_count)

        return false;

    size_t last = dsd->field_count - 1;

    Type dft = field_type(&dsd->fields[last]);

    Type sft = field_type(&ssd->fields[last]);


    if (!((dft.kind == RS_TY_SLICE && sft.kind == RS_TY_ARRAY) ||

          (dft.kind == RS_TY_DYN && sft.kind != RS_TY_SLICE &&

           sft.kind != RS_TY_DYN)))

        return false;

    for (size_t fi = 0; fi < last; fi++) {

        Type dpf = field_type(&dsd->fields[fi]);

        Type spf = field_type(&ssd->fields[fi]);


        if (!lower_types_compatible(l->mod, dpf.kind, dpf.id, spf.kind,

                                      spf.id, 0) ||

            (dpf.kind == RS_TY_ARRAY && dpf.len != spf.len))

            return false;

    }

    if (out_last) *out_last = last;

    return true;

}


/* Build a destination DST-instance frame from a source sized

 * frame: copy the sized prefix fields, then store the trailing

 * field converted to its fat pair (slice address + length, or

 * dyn data + vtable). */

static Wire dst_frame_from_sized(Lower *l, int dst_sid, int src_sid,

                               Wire src_addr) {

    const RsStructDef *dsd = &l->mod->structs[dst_sid];

    size_t last = 0;


    if (!dst_unsizing_fields(l, dst_sid, src_sid, &last)) return src_addr;

    Type dst = type(RS_TY_STRUCT, dst_sid);

    Type src = type(RS_TY_STRUCT, src_sid);

    Layout dlay = layout(l, dst);

    Layout slay = layout(l, src);

    Wire dest = frame(l, dst);


    for (size_t fi = 0; fi < last; fi++) {

        Layout fl = layout(l, field_type(&dsd->fields[fi]));


        if (fl.size)

            copy_bytes(offset(dest, (int)dlay.offsets[fi]),

                     offset(src_addr, (int)slay.offsets[fi]), fl.size);

    }

    Type dft = field_type(&dsd->fields[last]);

    Type sft = field_type(&l->mod->structs[src_sid].fields[last]);

    /* Substituted array fields can carry a zero length in the

     * field record; the instance template arguments hold the

     * actual array length. */

    if (sft.kind == RS_TY_ARRAY && sft.len == 0) {

        const RsStructDef *ssd2 = &l->mod->structs[src_sid];


        for (size_t ai2 = 0; ai2 < ssd2->template_arg_count; ai2++) {

            if (ssd2->template_args[ai2] == RS_TY_ARRAY &&

                ssd2->template_arg_elem_types[ai2] == sft.elem &&

                ssd2->template_arg_elem_sids[ai2] == sft.elem_id &&

                ssd2->template_arg_array_lens[ai2] > 0) {

                sft.len = ssd2->template_arg_array_lens[ai2];

                break;

            }

        }

    }

    Value pairv = convert(l, dft,

                          value(sft, offset(src_addr,

                                         (int)slay.offsets[last])));

    put(l, dest, (int)dlay.offsets[last], pairv);

    return dest;

}


static int s_rs_unknown_converts = 0;
static int s_rs_unknown_spans[8];
static int s_rs_unknown_span_count = 0;

static Value convert(Lower *l, Type t, Value v) {
    Type from = v.type;
    if (t.kind == RS_TY_VOID) return unit();
    if (from.kind == RS_TY_VOID) {
        /* Diverging expressions (panic!(), return, break, calls to
         * `-> !` fns) have VOID type but coerce to any type: the
         * value is unreachable, so supply a default. */
        return default_value(l, t);
    }
    if (rs_type_is_unresolved(t.kind) ||
        rs_type_is_unresolved(from.kind)) {
        /* Placeholder-hygiene diagnostic (CF_RS_UNKNOWN_TRACE=1):
         * unresolved types reaching lowering are stale-patch bugs;
         * count them per module so corpus runs can attribute them
         * instead of failing later as wrong values. */
        s_rs_unknown_converts++;
        if (s_rs_unknown_span_count < 8)
            s_rs_unknown_spans[s_rs_unknown_span_count++] = (int)l->span.line;
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
        return default_value(l, t);
    }
    if (t.kind == RS_TY_ENUM && from.kind != RS_TY_ENUM &&
        t.id >= 0 && (size_t)t.id < l->mod->enum_count &&
        !l->mod->enums[t.id].has_any_payload &&
        from.kind >= RS_TY_I8 && from.kind <= RS_TY_USIZE) {
        /* Inverse of the discriminant conversion below: an
         * integer discriminant becomes the variant index. */
        const RsEnumDef *ed = &l->mod->enums[t.id];
        Wire out = num(ed->variant_count ? (int64_t)ed->variant_count - 1 : 0);
        for (size_t i = ed->variant_count; i-- > 0;)
            out = mux(cmp(CC_EQ, v.w, num(ed->variants[i].discr)),
                      num((int64_t)i), out);
        return value(t, out);
    }
    if (from.kind == RS_TY_ENUM && t.kind != RS_TY_ENUM &&
        from.id >= 0 && (size_t)from.id < l->mod->enum_count &&
        !l->mod->enums[from.id].has_any_payload &&
        t.kind >= RS_TY_BOOL && t.kind <= RS_TY_F64) {
        /* Payload-free enum scalars carry the variant index;
         * integer conversion yields the discriminant. */
        const RsEnumDef *ed = &l->mod->enums[from.id];
        Wire out = num(ed->variant_count ? ed->variants[ed->variant_count - 1].discr : 0);
        for (size_t i = ed->variant_count; i-- > 0;)
            out = mux(cmp(CC_EQ, v.w, num((int64_t)i)),
                      num(ed->variants[i].discr), out);
        return convert(l, t, value(scalar(RS_TY_I64), out));
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[from.id].iter_def > 0 &&
        (size_t)(l->mod->structs[from.id].iter_def - 1) <
            l->mod->iter_count &&
        l->mod->iters[l->mod->structs[from.id].iter_def - 1].kind ==
            RS_ITER_RANGE &&
        l->mod->structs[t.id].iter_def == 0 &&
        RS_STR_PREFIX(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, "Range")) {
        /* Range iter value -> Range/RangeTo/RangeFrom/RangeFull
         * struct: fill start/end fields by name. */
        const RsIterDef *idf =
            &l->mod->iters[l->mod->structs[from.id].iter_def - 1];
        Type it = type(idf->item_type, idf->item_sid);
        Layout tl = layout(l, t);
        Wire dest = frame(l, t);

        copy_bytes(dest, WIRE_NONE, tl.size);
        for (size_t fi9 = 0; fi9 < l->mod->structs[t.id].field_count; fi9++) {
            const RsStructField *fld9 = &l->mod->structs[t.id].fields[fi9];
            Value bv9;

            if (RS_STR_EQ(fld9->name, fld9->name_len, "start"))
                bv9 = record(l, it) ? value(it, load(scalar(RS_TY_PTR), v.w, ITER_OFF_STATE))
                                      : fetch(l, it, offset(v.w, ITER_OFF_STATE), 0);
            else if (RS_STR_EQ(fld9->name, fld9->name_len, "end"))
                bv9 = record(l, it) ? value(it, load(scalar(RS_TY_PTR), v.w, ITER_OFF_SECOND))
                                      : fetch(l, it, offset(v.w, ITER_OFF_SECOND), 0);
            else continue;
            put(l, dest, (int)tl.offsets[fi9], convert(l, field_type(fld9), bv9));
        }
        return value(t, dest);
    }
    if (t.kind == RS_TY_STRUCT &&
        (from.kind == RS_TY_SLICE || from.kind == RS_TY_ARRAY) &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        l->mod->structs[t.id].iter_def > 0) {
        /* A sequence value materialized as an iterator struct starts at the
         * front with no flags set. Arrays implement IntoIterator, and a
         * generic parameter bounded by it can be specialized to the iterator
         * type instead of the array itself. */
        int did = l->mod->structs[t.id].iter_def - 1;
        Wire dest = frame(l, t);
        copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, v.w);
        store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0,
              from.kind == RS_TY_SLICE ? v.hi : num((int64_t)from.len));
        store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
              num((uint64_t)did + 1));
        return value(t, dest);
    }
    if (is_fat_ptr(t) && pair(from) && !record(l, from)) {
        /* Fat pointer from a slice/dyn value: both are (data, metadata)
         * words, so retag instead of copying to a frame (which would make
         * the value point at its own temporary). */
        v.type = t;
        return v;
    }
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count) {
        const RsPtrDef *pd = &l->mod->ptrs[t.id];
        if (!pd->is_fn && pd->elem_type == from.kind &&
            pd->elem_struct_id == from.id && from.kind != RS_TY_PTR &&
            !record(l, from)) {
            /* Taking a reference to a value: keep it in a frame so the
             * pointer stays valid for the rest of the function. */
            Wire tmp = frame(l, from);
            put(l, tmp, 0, v);
            return value(t, tmp);
        }
    }
    /* Unsizing between sized and DST instances of one generic

     * struct, through a pointer or by value from a pointer:

     * rebuild the destination frame (see dst_frame_from_sized). */

    if ((t.kind == RS_TY_PTR || t.kind == RS_TY_STRUCT) &&

        from.kind == RS_TY_PTR && from.id >= 0 &&

        (size_t)from.id < l->mod->ptr_count &&

        l->mod->ptrs[from.id].elem_type == RS_TY_STRUCT &&

        !l->mod->ptrs[from.id].is_fn) {

        int dst_sid9 = -1;


        if (t.kind == RS_TY_STRUCT) {

            dst_sid9 = t.id;

        } else if (t.id >= 0 && (size_t)t.id < l->mod->ptr_count &&

                   !l->mod->ptrs[t.id].is_fn &&

                   l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT) {

            dst_sid9 = l->mod->ptrs[t.id].elem_struct_id;

        }

        if (dst_sid9 >= 0 &&

            dst_unsizing_fields(l, dst_sid9,

                                l->mod->ptrs[from.id].elem_struct_id,

                                NULL))

            return value(t, dst_frame_from_sized(l, dst_sid9,

                                                  l->mod->ptrs[from.id].elem_struct_id,

                                                  v.w));

    }

    if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_SLICE) {
        Type et = element(l, t);
        unsigned esz = layout(l, et).size;
        if (!esz) esz = 1;
        Wire dest = frame(l, t);
        Wire count = num((int64_t)t.len);
        if (t.len) {
            Wire bytes = op2(OP_MUL, count, num(esz));
            copy_bytes(dest, v.w, bytes);
        }
        return value(t, dest);
    }
    if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_PTR &&
        from.id >= 0 && (size_t)from.id < l->mod->ptr_count &&
        l->mod->ptrs[from.id].elem_type == RS_TY_ARRAY) {
        /* A pointer to an array used where the array type is expected
         * (e.g. a substituted `&T` parameter with T an array type):
         * both values are the array's address on the wire. */
        return value(t, v.w);
    }
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count &&
        l->mod->ptrs[t.id].elem_type == RS_TY_ARRAY &&
        from.kind == RS_TY_ARRAY) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_SLICE) {
        const RsSliceDef *dst = &l->mod->slices[t.id], *src = &l->mod->slices[from.id];
        if (src->elem_type != RS_TY_INFER && dst->elem_type != RS_TY_INFER &&
            !lower_types_compatible(l->mod, dst->elem_type, dst->elem_struct_id,
                                    src->elem_type, src->elem_struct_id, 0))
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "slice element type mismatch (want %d/%d, got %d/%d, fn=%s)",
                                   (int)dst->elem_type, dst->elem_struct_id,
                                   (int)src->elem_type, src->elem_struct_id,
                                   s_cur_fn ? s_cur_fn : "-");
        if (dst->is_mut && !src->is_mut)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable slice");
        v.type = t;
        return v;
    }
    if (t.kind == RS_TY_DYN && from.kind == RS_TY_DYN) {
        const RsDynDef *dst = &l->mod->dyns[t.id], *src = &l->mod->dyns[from.id];
        if (dst->is_mut && !src->is_mut)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable dyn reference");
        if (!rs_slice_eq(dst->trait_name, dst->trait_len, src->trait_name, src->trait_len))
            cf_micro_diag_error_at(l->span.line, l->span.col, "dyn trait mismatch");
        v.type = t;
        return v;
    }
    if (t.kind == RS_TY_DYN && from.kind == RS_TY_PTR &&
        from.id >= 0 && (size_t)from.id < l->mod->ptr_count &&
        l->mod->ptrs[from.id].elem_type == RS_TY_DYN)
        return (Value){t, v.w, num(0)};
    /* &mut temp slice pair -> &mut dyn Iterator: materialize a
     * heap iter frame so POS/LEN state persists across calls. */
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count &&
        l->mod->ptrs[t.id].elem_type == RS_TY_DYN &&
        l->mod->ptrs[t.id].elem_struct_id >= 0 &&
        (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->dyn_count &&
        from.kind == RS_TY_PTR && from.id >= 0 &&
        (size_t)from.id < l->mod->ptr_count &&
        l->mod->ptrs[from.id].elem_type == RS_TY_SLICE &&
        l->mod->ptrs[from.id].elem_struct_id >= 0 &&
        (size_t)l->mod->ptrs[from.id].elem_struct_id < l->mod->slice_count) {
        const RsDynDef *dd9 = &l->mod->dyns[l->mod->ptrs[t.id].elem_struct_id];
        if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len, "Iterator", 8)) {
            Type sl9 = type(RS_TY_SLICE, l->mod->ptrs[from.id].elem_struct_id);
            Value pair9;
            if (v.hi != WIRE_NONE) {
                pair9 = (Value){sl9, v.w, v.hi};
            } else {
                pair9 = (Value){sl9, load(scalar(RS_TY_PTR), v.w, 0),
                                load(scalar(RS_TY_USIZE), v.w, 8)};
            }
            Value itf9 = iter_slice_from_value_ex(l, pair9, -1);
            uint32_t bsz9 = layout(l, itf9.type).size;
            if (!bsz9) bsz9 = 1;
            Wire sz9 = num(bsz9);
            Wire mem9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &sz9, 1);
            put(l, mem9, 0, itf9);
            const RsStructDef *isd9 = &l->mod->structs[itf9.type.id];
            return (Value){t, mem9,
                           num(lower_type_hash(isd9->name, isd9->name_len))};
        }
    }

    /* Fat pointer to a dyn trait object (`*const Trait`,

     * `*mut Trait`): form the dyn value (data + vtable hash)

     * and retag it as the pointer type. */

    if (t.kind == RS_TY_PTR && t.id >= 0 &&

        (size_t)t.id < l->mod->ptr_count &&

        l->mod->ptrs[t.id].elem_type == RS_TY_DYN &&

        l->mod->ptrs[t.id].elem_struct_id >= 0 &&

        (size_t)l->mod->ptrs[t.id].elem_struct_id < l->mod->dyn_count &&

        (from.kind == RS_TY_PTR || from.kind == RS_TY_STRUCT ||

         from.kind == RS_TY_ENUM)) {

        Value dv = convert(l, type(RS_TY_DYN,

                                     l->mod->ptrs[t.id].elem_struct_id), v);


        return (Value){t, dv.w, dv.hi};

    }


    if (t.kind == RS_TY_DYN && from.kind == RS_TY_SLICE &&
        t.id >= 0 && (size_t)t.id < l->mod->dyn_count) {
        const RsDynDef *dd9 = &l->mod->dyns[t.id];
        if (lower_trait_name_eq(dd9->trait_name, dd9->trait_len,
                                "Iterator", 8)) {
            /* Slice pair -> dyn Iterator: materialize a heap iter
             * frame (persistent POS) tagged with its struct hash. */
            Value itf9 = iter_slice_from_value_ex(l, v, -1);
            uint32_t bsz9 = layout(l, itf9.type).size;
            if (!bsz9) bsz9 = 1;
            Wire sz9 = num(bsz9);
            Wire mem9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                             scalar(RS_TY_PTR), &sz9, 1);
            put(l, mem9, 0, itf9);
            const RsStructDef *isd9 = &l->mod->structs[itf9.type.id];
            return (Value){t, mem9,
                           num(lower_type_hash(isd9->name, isd9->name_len))};
        }
    }
    if (t.kind == RS_TY_DYN &&
        (from.kind == RS_TY_PTR || from.kind == RS_TY_STRUCT ||
         from.kind == RS_TY_ENUM ||
         (from.kind >= RS_TY_BOOL && from.kind <= RS_TY_F64)) &&
        t.id >= 0 && (size_t)t.id < l->mod->dyn_count) {
        const RsDynDef *dd = &l->mod->dyns[t.id];
        RsTypeKind ekind = from.kind;
        int esid = from.id;
        if (from.kind == RS_TY_PTR) {
            if (from.id < 0 || (size_t)from.id >= l->mod->ptr_count)
                cf_micro_diag_error_at(l->span.line, l->span.col, "invalid pointer for dyn Trait");
            const RsPtrDef *pd = &l->mod->ptrs[from.id];
            if (dd->is_mut && !pd->is_mut)
                cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable reference for &mut dyn");
            ekind = pd->elem_type;
            esid = pd->elem_struct_id;
        }
        if (from.kind == RS_TY_STRUCT && from.id >= 0 &&
            (size_t)from.id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[from.id];
            if (bsd->field_count >= 1 && bsd->fields[0].type == RS_TY_DYN &&
                bsd->fields[0].struct_id == t.id) {
                int off = (int)layout(l, from).offsets[0];
                return fetch(l, t, v.w, off);
            }
        }
        if (from.kind != RS_TY_PTR && from.kind != RS_TY_STRUCT &&
            from.kind != RS_TY_ENUM) {
            /* Scalar source: dyn data must point at the value. */
            Wire tmp9 = frame(l, from);
            put(l, tmp9, 0, v);
            v.w = tmp9;
        }
        const char *tn = NULL;
        size_t tl = 0;
        if (ekind == RS_TY_STRUCT && esid >= 0 && (size_t)esid < l->mod->struct_count) {
            tn = l->mod->structs[esid].name;
            tl = l->mod->structs[esid].name_len;
        } else if (ekind == RS_TY_ENUM && esid >= 0 && (size_t)esid < l->mod->enum_count) {
            tn = l->mod->enums[esid].name;
            tl = l->mod->enums[esid].name_len;
        } else {
            tn = rs_type_name(ekind);
            tl = strlen(tn);
        }
        if (ekind == RS_TY_STRUCT && esid >= 0 &&
            (size_t)esid < l->mod->struct_count &&
            l->mod->structs[esid].iter_def > 0 &&
            lower_trait_name_eq(dd->trait_name, dd->trait_len, "Iterator", 8)) {
            return (Value){t, v.w, num(lower_type_hash(tn, tl))};
        }
        int impl_id = -1;
        const char *tmpl_tn = NULL;
        size_t tmpl_tl = 0;
        if (ekind == RS_TY_STRUCT && esid >= 0 &&
            (size_t)esid < l->mod->struct_count) {
            const RsStructDef *esd = &l->mod->structs[esid];
            if (esd->is_instance && esd->template_sid >= 0 &&
                (size_t)esd->template_sid < l->mod->struct_count) {
                tmpl_tn = l->mod->structs[esd->template_sid].name;
                tmpl_tl = l->mod->structs[esd->template_sid].name_len;
            }
        }
        int tmpl_impl = -1;
        int fallback_impl = -1;
        int tid = rs_find_trait(l->mod, dd->trait_name, dd->trait_len);
        for (size_t i = 0; i < l->mod->trait_impl_count; i++) {
            const RsTraitImpl *ti = &l->mod->trait_impls[i];
            if (!lower_dyn_impl_matches(l, dd, ti, 0)) continue;
            if (rs_slice_eq(ti->type_name, ti->type_len, tn, tl)) {
                if (fallback_impl < 0) fallback_impl = (int)i;
                bool has_fn = false;
                if (tid >= 0 && (size_t)tid < l->mod->trait_count) {
                    const RsTraitDef *td = &l->mod->traits[tid];
                    for (size_t mi = 0; mi < td->method_count && !has_fn; mi++) {
                        const RsTraitMethodSig *ms = &td->methods[mi];
                        if (ti->type_len + 2 + ms->name_len >= 1024) continue;
                        char mb[1024];
                        memcpy(mb, ti->type_name, ti->type_len);
                        mb[ti->type_len] = '_';
                        mb[ti->type_len + 1] = '_';
                        memcpy(mb + ti->type_len + 2, ms->name, ms->name_len);
                        size_t ml = ti->type_len + 2 + ms->name_len;
                        for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                            if (rs_slice_eq(l->mod->fns[fi].name, l->mod->fns[fi].name_len, mb, ml)) {
                                has_fn = true;
                                break;
                            }
                        }
                    }
                } else {
                    has_fn = true;
                }
                if (has_fn) {
                    impl_id = (int)i;
                    break;
                }
                continue;
            }
            if (tmpl_impl < 0 && tmpl_tn && rs_slice_eq(ti->type_name, ti->type_len, tmpl_tn, tmpl_tl))
                tmpl_impl = (int)i;
        }
        if (impl_id < 0) impl_id = fallback_impl >= 0 ? fallback_impl : tmpl_impl;
        if (impl_id < 0 && ekind == RS_TY_STRUCT && tn && RS_STR_PREFIX(tn, tl, "Debug") && RS_STR_SUFFIX(dd->trait_name, dd->trait_len, "Visit")) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
            impl_id = 0;
        }
        if (impl_id < 0 && dd->trait_len >= 3 &&
            ((RS_STR_EQ(dd->trait_name, dd->trait_len, "Any")) ||
             (dd->trait_len > 5 &&
              memcmp(dd->trait_name + dd->trait_len - 5, "__Any", 5) == 0))) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
            impl_id = 0;
        }
        if (impl_id < 0 && RS_STR_PREFIX(dd->trait_name, dd->trait_len, "Into")) {
            RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
            impl_id = 0;
        }
        if (impl_id < 0) {
            static const char *const io_traits[] = {
                "Write", "Read", "BufRead", "Seek"
            };
            bool io_trait = false;
            for (size_t it9 = 0;
                 it9 < sizeof(io_traits) / sizeof(io_traits[0]); it9++) {
                size_t il9 = strlen(io_traits[it9]);
                if (rs_slice_eq(dd->trait_name, dd->trait_len,
                                io_traits[it9], il9) ||
                    (dd->trait_len > il9 + 2 &&
                     memcmp(dd->trait_name + dd->trait_len - il9 - 2,
                            "__", 2) == 0 &&
                     memcmp(dd->trait_name + dd->trait_len - il9,
                            io_traits[it9], il9) == 0)) {
                    io_trait = true;
                    break;
                }
            }
            if (io_trait) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
                impl_id = 0;
            }
        }
        if (impl_id < 0 && ekind == RS_TY_STRUCT && esid >= 0 &&
            RS_STR_SUFFIX(dd->trait_name, dd->trait_len, "AnyComponent")) {
            /* iocraft's blanket `impl<C: Any + Component> AnyComponent for C`.
             * The dynamic tag carries the concrete struct id + 1 so dispatch
             * can target the component's Component impl methods. */
            return (Value){t, v.w, num(lower_type_hash(tn, tl))};
        }
        if (impl_id < 0) {
            bool is_fn_trait = false;
            if (RS_STR_EQ(dd->trait_name, dd->trait_len, "Fn"))
                is_fn_trait = true;
            else if (RS_STR_EQ(dd->trait_name, dd->trait_len, "FnMut"))
                is_fn_trait = true;
            else if (RS_STR_EQ(dd->trait_name, dd->trait_len, "FnOnce"))
                is_fn_trait = true;
            else if (dd->trait_len > 4 &&
                     (memcmp(dd->trait_name + dd->trait_len - 4, "__Fn", 4) == 0 ||
                      (dd->trait_len > 7 &&
                       (memcmp(dd->trait_name + dd->trait_len - 7,
                               "__FnMut", 7) == 0 ||
                        memcmp(dd->trait_name + dd->trait_len - 8,
                               "__FnOnce", 8) == 0))))
                is_fn_trait = true;
            if (is_fn_trait && from.kind == RS_TY_PTR && from.id >= 0 &&
                (size_t)from.id < l->mod->ptr_count &&
                (l->mod->ptrs[from.id].is_fn ||
                 l->mod->ptrs[from.id].elem_type == RS_TY_VOID)) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
                impl_id = 0;
                /* Dyn Fn dispatch matches on the fn index carried in
                 * the closure value's hi word (fid+1); preserve it
                 * instead of substituting the trait-object hash. */
                if (v.hi != WIRE_NONE)
                    return (Value){t, v.w, v.hi};
            }
        }
        if (impl_id < 0 &&
            lower_trait_name_eq(dd->trait_name, dd->trait_len, "Error", 5)) {
            /* Virtual std::error::Error: opaque error payloads (e.g. the
             * parse error pointer) can be boxed as trait objects without a
             * user-visible impl record. */
            return (Value){t, v.w, v.hi != WIRE_NONE ? v.hi : num(0)};
        }
        if (impl_id < 0 && tn) {
            /* char literals are modelled as i64 integers in this frontend;
             * an impl for char therefore satisfies an i64 receiver. */
            bool want_char = RS_STR_EQ(tn, tl, "i64");
            bool want_i64 = RS_STR_EQ(tn, tl, "char");
            if (want_char || want_i64) {
                for (size_t ai2 = 0; ai2 < l->mod->trait_impl_count; ai2++) {
                    const RsTraitImpl *ti2 = &l->mod->trait_impls[ai2];
                    const char *an2 = want_char ? "char" : "i64";
                    size_t anl2 = want_char ? 4 : 3;
                    if (rs_slice_eq(ti2->trait_name, ti2->trait_len, dd->trait_name, dd->trait_len) &&
                        rs_slice_eq(ti2->type_name, ti2->type_len, an2, anl2)) {
                        impl_id = (int)ai2;
                        break;
                    }
                }
            }
        }
        /* Integer literals default to i64; if exactly one integer
         * type implements the trait, the literal is that type
         * (e.g. `&1` as &dyn Foo with only `impl Foo for isize`). */
        if (impl_id < 0 && ekind >= RS_TY_I8 && ekind <= RS_TY_USIZE) {

            static const RsTypeKind int_kinds[] = { RS_TY_I8, RS_TY_I16,

                RS_TY_I32, RS_TY_I64, RS_TY_ISIZE, RS_TY_U8, RS_TY_U16,

                RS_TY_U32, RS_TY_U64, RS_TY_USIZE };

            int found9 = -1, count9 = 0;

            for (size_t ki9 = 0; ki9 < sizeof(int_kinds) / sizeof(int_kinds[0]); ki9++) {

                const char *kn = rs_type_name(int_kinds[ki9]);

                size_t kl = strlen(kn);

                for (size_t ai3 = 0; ai3 < l->mod->trait_impl_count; ai3++) {

                    const RsTraitImpl *ti3 = &l->mod->trait_impls[ai3];

                    if (rs_slice_eq(ti3->trait_name, ti3->trait_len, dd->trait_name, dd->trait_len) &&

                        rs_slice_eq(ti3->type_name, ti3->type_len, kn, kl)) {

                        found9 = (int)ai3;

                        count9++;

                    }

                }

            }

            if (count9 == 1) impl_id = found9;

        }
        if (impl_id < 0 && tn) {
            /* Blanket impl `impl<X: Bound> Trait for X`: accept when
             * the bound holds for the concrete type (direct impl, an
             * unconditional blanket, or a closure Fn* bound). */
            for (size_t bi9 = 0; impl_id < 0 &&
                                  bi9 < l->mod->blanket_impl_count; bi9++) {
                const struct RsBlanketImplRec *bi9r = &l->mod->blanket_impls[bi9];
                if (!rs_slice_eq(bi9r->trait_name, bi9r->trait_len, dd->trait_name, dd->trait_len))
                    continue;
                if (bi9r->bound_len == 0) { impl_id = 0; break; }
                const char *bn9 = bi9r->bound_name;
                size_t bl9 = bi9r->bound_len;
                if ((RS_STR_EQ(bn9, bl9, "?Sized")) ||
                    (RS_STR_EQ(bn9, bl9, "Send")) ||
                    (RS_STR_EQ(bn9, bl9, "Sync")) ||
                    (RS_STR_EQ(bn9, bl9, "Sized")) ||
                    (RS_STR_EQ(bn9, bl9, "Unpin"))) {
                    impl_id = 0;
                    break;
                }
                if (((RS_STR_EQ(bn9, bl9, "Fn")) ||
                     (RS_STR_EQ(bn9, bl9, "FnMut")) ||
                     (RS_STR_EQ(bn9, bl9, "FnOnce"))) &&
                    from.kind == RS_TY_PTR) {
                    impl_id = 0;
                    break;
                }
                for (size_t ai9 = 0; ai9 < l->mod->trait_impl_count; ai9++) {
                    const RsTraitImpl *ti9 = &l->mod->trait_impls[ai9];
                    if (rs_slice_eq(ti9->trait_name, ti9->trait_len, bn9, bl9) &&
                        rs_slice_eq(ti9->type_name, ti9->type_len, tn, tl)) {
                        impl_id = 0;
                        break;
                    }
                }
            }
        }
        if (impl_id < 0) {
            if (from.kind != RS_TY_PTR && from.kind != RS_TY_STRUCT &&
                from.kind != RS_TY_ENUM) {
                /* No matching impl for a scalar source: keep the
                 * old best-effort stub rather than erroring. */
                return (Value){t, v.w, num(0)};
            }
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "type '%.*s' does not implement trait '%.*s'",
                                   (int)tl, tn, (int)dd->trait_len, dd->trait_name);
        }
        /* Tag with the matched impl's type name, not the source
         * type's: numeric literals default to i64 while the only
         * impl may be for i32 (found via the alias search above),
         * and dyn_method matches candidates by this hash. */
        if (impl_id >= 0 && (size_t)impl_id < l->mod->trait_impl_count) {
            const RsTraitImpl *iti9 = &l->mod->trait_impls[impl_id];
            if (!iti9->is_template &&
                rs_parse_type_name(iti9->type_name, iti9->type_len) != RS_TY_INFER)
                return (Value){t, v.w,
                               num(lower_type_hash(iti9->type_name,
                                                   iti9->type_len))};
        }
        return (Value){t, v.w, num(lower_type_hash(tn, tl))};
    }
    if (t.kind == RS_TY_DYN) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
        return (Value){t, v.w, v.hi != WIRE_NONE ? v.hi : num(0)};
    }
    if ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) &&
        from.kind == RS_TY_PTR &&
        from.id >= 0 && (size_t)from.id < l->mod->ptr_count) {
        Wire addr = v.w;
        int pid = from.id;
        for (int depth = 0; depth < 8; depth++) {
            if (pid < 0 || (size_t)pid >= l->mod->ptr_count) break;
            const RsPtrDef *pd = &l->mod->ptrs[pid];
            if (pd->elem_type == t.kind && pd->elem_struct_id == t.id)
                return value(t, addr);
            if (pd->elem_type == RS_TY_PTR && pd->elem_struct_id >= 0) {
                addr = load(scalar(RS_TY_PTR), addr, 0);
                pid = pd->elem_struct_id;
                continue;
            }
            break;
        }
    }
    /* Autoderef through transparent wrappers for a by-reference receiver:
     * &Box<T> (and &Arc<T>/&Rc<T>/&RefCell<T>/&Mutex<T>) denotes T's address. */
    if ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) &&
        from.kind == RS_TY_PTR && from.id >= 0 &&
        (size_t)from.id < l->mod->ptr_count) {
        RsTypeKind ct = l->mod->ptrs[from.id].elem_type;
        int csid = l->mod->ptrs[from.id].elem_struct_id;
        Wire addr = v.w;
        for (int depth = 0; depth < 6 && ct == RS_TY_STRUCT && csid >= 0 &&
             (size_t)csid < l->mod->struct_count; depth++) {
            const RsStructDef *wsd = &l->mod->structs[csid];
            bool wrapper =
                lower_container_name_starts(wsd->name, wsd->name_len, "Box") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Arc") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Rc") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Lazy") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "OnceLock") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Mutex");
            if (!wrapper || wsd->field_count < 1) break;
            const RsStructField *wf = &wsd->fields[0];
            Type ft = field_type(wf);
            if (ft.kind == RS_TY_PTR) {
                int off = (int)layout(l, type(RS_TY_STRUCT, csid)).offsets[0];
                addr = load(scalar(RS_TY_PTR), addr, off);
                if (!rs_type_is_unresolved(wf->elem_type)) {
                    ct = wf->elem_type;
                    csid = wf->elem_struct_id;
                } else if (ft.id >= 0 && (size_t)ft.id < l->mod->ptr_count) {
                    ct = l->mod->ptrs[ft.id].elem_type;
                    csid = l->mod->ptrs[ft.id].elem_struct_id;
                } else {
                    break;
                }
            } else if (ft.kind == RS_TY_STRUCT || ft.kind == RS_TY_ENUM) {
                ct = ft.kind;
                csid = ft.id;
            } else {
                break;
            }
        }
        if (ct == t.kind && csid == t.id) return value(t, addr);
    }
    if ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) &&
        from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count) {
        RsTypeKind ct = RS_TY_STRUCT;
        int csid = from.id;
        Wire addr = v.w;
        for (int depth = 0; depth < 6 && ct == RS_TY_STRUCT && csid >= 0 &&
             (size_t)csid < l->mod->struct_count; depth++) {
            const RsStructDef *wsd = &l->mod->structs[csid];
            bool wrapper =
                lower_container_name_starts(wsd->name, wsd->name_len, "Box") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Arc") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Rc") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "RefCell") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Lazy") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "OnceLock") ||
                lower_container_name_starts(wsd->name, wsd->name_len, "Mutex");
            if (!wrapper || wsd->field_count < 1) break;
            const RsStructField *wf = &wsd->fields[0];
            Type ft = field_type(wf);
            int off = (int)layout(l, type(RS_TY_STRUCT, csid)).offsets[0];
            if (ft.kind == RS_TY_PTR) {
                addr = load(scalar(RS_TY_PTR), addr, off);
                if (!rs_type_is_unresolved(wf->elem_type)) {
                    ct = wf->elem_type;
                    csid = wf->elem_struct_id;
                } else if (ft.id >= 0 && (size_t)ft.id < l->mod->ptr_count) {
                    ct = l->mod->ptrs[ft.id].elem_type;
                    csid = l->mod->ptrs[ft.id].elem_struct_id;
                } else {
                    break;
                }
            } else if (ft.kind == RS_TY_STRUCT || ft.kind == RS_TY_ENUM) {
                addr = op2(OP_ADD, addr, num((uint64_t)off));
                ct = ft.kind;
                csid = ft.id;
            } else {
                break;
            }
        }
        if (ct == t.kind && csid == t.id) return value(t, addr);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        from.kind == RS_TY_SLICE && l->mod->structs[t.id].iter_def > 0) {
        /* A slice used as an iterator: build the abstract slice iterator
         * frame (ptr/len/pos/flags/desc). */
        int did = l->mod->structs[t.id].iter_def - 1;
        Wire dest = frame(l, t);
        store(scalar(RS_TY_U32), offset(dest, 24), 0, num(0));
        store(scalar(RS_TY_U32), offset(dest, 40), 0, num((uint64_t)did + 1));
        store(scalar(RS_TY_PTR), offset(dest, 0), 0, v.w);
        store(scalar(RS_TY_USIZE), offset(dest, 8), 0,
              v.hi != WIRE_NONE ? v.hi : num(0));
        store(scalar(RS_TY_USIZE), offset(dest, 16), 0, num(0));
        return value(t, dest);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        (from.kind == RS_TY_SLICE || from.kind == RS_TY_ARRAY) &&
        l->mod->structs[t.id].field_count >= 2 &&
        lower_container_name_starts(l->mod->structs[t.id].name,
                                    l->mod->structs[t.id].name_len, "String")) {
        /* Slice/array -> String: data pointer plus stored length, so
         * embedded NULs survive (never derive the length by strlen). */
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, v.w);
        store(scalar(RS_TY_USIZE), dest, 8,
              from.kind == RS_TY_SLICE
                  ? (v.hi != WIRE_NONE ? v.hi : num(0))
                  : num((int64_t)from.len));
        return value(t, dest);
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        (from.kind == RS_TY_SLICE || from.kind == RS_TY_ARRAY) &&
        l->mod->structs[t.id].field_count == 1 &&
        l->mod->structs[t.id].fields[0].type == RS_TY_PTR) {
        const RsStructDef *vsd = &l->mod->structs[t.id];
        bool container_like =
            (RS_STR_PREFIX(vsd->name, vsd->name_len, "Vec")) ||
            (RS_STR_PREFIX(vsd->name, vsd->name_len, "Box")) ||
            (RS_STR_PREFIX(vsd->name, vsd->name_len, "Arc")) ||
            (RS_STR_PREFIX(vsd->name, vsd->name_len, "Rc")) ||
            RS_STR_PREFIX(vsd->name, vsd->name_len, "String") ||
            RS_STR_PREFIX(vsd->name, vsd->name_len, "VecDeque");
        if (container_like) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_SLICE, l->span);
            Wire dest = frame(l, t);
            store(scalar(RS_TY_PTR), dest, 0, v.w);
            return value(t, dest);
        }
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[from.id].iter_def > 0 &&
        RS_STR_PREFIX(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, "Vec"))
        return iter_collect_value(l, v, t);
    if (t.kind == RS_TY_ENUM && from.kind == RS_TY_ENUM &&
        t.id >= 0 && from.id >= 0 && t.id != from.id &&
        (size_t)t.id < l->mod->enum_count &&
        (size_t)from.id < l->mod->enum_count) {
        const RsEnumDef *td = &l->mod->enums[t.id];
        const RsEnumDef *fd = &l->mod->enums[from.id];
        int tte = td->is_instance ? td->template_eid : t.id;
        int fte = fd->is_instance ? fd->template_eid : from.id;
        bool same_enum_tpl = (tte == fte && tte >= 0);
        if (!same_enum_tpl) {
            size_t tb = 0, fb = 0;
            while (tb + 1 < td->name_len &&
                   !(td->name[tb] == '_' && td->name[tb + 1] == '_')) tb++;
            while (fb + 1 < fd->name_len &&
                   !(fd->name[fb] == '_' && fd->name[fb + 1] == '_')) fb++;
            if (tb > 0 && rs_slice_eq(td->name, tb, fd->name, fb))
                same_enum_tpl = true;
        }
        if (same_enum_tpl) {
            Wire dest = frame(l, t);
            Layout tl = layout(l, t), fl = layout(l, from);
            Wire tagw = tag(l, v);
            copy_bytes(dest, WIRE_NONE, tl.size);
            tag_store(l, dest, t, tagw);
            unsigned end = label();
            for (size_t fi = 0; fi < fd->variant_count; fi++) {
                const RsEnumVariant *fv = &fd->variants[fi];
                if (!fv->has_payload) continue;
                int tv = rs_find_enum_variant(td, fv->name, fv->name_len);
                if (tv < 0 || !td->variants[tv].has_payload) continue;
                unsigned next = label();
                branch(OP_BRNZ, cmp(CC_NE, tagw, num(fi)), next);
                Type spt = variant_type(fv);
                Type dpt = variant_type(&td->variants[tv]);
                Value dv;
                if (fv->payload_type_param && fv->payload_type == RS_TY_VOID) {
                    dv = default_value(l, dpt);
                } else if (spt.kind == RS_TY_VOID) {
                    if (layout(l, dpt).size > 0)
                        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
                    dv = default_value(l, dpt);
                } else if (rs_type_is_unresolved(spt.kind) ||
                    rs_type_is_unresolved(dpt.kind)) {
                    Value sv = fetch(l, spt, v.w, (int)fl.offsets[0]);
                    unsigned sn = layout(l, spt).size;
                    unsigned dn = layout(l, dpt).size;
                    unsigned cn = sn < dn ? sn : dn;
                    Wire daddr = offset(dest, tl.offsets[0]);
                    if (record(l, spt) || rs_type_is_unresolved(spt.kind)) {
                        if (cn) copy_bytes(daddr, sv.w, cn);
                    } else {
                        store(scalar(RS_TY_U64), daddr, 0, sv.w);
                    }
                    dv = value(dpt, daddr);
                } else {
                    Value sv = fetch(l, spt, v.w, (int)fl.offsets[0]);
                    dv = convert(l, dpt, sv);
                }
                put(l, dest, (int)tl.offsets[0], dv);
                jump(end);
                mark(next);
            }
            mark(end);
            return value(t, dest);
        }
    }
    if ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) &&
        !(t.kind == from.kind && t.id == from.id)) {
        Value r = convert_from_fn(l, t, v);
        if (r.w != WIRE_NONE) return r;
    }
    if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_ARRAY &&
        (t.elem == RS_TY_INFER || from.elem == RS_TY_INFER)) {
        return from.elem != RS_TY_INFER ? v : (Value){t, v.w, v.hi};
    }
    if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_ARRAY &&
        t.len > 0 && t.len == from.len) {
        Type te = element(l, t), fe = element(l, from);
        if (!(te.kind == fe.kind && te.id == fe.id) &&
            !record(l, te) && !record(l, fe)) {
            Wire dest = frame(l, t);
            unsigned tsz = layout(l, te).size, fsz = layout(l, fe).size;
            for (size_t i = 0; i < t.len; i++) {
                Value item = fetch(l, fe, v.w, (int)(i * fsz));
                put(l, dest, (int)(i * tsz), convert(l, te, item));
            }
            return value(t, dest);
        }
    }
    /* &String coerces to &str. String is a one-word handle in this model, so
     * the byte length is not carried; the slice keeps the data pointer with a
     * zero length. This is an explicit lowering shim, not a silent success. */
    if (t.kind == RS_TY_SLICE &&
        ((from.kind == RS_TY_STRUCT && from.id >= 0 &&
          (size_t)from.id < l->mod->struct_count &&
          lower_struct_is_string_like(&l->mod->structs[from.id])) ||
         (from.kind == RS_TY_PTR && from.id >= 0 &&
          (size_t)from.id < l->mod->ptr_count &&
          l->mod->ptrs[from.id].elem_type == RS_TY_STRUCT &&
          l->mod->ptrs[from.id].elem_struct_id >= 0 &&
          (size_t)l->mod->ptrs[from.id].elem_struct_id < l->mod->struct_count &&
          lower_struct_is_string_like(
              &l->mod->structs[l->mod->ptrs[from.id].elem_struct_id])))) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_SLICE, l->span);
        Wire ptr = load(scalar(RS_TY_PTR), v.w, 0);
        Wire len = load(scalar(RS_TY_USIZE), v.w, 8);
        return (Value){t, ptr, len};
    }
    /* core::slice::from_ref(&x) is represented by the parser as its single
     * argument. A boxed scalar/tuple-struct value becomes a one-element
     * slice over the boxed inner value. */
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count) {
        const RsStructDef *wsd = &l->mod->structs[from.id];
        bool wrapper =
            (RS_STR_PREFIX(wsd->name, wsd->name_len, "Box")) ||
            (RS_STR_PREFIX(wsd->name, wsd->name_len, "Arc")) ||
            (RS_STR_PREFIX(wsd->name, wsd->name_len, "Rc"));
        if (wrapper && wsd->field_count >= 1 &&
            wsd->template_arg_count >= 1 &&
            wsd->template_args[0] != RS_TY_SLICE &&
            wsd->fields[0].elem_type != RS_TY_INFER &&
            (t.elem == RS_TY_INFER ||
             (wsd->fields[0].elem_type == t.elem &&
              wsd->fields[0].elem_struct_id == t.elem_id))) {
            if (t.elem == RS_TY_INFER && t.id >= 0 &&
                (size_t)t.id < l->mod->slice_count) {
                l->mod->slices[t.id].elem_type = wsd->fields[0].elem_type;
                l->mod->slices[t.id].elem_struct_id = wsd->fields[0].elem_struct_id;
                t.elem = wsd->fields[0].elem_type;
                t.elem_id = wsd->fields[0].elem_struct_id;
            }
            Wire inner = load(scalar(RS_TY_PTR), v.w, 0);
            return (Value){t, inner, num(1)};
        }
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_ARRAY) {
        return (Value){t, v.w, num(from.len)};
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_STRUCT &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[from.id].iter_def > 0) {
        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, l->span);
        Wire ptr = load(scalar(RS_TY_PTR), v.w, 0);
        Wire len = load(scalar(RS_TY_USIZE), v.w, 8);
        return (Value){t, ptr, len};
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_STRUCT &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count) {
        /* Vec<T>/String autoderef to a slice value: build the
         * (data, len) pair from the container handle. */
        Type vt9;
        if (lower_vec_info(l, from, &vt9))
            return (Value){t, vec_data_field(l, v.w), vec_len_field(l, v.w)};
        const RsStructDef *fsd9 = &l->mod->structs[from.id];
        if (lower_struct_is_string_like(fsd9)) {
            Wire data9 = load(scalar(RS_TY_PTR), v.w, 0);
            Wire len9 = load(scalar(RS_TY_USIZE), v.w, 8);
            return (Value){t, data9, len9};
        }
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        from.kind == RS_TY_ARRAY &&
        RS_STR_PREFIX(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, "Vec"))
        return array_collect_value(l, v, t);
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        /* `Vec<T>` from a slice view (`&[T]`, `&[T; N]`, `&str`/byte
         * slice via `.into()`/`From`). Copy the elements through the
         * regular Vec builder so owned storage is created. */
        Type vet;
        if (lower_vec_info(l, t, &vet) &&
            (from.kind == RS_TY_SLICE || from.kind == RS_TY_ARRAY ||
             from.kind == RS_TY_PTR)) {
            Type st;
            Wire data = WIRE_NONE, len = num(0);
            Type et = scalar(RS_TY_INFER);
            if (lower_slice_view(l, v, &st, &data, &len, &et) &&
                data != WIRE_NONE) {
                Value sv = (Value){st, data, len};
                return vec_from_value(l, t, vet, sv);
            }
        }
        /* String-like owned containers (`String`/`OsString`/`PathBuf`)
         * from a byte slice view (`&str`/`&[u8]` via `.into()`/`From`):
         * copy the bytes into the (data, len) layout. */
        if (lower_struct_is_string_like(&l->mod->structs[t.id]) &&
            from.kind == RS_TY_SLICE && from.id >= 0 &&
            (size_t)from.id < l->mod->slice_count) {
            const RsSliceDef *sd9 = &l->mod->slices[from.id];
            if (sd9->elem_type == RS_TY_U8 || sd9->elem_type == RS_TY_INFER) {
                Type st;
                Wire data = WIRE_NONE, len = num(0);
                Type et = scalar(RS_TY_INFER);
                if (lower_slice_view(l, v, &st, &data, &len, &et) &&
                    data != WIRE_NONE)
                    return lower_string_from_bytes(l, t, data, len);
            }
        }
    }
    if (t.kind == RS_TY_SLICE && from.kind >= RS_TY_I8 && from.kind <= RS_TY_USIZE) {
        return (Value){t, v.w, num(0)};
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_PTR) {
        /* &Vec<T>/&String coerce to a slice over their elements, not over
         * their own struct bytes. */
        if (from.id >= 0 && (size_t)from.id < l->mod->ptr_count) {
            const RsPtrDef *fpd = &l->mod->ptrs[from.id];
            if (fpd->elem_type == RS_TY_STRUCT && fpd->elem_struct_id >= 0 &&
                (size_t)fpd->elem_struct_id < l->mod->struct_count) {
                Type vt;
                if (lower_vec_info(l, type(RS_TY_STRUCT, fpd->elem_struct_id),
                                   &vt))
                    return (Value){t, vec_data_field(l, v.w),
                                   vec_len_field(l, v.w)};
                const RsStructDef *fsd =
                    &l->mod->structs[fpd->elem_struct_id];
                if (lower_container_name_starts(fsd->name, fsd->name_len,
                                                "String")) {
                    Wire data = load(scalar(RS_TY_PTR), v.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), v.w, 8);
                    return (Value){t, data, len};
                }
            }
        }
        /* &Struct with a Deref-to-slice impl coerces through the
         * impl, not by reinterpreting the struct address. */
        {
            int dsid2 = -1;
            if (from.id >= 0 && (size_t)from.id < l->mod->ptr_count &&
                l->mod->ptrs[from.id].elem_type == RS_TY_STRUCT &&
                l->mod->ptrs[from.id].elem_struct_id >= 0 &&
                (size_t)l->mod->ptrs[from.id].elem_struct_id <
                    l->mod->struct_count)
                dsid2 = l->mod->ptrs[from.id].elem_struct_id;
            else if (from.elem == RS_TY_STRUCT && from.elem_id >= 0 &&
                     (size_t)from.elem_id < l->mod->struct_count)
                dsid2 = from.elem_id;
            if (dsid2 >= 0) {
                const RsStructDef *dsd2 = &l->mod->structs[dsid2];
                static const char *const k_ptr_deref[] = {
                    "deref", "deref_mut", "as_slice", "as_mut_slice"
                };
                for (size_t mi = 0;
                     mi < sizeof(k_ptr_deref) / sizeof(k_ptr_deref[0]); mi++) {
                    char fnm[1024];
                    int fl = snprintf(fnm, sizeof(fnm), "%.*s__%s",
                                      (int)(dsd2->name_len < 800 ? dsd2->name_len : 800),
                                      dsd2->name, k_ptr_deref[mi]);
                    if (fl <= 0 || (size_t)fl >= sizeof(fnm)) continue;
                    int fid = -1;
                    for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                        if (l->mod->fns[fi].name_len == (size_t)fl &&
                            memcmp(l->mod->fns[fi].name, fnm, (size_t)fl) == 0) {
                            fid = (int)fi;
                            break;
                        }
                    }
                    if (fid < 0 || l->mod->fns[fid].param_count != 1) continue;
                    Type mret = type(l->mod->fns[fid].ret_type,
                                     l->mod->fns[fid].ret_struct_id);
                    if (mret.kind != RS_TY_SLICE) continue;
                    Wire argv[1] = { v.w };
                    Value mv = call_fn_value(l, fid, mret, argv, 1);
                    return (Value){t, mv.w, mv.hi};
                }
            }
        }
        return (Value){t, v.w, v.hi != WIRE_NONE ? v.hi : num(0)};
    }
    if (t.kind == RS_TY_PTR && from.kind == RS_TY_SLICE) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_PTR && t.id >= 0 &&
        (size_t)t.id < l->mod->ptr_count &&
        l->mod->ptrs[t.id].elem_type == RS_TY_SLICE &&
        from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count) {
        /* &Vec<T>/&String autoderef to a fat &[T]/&str pointer: build
         * the (data, len) pair instead of passing the struct frame
         * address, which a by-value &[T] receiver would misread as
         * an empty slice. */
        Type vt9;
        if (lower_vec_info(l, from, &vt9))
            return (Value){t, vec_data_field(l, v.w), vec_len_field(l, v.w)};
        const RsStructDef *fsd9 = &l->mod->structs[from.id];
        if (lower_struct_is_string_like(fsd9)) {
            Wire data9 = load(scalar(RS_TY_PTR), v.w, 0);
            Wire len9 = load(scalar(RS_TY_USIZE), v.w, 8);
            return (Value){t, data9, len9};
        }
    }
    if (t.kind == RS_TY_PTR && from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count &&
        lower_struct_is_string_like(&l->mod->structs[from.id]) &&
        !(t.id >= 0 && (size_t)t.id < l->mod->ptr_count &&
          l->mod->ptrs[t.id].elem_type == RS_TY_STRUCT &&
          l->mod->ptrs[t.id].elem_struct_id == from.id))
        /* Coercing String to &str or *const u8 loads the data word. A
         * destination of &String itself (pointee is the String
         * struct) must instead fall through to the record branch
         * below and pass the frame address. */
        return value(t, load(scalar(RS_TY_PTR), v.w, 0));
    if (t.kind == RS_TY_PTR && record(l, from)) {
        return value(t, v.w);
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count) {
        const RsStructDef *td = &l->mod->structs[t.id];
        const RsStructDef *fd = &l->mod->structs[from.id];
        if (t.id != from.id && lower_struct_is_string_like(td) &&
            lower_struct_is_string_like(fd))
            return value(t, v.w);
        bool tb = RS_STR_EQ(td->name, td->name_len, "Box") ||
                  RS_STR_PREFIX_GT(td->name, td->name_len, "Box__");
        bool fb = RS_STR_EQ(fd->name, fd->name_len, "Box") ||
                  RS_STR_PREFIX_GT(fd->name, fd->name_len, "Box__");
        if (tb && fb && td->template_arg_count >= 1 && fd->template_arg_count >= 1 &&
            td->template_args[0] == RS_TY_STRUCT &&
            fd->template_args[0] == RS_TY_STRUCT &&
            td->template_arg_sids[0] >= 0 && fd->template_arg_sids[0] >= 0) {
            int dsid = td->template_arg_sids[0];
            int ssid = fd->template_arg_sids[0];
            if ((size_t)dsid < l->mod->struct_count &&
                (size_t)ssid < l->mod->struct_count &&
                dst_unsizing_fields(l, dsid, ssid, NULL)) {
                Wire srcptr = load(scalar(RS_TY_PTR), v.w, 0);
                Wire frame_dst = dst_frame_from_sized(l, dsid, ssid, srcptr);
                Wire dest = frame(l, t);
                store(scalar(RS_TY_PTR), dest, 0, frame_dst);
                return value(t, dest);
            }
        }
    }
    if ((t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) &&
        from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count) {
        const RsStructDef *fsd = &l->mod->structs[from.id];
        bool guard_wrapper =
            lower_container_name_starts(fsd->name, fsd->name_len, "RwLockReadGuard") ||
            lower_container_name_starts(fsd->name, fsd->name_len, "RwLockWriteGuard") ||
            lower_container_name_starts(fsd->name, fsd->name_len, "MutexGuard") ||
            lower_container_name_starts(fsd->name, fsd->name_len, "MappedRwLockReadGuard") ||
            lower_container_name_starts(fsd->name, fsd->name_len, "MappedRwLockWriteGuard") ||
            lower_container_name_starts(fsd->name, fsd->name_len, "MappedMutexGuard") ||
            lower_is_synthetic_ref_guard(fsd->name, fsd->name_len);
        if (guard_wrapper && fsd->template_arg_count >= 1) {
            size_t ta = fsd->template_arg_count - 1;
            if (fsd->template_args[ta] == t.kind &&
                fsd->template_arg_sids[ta] == t.id) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
                return value(t, v.w);
            }
        }
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        RS_STR_PREFIX(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, "Box__") &&
        RS_STR_PREFIX(l->mod->structs[from.id].name, l->mod->structs[from.id].name_len, "Box__") &&
        l->mod->structs[t.id].field_count > 0 &&
        l->mod->structs[t.id].fields[0].type == RS_TY_DYN &&
        l->mod->structs[t.id].fields[0].struct_id >= 0) {
        const RsStructField *sf = &l->mod->structs[from.id].fields[0];
        int dyn_id = l->mod->structs[t.id].fields[0].struct_id;
        if (sf->elem_type != RS_TY_DYN && dyn_id >= 0 &&
            (size_t)dyn_id < l->mod->dyn_count) {
            const RsDynDef *dd = &l->mod->dyns[dyn_id];
            const char *tn = NULL;
            size_t tl = 0;
            if (sf->elem_type == RS_TY_STRUCT && sf->elem_struct_id >= 0 &&
                (size_t)sf->elem_struct_id < l->mod->struct_count) {
                tn = l->mod->structs[sf->elem_struct_id].name;
                tl = l->mod->structs[sf->elem_struct_id].name_len;
            } else if (sf->elem_type == RS_TY_ENUM && sf->elem_struct_id >= 0 &&
                       (size_t)sf->elem_struct_id < l->mod->enum_count) {
                tn = l->mod->enums[sf->elem_struct_id].name;
                tl = l->mod->enums[sf->elem_struct_id].name_len;
            } else {
                tn = rs_type_name(sf->elem_type);
                tl = strlen(tn);
            }
            int impl_id = -1;
            for (size_t i = 0; i < l->mod->trait_impl_count; i++) {
                const RsTraitImpl *ti = &l->mod->trait_impls[i];
                if (lower_dyn_impl_matches(l, dd, ti, 0) &&
                    rs_slice_eq(ti->type_name, ti->type_len, tn, tl)) {
                    impl_id = (int)i;
                    break;
                }
            }
            if (impl_id >= 0) {
                Wire data = load(scalar(RS_TY_PTR), v.w, 0);
                Wire dest = frame(l, t);
                put(l, dest, 0, (Value){type(RS_TY_DYN, dyn_id), data,
                                        num((uint64_t)impl_id)});
                return value(t, dest);
            }
        }
    }
    if (t.kind == RS_TY_STRUCT && from.kind != RS_TY_DYN &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *bsd = &l->mod->structs[t.id];
        bool is_box = RS_STR_EQ(bsd->name, bsd->name_len, "Box") ||
                      RS_STR_PREFIX_GT(bsd->name, bsd->name_len, "Box__");
        if (is_box && bsd->field_count > 0 &&
            bsd->fields[0].type == RS_TY_DYN &&
            bsd->fields[0].struct_id >= 0 &&
            (size_t)bsd->fields[0].struct_id < l->mod->dyn_count) {
            bool from_is_box = false;
            if (from.kind == RS_TY_STRUCT && from.id >= 0 &&
                (size_t)from.id < l->mod->struct_count) {
                const RsStructDef *fsd = &l->mod->structs[from.id];
                from_is_box = RS_STR_EQ(fsd->name, fsd->name_len, "Box") ||
                              RS_STR_PREFIX_GT(fsd->name, fsd->name_len, "Box__");
            }
            if (!from_is_box) {
                int dyn_id = bsd->fields[0].struct_id;
                uint32_t bytes = layout(l, from).size;
                if (!bytes) bytes = 1;
                Wire sz = num(bytes);
                Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                scalar(RS_TY_PTR), &sz, 1);
                if (record(l, from)) copy_bytes(mem, v.w, bytes);
                else put(l, mem, 0, v);
                Value dv = convert(l, type(RS_TY_DYN, dyn_id),
                                   value(from, mem));
                Wire dest = frame(l, t);
                put(l, dest, 0, dv);
                return value(t, dest);
            }
        }
    }
    if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
        t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[t.id].iter_def > 0 && l->mod->structs[from.id].iter_def > 0) {
        int td = l->mod->structs[t.id].iter_def - 1;
        int fd = l->mod->structs[from.id].iter_def - 1;
        if ((size_t)td < l->mod->iter_count && (size_t)fd < l->mod->iter_count &&
            (l->mod->iters[td].kind == RS_ITER_ABSTRACT ||
             l->mod->iters[fd].kind == RS_ITER_ABSTRACT))
            return (Value){t, v.w, v.hi};
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_STRUCT &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[from.id].iter_def > 0 &&
        l->mod->iters[l->mod->structs[from.id].iter_def - 1].kind ==
            RS_ITER_SLICE) {
        return (Value){t, load(scalar(RS_TY_PTR), v.w, 0),
                       load(scalar(RS_TY_USIZE), offset(v.w, 8), 0)};
    }
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_STRUCT &&
        from.id >= 0 && (size_t)from.id < l->mod->struct_count) {
        const RsStructDef *fsd = &l->mod->structs[from.id];
        static const char *const k_slice_methods[] = {
            "deref", "deref_mut", "as_slice", "as_mut_slice", "as_ref", "as_mut"
        };
        for (size_t mi = 0;
             mi < sizeof(k_slice_methods) / sizeof(k_slice_methods[0]); mi++) {
            char fnm[1024];
            int fl = snprintf(fnm, sizeof(fnm), "%.*s__%s",
                              (int)(fsd->name_len < 800 ? fsd->name_len : 800),
                              fsd->name, k_slice_methods[mi]);
            if (fl <= 0 || (size_t)fl >= sizeof(fnm)) continue;
            int fid = -1;
            for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                if (l->mod->fns[fi].name_len == (size_t)fl &&
                    memcmp(l->mod->fns[fi].name, fnm, (size_t)fl) == 0) {
                    fid = (int)fi;
                    break;
                }
            }
            if (fid < 0 || l->mod->fns[fid].param_count != 1) continue;
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = v.w;
            Type mret = type(l->mod->fns[fid].ret_type,
                             l->mod->fns[fid].ret_struct_id);
            if (mret.kind == RS_TY_SLICE) {
                Value mv = call_fn_value(l, fid, mret, argv, n);
                return (Value){t, mv.w, mv.hi};
            }
        }
        return (Value){t, num(0), num(0)};
    }
    /* Deref coercion to a slice reference: `&Struct` (or an owned
     * Struct) used where `&[T]` is expected must run the user's
     * Deref/as_slice impl instead of reinterpreting the struct
     * pointer as the fat pair (data = address, length = 0). Only
     * fires when such an impl exists; otherwise fall through. */
    if ((t.kind == RS_TY_SLICE || is_fat_ptr(t)) &&
        (t.kind == RS_TY_SLICE ||
         t.elem == RS_TY_SLICE ||
         (t.id >= 0 && (size_t)t.id < l->mod->ptr_count &&
          l->mod->ptrs[t.id].elem_type == RS_TY_SLICE))) {
        int src_sid = -1;
        if (from.kind == RS_TY_STRUCT && from.id >= 0 &&
            (size_t)from.id < l->mod->struct_count)
            src_sid = from.id;
        else if (from.kind == RS_TY_PTR && from.id >= 0 &&
                 (size_t)from.id < l->mod->ptr_count &&
                 l->mod->ptrs[from.id].elem_type == RS_TY_STRUCT &&
                 l->mod->ptrs[from.id].elem_struct_id >= 0 &&
                 (size_t)l->mod->ptrs[from.id].elem_struct_id <
                     l->mod->struct_count)
            src_sid = l->mod->ptrs[from.id].elem_struct_id;
        else if (from.kind == RS_TY_PTR && from.elem == RS_TY_STRUCT &&
                 from.elem_id >= 0 &&
                 (size_t)from.elem_id < l->mod->struct_count)
            src_sid = from.elem_id;
        if (src_sid >= 0) {
            const RsStructDef *fsd = &l->mod->structs[src_sid];
            static const char *const k_deref_methods[] = {
                "deref", "as_slice"
            };
            for (size_t mi = 0;
                 mi < sizeof(k_deref_methods) / sizeof(k_deref_methods[0]);
                 mi++) {
                char fnm[1024];
                int fl = snprintf(fnm, sizeof(fnm), "%.*s__%s",
                                  (int)(fsd->name_len < 800 ? fsd->name_len : 800),
                                  fsd->name, k_deref_methods[mi]);
                if (fl <= 0 || (size_t)fl >= sizeof(fnm)) continue;
                int fid = -1;
                for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                    if (l->mod->fns[fi].name_len == (size_t)fl &&
                        memcmp(l->mod->fns[fi].name, fnm, (size_t)fl) == 0) {
                        fid = (int)fi;
                        break;
                    }
                }
                if (fid < 0 || l->mod->fns[fid].param_count != 1) continue;
                Type mret = type(l->mod->fns[fid].ret_type,
                                 l->mod->fns[fid].ret_struct_id);
                if (mret.kind != RS_TY_SLICE) continue;
                Wire argv[1] = { v.w };
                Value mv = call_fn_value(l, fid, mret, argv, 1);
                return (Value){t, mv.w, mv.hi};
            }
        }
    }
    /* Single-field newtype wrappers (StateID(SmallIndex(u32))) convert
     * to a scalar target by unwrapping to the inner field; without
     * this the frame address wire leaks out as the scalar value. */
    if (from.kind == RS_TY_STRUCT && from.id >= 0 &&
        (size_t)from.id < l->mod->struct_count &&
        l->mod->structs[from.id].field_count == 1 &&
        ((l->mod->structs[from.id].fields[0].type >= RS_TY_BOOL &&
          l->mod->structs[from.id].fields[0].type <= RS_TY_F64) ||
         (l->mod->structs[from.id].fields[0].type == RS_TY_STRUCT &&
          l->mod->structs[from.id].fields[0].struct_id >= 0 &&
          (size_t)l->mod->structs[from.id].fields[0].struct_id <
              l->mod->struct_count &&
          l->mod->structs[l->mod->structs[from.id].fields[0].struct_id]
              .field_count == 1)) &&
        t.kind >= RS_TY_BOOL && t.kind <= RS_TY_F64) {
        const RsStructDef *sd9 = &l->mod->structs[from.id];
        Type ft9 = field_type(&sd9->fields[0]);
        Layout r9 = layout(l, from);
        Value fv9 = fetch(l, ft9, v.w, (int)r9.offsets[0]);
        return convert(l, t, fv9);
    }
    if (record(l, t) || record(l, from) || t.kind == RS_TY_SLICE || from.kind == RS_TY_SLICE) {
        if (t.kind != from.kind || (t.kind != RS_TY_ARRAY && t.id != from.id) ||
            (t.kind == RS_TY_ARRAY && (t.len != from.len || t.elem != from.elem ||
                                       (t.elem >= RS_TY_STRUCT && t.elem_id != from.elem_id)))) {
            if (t.kind == RS_TY_TUPLE && from.kind == RS_TY_TUPLE &&
                t.id >= 0 && (size_t)t.id < l->mod->tuple_count &&
                from.id >= 0 && (size_t)from.id < l->mod->tuple_count) {
                const RsTupleDef *td = &l->mod->tuples[t.id];
                const RsTupleDef *fd = &l->mod->tuples[from.id];
                if (td->count == fd->count) {
                    Layout tl = layout(l, t), fl = layout(l, from);
                    Wire dest = frame(l, t);
                    for (size_t ti = 0; ti < td->count; ti++) {
                        Type st = tuple_elem_type(fd, ti);
                        Type dt = tuple_elem_type(td, ti);
                        Value sv = fetch(l, st, v.w, (int)fl.offsets[ti]);
                        put(l, dest, (int)tl.offsets[ti],
                            convert(l, dt, sv));
                    }
                    return value(t, dest);
                }
            }
            bool same_tpl = false;
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                from.id >= 0 && (size_t)from.id < l->mod->struct_count) {
                int ts = l->mod->structs[t.id].template_sid;
                int fs = l->mod->structs[from.id].template_sid;
                same_tpl = (ts >= 0 && ts == fs) ||
                           ts == from.id || fs == t.id ||
                           (rs_slice_eq(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, l->mod->structs[from.id].name, l->mod->structs[from.id].name_len));
            }
            if (same_tpl) {
                Wire dest = frame(l, t);
                copy_bytes(dest, v.w, layout(l, t).size);
                return value(t, dest);
            }
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                from.id >= 0 && (size_t)from.id < l->mod->struct_count) {
                const RsStructDef *tsd = &l->mod->structs[t.id];
                const RsStructDef *fsd = &l->mod->structs[from.id];
                /* `String -> Vec<u8>` via Into/From. */
                if (lower_container_name_starts(tsd->name, tsd->name_len, "Vec") &&
                    lower_container_name_starts(fsd->name, fsd->name_len, "String") &&
                    tsd->template_arg_count >= 1 &&
                    tsd->template_args[0] == RS_TY_U8) {
                    int slid = rs_intern_slice(l->mod, RS_TY_U8, -1, false);
                    Wire ptr = load(scalar(RS_TY_PTR), v.w, 0);
                    Wire len = load(scalar(RS_TY_USIZE), v.w, 8);
                    Value sv = {type(RS_TY_SLICE, slid), ptr, len};
                    return vec_from_value(l, t, scalar(RS_TY_U8), sv);
                }
                /* `Vec<T> -> Box<[T]>` (and Arc/Rc slices) via Into. */
                bool box_slice =
                    (lower_container_name_starts(tsd->name, tsd->name_len, "Box") ||
                     lower_container_name_starts(tsd->name, tsd->name_len, "Arc") ||
                     lower_container_name_starts(tsd->name, tsd->name_len, "Rc")) &&
                    tsd->template_arg_count >= 1 &&
                    tsd->template_args[0] == RS_TY_SLICE;
                Type vet0 = scalar(RS_TY_INFER);
                if (box_slice && lower_vec_info(l, from, &vet0)) {
                    Wire args9[1] = { v.w };
                    Wire pair9 = vec_cfrt_call(l, "cf_vec_into_boxed_slice",
                                               scalar(RS_TY_PTR), args9, 1);
                    Wire data9 = load(scalar(RS_TY_PTR), pair9, 0);
                    Wire len9 = load(scalar(RS_TY_USIZE), pair9, 8);
                    Wire dest9 = frame(l, t);
                    if (tsd->field_count >= 1 &&
                        field_type(&tsd->fields[0]).kind == RS_TY_PTR &&
                        is_fat_ptr(field_type(&tsd->fields[0]))) {
                        Layout dl9 = layout(l, t);
                        put(l, dest9, (int)dl9.offsets[0],
                            (Value){field_type(&tsd->fields[0]), data9, len9});
                    } else {
                        store(scalar(RS_TY_PTR), dest9, 0, data9);
                        store(scalar(RS_TY_USIZE), dest9, 8, len9);
                    }
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, l->span);
                    return value(t, dest9);
                }
                bool wrapper =
                    lower_container_name_starts(tsd->name, tsd->name_len, "Box") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "Arc") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "Rc") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "Mutex") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "RefCell") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "Cow") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "Lazy") ||
                    lower_container_name_starts(tsd->name, tsd->name_len, "OnceLock");
                if (wrapper) {
                    int match_field = -1;
                    for (size_t fi = 0; fi < tsd->field_count; fi++) {
                        Type ft = field_type(&tsd->fields[fi]);
                        if (ft.kind != RS_TY_STRUCT && ft.kind != RS_TY_ENUM)
                            continue;
                        if (ft.kind == from.kind && ft.id == from.id) {
                            match_field = (int)fi;
                            break;
                        }
                        if (ft.kind == RS_TY_STRUCT && ft.id >= 0 &&
                            (size_t)ft.id < l->mod->struct_count) {
                            int fts = l->mod->structs[ft.id].template_sid;
                            int ffs = l->mod->structs[from.id].template_sid;
                            if (fts == from.id || ffs == ft.id ||
                                (fts >= 0 && fts == ffs) ||
                                (rs_slice_eq(l->mod->structs[ft.id].name, l->mod->structs[ft.id].name_len, l->mod->structs[from.id].name, l->mod->structs[from.id].name_len))) {
                                match_field = (int)fi;
                                break;
                            }
                        }
                    }
                    if (match_field >= 0) {
                        Wire dest = frame(l, t);
                        Layout tl = layout(l, t);
                        copy_bytes(dest, WIRE_NONE, tl.size);
                        Type ft = field_type(&tsd->fields[match_field]);
                        put(l, dest, (int)tl.offsets[match_field],
                            convert(l, ft, v));
                        RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, l->span);
                        return value(t, dest);
                    }
                }
            }
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
                t.id != from.id) {
                /* User Deref/DerefMut conversion: a wrapper struct passed
                 * where its target struct is expected. */
                const RsStructDef *fsd9 = &l->mod->structs[from.id];
                static const char *const dsfx9[2] = { "deref_mut", "deref" };
                for (int dp9 = 0; dp9 < 2; dp9++) {
                    size_t sflen9 = strlen(dsfx9[dp9]);
                    int dfid9 = -1;
                    for (size_t fi9 = 0; fi9 < l->mod->fn_count; fi9++) {
                        const RsFn *cf9 = &l->mod->fns[fi9];
                        if (cf9->param_count != 1 || cf9->type_param_count > 0)
                            continue;
                        if (cf9->name_len < sflen9 + 2 ||
                            memcmp(cf9->name + cf9->name_len - sflen9,
                                   dsfx9[dp9], sflen9) != 0 ||
                            cf9->name[cf9->name_len - sflen9 - 1] != '_' ||
                            cf9->name[cf9->name_len - sflen9 - 2] != '_')
                            continue;
                        if (cf9->name_len >= fsd9->name_len + 2 &&
                            memcmp(cf9->name, fsd9->name, fsd9->name_len) == 0 &&
                            cf9->name[fsd9->name_len] == '_' &&
                            cf9->name[fsd9->name_len + 1] == '_') {
                            dfid9 = (int)fi9;
                            break;
                        }
                    }
                    if (dfid9 < 0) continue;
                    Type drt9 = type(l->mod->fns[dfid9].ret_type,
                                     l->mod->fns[dfid9].ret_struct_id);
                    if (drt9.kind != RS_TY_PTR || drt9.id < 0 ||
                        (size_t)drt9.id >= l->mod->ptr_count)
                        continue;
                    const RsPtrDef *dpd9 = &l->mod->ptrs[drt9.id];
                    if (dpd9->elem_type != t.kind || dpd9->elem_struct_id != t.id)
                        continue;
                    Wire darg9[1] = { v.w };
                    Value dv9 = call_fn_value(l, dfid9, drt9, darg9, 1);
                    return fetch(l, t, dv9.w, 0);
                }
            }
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                from.id >= 0 && (size_t)from.id < l->mod->struct_count &&
                l->mod->structs[from.id].iter_def > 0 &&
                (size_t)(l->mod->structs[from.id].iter_def - 1) <
                    l->mod->iter_count &&
                l->mod->iters[l->mod->structs[from.id].iter_def - 1].kind ==
                    RS_ITER_RANGE &&
                l->mod->structs[t.id].iter_def == 0 &&
                l->mod->structs[t.id].field_count >= 2 &&
                RS_STR_PREFIX(l->mod->structs[t.id].name, l->mod->structs[t.id].name_len, "Range")) {
                const RsIterDef *idf =
                    &l->mod->iters[l->mod->structs[from.id].iter_def - 1];
                Type it = type(idf->item_type, idf->item_sid);
                Layout tl = layout(l, t);
                Wire dest = frame(l, t);
                Value lo = fetch(l, it, offset(v.w, 64), 0);
                Value hi = fetch(l, it, offset(v.w, 32), 0);
                const RsStructField *fs = &l->mod->structs[t.id].fields[0];
                const RsStructField *fe = &l->mod->structs[t.id].fields[1];
                put(l, dest, (int)tl.offsets[0],
                    convert(l, field_type(fs), lo));
                put(l, dest, (int)tl.offsets[1],
                    convert(l, field_type(fe), hi));
                return value(t, dest);
            }
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_PTR &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count) {
                const RsStructDef *isd = &l->mod->structs[t.id];
                if (isd->name_len >= 5 &&
                    (memmem(isd->name, isd->name_len, "Input", 5) != NULL)) {
                    Type st9;
                    Wire data9 = WIRE_NONE, len9 = num(0);
                    Type et9 = scalar(RS_TY_INFER);
                    if (lower_slice_view(l, v, &st9, &data9, &len9, &et9) &&
                        data9 != WIRE_NONE) {
                        v = (Value){st9, data9, len9};
                        from = st9;
                    }
                }
            }
            if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_SLICE &&
                t.id >= 0 && (size_t)t.id < l->mod->struct_count) {
                const RsStructDef *isd = &l->mod->structs[t.id];
                if (isd->name_len >= 5 &&
                    (memmem(isd->name, isd->name_len, "Input", 5) != NULL)) {
                    Wire dest = frame(l, t);
                    Layout il = layout(l, t);
                    copy_bytes(dest, WIRE_NONE, il.size);
                    for (size_t fi = 0; fi < isd->field_count; fi++) {
                        const RsStructField *fld = &isd->fields[fi];
                        if (RS_STR_EQ(fld->name, fld->name_len, "haystack")) {
                            put(l, dest, (int)il.offsets[fi],
                                convert(l, field_type(fld), v));
                        } else if (RS_STR_EQ(fld->name, fld->name_len, "span")) {
                            Type st = field_type(fld);
                            if (st.kind == RS_TY_STRUCT && st.id >= 0 &&
                                (size_t)st.id < l->mod->struct_count) {
                                const RsStructDef *ssd = &l->mod->structs[st.id];
                                Wire sf = frame(l, st);
                                Layout sl = layout(l, st);
                                copy_bytes(sf, WIRE_NONE, sl.size);
                                for (size_t si = 0; si < ssd->field_count; si++) {
                                    const RsStructField *sfl = &ssd->fields[si];
                                    if (RS_STR_EQ(sfl->name, sfl->name_len, "start")) {
                                        put(l, sf, (int)sl.offsets[si],
                                            convert(l, field_type(sfl),
                                                    value(scalar(RS_TY_USIZE), num(0))));
                                    } else if (RS_STR_EQ(sfl->name, sfl->name_len, "end")) {
                                        put(l, sf, (int)sl.offsets[si],
                                            convert(l, field_type(sfl),
                                                    value(scalar(RS_TY_USIZE), v.hi)));
                                    }
                                }
                                put(l, dest, (int)il.offsets[fi], value(st, sf));
                            }
                        } else if (RS_STR_EQ(fld->name, fld->name_len, "anchored")) {
                            /* From<&H> for Input sets Anchored::No via
                             * Input::new; the zeroed frame would read
                             * variant 0 (Yes). */
                            Type ft = field_type(fld);
                            if (ft.kind == RS_TY_ENUM && ft.id >= 0 &&
                                (size_t)ft.id < l->mod->enum_count) {
                                const RsEnumDef *aed = &l->mod->enums[ft.id];
                                int nv = rs_find_enum_variant(aed, "No", 2);
                                if (nv >= 0)
                                    put(l, dest, (int)il.offsets[fi],
                                        convert(l, ft, value(scalar(RS_TY_USIZE),
                                                            num(nv))));
                            }
                        }
                    }
                    RS_SHIM(RS_SHIM_LOWER_CONTAINER_SLICE, l->span);
                    return value(t, dest);
                }
            }
            /* Same-template aggregates whose type arguments differ only
             * by an unresolved placeholder (e.g. [Mask<P1>; 0] produced
             * by a generic helper whose V could not be inferred from
             * its arguments, used where [Mask<__m128i>; 0] is expected):
             * with equal layout sizes the frame representation is
             * identical, so retype instead of rejecting. */
            {
                bool compat9 = false;
                if (t.kind == RS_TY_ARRAY && from.kind == RS_TY_ARRAY &&
                    t.len == from.len && t.elem == from.elem &&
                    layout(l, t).size == layout(l, from).size) {
                    if (t.elem == RS_TY_STRUCT && t.elem_id >= 0 &&
                        (size_t)t.elem_id < l->mod->struct_count &&
                        from.elem_id >= 0 &&
                        (size_t)from.elem_id < l->mod->struct_count) {
                        int ts9 = l->mod->structs[t.elem_id].template_sid;
                        int fs9 = l->mod->structs[from.elem_id].template_sid;
                        compat9 = (ts9 >= 0 && ts9 == fs9) ||
                                  ts9 == from.elem_id || fs9 == t.elem_id;
                    } else if (t.elem_id == from.elem_id) {
                        compat9 = true;
                    }
                } else if (t.kind == RS_TY_STRUCT && from.kind == RS_TY_STRUCT &&
                           t.id >= 0 && (size_t)t.id < l->mod->struct_count &&
                           from.id >= 0 &&
                           (size_t)from.id < l->mod->struct_count &&
                           layout(l, t).size == layout(l, from).size) {
                    int ts9 = l->mod->structs[t.id].template_sid;
                    int fs9 = l->mod->structs[from.id].template_sid;
                    compat9 = (ts9 >= 0 && ts9 == fs9) ||
                              ts9 == from.id || fs9 == t.id;
                }
                if (compat9) {
                    Value r9 = v;
                    r9.type = t;
                    return r9;
                }
            }
            char wantb[256], gotb[256];
            rs_format_type_buf(l->mod, t.kind, t.id, t.elem, t.elem_id,
                               t.len, wantb, sizeof(wantb), 0);
            rs_format_type_buf(l->mod, from.kind, from.id, from.elem,
                               from.elem_id, from.len, gotb, sizeof(gotb), 0);
            const char *sn = NULL;
            if (from.kind == RS_TY_STRUCT && from.id >= 0 && (size_t)from.id < l->mod->struct_count) sn = l->mod->structs[from.id].name;
            else if (from.kind == RS_TY_ENUM && from.id >= 0 && (size_t)from.id < l->mod->enum_count) sn = l->mod->enums[from.id].name;
            bool unknown_src = sn && strstr(sn, "unknown") != NULL;
            if (unknown_src) {
                /* Unresolved generic associated type: avoid aborting. */
                return default_value(l, t);
            }
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "incompatible aggregate types: want %s (%d/%d), got %s (%d/%d), fn=%s",
                                   wantb, (int)t.kind, t.id,
                                   gotb, (int)from.kind, from.id,
                                   s_cur_fn ? s_cur_fn : "");
            return v;
        }
        return v;
    }
    Wire w = v.w;
    if (wide(t)) {
        if (fp(from)) {
            Wire cw = node(uns(t) ? OP_FTOU : OP_FTOI,
                           FLAG_PURE | (from.kind == RS_TY_F32 ? FLAG_F32 : 0),
                           0, w, WIRE_NONE, WIRE_NONE, 0);
            Wire hi = uns(t) ? num(0) : shift(OP_ASR_IMM, cw, 63);
            return (Value){t, cw, hi};
        }
        Wire hi = wide(from) ? v.hi : uns(from) ? num(0) : shift(OP_ASR_IMM, w, 63);
        return (Value){t, w, hi};
    }
    if (fp(t)) {
        if (from.kind == t.kind) return v;
        int op = fp(from) ? (t.kind == RS_TY_F32 ? OP_F64_TO_F32 : OP_F32_TO_F64) :
                            (uns(from) ? OP_UTOF : OP_ITOF);
        return value(t, node(op, FLAG_PURE | flags(t), 0, w, WIRE_NONE, WIRE_NONE, 0));
    }
    if (fp(from))
        w = node(uns(t) ? OP_FTOU : OP_FTOI, FLAG_PURE | (from.kind == RS_TY_F32 ? FLAG_F32 : 0),
                 0, w, WIRE_NONE, WIRE_NONE, 0);
    return value(t, narrow(t, w));
}

static Value wide_neg(Value x) {
    Wire lo = op1(OP_NEG, x.w);
    Wire hi = op2(OP_SUB, op1(OP_NEG, x.hi), cmp(CC_NE, x.w, num(0)));
    return (Value){x.type, lo, hi};
}
static Value select_pair(Wire cond, Value a, Value b) {
    return (Value){a.type, mux(cond, a.w, b.w), mux(cond, a.hi, b.hi)};
}
static Wire wide_less(Value a, Value b, bool sign) {
    return mux(cmp(CC_EQ, a.hi, b.hi), cmp(CC_LO, a.w, b.w),
               cmp(sign ? CC_LT : CC_LO, a.hi, b.hi));
}
static Value wide_sub(Value a, Value b) {
    Wire borrow = cmp(CC_LO, a.w, b.w);
    Wire hi = op2(OP_SUB, op2(OP_SUB, a.hi, b.hi), borrow);
    return (Value){a.type, op2(OP_SUB, a.w, b.w), hi};
}

/* Restoring division. Shift the dividend out of q while shifting quotient
 * bits back in. The signed variant works on magnitudes and restores signs. */
static Value wide_div(Lower *l, Value a, Value b, bool rem) {
    Wire neg = WIRE_NONE;
    if (!uns(a.type)) {
        Wire na = cmp(CC_LT, a.hi, num(0)), nb = cmp(CC_LT, b.hi, num(0));
        a = select_pair(na, wide_neg(a), a);
        b = select_pair(nb, wide_neg(b), b);
        neg = rem ? na : op2(OP_XOR, na, nb);
    }
    Binding q = temporary(l, a.type), r = temporary(l, a.type);
    Wire count = new_slot(l, scalar(RS_TY_U64));
    write_slot(count, num(128));
    set(l, q, a);
    set(l, r, (Value){a.type, num(0), num(0)});
    unsigned start = label();
    mark(start);
    Value x = get(l, q), y = get(l, r);
    y.hi = op2(OP_OR, shift(OP_SHL_IMM, y.hi, 1), shift(OP_LSR_IMM, y.w, 63));
    y.w = op2(OP_OR, shift(OP_SHL_IMM, y.w, 1), shift(OP_LSR_IMM, x.hi, 63));
    Wire ge = op1(OP_LNOT, wide_less(y, b, false));
    set(l, r, select_pair(ge, wide_sub(y, b), y));
    x.hi = op2(OP_OR, shift(OP_SHL_IMM, x.hi, 1), shift(OP_LSR_IMM, x.w, 63));
    x.w = op2(OP_OR, shift(OP_SHL_IMM, x.w, 1), ge);
    set(l, q, x);
    Wire left = op2(OP_SUB, read_slot(scalar(RS_TY_U64), count), num(1));
    write_slot(count, left);
    branch(OP_BRNZ, left, start);
    Value result = get(l, rem ? r : q);
    return neg == WIRE_NONE ? result : select_pair(neg, wide_neg(result), result);
}

static Wire unsigned_high(Wire a, Wire b) {
    if (!(g_cf.cli_flags & CLI_VERILOG) && (g_cf.target_arch == ARCH_ARM64 ||
        g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_WASM)) {
        /* Recover the unsigned high half from signed multiply-high. */
        Wire high = op2(OP_SMULH, a, b);
        high = op2(OP_ADD, high, op2(OP_AND, shift(OP_ASR_IMM, a, 63), b));
        return op2(OP_ADD, high, op2(OP_AND, shift(OP_ASR_IMM, b, 63), a));
    }
    /* Backends without multiply-high use four 32-bit partial products. */
    Wire al = op1(OP_UXTW, a), ah = shift(OP_LSR_IMM, a, 32);
    Wire bl = op1(OP_UXTW, b), bh = shift(OP_LSR_IMM, b, 32);
    Wire carry = shift(OP_LSR_IMM, op2(OP_MUL, al, bl), 32);
    Wire x = op2(OP_ADD, op2(OP_MUL, ah, bl), carry);
    Wire y = op2(OP_ADD, op2(OP_MUL, al, bh), op1(OP_UXTW, x));
    Wire high = op2(OP_ADD, op2(OP_MUL, ah, bh), shift(OP_LSR_IMM, x, 32));
    return op2(OP_ADD, high, shift(OP_LSR_IMM, y, 32));
}

static Value wide_binary(Lower *l, RsBinaryOp op, Value a, Value b) {
    Type t = a.type;
    if (op == RS_BIN_SHL || op == RS_BIN_SHR) {
        bool left = op == RS_BIN_SHL;
        Wire n = op2(OP_AND, b.w, num(63)), big = op2(OP_AND, b.w, num(64));
        Wire inv = op2(OP_AND, op1(OP_NEG, n), num(63));
        int right = uns(t) ? OP_LSR : OP_ASR;
        Wire cross = op2(left ? OP_LSR : OP_SHL, left ? a.w : a.hi, inv);
        cross = mux(n, cross, num(0));
        Wire lo = op2(left ? OP_SHL : OP_LSR, a.w, n);
        Wire hi = op2(left ? OP_SHL : right, a.hi, n);
        if (left) return (Value){t, mux(big, num(0), lo), mux(big, lo, op2(OP_OR, hi, cross))};
        Wire fill = uns(t) ? num(0) : shift(OP_ASR_IMM, a.hi, 63);
        return (Value){t, mux(big, hi, op2(OP_OR, lo, cross)), mux(big, fill, hi)};
    }
    b = convert(l, t, b);
    if (op == RS_BIN_ADD) {
        Wire lo = op2(OP_ADD, a.w, b.w);
        Wire hi = op2(OP_ADD, op2(OP_ADD, a.hi, b.hi), cmp(CC_LO, lo, a.w));
        return (Value){t, lo, hi};
    }
    if (op == RS_BIN_SUB) return wide_sub(a, b);
    if (op == RS_BIN_MUL) {
        Wire high = unsigned_high(a.w, b.w);
        high = op2(OP_ADD, high, op2(OP_MUL, a.w, b.hi));
        high = op2(OP_ADD, high, op2(OP_MUL, a.hi, b.w));
        return (Value){t, op2(OP_MUL, a.w, b.w), high};
    }
    if (op == RS_BIN_DIV || op == RS_BIN_MOD) return wide_div(l, a, b, op == RS_BIN_MOD);
    if (op >= RS_BIN_BITAND && op <= RS_BIN_BITXOR) {
        int gate = OP_AND + (op - RS_BIN_BITAND);
        return (Value){t, op2(gate, a.w, b.w), op2(gate, a.hi, b.hi)};
    }
    Wire test;
    if (op == RS_BIN_EQ || op == RS_BIN_NEQ) {
        test = op2(OP_AND, cmp(CC_EQ, a.w, b.w), cmp(CC_EQ, a.hi, b.hi));
    } else {
        bool reverse = op == RS_BIN_GT || op == RS_BIN_LE;
        test = reverse ? wide_less(b, a, !uns(t)) : wide_less(a, b, !uns(t));
    }
    if (op == RS_BIN_NEQ || op == RS_BIN_LE || op == RS_BIN_GE) test = op1(OP_LNOT, test);
    return value(scalar(RS_TY_BOOL), test);
}

static Wire equal_values(Lower *l, Value a, Value b, Type t);
static Wire equal_values_rec(Lower *l, Value a, Value b, Type t);
static Wire cmp_values(Lower *l, Value a, Value b, Type t);

/* Find a user trait-impl method (`<Type>__<name>`) for operator dispatch.
 * When rhs is resolved, prefer the impl whose second parameter type
 * matches it (cross-type impls like PartialEq<Bar> for Foo). */
static int find_user_trait_method(Lower *l, Type t, const char *mname, Type rhs) {
    const char *base = NULL;
    size_t blen = 0;
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        base = l->mod->structs[t.id].name;
        blen = l->mod->structs[t.id].name_len;
    } else if (t.kind == RS_TY_ENUM && t.id >= 0 &&
               (size_t)t.id < l->mod->enum_count) {
        base = l->mod->enums[t.id].name;
        blen = l->mod->enums[t.id].name_len;
    } else {
        return -1;
    }
    size_t ml = strlen(mname);
    if (blen + 2 + ml >= 1024) return -1;
    char mangled[1024];
    memcpy(mangled, base, blen);
    mangled[blen] = '_';
    mangled[blen + 1] = '_';
    memcpy(mangled + blen + 2, mname, ml);
    size_t flen = blen + 2 + ml;
    int first = -1;
    int num9 = -1;
    bool saw_resolved_rhs = false;
    Type rhs_et = rhs;
    if (rhs_et.kind == RS_TY_PTR && rhs_et.id >= 0 &&
        (size_t)rhs_et.id < l->mod->ptr_count)
        rhs_et = type(l->mod->ptrs[rhs_et.id].elem_type,
                      l->mod->ptrs[rhs_et.id].elem_struct_id);
    for (size_t i = 0; i < l->mod->fn_count; i++) {
        const RsFn *fn = &l->mod->fns[i];
        /* Exact `<Type>__<name>`, or the disambiguated
         * `<Type>__ov<hash>__<name>` form used for additional
         * trait-arg variants of the same trait. */
        bool name_ok = rs_slice_eq(fn->name, fn->name_len, mangled, flen);
        if (!name_ok && fn->is_trait_impl && fn->name_len > flen + 4) {
            /* <base>__ov<digits>__<mname>: check suffix method name. */
            size_t suf = fn->name_len - (ml + 2);
            if (suf > blen + 4 && fn->name[suf] == '_' &&
                fn->name[suf + 1] == '_' &&
                memcmp(fn->name + suf + 2, mname, ml) == 0 &&
                memcmp(fn->name, base, blen) == 0 &&
                fn->name[blen] == '_' && fn->name[blen + 1] == '_' &&
                fn->name[blen + 2] == 'o' && fn->name[blen + 3] == 'v')
                name_ok = true;
        }
        if (fn->is_trait_impl && name_ok && fn->param_count == 2) {
            if (first < 0) first = (int)i;
            if (!rs_type_is_unresolved(rhs_et.kind)) {
                Type pt = param_type(&fn->params[1]);
                if (pt.kind == RS_TY_PTR && pt.id >= 0 &&
                    (size_t)pt.id < l->mod->ptr_count)
                    pt = type(l->mod->ptrs[pt.id].elem_type,
                              l->mod->ptrs[pt.id].elem_struct_id);
                if (!rs_type_is_unresolved(pt.kind)) saw_resolved_rhs = true;
                if (num9 < 0 && pt.kind >= RS_TY_BOOL && pt.kind <= RS_TY_F64 &&
                    rhs_et.kind >= RS_TY_BOOL && rhs_et.kind <= RS_TY_F64)
                    num9 = (int)i;

                if (pt.kind == rhs_et.kind && pt.id == rhs_et.id)
                    return (int)i;
            }
        }
    }
    /* A resolved RHS with only non-matching resolved impls means no
     * user impl applies (e.g. Bar == Bar when only
     * PartialEq<Foo> for Bar exists): fall back structurally. */
    if (num9 >= 0) return num9;

    if (!rs_type_is_unresolved(rhs_et.kind) && saw_resolved_rhs)
        return -1;
    return first;
}

static int find_user_trait_method_named(Lower *l, Type t,
                                        const char *trait_name,
                                        const char *mname, Type rhs) {
    const char *base = NULL;
    size_t blen = 0;
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        base = l->mod->structs[t.id].name;
        blen = l->mod->structs[t.id].name_len;
    } else if (t.kind == RS_TY_ENUM && t.id >= 0 &&
               (size_t)t.id < l->mod->enum_count) {
        base = l->mod->enums[t.id].name;
        blen = l->mod->enums[t.id].name_len;
    } else {
        return -1;
    }
    if (!trait_name || !mname) return -1;
    size_t tl = strlen(trait_name), ml = strlen(mname);
    if (blen + 2 + tl + 2 + ml >= 1024) return -1;
    char mangled[1024];
    size_t n = 0;
    memcpy(mangled, base, blen); n += blen;
    mangled[n++] = '_'; mangled[n++] = '_';
    memcpy(mangled + n, trait_name, tl); n += tl;
    mangled[n++] = '_'; mangled[n++] = '_';
    memcpy(mangled + n, mname, ml); n += ml;
    for (size_t i = 0; i < l->mod->fn_count; i++) {
        const RsFn *fn = &l->mod->fns[i];
        if (!fn->is_trait_impl || fn->param_count != 2) continue;
        if (rs_slice_eq(fn->name, fn->name_len, mangled, n))
            return (int)i;
    }
    (void)rhs;
    return -1;
}

/* Translate a payload-free enum tag index wire to its discriminant
 * value wire (derived Ord/Eq compare discriminants, not indices). */
static Wire enum_discr_wire(Lower *l, const RsEnumDef *ed, Wire tagw) {
    Wire d = num(ed->variant_count ? ed->variants[ed->variant_count - 1].discr : 0);
    for (size_t vi = ed->variant_count; vi-- > 0;)
        d = mux(cmp(CC_EQ, tagw, num((int64_t)vi)),
                num(ed->variants[vi].discr), d);
    (void)l;
    return d;
}

/* Convert an operand to a trait method's parameter pointee type
 * so cross-width tuple/scalar compares read the right bytes
 * (e.g. (i64, i64) literal against (i32, i32) PartialEq). */
static Value convert_to_param_pointee(Lower *l, const RsFn *fn,
                                      unsigned pi, Value v) {
    if (pi >= fn->param_count) return v;
    Type pt = param_type(&fn->params[pi]);
    Type want = pt;
    if (pt.kind == RS_TY_PTR) {
        want = (Type){pt.elem, pt.elem_id, RS_TY_INFER, -1, 0};
        if (want.kind == RS_TY_INFER && pt.id >= 0 &&
            (size_t)pt.id < l->mod->ptr_count)
            want = type(l->mod->ptrs[pt.id].elem_type,
                        l->mod->ptrs[pt.id].elem_struct_id);
    }
    if (rs_type_is_unresolved(want.kind) || rs_type_is_unresolved(v.type.kind))
        return v;
    if (want.kind == v.type.kind && want.id == v.type.id)
        return v;
    return convert(l, want, v);
}

static Value binary(Lower *l, RsBinaryOp op, Value a, Value b) {

    Type t = a.type;
    if (wide(t)) return wide_binary(l, op, a, b);
    /* String concatenation: allocate-copy append (never realloc,
     * the lhs buffer may alias a literal). */
    if (op == RS_BIN_ADD && t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *ssd9 = &l->mod->structs[t.id];
        const char *snm9 = ssd9->name;
        size_t snl9 = ssd9->name_len;
        if (ssd9->is_instance && ssd9->template_sid >= 0 &&
            (size_t)ssd9->template_sid < l->mod->struct_count) {
            snm9 = l->mod->structs[ssd9->template_sid].name;
            snl9 = l->mod->structs[ssd9->template_sid].name_len;
        }
        if (RS_STR_EQ(snm9, snl9, "String")) {
            Wire adata9 = load(scalar(RS_TY_PTR), a.w, 0);
            Wire alen9 = load(scalar(RS_TY_USIZE), a.w, 8);
            Wire bdata9 = WIRE_NONE, blen9 = WIRE_NONE;
            if (b.type.kind == RS_TY_SLICE) {
                bdata9 = b.w;
                blen9 = b.hi;
            } else if (b.type.kind == RS_TY_STRUCT && b.type.id >= 0 &&
                       (size_t)b.type.id < l->mod->struct_count) {
                bdata9 = load(scalar(RS_TY_PTR), b.w, 0);
                blen9 = load(scalar(RS_TY_USIZE), b.w, 8);
            } else if (b.type.kind == RS_TY_PTR && b.type.id >= 0 &&
                       (size_t)b.type.id < l->mod->ptr_count &&
                       l->mod->ptrs[b.type.id].elem_type == RS_TY_SLICE) {
                bdata9 = load(scalar(RS_TY_PTR), b.w, 0);
                blen9 = load(scalar(RS_TY_USIZE), b.w, 8);
            } else if (b.type.kind == RS_TY_PTR && b.type.id >= 0 &&
                       (size_t)b.type.id < l->mod->ptr_count &&
                       l->mod->ptrs[b.type.id].elem_type == RS_TY_STRUCT) {
                bdata9 = load(scalar(RS_TY_PTR), b.w, 0);
                blen9 = load(scalar(RS_TY_USIZE), b.w, 8);
            }
            if (bdata9 != WIRE_NONE && blen9 != WIRE_NONE) {
                Wire total9 = op2(OP_ADD, alen9, blen9);
                Wire alloc9 = op2(OP_ADD, total9, num(1));
                Wire buf9 = call(l, true, runtime_alloc_fn("malloc", 1, true),
                                 scalar(RS_TY_PTR), &alloc9, 1);
                Wire margs9[3] = {buf9, adata9, alen9};
                (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
                           scalar(RS_TY_PTR), margs9, 3);
                Wire margs9b[3] = {op2(OP_ADD, buf9, alen9), bdata9, blen9};
                (void)call(l, true, runtime_alloc_fn("memcpy", 3, true),
                           scalar(RS_TY_PTR), margs9b, 3);
                store(scalar(RS_TY_U8), op2(OP_ADD, buf9, total9), 0, num(0));
                Wire dest9 = frame(l, t);
                store(scalar(RS_TY_PTR), dest9, 0, buf9);
                store(scalar(RS_TY_USIZE), dest9, 8, total9);
                return value(t, dest9);
            }
        }
    }
    /* User PartialEq/PartialOrd impls take precedence over structural
     * comparison for ==, !=, <, <=, >, >= on struct/enum operands. */
    bool core_optres9 = false;
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed9 = &l->mod->enums[t.id];
        const char *nm9 = ed9->name;
        size_t nl9 = ed9->name_len;
        if (ed9->is_instance && ed9->template_eid >= 0 &&
            (size_t)ed9->template_eid < l->mod->enum_count) {
            nm9 = l->mod->enums[ed9->template_eid].name;
            nl9 = l->mod->enums[ed9->template_eid].name_len;
        }
        for (size_t ni9 = 1; ni9 + 1 < nl9; ni9++)
            if (nm9[ni9] == '_' && nm9[ni9 + 1] == '_') { nl9 = ni9; break; }
        core_optres9 = (RS_STR_EQ(nm9, nl9, "Option") ||
                                     RS_STR_EQ(nm9, nl9, "Result"));
    }
    if (op >= RS_BIN_EQ && op <= RS_BIN_GE &&
        (t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM) && t.id >= 0 &&
        b.type.kind == t.kind && !core_optres9) {
        /* Core Option/Result compare structurally below; invoking a
         * generic PartialEq template for them crashes. */
        const char *cmname = op == RS_BIN_EQ ? "eq" : op == RS_BIN_NEQ ? "ne"
            : op == RS_BIN_LT ? "lt" : op == RS_BIN_LE ? "le"
            : op == RS_BIN_GT ? "gt" : "ge";
        int fid = find_user_trait_method(l, t, cmname, b.type);
        bool negated = false;
        if (fid < 0 && op == RS_BIN_NEQ) {
            fid = find_user_trait_method(l, t, "eq", b.type);
            negated = fid >= 0;
        }
        if (fid >= 0) {
            a = convert_to_param_pointee(l, &l->mod->fns[fid], 0, a);
            b = convert_to_param_pointee(l, &l->mod->fns[fid], 1, b);
            /* Scalar-represented aggregates (payload-free enums) travel
             * as tag values, but trait methods take &self: spill to a
             * frame slot so the argument is a real address. */
            if (!record(l, a.type)) {
                Wire sa9 = frame(l, a.type);
                store(a.type, sa9, 0, a.w);
                a.w = sa9;
            }
            if (!record(l, b.type)) {
                Wire sb9 = frame(l, b.type);
                store(b.type, sb9, 0, b.w);
                b.w = sb9;
            }
            Wire argv2[2] = { a.w, b.w };
            Wire res2 = call_fn_value(l, fid, scalar(RS_TY_BOOL), argv2, 2).w;
            if (negated) res2 = op1(OP_LNOT, res2);
            return value(scalar(RS_TY_BOOL), res2);
        }
        if (op != RS_BIN_EQ && op != RS_BIN_NEQ) {
            int pcf = find_user_trait_method(l, t, "partial_cmp", b.type);
            int oeid = rs_find_enum(l->mod, "Ordering", 8);
            if (pcf >= 0 && oeid >= 0) {
                a = convert_to_param_pointee(l, &l->mod->fns[pcf], 0, a);
                b = convert_to_param_pointee(l, &l->mod->fns[pcf], 1, b);
                const RsEnumDef *oed = &l->mod->enums[oeid];
                int less_v = rs_find_enum_variant(oed, "Less", 4);
                int equal_v = rs_find_enum_variant(oed, "Equal", 5);
                if (!record(l, a.type)) {
                    Wire sa9 = frame(l, a.type);
                    store(a.type, sa9, 0, a.w);
                    a.w = sa9;
                }
                if (!record(l, b.type)) {
                    Wire sb9 = frame(l, b.type);
                    store(b.type, sb9, 0, b.w);
                    b.w = sb9;
                }
                Wire argv3[2] = { a.w, b.w };
                Type ort = type(RS_TY_ENUM, l->mod->fns[pcf].ret_struct_id);
                Value pc = call_fn_value(l, pcf, ort, argv3, 2);
                if (pc.type.kind == RS_TY_ENUM && pc.type.id >= 0 &&
                    (size_t)pc.type.id < l->mod->enum_count) {
                    const RsEnumDef *ped = &l->mod->enums[pc.type.id];
                    int some_v = rs_find_enum_variant(ped, "Some", 4);
                    Wire otag = tag(l, fetch(
                                        l,
                                        some_v >= 0 ? variant_type(&ped->variants[some_v])
                                                  : scalar(RS_TY_I32),
                                        pc.w,
                                        (int)layout(l, pc.type).offsets[0]));
                    Wire is_some = cmp(CC_EQ, tag(l, pc), num(some_v));
                    Wire is_less = cmp(CC_EQ, otag, num(less_v));
                    Wire is_equal = cmp(CC_EQ, otag, num(equal_v));
                    Wire cond2;
                    if (op == RS_BIN_LT)
                        cond2 = is_less;
                    else if (op == RS_BIN_LE)
                        cond2 = op2(OP_OR, is_less, is_equal);
                    else if (op == RS_BIN_GT)
                        cond2 = op2(OP_AND, op1(OP_LNOT, is_less),
                                    op1(OP_LNOT, is_equal));
                    else
                        cond2 = op1(OP_LNOT, is_less);
                    return value(scalar(RS_TY_BOOL),
                                 op2(OP_AND, is_some, cond2));
                }
            }
        }
    }
    Type svat, svbt;
    Wire svad = WIRE_NONE, sval = WIRE_NONE, svbd = WIRE_NONE, svbl = WIRE_NONE;
    Type svaet, svbet;
    bool have_sviews = false;
    if (op >= RS_BIN_EQ && op <= RS_BIN_GE) {
        have_sviews = lower_slice_view(l, a, &svat, &svad, &sval, &svaet) &&
                      lower_slice_view(l, b, &svbt, &svbd, &svbl, &svbet) &&
                      svat.kind == RS_TY_SLICE && svbt.kind == RS_TY_SLICE;
    }
    if (op >= RS_BIN_LT && op <= RS_BIN_GE && have_sviews) {
        Wire len_a = sval;
        Wire len_b = svbl;
        Type el_a = svaet;
        Type el_b = svbet;
        if (el_a.kind == RS_TY_INFER) el_a = el_b;
        if (el_b.kind == RS_TY_INFER) el_b = el_a;
        Wire minlen = mux(cmp(CC_LO, len_a, len_b), len_a, len_b);
        Binding ord = temporary(l, scalar(RS_TY_I64));
        write_slot(ord.value.w, num(0));
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        write_slot(idx.value.w, num(0));
        unsigned loop = label(), inc = label(), done = label();
        mark(loop);
        Wire i = read_slot(scalar(RS_TY_USIZE), idx.value.w);
        branch(OP_BRZ, cmp(CC_LO, i, minlen), done);
        Wire cur = read_slot(scalar(RS_TY_I64), ord.value.w);
        branch(OP_BRNZ, cmp(CC_NE, cur, num(0)), inc);
        Value va = fetch(l, el_a, indexed(l, svad, el_a, i), 0);
        Value vb = fetch(l, el_b, indexed(l, svbd, el_b, i), 0);
        Wire eq = equal_values(l, va, vb, el_a);
        branch(OP_BRNZ, eq, inc);
        Wire lt = binary(l, RS_BIN_LT, va, vb).w;
        write_slot(ord.value.w, mux(lt, num(-1), num(1)));
        mark(inc);
        write_slot(idx.value.w, op2(OP_ADD, i, num(1)));
        jump(loop);
        mark(done);
        Wire ordv = read_slot(scalar(RS_TY_I64), ord.value.w);
        Wire ord_lt = cmp(CC_LT, ordv, num(0));
        Wire ord_eq = cmp(CC_EQ, ordv, num(0));
        Wire ord_gt = op2(OP_AND, op1(OP_LNOT, ord_lt), op1(OP_LNOT, ord_eq));
        Wire len_eq = cmp(CC_EQ, len_a, len_b);
        Wire len_lt = cmp(CC_LO, len_a, len_b);
        Wire len_gt = op2(OP_AND, op1(OP_LNOT, len_lt), op1(OP_LNOT, len_eq));
        Wire f_lt = op2(OP_OR, ord_lt, op2(OP_AND, ord_eq, len_lt));
        Wire f_gt = op2(OP_OR, ord_gt, op2(OP_AND, ord_eq, len_gt));
        Wire f_eq = op2(OP_AND, ord_eq, len_eq);
        Wire cond = f_lt;
        if (op == RS_BIN_LE) cond = op2(OP_OR, f_lt, f_eq);
        else if (op == RS_BIN_GT) cond = f_gt;
        else if (op == RS_BIN_GE) cond = op2(OP_OR, f_gt, f_eq);
        return value(scalar(RS_TY_BOOL), cond);
    }
    if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) && have_sviews) {
        Wire len_a = sval;
        Wire len_b = svbl;
        Type el_a = svaet;
        Type el_b = svbet;
        if (el_a.kind == RS_TY_INFER) el_a = el_b;
        if (el_b.kind == RS_TY_INFER) el_b = el_a;
        Binding res = temporary(l, scalar(RS_TY_BOOL));
        write_slot(res.value.w, num(0));
        unsigned done = label(), loop = label();
        branch(OP_BRZ, cmp(CC_EQ, len_a, len_b), done);
        Binding idx = temporary(l, scalar(RS_TY_USIZE));
        write_slot(idx.value.w, num(0));
        mark(loop);
        Wire i = read_slot(scalar(RS_TY_USIZE), idx.value.w);
        unsigned eq_ok = label();
        branch(OP_BRNZ, cmp(CC_LO, i, len_a), eq_ok);
        write_slot(res.value.w, num(1));
        jump(done);
        mark(eq_ok);
        Value va = fetch(l, el_a, indexed(l, svad, el_a, i), 0);
        Value vb = fetch(l, el_b, indexed(l, svbd, el_b, i), 0);
        Wire elem_eq = equal_values(l, va, vb, el_a);
        branch(OP_BRZ, elem_eq, done);
        write_slot(idx.value.w, op2(OP_ADD, i, num(1)));
        jump(loop);
        mark(done);
        Wire out = read_slot(scalar(RS_TY_BOOL), res.value.w);
        if (op == RS_BIN_NEQ) out = op1(OP_LNOT, out);
        return value(scalar(RS_TY_BOOL), out);
    }
    if (op == RS_BIN_EQ || op == RS_BIN_NEQ) {
        /* Compare byte-sequence containers by content: Vec/String against
         * slices, arrays or &str, which is what PartialEq does in Rust. */
        Type sat, sbt;
        Wire ad, al, bd, bl;
        if (lower_slice_view(l, a, &sat, &ad, &al, NULL) &&
            lower_slice_view(l, b, &sbt, &bd, &bl, NULL) &&
            sat.kind == RS_TY_SLICE && sat.id >= 0 &&
            (size_t)sat.id < l->mod->slice_count &&
            sbt.kind == RS_TY_SLICE && sbt.id >= 0 &&
            (size_t)sbt.id < l->mod->slice_count) {
            Value sa = {sat, ad, al}, sb = {sbt, bd, bl};
            Wire eq = binary(l, RS_BIN_EQ, sa, sb).w;
            return value(scalar(RS_TY_BOOL),
                         op == RS_BIN_EQ ? eq : op1(OP_LNOT, eq));
        }
    }
    if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
        t.kind == RS_TY_PTR && b.type.kind == RS_TY_PTR &&
        t.id >= 0 && (size_t)t.id < l->mod->ptr_count &&
        b.type.id >= 0 && (size_t)b.type.id < l->mod->ptr_count &&
        !l->mod->ptrs[t.id].is_raw && !l->mod->ptrs[b.type.id].is_raw &&
        /* Same pointee type, or both numeric (widths may differ:
         * &i32 vs &i64 literals -- fetch each side at its own
         * width and compare converted). */
        ((l->mod->ptrs[t.id].elem_type == l->mod->ptrs[b.type.id].elem_type) ||
         ((l->mod->ptrs[t.id].elem_type >= RS_TY_BOOL &&
           l->mod->ptrs[t.id].elem_type <= RS_TY_F64) &&
          (l->mod->ptrs[b.type.id].elem_type >= RS_TY_BOOL &&
           l->mod->ptrs[b.type.id].elem_type <= RS_TY_F64))) &&
        l->mod->ptrs[t.id].elem_type != RS_TY_SLICE &&
        l->mod->ptrs[t.id].elem_type != RS_TY_DYN &&
        !rs_type_is_unresolved(l->mod->ptrs[t.id].elem_type)) {
        /* &T == &T compares pointees (raw pointers compare addresses). */
        Type et9 = type(l->mod->ptrs[t.id].elem_type,
                        l->mod->ptrs[t.id].elem_struct_id);
        Type etb9 = type(l->mod->ptrs[b.type.id].elem_type,
                         l->mod->ptrs[b.type.id].elem_struct_id);
        Value pa9 = fetch(l, et9, a.w, 0);
        Value pb9 = fetch(l, etb9, b.w, 0);
        if (et9.kind != etb9.kind) {
            Type common9 = (fp(et9) || fp(etb9)) ? scalar(RS_TY_F64)
                           : (uns(et9) && uns(etb9)) ? scalar(RS_TY_U64)
                                                    : scalar(RS_TY_I64);
            pa9 = convert(l, common9, pa9);
            pb9 = convert(l, common9, pb9);
        }
        Wire eq9 = binary(l, RS_BIN_EQ, pa9, pb9).w;
        if (op == RS_BIN_NEQ) eq9 = op1(OP_LNOT, eq9);
        return value(scalar(RS_TY_BOOL), eq9);
    }
    if (op >= RS_BIN_EQ && op <= RS_BIN_GE) {
        /* Reference-vs-value comparison: `*place == value` where the
         * deref desugared to a Deref/DerefMut call returning &T (so
         * the operand types as &T, not T). Fetch the pointee and
         * recurse on values. */
        Value pv9, ov9;
        Type pt9;
        bool flipped9 = false, have9 = false;
        if (t.kind == RS_TY_PTR && t.id >= 0 &&
            (size_t)t.id < l->mod->ptr_count &&
            !l->mod->ptrs[t.id].is_raw && !l->mod->ptrs[t.id].is_fn &&
            l->mod->ptrs[t.id].elem_type != RS_TY_SLICE &&
            l->mod->ptrs[t.id].elem_type != RS_TY_DYN &&
            l->mod->ptrs[t.id].elem_type != RS_TY_VOID &&
            !rs_type_is_unresolved(l->mod->ptrs[t.id].elem_type) &&
            b.type.kind != RS_TY_PTR) {
            pt9 = type(l->mod->ptrs[t.id].elem_type,
                       l->mod->ptrs[t.id].elem_struct_id);
            pv9 = a;
            ov9 = b;
            have9 = true;
        } else if (b.type.kind == RS_TY_PTR && b.type.id >= 0 &&
                   (size_t)b.type.id < l->mod->ptr_count &&
                   !l->mod->ptrs[b.type.id].is_raw &&
                   !l->mod->ptrs[b.type.id].is_fn &&
                   l->mod->ptrs[b.type.id].elem_type != RS_TY_SLICE &&
                   l->mod->ptrs[b.type.id].elem_type != RS_TY_DYN &&
                   l->mod->ptrs[b.type.id].elem_type != RS_TY_VOID &&
                   !rs_type_is_unresolved(l->mod->ptrs[b.type.id].elem_type) &&
                   t.kind != RS_TY_PTR) {
            pt9 = type(l->mod->ptrs[b.type.id].elem_type,
                       l->mod->ptrs[b.type.id].elem_struct_id);
            pv9 = b;
            ov9 = a;
            flipped9 = true;
            have9 = true;
        }
        if (have9 &&
            ((pt9.kind == ov9.type.kind && pt9.id == ov9.type.id) ||
             (pt9.kind >= RS_TY_BOOL && pt9.kind <= RS_TY_F64 &&
              ov9.type.kind >= RS_TY_BOOL && ov9.type.kind <= RS_TY_F64))) {
            Value fetched9 = fetch(l, pt9, pv9.w, 0);
            return flipped9 ? binary(l, op, ov9, fetched9)
                            : binary(l, op, fetched9, ov9);
        }
    }
    if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
        (record(l, t) || record(l, b.type))) {
        Type et = record(l, t) ? t : b.type;
        Value av = a, bv = b;
        if (!record(l, t)) {
            Value tmp = a;
            av = b;
            bv = tmp;
        }
        Wire eq = equal_values(l, av, bv, et);
        if (op == RS_BIN_NEQ) eq = op1(OP_LNOT, eq);
        return value(scalar(RS_TY_BOOL), eq);
    }
    if (op >= RS_BIN_EQ && op <= RS_BIN_GE &&
        t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count &&
        b.type.kind == RS_TY_STRUCT && b.type.id == t.id) {
        const RsStructDef *sd = &l->mod->structs[t.id];
        if (sd->field_count == 1) {
            Type ft = field_type(&sd->fields[0]);
            Layout r = layout(l, t);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[0]);
            Value fb = fetch(l, ft, b.w, (int)r.offsets[0]);
            return binary(l, op, fa, fb);
        }
    }
    if (op >= RS_BIN_LT && op <= RS_BIN_GE &&
        (record(l, t) || record(l, b.type))) {
        Type ct = record(l, t) ? t : b.type;
        Wire ord = cmp_values(l, a, b, ct);
        Wire cond = num(0);
        if (op == RS_BIN_LT) cond = cmp(CC_EQ, ord, num(0));
        else if (op == RS_BIN_LE) cond = cmp(CC_NE, ord, num(2));
        else if (op == RS_BIN_GT) cond = cmp(CC_EQ, ord, num(2));
        else cond = cmp(CC_NE, ord, num(0));
        return value(scalar(RS_TY_BOOL), cond);
    }
    if (op >= RS_BIN_EQ && op <= RS_BIN_GE &&
        t.kind == RS_TY_ENUM && b.type.kind == RS_TY_ENUM &&
        t.id >= 0 && t.id == b.type.id &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        if (!ed->has_any_payload) {
            Wire da = enum_discr_wire(l, ed, a.w);
            Wire db = enum_discr_wire(l, ed, b.w);
            bool uns9 = !rs_type_is_unresolved(ed->repr_int_type) &&
                        uns(scalar(ed->repr_int_type));
            Wire lt = uns9 ? cmp(CC_LO, da, db) : cmp(CC_LT, da, db);
            Wire gt = uns9 ? cmp(CC_HI, da, db) : cmp(CC_GT, da, db);
            Wire eq = cmp(CC_EQ, da, db);
            Wire cond = lt;
            if (op == RS_BIN_EQ) cond = eq;
            else if (op == RS_BIN_NEQ) cond = op1(OP_LNOT, eq);
            else if (op == RS_BIN_LE) cond = op2(OP_OR, lt, eq);
            else if (op == RS_BIN_GT) cond = gt;
            else if (op == RS_BIN_GE) cond = op2(OP_OR, gt, eq);
            return value(scalar(RS_TY_BOOL), cond);
        }
    }
    if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
        (a.type.kind == RS_TY_VOID || b.type.kind == RS_TY_VOID) &&
        a.type.kind != b.type.kind) {
        /* One side erased to a void DEFAULT (unresolved accessor in
         * graph mode, e.g. PathBuf::as_os_str): compare as empty. */
        Value ov = a.type.kind == RS_TY_VOID ? b : a;
        Wire eq = ov.hi != WIRE_NONE ? cmp(CC_EQ, ov.hi, num(0))
                                     : cmp(CC_EQ, ov.w, num(0));
        if (op == RS_BIN_NEQ) eq = op1(OP_LNOT, eq);
        return value(scalar(RS_TY_BOOL), eq);
    }
    if (record(l, t)) {
        RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, l->span);
        return default_value(l, t);
    }
    if (t.kind == RS_TY_VOID && b.type.kind == RS_TY_VOID &&
        op >= RS_BIN_EQ && op <= RS_BIN_GE) {
        /* `()` compares equal to itself and is never less. */
        bool truth = op == RS_BIN_EQ || op == RS_BIN_LE || op == RS_BIN_GE;
        return value(scalar(RS_TY_BOOL), num(truth ? 1 : 0));
    }
    if (record(l, b.type) || pair(b.type) || pair(t) ||
        a.w == WIRE_NONE || b.w == WIRE_NONE) {
        cf_micro_diag_error_at(l->span.line, l->span.col,
                               "expected scalar operands (fn=%s op=%d a=%d/%d b=%d/%d t=%d/%d aw=%d bw=%d line=%d)",
                               s_cur_fn ? s_cur_fn : "", (int)op,
                               (int)a.type.kind, a.type.id, (int)b.type.kind, b.type.id,
                               (int)t.kind, t.id, (int)a.w, (int)b.w, l->span.line);
    }
    if (fp(t) || fp(b.type)) {
        if (!fp(t)) t = b.type;
        a = convert(l, t, a);
        b = convert(l, t, b);
        if (op >= RS_BIN_EQ)
            return value(scalar(RS_TY_BOOL), node(OP_FCMP, FLAG_PURE | FLAG_BOOL |
                         (t.kind == RS_TY_F32 ? FLAG_F32 : 0), op - RS_BIN_EQ, a.w, b.w, WIRE_NONE, 0));
        if (op == RS_BIN_MOD) {
            Wire q = node(OP_FDIV, FLAG_PURE | flags(t), 0, a.w, b.w, WIRE_NONE, 0);
            Wire qi = node(OP_FTOI, FLAG_PURE | (t.kind == RS_TY_F32 ? FLAG_F32 : 0),
                           0, q, WIRE_NONE, WIRE_NONE, 0);
            Wire qf = node(OP_ITOF, FLAG_PURE | flags(t), 0, qi, WIRE_NONE, WIRE_NONE, 0);
            Wire prod = node(OP_FMUL, FLAG_PURE | flags(t), 0, qf, b.w, WIRE_NONE, 0);
            return value(t, node(OP_FSUB, FLAG_PURE | flags(t), 0, a.w, prod,
                                 WIRE_NONE, 0));
        }
        if (op > RS_BIN_DIV) cf_micro_diag_error_at(l->span.line, l->span.col, "invalid float operation");
        return value(t, node(OP_FADD + op, FLAG_PURE | flags(t), 0, a.w, b.w, WIRE_NONE, 0));
    }
    if (op >= RS_BIN_EQ) {
        /* Mixed scalar representations (e.g. payload-free enum index
         * vs integer discriminant) compare after converting the
         * operand whose type differs from the LHS type. */
        if (!rs_type_is_unresolved(t.kind) &&
            !rs_type_is_unresolved(b.type.kind) &&
            (b.type.kind != t.kind || b.type.id != t.id))
            b = convert(l, t, b);
        int cc = op - RS_BIN_EQ;
        if (cc >= CC_LT && uns(t)) cc += CC_LO - CC_LT;
        return value(scalar(RS_TY_BOOL), cmp(cc, a.w, b.w));
    }
    static const uint8_t ops[] = {OP_ADD, OP_SUB, OP_MUL, OP_SDIV, OP_SMOD,
                                    OP_AND, OP_OR, OP_XOR, OP_SHL, OP_ASR};
    int gate = ops[op];
    if (uns(t)) {
        if (op == RS_BIN_DIV) gate = OP_UDIV;
        if (op == RS_BIN_MOD) gate = OP_UMOD;
        if (op == RS_BIN_SHR) gate = OP_LSR;
    }
    Wire w = op2(gate, a.w, b.w);
    if (width(t) < 64) w = narrow(t, w);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return value(t, w);
}

/* AND-accumulate a payload comparison only when the tag selects this
 * variant. Payloads of other variants (e.g. the pointer inside a None
 * Option) are uninitialized and must never be dereferenced. */
static Wire equal_values_if_tag(Lower *l, Wire result, Wire ta, int64_t idx,
                                Value pa, Value pb, Type pt) {
    Binding slot = temporary(l, scalar(RS_TY_BOOL));
    set(l, slot, value(scalar(RS_TY_BOOL), result));
    unsigned done = label();
    branch(OP_BRNZ, cmp(CC_NE, ta, num(idx)), done);
    Wire cond = equal_values_rec(l, pa, pb, pt);
    set(l, slot, value(scalar(RS_TY_BOOL), op2(OP_AND, get(l, slot).w, cond)));
    mark(done);
    return get(l, slot).w;
}

static Type s_eq_active_stack[64];
static int s_eq_active_depth = 0;
static Wire equal_values_rec(Lower *l, Value a, Value b, Type t) {
    Wire eq_result = num(0);
    int eq_saved_depth = s_eq_active_depth;
    if (t.kind == RS_TY_STRUCT || t.kind == RS_TY_ENUM ||
        t.kind == RS_TY_TUPLE || t.kind == RS_TY_ARRAY) {
        for (int si = 0; si < s_eq_active_depth; si++)
            if (s_eq_active_stack[si].kind == t.kind &&
                s_eq_active_stack[si].id == t.id &&
                s_eq_active_stack[si].elem == t.elem &&
                s_eq_active_stack[si].elem_id == t.elem_id &&
                s_eq_active_stack[si].len == t.len) {
                return num(0);
            }
        if (s_eq_active_depth >= 64) return num(0);
        s_eq_active_stack[s_eq_active_depth++] = t;
    }
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *sd = &l->mod->structs[t.id];
        /* String/Vec compare by content, not by handle fields. */
        {
            Type sat, sbt;
            Wire ad, al, bd, bl;
            if (lower_slice_view(l, a, &sat, &ad, &al, NULL) &&
                lower_slice_view(l, b, &sbt, &bd, &bl, NULL) &&
                sat.kind == RS_TY_SLICE && sbt.kind == RS_TY_SLICE &&
                (lower_struct_is_string_like(sd) ||
                 lower_container_name_starts(sd->name, sd->name_len, "Vec"))) {
                Value sa = {sat, ad, al}, sb = {sbt, bd, bl};
                { eq_result = binary(l, RS_BIN_EQ, sa, sb).w; goto eq_done; }
            }
        }
        /* Range equality compares bounds, not iterator state:
         * STATE/SECOND slots hold bounds (record bounds as frame
         * pointers), so compare the loaded bound values. */
        if (sd->iter_def > 0 && (size_t)(sd->iter_def - 1) < l->mod->iter_count) {
            const RsIterDef *def9 = &l->mod->iters[sd->iter_def - 1];

            if (def9->kind == RS_ITER_RANGE) {
                Type it9 = type(def9->item_type, def9->item_sid);
                Value sa9, sb9, sa29, sb29;

                if (record(l, it9)) {
                    sa9 = value(it9, load(scalar(RS_TY_PTR), a.w, ITER_OFF_STATE));
                    sb9 = value(it9, load(scalar(RS_TY_PTR), b.w, ITER_OFF_STATE));
                    sa29 = value(it9, load(scalar(RS_TY_PTR), a.w, ITER_OFF_SECOND));
                    sb29 = value(it9, load(scalar(RS_TY_PTR), b.w, ITER_OFF_SECOND));
                } else {
                    sa9 = fetch(l, it9, a.w, ITER_OFF_STATE);
                    sb9 = fetch(l, it9, b.w, ITER_OFF_STATE);
                    sa29 = fetch(l, it9, a.w, ITER_OFF_SECOND);
                    sb29 = fetch(l, it9, b.w, ITER_OFF_SECOND);
                }
                Wire eq1 = equal_values_rec(l, sa9, sb9, it9);
                Wire eq2 = equal_values_rec(l, sa29, sb29, it9);
                { eq_result = op2(OP_AND, eq1, eq2); goto eq_done; }
            }
        }

        Layout r = layout(l, t);
        /* Short-circuit: later fields may panic on compare (and must
         * not be evaluated once an earlier field already differs). */
        Binding slot = temporary(l, scalar(RS_TY_BOOL));
        set(l, slot, value(scalar(RS_TY_BOOL), num(1)));
        for (size_t i = 0; i < sd->field_count; i++) {
            unsigned skip = label();
            branch(OP_BRZ, get(l, slot).w, skip);
            Type ft = field_type(&sd->fields[i]);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb;
            if (b.type.kind == RS_TY_STRUCT && b.type.id >= 0 &&
                (size_t)b.type.id < l->mod->struct_count &&
                b.type.id != t.id) {
                /* Same-template instance with different field types:
                 * fetch RHS with its own field types/offsets. */
                const RsStructDef *bsd = &l->mod->structs[b.type.id];
                Layout br2 = layout(l, b.type);
                fb = fetch(l, field_type(&bsd->fields[i]), b.w,
                           (int)br2.offsets[i]);
            } else {
                fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            }
            Wire cond = equal_values_rec(l, fa, fb, ft);
            set(l, slot, value(scalar(RS_TY_BOOL),
                               op2(OP_AND, get(l, slot).w, cond)));
            mark(skip);
        }
        { eq_result = get(l, slot).w; goto eq_done; }
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        const RsTupleDef *td = &l->mod->tuples[t.id];
        Layout r = layout(l, t);
        Binding slot = temporary(l, scalar(RS_TY_BOOL));
        set(l, slot, value(scalar(RS_TY_BOOL), num(1)));
        for (size_t i = 0; i < td->count; i++) {
            unsigned skip = label();
            branch(OP_BRZ, get(l, slot).w, skip);
            Type ft = tuple_elem_type(td, i);
            Value fa = fetch(l, ft, a.w, (int)r.offsets[i]);
            Value fb;
            if (b.type.kind == RS_TY_TUPLE && b.type.id >= 0 &&
                (size_t)b.type.id < l->mod->tuple_count &&
                b.type.id != t.id) {
                const RsTupleDef *bd2 = &l->mod->tuples[b.type.id];
                if (bd2->count == td->count) {
                    Layout br2 = layout(l, b.type);
                    fb = fetch(l, tuple_elem_type(bd2, i), b.w,
                               (int)br2.offsets[i]);
                } else {
                    fb = fetch(l, ft, b.w, (int)r.offsets[i]);
                }
            } else {
                fb = fetch(l, ft, b.w, (int)r.offsets[i]);
            }
            Wire cond = equal_values_rec(l, fa, fb, ft);
            set(l, slot, value(scalar(RS_TY_BOOL),
                               op2(OP_AND, get(l, slot).w, cond)));
            mark(skip);
        }
        { eq_result = get(l, slot).w; goto eq_done; }
    }
    if (t.kind == RS_TY_ARRAY) {
        Layout r = layout(l, t);
        Type el = element(l, t);
        unsigned esz = layout(l, el).size;
        Binding slot = temporary(l, scalar(RS_TY_BOOL));
        set(l, slot, value(scalar(RS_TY_BOOL), num(1)));
        for (size_t i = 0; i < t.len; i++) {
            unsigned skip = label();
            branch(OP_BRZ, get(l, slot).w, skip);
            Value fa = fetch(l, el, a.w, (int)(i * esz));
            Value fb;
            if (b.type.kind == RS_TY_ARRAY &&
                (b.type.elem != t.elem || b.type.elem_id != t.elem_id)) {
                Type bel = element(l, b.type);
                unsigned belsz = layout(l, bel).size;
                fb = fetch(l, bel, b.w, (int)(i * belsz));
            } else {
                fb = fetch(l, el, b.w, (int)(i * esz));
            }
            Wire cond = equal_values_rec(l, fa, fb, el);
            set(l, slot, value(scalar(RS_TY_BOOL),
                               op2(OP_AND, get(l, slot).w, cond)));
            mark(skip);
        }
        (void)r;
        { eq_result = get(l, slot).w; goto eq_done; }
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        if (!ed->has_any_payload) {
            /* Payload-free enum values are scalars: a.w/b.w are the tag
             * indices themselves; equality is by discriminant value
             * (duplicate discriminants compare equal). */
            { eq_result = cmp(CC_EQ, enum_discr_wire(l, ed, a.w),
                       enum_discr_wire(l, ed, b.w)); goto eq_done; }
        }
        Wire ta = tag(l, a);
        Wire tb = tag(l, b);
        Wire result = cmp(CC_EQ, ta, tb);
        /* Same-template instances with different payload types (e.g.
         * Option<u32> vs an inferred Option<i64>): compare tags and
         * payloads fetched/convered per-side. */
        if (b.type.kind == RS_TY_ENUM && b.type.id >= 0 &&
            (size_t)b.type.id < l->mod->enum_count && b.type.id != t.id) {
            const RsEnumDef *edb = &l->mod->enums[b.type.id];
            if (ed->template_eid >= 0 && ed->template_eid == edb->template_eid &&
                ed->variant_count == edb->variant_count) {
                Layout ra2 = layout(l, a.type);
                Layout rb2 = layout(l, b.type);
                for (size_t i = 0; i < ed->variant_count; i++) {
                    const RsEnumVariant *eva = &ed->variants[i];
                    const RsEnumVariant *evb = &edb->variants[i];
                    if (!eva->has_payload || !evb->has_payload) continue;
                    Type pta = variant_type(eva);
                    Type ptb = variant_type(evb);
                    /* One side's payload type may be unresolved (e.g.
                     * Ok(1) against Result<usize, &str>): fetch both
                     * sides with the resolved payload type. */
                    if (rs_type_is_unresolved(pta.kind) &&
                        !rs_type_is_unresolved(ptb.kind)) pta = ptb;
                    if (rs_type_is_unresolved(ptb.kind) &&
                        !rs_type_is_unresolved(pta.kind)) ptb = pta;
                    Value pa = fetch(l, pta, a.w, (int)ra2.offsets[0]);
                    Value pb = fetch(l, ptb, b.w, (int)rb2.offsets[0]);
                    Wire cond;
                    bool anum = pta.kind >= RS_TY_BOOL && pta.kind <= RS_TY_F64;
                    bool bnum = ptb.kind >= RS_TY_BOOL && ptb.kind <= RS_TY_F64;
                    if (anum && bnum) {
                        Type common;
                        if (fp(pta) || fp(ptb))
                            common = scalar(RS_TY_F64);
                        else if (uns(pta) && uns(ptb))
                            common = scalar(RS_TY_U64);
                        else
                            common = scalar(RS_TY_I64);
                        cond = binary(l, RS_BIN_EQ, convert(l, common, pa),
                                      convert(l, common, pb)).w;
                    } else {
                        cond = num(1); /* computed under tag guard below */
                    }
                    if (anum && bnum) {
                        Wire not_this = cmp(CC_NE, ta, num((int64_t)i));
                        result = op2(OP_AND, result, op2(OP_OR, not_this, cond));
                    } else {
                        result = equal_values_if_tag(l, result, ta, (int64_t)i, pa, pb, pta);
                    }
                }
                { eq_result = result; goto eq_done; }
            }
        }
        Layout r = layout(l, t);
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *ev = &ed->variants[i];
            if (!ev->has_payload) continue;
            Type pt = variant_type(ev);
            Value pa = fetch(l, pt, a.w, (int)r.offsets[0]);
            Value pb = fetch(l, pt, b.w, (int)r.offsets[0]);
            result = equal_values_if_tag(l, result, ta, (int64_t)i, pa, pb, pt);
        }
        { eq_result = result; goto eq_done; }
    }
    if (t.kind == RS_TY_SLICE) { eq_result = binary(l, RS_BIN_EQ, a, b).w; goto eq_done; }
    if (t.kind == RS_TY_DYN)
        { eq_result = op2(OP_AND, cmp(CC_EQ, a.w, b.w), cmp(CC_EQ, a.hi, b.hi)); goto eq_done; }
    { eq_result = binary(l, RS_BIN_EQ, a, b).w; goto eq_done; }
    eq_done:
    s_eq_active_depth = eq_saved_depth;
    return eq_result;
}
static Wire equal_values(Lower *l, Value a, Value b, Type t) {
    return equal_values_rec(l, a, b, t);
}

static Wire saturate(Type t, Wire a, Wire b, bool sub) {
    unsigned bits = width(t);
    Wire r = op2(sub ? OP_SUB : OP_ADD, a, b);
    if (uns(t)) {
        if (sub) return mux(cmp(CC_LO, a, b), num(0), r);
        Wire max = num(UINT64_MAX >> (64 - bits));
        return mux(bits == 64 ? cmp(CC_LO, r, a) : cmp(CC_HI, r, max), max, r);
    }
    int64_t max = INT64_MAX >> (64 - bits);
    Wire hi = num(max), lo = num(-max - 1);
    if (bits == 64) {
        Wire ov = cf_ir_i64_overflow(sub ? OP_SUB : OP_ADD, a, b, r);
        return mux(ov, mux(cmp(CC_LT, a, num(0)), lo, hi), r);
    }
    return mux(cmp(CC_GT, r, hi), hi, mux(cmp(CC_LT, r, lo), lo, r));
}

static Wire swap_bytes(Wire w, unsigned bits) {
    /* The backend recognizes this mask/shift tree as a byte reversal. */
    if (bits < 64) w = op2(OP_AND, w, num(UINT64_MAX >> (64 - bits)));
    Wire result = shift(OP_LSR_IMM, w, bits - 8);
    for (unsigned n = 0; n + 8 < bits; n += 8) {
        unsigned dest = bits - 8 - n;
        Wire byte = dest > n ? shift(OP_SHL_IMM, op2(OP_AND, w, num(UINT64_C(255) << n)), dest - n)
                             : op2(OP_AND, shift(OP_LSR_IMM, w, n - dest), num(UINT64_C(255) << dest));
        result = op2(OP_OR, result, byte);
    }
    return result;
}

static Wire float_const_wire(Type t, double v) {
    uint64_t bits = 0;
    if (t.kind == RS_TY_F32) {
        float x = (float)v;
        uint32_t u;
        memcpy(&u, &x, sizeof(u));
        bits = u;
    } else memcpy(&bits, &v, sizeof(bits));
    return node(OP_CONST, FLAG_PURE | flags(t), 0, WIRE_NONE, WIRE_NONE,
                WIRE_NONE, cf_add_const(bits));
}
static Wire char_between(Wire x, int lo, int hi) {
    return op2(OP_AND, cmp(CC_GE, x, num(lo)), cmp(CC_LE, x, num(hi)));
}

static Value numeric_method(Lower *l, const RsExpr *e, Value a, Value *args) {
    Type t = a.type;
    /* Clone on aggregate receivers (tuples, arrays, structs via a
     * type parameter) has no scalar width; the value itself is the
     * copy (return conversion materializes it). */
    if (named(e->u.method_call.name, e->u.method_call.name_len, "clone") &&
        (record(l, t) || pair(t)))
        return a;
    if (e->type == RS_TY_ENUM &&
        RS_STR_PREFIX(e->u.method_call.name, e->u.method_call.name_len, "to_") &&
        !named(e->u.method_call.name, e->u.method_call.name_len, "to_digit")) {
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
            (size_t)rt.id < l->mod->enum_count) {
            const RsEnumDef *ed = &l->mod->enums[rt.id];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            if (some_v >= 0 && ed->variants[some_v].has_payload) {
                Wire dest = frame(l, rt);
                tag_store(l, dest, rt, num(some_v));
                Type pt = variant_type(&ed->variants[some_v]);
                put(l, dest, layout(l, rt).offsets[0], convert(l, pt, a));
                return value(rt, dest);
            }
        }
    }
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    if (t.kind == RS_TY_ARRAY) {
        if (named(name, len, "fill") && e->u.method_call.args.count == 1) {
            Type et = element(l, t);
            Value fv = convert(l, et, args[0]);
            unsigned esz = layout(l, et).size;
            if (!esz) esz = 1;
            for (size_t i = 0; i < t.len; i++)
                put(l, a.w, (int)(i * esz), fv);
            return unit();
        }
        return default_value(l, expr_type(e));
    }
    if (t.kind == RS_TY_TUPLE || t.kind == RS_TY_STRUCT ||
        t.kind == RS_TY_ENUM || t.kind == RS_TY_SLICE ||
        t.kind == RS_TY_PTR || t.kind == RS_TY_DYN) {
        /* Non-scalar receiver with no resolved callee (e.g. tuple
         * Arbitrary::shrink from macro-generated impls): default
         * result instead of asserting in width(). */
        return default_value(l, expr_type(e));
    }
    unsigned bits = wide(t) ? 128 : width(t);
    Wire x = a.w, w;
    if (t.kind == RS_TY_CHAR) {
        size_t cac = e->u.method_call.args.count;
        if (cac == 0 && (named(name, len, "to_ascii_uppercase") ||
                         named(name, len, "to_ascii_lowercase"))) {
            Wire lo = char_between(x, 'a', 'z');
            Wire hi = char_between(x, 'A', 'Z');
            Wire up = named(name, len, "to_ascii_uppercase");
            Wire from = up ? lo : hi;
            Wire delta = num(up ? 32 : 32);
            Wire nx = mux(from, up ? op2(OP_SUB, x, delta)
                                   : op2(OP_ADD, x, delta), x);
            return value(expr_type(e), nx);
        }
        if (cac == 0 && named(name, len, "len_utf8")) {
            Wire n = mux(cmp(CC_LT, x, num(0x80)), num(1),
                         mux(cmp(CC_LT, x, num(0x800)), num(2),
                             mux(cmp(CC_LT, x, num(0x10000)), num(3), num(4))));
            return value(scalar(RS_TY_USIZE), n);
        }
        if (cac == 0 && named(name, len, "len_utf16"))
            return value(scalar(RS_TY_USIZE),
                         mux(cmp(CC_LT, x, num(0x10000)), num(1), num(2)));
        Wire digit = char_between(x, '0', '9');
        Wire lower = char_between(x, 'a', 'z');
        Wire upper = char_between(x, 'A', 'Z');
        Wire alpha = op2(OP_OR, lower, upper);
        Wire ws = op2(OP_OR, x, num(0));
        (void)ws;
        Wire pred = num(0);
        if (named(name, len, "is_ascii_digit") ||
            named(name, len, "is_numeric"))
            pred = digit;
        else if (named(name, len, "is_ascii_alphabetic") ||
                 named(name, len, "is_alphabetic"))
            pred = alpha;
        else if (named(name, len, "is_ascii_alphanumeric") ||
                 named(name, len, "is_alphanumeric"))
            pred = op2(OP_OR, digit, alpha);
        else if (named(name, len, "is_ascii_lowercase") ||
                 named(name, len, "is_lowercase"))
            pred = lower;
        else if (named(name, len, "is_ascii_uppercase") ||
                 named(name, len, "is_uppercase"))
            pred = upper;
        else if (named(name, len, "is_ascii_hexdigit")) {
            Wire hx = op2(OP_OR, char_between(x, 'A', 'F'),
                          char_between(x, 'a', 'f'));
            pred = op2(OP_OR, digit, hx);
        } else if (named(name, len, "is_ascii_whitespace") ||
                   named(name, len, "is_whitespace")) {
            Wire sp = op2(OP_OR,
                          cmp(CC_EQ, x, num(32)),
                          op2(OP_OR, char_between(x, 9, 13),
                              cmp(CC_EQ, x, num(0x85))));
            pred = sp;
        } else if (named(name, len, "is_ascii_control") ||
                   named(name, len, "is_control")) {
            pred = op2(OP_OR, cmp(CC_LT, x, num(32)),
                       cmp(CC_EQ, x, num(127)));
        } else if (named(name, len, "is_ascii_graphic")) {
            pred = char_between(x, 33, 126);
        } else if (named(name, len, "is_ascii_printable")) {
            pred = char_between(x, 32, 126);
        } else if (named(name, len, "is_ascii_punctuation")) {
            Wire p1 = char_between(x, 33, 47);
            Wire p2 = char_between(x, 58, 64);
            Wire p3 = char_between(x, 91, 96);
            Wire p4 = char_between(x, 123, 126);
            pred = op2(OP_OR, op2(OP_OR, p1, p2), op2(OP_OR, p3, p4));
        } else if (named(name, len, "is_ascii")) {
            pred = cmp(CC_LT, x, num(128));
        } else if (cac == 1 && (named(name, len, "is_digit") ||
                                named(name, len, "to_digit"))) {
            Wire radix = convert(l, scalar(RS_TY_U32), args[0]).w;
            Wire dval = mux(digit, op2(OP_SUB, x, num('0')),
                         mux(lower,
                             op2(OP_ADD, op2(OP_SUB, x, num('a')), num(10)),
                             op2(OP_ADD, op2(OP_SUB, x, num('A')), num(10))));
            Wire valid = op2(OP_AND, op2(OP_OR, digit, alpha),
                             cmp(CC_LT, dval, radix));
            if (named(name, len, "is_digit"))
                return value(scalar(RS_TY_BOOL), valid);
            Type rt = expr_type(e);
            const RsEnumDef *red = (rt.kind == RS_TY_ENUM && rt.id >= 0 &&
                                    (size_t)rt.id < l->mod->enum_count)
                                       ? &l->mod->enums[rt.id] : NULL;
            if (!red) return default_value(l, rt);
            int sv = rs_find_enum_variant(red, "Some", 4);
            int nv = rs_find_enum_variant(red, "None", 4);
            if (sv < 0 || nv < 0) return default_value(l, rt);
            Wire dest = frame(l, rt);
            Layout rl = layout(l, rt);
            unsigned some_lbl = label(), done = label();
            branch(OP_BRNZ, valid, some_lbl);
            tag_store(l, dest, rt, num(nv));
            jump(done);
            mark(some_lbl);
            tag_store(l, dest, rt, num(sv));
            Type pt = variant_type(&red->variants[sv]);
            put(l, dest, (int)rl.offsets[0],
                convert(l, pt, value(scalar(RS_TY_U32), dval)));
            mark(done);
            return value(rt, dest);
        }
        if (pred != num(0) || named(name, len, "is_ascii_digit"))
            return value(scalar(RS_TY_BOOL), pred);
        if (len > 3 && memcmp(name, "is_", 3) == 0)
            return value(scalar(RS_TY_BOOL), num(0));
    }
    if (named(name, len, "unwrap_or_else") ||
        named(name, len, "unwrap_or_default"))
        return a;
    if (named(name, len, "encode_utf8") && e->u.method_call.args.count == 1) {
        Wire ptr = args[0].w;
        Wire c1 = cmp(CC_LO, x, num(0x80));
        Wire c2 = cmp(CC_LO, x, num(0x800));
        Wire c3 = cmp(CC_LO, x, num(0x10000));
        Wire n = mux(c1, num(1), mux(c2, num(2), mux(c3, num(3), num(4))));
        unsigned one = label(), two = label(), three = label(), four = label();
        unsigned done = label();
        branch(OP_BRNZ, c1, one);
        branch(OP_BRNZ, c2, two);
        branch(OP_BRNZ, c3, three);
        jump(four);
        mark(four);
        store(scalar(RS_TY_U8), ptr, 0,
              op2(OP_OR, num(0xF0), shift(OP_LSR_IMM, x, 18)));
        store(scalar(RS_TY_U8), ptr, 1,
              op2(OP_OR, num(0x80),
                  op2(OP_AND, shift(OP_LSR_IMM, x, 12), num(0x3F))));
        store(scalar(RS_TY_U8), ptr, 2,
              op2(OP_OR, num(0x80),
                  op2(OP_AND, shift(OP_LSR_IMM, x, 6), num(0x3F))));
        store(scalar(RS_TY_U8), ptr, 3,
              op2(OP_OR, num(0x80), op2(OP_AND, x, num(0x3F))));
        jump(done);
        mark(three);
        store(scalar(RS_TY_U8), ptr, 0,
              op2(OP_OR, num(0xE0), shift(OP_LSR_IMM, x, 12)));
        store(scalar(RS_TY_U8), ptr, 1,
              op2(OP_OR, num(0x80),
                  op2(OP_AND, shift(OP_LSR_IMM, x, 6), num(0x3F))));
        store(scalar(RS_TY_U8), ptr, 2,
              op2(OP_OR, num(0x80), op2(OP_AND, x, num(0x3F))));
        jump(done);
        mark(two);
        store(scalar(RS_TY_U8), ptr, 0,
              op2(OP_OR, num(0xC0), shift(OP_LSR_IMM, x, 6)));
        store(scalar(RS_TY_U8), ptr, 1,
              op2(OP_OR, num(0x80), op2(OP_AND, x, num(0x3F))));
        jump(done);
        mark(one);
        store(scalar(RS_TY_U8), ptr, 0, x);
        mark(done);
        Type rt = expr_type(e);
        if (rt.kind == RS_TY_SLICE) return (Value){rt, ptr, n};
        if (rt.kind == RS_TY_PTR) return value(rt, ptr);
        return value(scalar(RS_TY_U32), n);
    }
    if ((named(name, len, "compare_exchange") ||
         named(name, len, "compare_exchange_weak")) &&
        e->u.method_call.args.count >= 2 &&
        e->type == RS_TY_ENUM) {
        Type ot = expr_type(e);
        Wire dest = frame(l, ot);
        const RsEnumDef *ed = &l->mod->enums[ot.id];
        int ok_v = rs_find_enum_variant(ed, "Ok", 2);
        int err_v = rs_find_enum_variant(ed, "Err", 3);
        Wire expected = convert(l, t, args[0]).w;
        Wire desired = convert(l, t, args[1]).w;
        Wire equal = cmp(CC_EQ, x, expected);
        if (ok_v >= 0 && err_v >= 0) {
            tag_store(l, dest, ot,
                  mux(equal, num(ok_v), num(err_v)));
            Type pt = variant_type(&ed->variants[ok_v]);
            put(l, dest, layout(l, ot).offsets[0],
                convert(l, pt, value(t, mux(equal, desired, x))));
        }
        return value(ot, dest);
    }
    if (named(name, len, "min") || named(name, len, "max") || named(name, len, "clamp")) {
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            bool min = i || named(name, len, "min");
            Value b = convert(l, t, args[i]);
            Wire test = binary(l, min ? RS_BIN_LT : RS_BIN_GT, a, b).w;
            a.w = mux(test, a.w, b.w);
        }
        return a;
    }
    if (named(name, len, "get")) return a;
    if (len >= 4 && memcmp(name, "as_", 3) == 0 && !e->u.method_call.args.count) {
        Type rt = expr_type(e);
        if (rt.kind >= RS_TY_BOOL && rt.kind <= RS_TY_F64)
            return convert(l, rt, a);
        return a;
    }
    if (fp(t) && !e->u.method_call.args.count) {
        /* Float classification and rounding (no libm dependency). */
        Value zero = value(t, float_const_wire(t, 0.0));
        if (named(name, len, "is_nan"))
            return value(scalar(RS_TY_BOOL),
                         binary(l, RS_BIN_NEQ, a, a).w);
        if (named(name, len, "is_infinite")) {
            Value inf = value(t, float_const_wire(t, rs_float_const_value("INFINITY", 8, t.kind)));
            Value ninf = value(t, float_const_wire(t, rs_float_const_value("NEG_INFINITY", 12, t.kind)));
            return value(scalar(RS_TY_BOOL),
                         op2(OP_OR, binary(l, RS_BIN_EQ, a, inf).w,
                             binary(l, RS_BIN_EQ, a, ninf).w));
        }
        if (named(name, len, "is_finite")) {
            Value inf = value(t, float_const_wire(t, rs_float_const_value("INFINITY", 8, t.kind)));
            Value ninf = value(t, float_const_wire(t, rs_float_const_value("NEG_INFINITY", 12, t.kind)));
            Wire bad = op2(OP_OR, binary(l, RS_BIN_NEQ, a, a).w,
                           op2(OP_OR, binary(l, RS_BIN_EQ, a, inf).w,
                               binary(l, RS_BIN_EQ, a, ninf).w));
            return value(scalar(RS_TY_BOOL), op1(OP_LNOT, bad));
        }
        if (named(name, len, "is_sign_positive") ||
            named(name, len, "is_sign_negative")) {
            /* Sign of 1/x matches sign of x (including zeros/inf). */
            Value one = value(t, float_const_wire(t, 1.0));
            Wire rec = binary(l, RS_BIN_DIV, one, a).w;
            Wire neg = binary(l, RS_BIN_LT, value(t, rec), zero).w;
            if (named(name, len, "is_sign_negative"))
                return value(scalar(RS_TY_BOOL), neg);
            return value(scalar(RS_TY_BOOL), op1(OP_LNOT, neg));
        }
        if (named(name, len, "floor"))
            return value(t, node(OP_FFLOOR, FLAG_PURE | flags(t), 0, x,
                                 WIRE_NONE, WIRE_NONE, 0));
        if (named(name, len, "sqrt"))
            return value(t, node(OP_FSQRT, FLAG_PURE | flags(t), 0, x,
                                 WIRE_NONE, WIRE_NONE, 0));
        if (named(name, len, "ceil") || named(name, len, "trunc") ||
            named(name, len, "round") || named(name, len, "fract")) {
            Wire fl = node(OP_FFLOOR, FLAG_PURE | flags(t), 0, x,
                           WIRE_NONE, WIRE_NONE, 0);
            Wire negx = node(OP_FNEG, FLAG_PURE | flags(t), 0, x,
                             WIRE_NONE, WIRE_NONE, 0);
            Wire ce = node(OP_FNEG, FLAG_PURE | flags(t), 0,
                           node(OP_FFLOOR, FLAG_PURE | flags(t), 0, negx,
                                WIRE_NONE, WIRE_NONE, 0),
                           WIRE_NONE, WIRE_NONE, 0);
            Wire nonneg = binary(l, RS_BIN_GE, a, zero).w;
            if (named(name, len, "ceil")) return value(t, ce);
            Wire tru = named(name, len, "trunc") || named(name, len, "fract")
                           ? mux(nonneg, fl, ce)
                           : mux(nonneg,
                                 binary(l, RS_BIN_ADD, a,
                                        value(t, float_const_wire(t, 0.5))).w,
                                 binary(l, RS_BIN_SUB, a,
                                        value(t, float_const_wire(t, 0.5))).w);
            if (named(name, len, "fract"))
                return value(t, binary(l, RS_BIN_SUB, a, value(t, tru)).w);
            if (named(name, len, "trunc")) return value(t, tru);
            /* round half away from zero */
            Wire fl2 = node(OP_FFLOOR, FLAG_PURE | flags(t), 0, tru,
                            WIRE_NONE, WIRE_NONE, 0);
            Wire ce2 = node(OP_FNEG, FLAG_PURE | flags(t), 0,
                            node(OP_FFLOOR, FLAG_PURE | flags(t), 0,
                                 node(OP_FNEG, FLAG_PURE | flags(t), 0, tru,
                                      WIRE_NONE, WIRE_NONE, 0),
                                 WIRE_NONE, WIRE_NONE, 0),
                            WIRE_NONE, WIRE_NONE, 0);
            return value(t, mux(nonneg, fl2, ce2));
        }
    }
    if (named(name, len, "abs"))
        w = uns(t) ? x : fp(t) ? node(OP_FABS, FLAG_PURE | flags(t), 0, x,
                                      WIRE_NONE, WIRE_NONE, 0)
                                : op1(OP_ABS, x);
    else if (named(name, len, "clone")) {
        /* `(&x).clone()` copies the pointee, not the reference. */
        if (t.kind == RS_TY_PTR) {
            Type et = element(l, t);
            if (!rs_type_is_unresolved(et.kind))
                return fetch(l, et, a.w, 0);
        }
        return a;
    }
    else if (named(name, len, "wrapping_neg")) w = op1(OP_NEG, x);
    else if (named(name, len, "swap_bytes")) w = swap_bytes(x, bits);
    else if (named(name, len, "next_power_of_two") ||
             named(name, len, "checked_next_power_of_two")) {
        int tb = (int)bits;
        Wire xu = x;
        if (bits < 64) xu = op2(OP_AND, xu, num(UINT64_MAX >> (64 - bits)));
        Wire m = op2(OP_SUB, xu, num(1));
        if (bits < 64) m = op2(OP_AND, m, num(UINT64_MAX >> (64 - bits)));
        Wire lz = op2(OP_SUB, op1(OP_CLZ, m), num(64 - tb));
        Wire sh = op2(OP_SUB, num(tb), lz);
        Wire np = op2(OP_SHL, num(1), sh);
        np = mux(cmp(CC_EQ, xu, num(0)), num(1), np);
        if (bits < 64) np = op2(OP_AND, np, num(UINT64_MAX >> (64 - bits)));
        if (named(name, len, "next_power_of_two"))
            return value(t, narrow(t, np));
        Type ot = expr_type(e);
        const RsEnumDef *red = (ot.kind == RS_TY_ENUM && ot.id >= 0 &&
                                (size_t)ot.id < l->mod->enum_count)
                                   ? &l->mod->enums[ot.id] : NULL;
        if (!red) return default_value(l, ot);
        int sv = rs_find_enum_variant(red, "Some", 4);
        int nv = rs_find_enum_variant(red, "None", 4);
        if (sv < 0 || nv < 0) return default_value(l, ot);
        Wire limit = num((int64_t)(UINT64_C(1) << (uns(t) ? bits - 1 : bits - 2)));
        Wire nonneg = uns(t) ? num(1) : cmp(CC_GE, xu, num(0));
        Wire ok = op2(OP_AND, nonneg, cmp(CC_LE, xu, limit));
        Wire dest = frame(l, ot);
        tag_store(l, dest, ot, mux(ok, num(sv), num(nv)));
        Type pt = variant_type(&red->variants[sv]);
        put(l, dest, (int)layout(l, ot).offsets[0],
            convert(l, pt, value(t, narrow(t, np))));
        return value(ot, dest);
    }
    else if (e->type == RS_TY_ARRAY) {
        Type at = expr_type(e);
        Wire addr = frame(l, at);
        for (unsigned i = 0; i < at.len; i++) {
            unsigned k = (name[3] == 'l' || name[3] == 'n') ? i : at.len - 1 - i;
            store(scalar(RS_TY_U8), addr, i, shift(OP_LSR_IMM, x, 8 * k));
        }
        return value(at, addr);
    } else if (!e->u.method_call.args.count) {
        if (bits < 64) x = op2(OP_AND, x, num(UINT64_MAX >> (64 - bits)));
        if (named(name, len, "checked_neg") || named(name, len, "checked_abs")) {
            Type ot = expr_type(e);
            if (wide(t) || ot.kind != RS_TY_ENUM)
                return default_value(l, ot);
            Wire dest = frame(l, ot);
            int64_t minv = bits >= 64 ? (int64_t)INT64_MIN
                                      : -(int64_t)(UINT64_C(1) << (bits - 1));
            Wire ok = cmp(CC_NE, x, num(minv));
            Wire r = named(name, len, "checked_neg")
                ? op1(OP_NEG, x)
                : mux(cmp(CC_LT, x, num(0)), op1(OP_NEG, x), x);
            r = narrow(t, r);
            tag_store(l, dest, ot, mux(ok, num(1), num(0)));
            store(t, dest, layout(l, ot).offsets[0], r);
            return value(ot, dest);
        }
        if (named(name, len, "count_ones")) w = op1(OP_POPCNT, x);
        else if (named(name, len, "leading_zeros")) w = op2(OP_SUB, op1(OP_CLZ, x), num(64 - bits));
        else w = op1(OP_CTZ, bits == 64 ? x : op2(OP_OR, x, num(UINT64_C(1) << bits)));
        return value(scalar(RS_TY_U32), w);
    } else {
        /* Only the checked/wrapping/saturating/rotate families take a
         * same-typed numeric argument. Other trait methods on
         * primitives (fmt, ...) must not have their arguments forced
         * through the receiver type. */
        if (!(named(name, len, "checked_add") || named(name, len, "checked_sub") ||
              named(name, len, "checked_mul") || named(name, len, "checked_div") ||
              named(name, len, "checked_rem") || named(name, len, "checked_shl") ||
              named(name, len, "checked_shr") || named(name, len, "wrapping_add") ||
              named(name, len, "wrapping_add_signed") ||
              named(name, len, "wrapping_add_unsigned") ||
              named(name, len, "wrapping_sub") || named(name, len, "wrapping_mul") ||
              named(name, len, "saturating_add") ||
              named(name, len, "saturating_add_signed") ||
              named(name, len, "saturating_add_unsigned") ||
              named(name, len, "saturating_sub") ||
              named(name, len, "rotate_left") || named(name, len, "rotate_right")))
            return default_value(l, expr_type(e));
        Wire y = convert(l, t, args[0]).w;
        if (named(name, len, "checked_add") || named(name, len, "checked_sub") ||
            named(name, len, "checked_mul") || named(name, len, "checked_div") ||
            named(name, len, "checked_rem") ||
            named(name, len, "checked_shl") || named(name, len, "checked_shr")) {
            Type ot = expr_type(e);
            if (wide(t)) {
                RS_SHIM(RS_SHIM_LOWER_UNKNOWN_PLACEHOLDER, e->span);
                return default_value(l, ot);
            }
            Wire dest = frame(l, ot);
            Wire r = x, ok = num(1);
            if (named(name, len, "checked_shl") || named(name, len, "checked_shr")) {
                ok = cmp(CC_LO, y, num(bits));
                Wire safe_y = mux(ok, y, num(0));
                r = narrow(t, op2(named(name, len, "checked_shl") ? OP_SHL : (uns(t) ? OP_LSR : OP_ASR),
                                  x, safe_y));
            } else if (named(name, len, "checked_rem")) {
                ok = cmp(CC_NE, y, num(0));
                Wire safe_y = mux(ok, y, num(1));
                r = narrow(t, mux(ok, op2(uns(t) ? OP_UMOD : OP_SMOD, x, safe_y), num(0)));
            } else if (named(name, len, "checked_sub")) {
                r = narrow(t, op2(OP_SUB, x, y));
                if (uns(t)) ok = cmp(CC_HS, x, y);
                else {
                    Wire ov = op2(OP_AND, op2(OP_XOR, x, y), op2(OP_XOR, x, r));
                    ok = cmp(CC_EQ, op2(OP_AND, ov, num(UINT64_C(1) << (bits - 1))), num(0));
                }
            } else if (named(name, len, "checked_add")) {
                r = narrow(t, op2(OP_ADD, x, y));
                if (uns(t)) ok = cmp(CC_HS, r, x);
                else {
                    Wire ov = op2(OP_AND, op2(OP_XOR, r, x), op2(OP_XOR, r, y));
                    ok = cmp(CC_EQ, op2(OP_AND, ov, num(UINT64_C(1) << (bits - 1))), num(0));
                }
            } else if (named(name, len, "checked_mul")) {
                r = narrow(t, op2(OP_MUL, x, y));
                Wire safe_x = mux(cmp(CC_NE, x, num(0)), x, num(1));
                ok = op2(OP_OR, cmp(CC_EQ, x, num(0)),
                         cmp(CC_EQ, op2(uns(t) ? OP_UDIV : OP_SDIV, r, safe_x), y));
            } else {
                ok = cmp(CC_NE, y, num(0));
                Wire safe_y = mux(ok, y, num(1));
                r = narrow(t, mux(ok, op2(uns(t) ? OP_UDIV : OP_SDIV, x, safe_y), num(0)));
            }
            tag_store(l, dest, ot, mux(ok, num(1), num(0)));
            store(t, dest, layout(l, ot).offsets[0], r);
            return value(ot, dest);
        }
        if (named(name, len, "wrapping_add") ||
            named(name, len, "wrapping_add_signed") ||
            named(name, len, "wrapping_add_unsigned")) w = op2(OP_ADD, x, y);
        else if (named(name, len, "wrapping_sub")) w = op2(OP_SUB, x, y);
        else if (named(name, len, "wrapping_mul")) w = op2(OP_MUL, x, y);
        else if (named(name, len, "saturating_add") ||
                 named(name, len, "saturating_add_signed") ||
                 named(name, len, "saturating_add_unsigned") ||
                 named(name, len, "saturating_sub"))
            w = saturate(t, x, y, name[11] == 's');
        else if (named(name, len, "rotate_left") ||
                 named(name, len, "rotate_right")) {
            if (bits < 64) x = op2(OP_AND, x, num(UINT64_MAX >> (64 - bits)));
            if (named(name, len, "rotate_right")) y = op1(OP_NEG, y);
            Wire n = op2(OP_AND, y, num(bits - 1));
            Wire inv = op2(OP_AND, op1(OP_NEG, y), num(bits - 1));
            w = op2(OP_OR, op2(OP_SHL, x, n), op2(OP_LSR, x, inv));
        } else {
            return default_value(l, expr_type(e));
        }
    }
    return value(t, narrow(t, w));
}
