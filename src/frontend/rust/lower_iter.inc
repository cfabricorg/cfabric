/* Iterator state helpers extracted from lower_expr.inc (no-op split):
 * slice-iter construction, capture/value slot IO, and item indexing.
 * Included by lower.c between lower_calls.inc and lower_expr.inc in
 * the original relative order. */
static Value iter_next_option(Lower *l, int iter_def_id, Wire iter_base);
static Value payload(Lower *l, Value v, int variant);
static Value iter_call_stateful(Lower *l, const RsIterDef *def, Wire iter_base,
                                Value item, bool has_item);

static void iter_store_value(Lower *l, Wire base, unsigned off, Type t, Value v) {
    Wire addr = offset(base, off);
    if (record(l, t)) {
        store(scalar(RS_TY_PTR), addr, 0, v.w);
    } else if (pair(t)) {
        Type lo = part(t, 0);
        store(lo, addr, 0, v.w);
        store(part(t, 1), addr, width(lo) / 8, v.hi);
    } else {
        store(part(t, 0), addr, 0, v.w);
    }
}

/* Only compiler-generated iterator frames have a length hint at ITER_OFF_LEN.
 * User iterator structs (Iterator impls) and abstract wrappers have their own
 * layout, so reading offset ITER_OFF_LEN from them would see an arbitrary
 * field. */
static bool iter_state_has_len(const RsIterDef *def) {
    return def && def->kind != RS_ITER_USER && def->kind != RS_ITER_ABSTRACT;
}

static Wire iter_len_hint(Lower *l, const RsIterDef *def, Wire base) {
    (void)l;
    if (!iter_state_has_len(def)) return num(0);
    return load(scalar(RS_TY_USIZE), offset(base, ITER_OFF_LEN), 0);
}

static Value iter_index_id_value(Lower *l, Type idty, Wire pos) {
    if (idty.kind == RS_TY_STRUCT || idty.kind == RS_TY_ENUM) {
        Wire cell = frame(l, idty);
        unsigned sz = layout(l, idty).size;
        RsTypeKind st = sz <= 1 ? RS_TY_U8
                       : sz <= 2 ? RS_TY_U16
                       : sz <= 4 ? RS_TY_U32 : RS_TY_U64;
        put(l, cell, 0, value(scalar(st), pos));
        return value(idty, cell);
    }
    return convert(l, idty, value(scalar(RS_TY_USIZE), pos));
}

static Value iter_load_value(Lower *l, Wire base, unsigned off, Type t) {
    Wire addr = offset(base, off);
    if (record(l, t)) return value(t, load(scalar(RS_TY_PTR), addr, 0));
    if (pair(t)) {
        Type lo = part(t, 0);
        Value v = value(t, load(lo, addr, 0));
        v.hi = load(part(t, 1), addr, width(lo) / 8);
        return v;
    }
    return value(t, load(part(t, 0), addr, 0));
}



static Value iter_slice_from_value_ex(Lower *l, Value s, int want_ptr_item) {
    const RsSliceDef *sl = &l->mod->slices[s.type.id];
    int def_id = -1;
    /* Borrowing an owning iterator mutably changes its state access,
     * but into_iter still yields values, even for a mutable slice. */
    bool base_mut = sl->is_mut && want_ptr_item >= 0;
    int fallback_id = -1;
    for (size_t i = 0; i < l->mod->iter_count; i++) {
        const RsIterDef *d = &l->mod->iters[i];
        if (d->kind == RS_ITER_SLICE &&
            d->base_elem_type == sl->elem_type &&
            d->base_elem_sid == sl->elem_struct_id &&
            d->base_mut == base_mut) {
            if (fallback_id < 0) fallback_id = (int)i;
            bool is_ptr_item = d->item_type == RS_TY_PTR;
            if ((want_ptr_item > 0 && is_ptr_item) ||
                (want_ptr_item < 0 && !is_ptr_item)) {
                def_id = (int)i;
                break;
            }
        }
    }
    if (def_id < 0) def_id = fallback_id;
    if (def_id < 0) {
        cf_micro_diag_error_at(l->span.line, l->span.col,
                               "missing slice iterator metadata");
        return default_value(l, s.type);
    }
    Type rt = type(RS_TY_STRUCT, l->mod->iters[def_id].struct_id);
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)def_id + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    return value(rt, dest);
}

static Value iter_slice_from_value(Lower *l, Value s) {
    return iter_slice_from_value_ex(l, s, 0);
}

/* -1 = by-value items (into_iter), 1 = reference items (iter/iter_mut),
 * 0 = unknown (bound slice values). */
static int slice_iter_want_ptr(const RsExpr *recv) {
    if (recv && recv->kind == RS_EXPR_METHOD_CALL) {
        const char *n = recv->u.method_call.name;
        size_t nl = recv->u.method_call.name_len;
        if (RS_STR_EQ(n, nl, "into_iter")) return -1;
        if ((RS_STR_EQ(n, nl, "iter")) ||
            (RS_STR_EQ(n, nl, "iter_mut")))
            return 1;
    }
    return 0;
}

/* Materialize slice iterator state for a specific def (adapter bases
 * like enumerate/chain expect their inner iterator frame, not the raw
 * data pointer). */
static Value iter_slice_from_def(Lower *l, Value s, int def_id) {
    if (def_id < 0 || (size_t)def_id >= l->mod->iter_count)
        return iter_slice_from_value(l, s);
    Type rt = type(RS_TY_STRUCT, l->mod->iters[def_id].struct_id);
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0,
          num((uint64_t)def_id + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, s.w);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, s.hi);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    return value(rt, dest);
}

static Value iter_utf8_decode(Lower *l, Wire ptr, Wire pos, Binding next_out, bool want_next);

static Wire iter_splitws_bounds(Lower *l, Wire ptr, Wire len, Wire pos,
                                Wire *start, Wire *end) {
    Wire sslot = stack_bytes(l, 8, 8);
    Wire eslot = stack_bytes(l, 8, 8);
    Type ptypes[5] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE),
                       scalar(RS_TY_USIZE), scalar(RS_TY_PTR),
                       scalar(RS_TY_PTR) };
    Wire pargs[5] = { ptr, len, pos, sslot, eslot };
    Wire ok = call(l, true,
                   runtime_cfrt_fn(l, "cf_rust_str_next_word",
                                   scalar(RS_TY_I32), ptypes, 5),
                   scalar(RS_TY_I32), pargs, 5);
    if (start) *start = load(scalar(RS_TY_USIZE), sslot, 0);
    if (end) *end = load(scalar(RS_TY_USIZE), eslot, 0);
    return cmp(CC_NE, ok, num(0));
}
static Value iter_map_entry_value(Lower *l, const RsIterDef *def, Wire handle,
                                  Wire pos) {
    Wire kslot = stack_bytes(l, 8, 8);
    Type kp[3] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE), scalar(RS_TY_PTR) };
    Wire ka[3] = { handle, pos, kslot };
    int kid = runtime_cfrt_fn(l, "cf_map_key_at", scalar(RS_TY_PTR), kp, 3);
    Wire kptr = call(l, true, kid, scalar(RS_TY_PTR), ka, 3);
    Wire klen = load(scalar(RS_TY_USIZE), kslot, 0);
    Type vp[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
    Wire va[2] = { handle, pos };
    int vid = runtime_cfrt_fn(l, "cf_map_val_at", scalar(RS_TY_PTR), vp, 2);
    Wire vptr = call(l, true, vid, scalar(RS_TY_PTR), va, 2);
    Type kt = type(def->state_type, def->state_sid);
    Type vt = type(def->base_elem_type, def->base_elem_sid);
    Value kv;
    if (kt.kind == RS_TY_STRUCT && lower_type_is_string_like(l, kt)) {
        Wire kf = frame(l, kt);
        Layout kl = layout(l, kt);
        store(scalar(RS_TY_PTR), kf, (int)kl.offsets[0], kptr);
        if (kl.size >= 16)
            store(scalar(RS_TY_USIZE), kf, (int)kl.offsets[1], klen);
        kv = value(kt, kf);
    } else if (kt.kind == RS_TY_SLICE && kt.id >= 0 &&
               (size_t)kt.id < l->mod->slice_count &&
               l->mod->slices[kt.id].elem_type == RS_TY_U8) {
        kv = value(kt, kptr);
        kv.hi = klen;
    } else {
        kv = fetch(l, kt, kptr, 0);
    }
    Value vv = fetch(l, vt, vptr, 0);
    Type it = type(def->item_type, def->item_sid);
    if (def->map_mode == 1) return kv;
    if (def->map_mode == 2) return vv;
    Wire tf = frame(l, it);
    Layout tl = layout(l, it);
    put(l, tf, (int)tl.offsets[0], kv);
    put(l, tf, (int)tl.offsets[1], vv);
    return value(it, tf);
}

static Wire iter_clone_flatmap_state(Lower *l, const RsIterDef *idf, Wire src) {
    Type rt = type(RS_TY_STRUCT, idf->struct_id);
    uint32_t rsz = layout(l, rt).size;
    if (!rsz) rsz = 8;
    Wire tmp = stack_bytes(l, rsz, 8);
    copy_bytes(tmp, src, rsz);
    Type it = type(idf->state_type, idf->state_sid);
    uint32_t isz = (it.kind == RS_TY_STRUCT && it.id >= 0 &&
                    (size_t)it.id < l->mod->struct_count)
                       ? layout(l, it).size : 0;
    if (isz) {
        Wire cell = load(scalar(RS_TY_PTR), offset(src, ITER_OFF_SECOND), 0);
        unsigned have = label(), done = label();
        branch(OP_BRNZ, cell, have);
        store(scalar(RS_TY_PTR), offset(tmp, ITER_OFF_SECOND), 0, num(0));
        jump(done);
        mark(have);
        Wire sz = num(isz);
        Wire nc = call(l, true, runtime_alloc_fn("malloc", 1, true),
                       scalar(RS_TY_PTR), &sz, 1);
        copy_bytes(nc, cell, isz);
        store(scalar(RS_TY_PTR), offset(tmp, ITER_OFF_SECOND), 0, nc);
        mark(done);
    }
    return tmp;
}

static Value iter_fs_dir_result(Lower *l, const RsIterDef *idf, Wire ent) {
    Type rt = type(idf->item_type, idf->item_sid);
    Wire dest = frame(l, rt);
    copy_bytes(dest, WIRE_NONE, layout(l, rt).size);
    if (rt.kind != RS_TY_ENUM || rt.id < 0 ||
        (size_t)rt.id >= l->mod->enum_count)
        return value(rt, dest);
    const RsEnumDef *ed = &l->mod->enums[rt.id];
    int okv = rs_find_enum_variant(ed, "Ok", 2);
    int errv = rs_find_enum_variant(ed, "Err", 3);
    if (okv < 0) okv = 0;
    if (errv < 0) errv = 1;
    if (ent == WIRE_NONE) {
        tag_store(l, dest, rt, num(errv));
        return value(rt, dest);
    }
    tag_store(l, dest, rt, num(okv));
    if (ed->variants[okv].has_payload) {
        Type pt = variant_type(&ed->variants[okv]);
        Wire pf = frame(l, pt);
        copy_bytes(pf, WIRE_NONE, layout(l, pt).size);
        store(scalar(RS_TY_PTR), pf, 0, ent);
        put(l, dest, (int)layout(l, rt).offsets[0], value(pt, pf));
    }
    return value(rt, dest);
}

static Value iter_index_item(Lower *l, int def_id, Wire iter_addr, Wire idx) {
    if (def_id < 0 || (size_t)def_id >= l->mod->iter_count)
        return unit();
    const RsIterDef *idf = &l->mod->iters[def_id];
    if (idf->kind == RS_ITER_MAP) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Value item = iter_index_item(l, idf->base1, base, idx);
        return iter_call_stateful(l, idf, iter_addr, item, true);
    }
    if (idf->kind == RS_ITER_READ_DIR) {
        Wire handle = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Type ap[2] = { scalar(RS_TY_PTR), scalar(RS_TY_USIZE) };
        Wire aa[2] = { handle, idx };
        Wire ent = call(l, true,
                        runtime_cfrt_fn(l, "cf_rust_readdir_nth",
                                        scalar(RS_TY_PTR), ap, 2),
                        scalar(RS_TY_PTR), aa, 2);
        return iter_fs_dir_result(l, idf, ent);
    }
    if (idf->kind == RS_ITER_MAP_ENTRIES) {
        Wire handle = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire base = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_MBASE), 0);
        Wire mend = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_MEND), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_addr, ITER_OFF_FLAGS), 0);
        Binding ord = temporary(l, scalar(RS_TY_USIZE));
        unsigned revl = label(), fwdl = label(), dn = label();
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), revl);
        jump(fwdl);
        mark(revl);
        set(l, ord, value(scalar(RS_TY_USIZE),
                          op2(OP_ADD, base,
                              op2(OP_SUB, op2(OP_SUB, mend, num(1)), idx))));
        jump(dn);
        mark(fwdl);
        set(l, ord, value(scalar(RS_TY_USIZE), op2(OP_ADD, base, idx)));
        mark(dn);
        return iter_map_entry_value(l, idf, handle, get(l, ord).w);
    }
    if (idf->kind == RS_ITER_ENUMERATE) {
        /* Enumerate frames created by enumerate() adapters hold the inner
         * iterator frame at PTR (DESC == this def); frames passed through
         * from the base iterator carry the base def's DESC instead. */
        Wire desc6 = load(scalar(RS_TY_U32), offset(iter_addr, ITER_OFF_DESC), 0);
        Wire inner = mux(cmp(CC_EQ, desc6, num((uint64_t)def_id + 1)),
                         load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0),
                         iter_addr);
        Wire bp = load(scalar(RS_TY_PTR), offset(inner, ITER_OFF_PTR), 0);
        Wire n = load(scalar(RS_TY_USIZE), offset(inner, ITER_OFF_LEN), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_addr, ITER_OFF_FLAGS), 0);
        Binding ai = temporary(l, scalar(RS_TY_USIZE));
        unsigned rev_lbl = label(), fwd_lbl = label(), done = label();
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        set(l, ai, value(scalar(RS_TY_USIZE),
                         op2(OP_SUB, op2(OP_SUB, n, num(1)), idx)));
        jump(done);
        mark(fwd_lbl);
        set(l, ai, value(scalar(RS_TY_USIZE), idx));
        mark(done);
        Wire actual = get(l, ai).w;
        Type elem = type(idf->base_elem_type, idf->base_elem_sid);
        Type tt = type(idf->item_type, idf->item_sid);
        const RsIterDef *enb = (idf->base1 >= 0 &&
                                (size_t)idf->base1 < l->mod->iter_count)
                                   ? &l->mod->iters[idf->base1] : NULL;
        Type etup = type(RS_TY_TUPLE, idf->item_sid);
        Layout etl = layout(l, etup);
        Wire edst = frame(l, etup);
        if (enb && enb->kind != RS_ITER_SLICE) {
            Value ev2 = iter_index_item(l, idf->base1, inner, actual);
            put(l, edst, (int)etl.offsets[0],
                iter_index_id_value(l,
                    tuple_elem_type(&l->mod->tuples[idf->item_sid], 0),
                    actual));
            const RsTupleDef *etd = &l->mod->tuples[idf->item_sid];
            Type e1t = etd->count >= 2 ? tuple_elem_type(etd, 1)
                                       : scalar(RS_TY_INFER);
            put(l, edst, (int)etl.offsets[1], convert(l, e1t, ev2));
            return value(etup, edst);
        }
        Value ev;
        if (idf->item_sid >= 0 &&
            (size_t)idf->item_sid < l->mod->tuple_count &&
            tuple_elem_type(&l->mod->tuples[idf->item_sid], 1).kind ==
                RS_TY_PTR) {
            const RsTupleDef *td = &l->mod->tuples[idf->item_sid];
            Type pt = tuple_elem_type(td, 1);
            /* Fat-pointer items (&&str, &dyn) are pairs: load the pair
             * from the element slot instead of taking its address. */
            ev = is_fat_ptr(pt)
                     ? fetch(l, pt, indexed(l, bp, elem, actual), 0)
                     : value(pt, indexed(l, bp, elem, actual));
        } else {
            ev = fetch(l, elem, indexed(l, bp, elem, actual), 0);
        }
        Layout tl = layout(l, tt);
        Wire dest = frame(l, tt);
        put(l, dest, tl.offsets[0],
            iter_index_id_value(l,
                tuple_elem_type(&l->mod->tuples[idf->item_sid], 0),
                actual));
        put(l, dest, tl.offsets[1], ev);
        return value(tt, dest);
    }
    if (idf->kind == RS_ITER_RANGE) {
        Type it = type(idf->item_type, idf->item_sid);
        Value lo = iter_load_value(l, iter_addr, ITER_OFF_STATE, it);
        Value hi = iter_load_value(l, iter_addr, ITER_OFF_SECOND, it);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_addr, ITER_OFF_FLAGS), 0);
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        Wire is_incl = op2(OP_AND, flags, num(ITER_FLAG_INCL));
        Binding v = temporary(l, it);
        unsigned rev_lbl = label(), fwd_lbl = label(), done_lbl = label();
        branch(OP_BRNZ, is_rev, rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        {
            Binding top = temporary(l, it);
            unsigned dec = label(), top_done = label();
            branch(OP_BRNZ, is_incl, dec);
            set(l, top, hi);
            jump(top_done);
            mark(dec);
            set(l, top, binary(l, RS_BIN_SUB, hi, value(it, num(1))));
            mark(top_done);
            set(l, v, binary(l, RS_BIN_SUB, get(l, top),
                             convert(l, it, value(scalar(RS_TY_USIZE), idx))));
        }
        jump(done_lbl);
        mark(fwd_lbl);
        set(l, v, binary(l, RS_BIN_ADD, lo,
                         convert(l, it, value(scalar(RS_TY_USIZE), idx))));
        mark(done_lbl);
        return get(l, v);
    }
    if (idf->kind == RS_ITER_CHARS || idf->kind == RS_ITER_CHAR_INDICES) {
        bool with_idx = idf->kind == RS_ITER_CHAR_INDICES;
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire blen = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_LEN), 0);
        Binding i = temporary(l, scalar(RS_TY_USIZE));
        Binding ord = temporary(l, scalar(RS_TY_USIZE));
        Binding cp = temporary(l, scalar(RS_TY_U32));
        Binding bidx = temporary(l, scalar(RS_TY_USIZE));
        set(l, i, value(scalar(RS_TY_USIZE), num(0)));
        set(l, ord, value(scalar(RS_TY_USIZE), num(0)));
        set(l, cp, value(scalar(RS_TY_U32), num(0)));
        set(l, bidx, value(scalar(RS_TY_USIZE), num(0)));
        unsigned lp = label(), have = label(), done = label();
        mark(lp);
        branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, blen), done);
        {
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire old = get(l, i).w;
            Wire cv = iter_utf8_decode(l, ptr, old, next_out, true).w;
            unsigned not_target = label();
            branch(OP_BRZ, cmp(CC_EQ, get(l, ord).w, idx), not_target);
            set(l, cp, value(scalar(RS_TY_U32), cv));
            set(l, bidx, value(scalar(RS_TY_USIZE), old));
            jump(done);
            mark(not_target);
            set(l, i, value(scalar(RS_TY_USIZE), get(l, next_out).w));
            set(l, ord, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, ord).w, num(1))));
        }
        jump(lp);
        mark(done);
        Type it = type(idf->item_type, idf->item_sid);
        if (with_idx && it.kind == RS_TY_TUPLE && it.id >= 0 &&
            (size_t)it.id < l->mod->tuple_count) {
            Wire dest = frame(l, it);
            Layout tl = layout(l, it);
            const RsTupleDef *td = &l->mod->tuples[it.id];
            put(l, dest, (int)tl.offsets[0],
                convert(l, tuple_elem_type(td, 0), get(l, bidx)));
            put(l, dest, (int)tl.offsets[1],
                convert(l, tuple_elem_type(td, 1),
                       value(scalar(RS_TY_U32), get(l, cp).w)));
            return value(it, dest);
        }
        return convert(l, it, value(scalar(RS_TY_U32), get(l, cp).w));
    }
    if (idf->kind == RS_ITER_SLICE) {
        Type elem = type(idf->base_elem_type, idf->base_elem_sid);
        if (idf->base_elem_type == RS_TY_ARRAY) {
            elem.elem = idf->item_elem_type;
            elem.elem_id = idf->item_elem_sid;
            elem.len = idf->item_array_len;
        }
        Wire bp = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire n = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_LEN), 0);
        Wire flags = load(scalar(RS_TY_U32), offset(iter_addr, ITER_OFF_FLAGS), 0);
        Binding ai = temporary(l, scalar(RS_TY_USIZE));
        unsigned rev_lbl = label(), fwd_lbl = label(), done = label();
        branch(OP_BRNZ, op2(OP_AND, flags, num(ITER_FLAG_REV)), rev_lbl);
        jump(fwd_lbl);
        mark(rev_lbl);
        set(l, ai, value(scalar(RS_TY_USIZE),
                         op2(OP_SUB, op2(OP_SUB, n, num(1)), idx)));
        jump(done);
        mark(fwd_lbl);
        set(l, ai, value(scalar(RS_TY_USIZE), idx));
        mark(done);
        if (idf->item_type == RS_TY_PTR && idf->base_mut &&
            (elem.kind == RS_TY_STRUCT || elem.kind == RS_TY_ENUM))
            return value(type(idf->item_type, idf->item_sid),
                         indexed(l, bp, elem, get(l, ai).w));
        return fetch(l, elem, indexed(l, bp, elem, get(l, ai).w), 0);
    }
    if (idf->kind == RS_ITER_SPLIT_WS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire lenw = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_LEN), 0);
        Binding posb = temporary(l, scalar(RS_TY_USIZE));
        Binding ord = temporary(l, scalar(RS_TY_USIZE));
        Binding rp = temporary(l, scalar(RS_TY_PTR));
        Binding rl = temporary(l, scalar(RS_TY_USIZE));
        set(l, posb, value(scalar(RS_TY_USIZE), num(0)));
        set(l, ord, value(scalar(RS_TY_USIZE), num(0)));
        set(l, rp, value(scalar(RS_TY_PTR), num(0)));
        set(l, rl, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), found = label(), done = label();
        mark(loop);
        {
            Wire wstart = WIRE_NONE, wend = WIRE_NONE;
            Wire ok = iter_splitws_bounds(l, ptr, lenw, get(l, posb).w,
                                          &wstart, &wend);
            branch(OP_BRZ, ok, done);
            branch(OP_BRNZ, cmp(CC_EQ, get(l, ord).w, idx), found);
            set(l, posb, value(scalar(RS_TY_USIZE), wend));
            set(l, ord, value(scalar(RS_TY_USIZE),
                              op2(OP_ADD, get(l, ord).w, num(1))));
            jump(loop);
            mark(found);
            set(l, rp, value(scalar(RS_TY_PTR), op2(OP_ADD, ptr, wstart)));
            set(l, rl, value(scalar(RS_TY_USIZE), op2(OP_SUB, wend, wstart)));
            jump(done);
        }
        mark(done);
        Type slit = type(idf->item_type, idf->item_sid);
        return (Value){slit, get(l, rp).w, get(l, rl).w};
    }
    if (idf->kind == RS_ITER_ZIP) {
        Wire b1p = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire b2p = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_SECOND), 0);
        Value p1 = iter_index_item(l, idf->base1, b1p, idx);
        Value p2 = iter_index_item(l, idf->base2, b2p, idx);
        Type tt = type(idf->item_type, idf->item_sid);
        Layout tl = layout(l, tt);
        Wire tdest = frame(l, tt);
        put(l, tdest, (int)tl.offsets[0], p1);
        put(l, tdest, (int)tl.offsets[1], p2);
        return value(tt, tdest);
    }
    if (idf->kind == RS_ITER_TAKE) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        return iter_index_item(l, idf->base1, inner, idx);
    }
    if (idf->kind == RS_ITER_SKIP) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire skip = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_STATE), 0);
        Wire actual = op2(OP_ADD, idx, skip);
        return iter_index_item(l, idf->base1, inner, actual);
    }
    if (idf->kind == RS_ITER_STEP) {
        Wire inner = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire stepw = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_STATE), 0);
        Wire stepv = mux(cmp(CC_NE, stepw, num(0)), stepw, num(1));
        Wire actual = op2(OP_MUL, idx, stepv);
        return iter_index_item(l, idf->base1, inner, actual);
    }
    if (idf->kind == RS_ITER_SPLIT_PAT || idf->kind == RS_ITER_MATCH_INDICES ||
        idf->kind == RS_ITER_CHUNK || idf->kind == RS_ITER_FLAT_MAP ||
        idf->kind == RS_ITER_SUCCESSORS || idf->kind == RS_ITER_FROM_FN ||
        idf->kind == RS_ITER_ONCE || idf->kind == RS_ITER_EMPTY ||
        idf->kind == RS_ITER_USER || idf->kind == RS_ITER_ABSTRACT) {
        Type rt = type(RS_TY_STRUCT, idf->struct_id);
        uint32_t rsz = layout(l, rt).size;
        Wire tmp;
        if (idf->kind == RS_ITER_FLAT_MAP)
            tmp = iter_clone_flatmap_state(l, idf, iter_addr);
        else {
            tmp = stack_bytes(l, rsz ? rsz : 8, 8);
            copy_bytes(tmp, iter_addr, rsz);
        }
        Binding i = temporary(l, scalar(RS_TY_USIZE));
        set(l, i, value(scalar(RS_TY_USIZE), num(0)));
        unsigned lp = label(), done = label();
        mark(lp);
        branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, idx), done);
        {
            Value n = iter_next_option(l, def_id, tmp);
            const RsEnumDef *ed = &l->mod->enums[n.type.id];
            int some_v = rs_find_enum_variant(ed, "Some", 4);
            unsigned have = label();
            branch(OP_BRNZ, cmp(CC_EQ, tag(l, n), num(some_v)), have);
            jump(done);
            mark(have);
        }
        set(l, i, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, i).w, num(1))));
        jump(lp);
        mark(done);
        Value out = iter_next_option(l, def_id, tmp);
        const RsEnumDef *oed = &l->mod->enums[out.type.id];
        int some_v = rs_find_enum_variant(oed, "Some", 4);
        Binding result = temporary(l, type(idf->item_type, idf->item_sid));
        set(l, result, default_value(l, type(idf->item_type, idf->item_sid)));
        unsigned got = label(), finish = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, out), num(some_v)), got);
        jump(finish);
        mark(got);
        set(l, result, payload(l, out, some_v));
        mark(finish);
        return get(l, result);
    }
    Type it = type(idf->item_type, idf->item_sid);
    if (record(l, it) || (it.kind == RS_TY_ENUM && it.id >= 0)) {
        Wire dest = frame(l, it);
        copy_bytes(dest, WIRE_NONE, layout(l, it).size);
        return value(it, dest);
    }
    return value(it, num(0));
}

