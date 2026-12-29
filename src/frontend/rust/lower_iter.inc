/* Iterator state helpers extracted from lower_expr.inc (no-op split):
 * slice-iter construction, capture/value slot IO, and item indexing.
 * Included by lower.c between lower_calls.inc and lower_expr.inc in
 * the original relative order. */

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
    int fallback_id = -1;
    for (size_t i = 0; i < l->mod->iter_count; i++) {
        const RsIterDef *d = &l->mod->iters[i];
        if (d->kind == RS_ITER_SLICE &&
            d->base_elem_type == sl->elem_type &&
            d->base_elem_sid == sl->elem_struct_id &&
            d->base_mut == sl->is_mut) {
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

static Value iter_index_item(Lower *l, int def_id, Wire iter_addr, Wire idx) {
    if (def_id < 0 || (size_t)def_id >= l->mod->iter_count)
        return unit();
    const RsIterDef *idf = &l->mod->iters[def_id];
    if (idf->kind == RS_ITER_MAP_ENTRIES) {
        Wire handle = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        return iter_map_entry_value(l, idf, handle, idx);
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
        Value ev;
        if (idf->item_sid >= 0 &&
            (size_t)idf->item_sid < l->mod->tuple_count &&
            tuple_elem_type(&l->mod->tuples[idf->item_sid], 1).kind ==
                RS_TY_PTR) {
            const RsTupleDef *td = &l->mod->tuples[idf->item_sid];
            Type pt = tuple_elem_type(td, 1);
            ev = value(pt, indexed(l, bp, elem, actual));
        } else {
            ev = fetch(l, elem, indexed(l, bp, elem, actual), 0);
        }
        Layout tl = layout(l, tt);
        Wire dest = frame(l, tt);
        put(l, dest, tl.offsets[0], value(scalar(RS_TY_USIZE), actual));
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
    if (idf->kind == RS_ITER_CHARS) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_addr, ITER_OFF_PTR), 0);
        Wire blen = load(scalar(RS_TY_USIZE), offset(iter_addr, ITER_OFF_LEN), 0);
        Binding i = temporary(l, scalar(RS_TY_USIZE));
        Binding ord = temporary(l, scalar(RS_TY_USIZE));
        Binding cp = temporary(l, scalar(RS_TY_U32));
        set(l, i, value(scalar(RS_TY_USIZE), num(0)));
        set(l, ord, value(scalar(RS_TY_USIZE), num(0)));
        set(l, cp, value(scalar(RS_TY_U32), num(0)));
        unsigned lp = label(), have = label(), done = label();
        mark(lp);
        branch(OP_BRNZ, cmp(CC_GE, get(l, i).w, blen), done);
        {
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cv = iter_utf8_decode(l, ptr, get(l, i).w, next_out, true).w;
            unsigned not_target = label();
            branch(OP_BRZ, cmp(CC_EQ, get(l, ord).w, idx), not_target);
            set(l, cp, value(scalar(RS_TY_U32), cv));
            jump(done);
            mark(not_target);
            set(l, i, value(scalar(RS_TY_USIZE), get(l, next_out).w));
            set(l, ord, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, ord).w, num(1))));
        }
        jump(lp);
        mark(done);
        return convert(l, type(idf->item_type, idf->item_sid),
                       value(scalar(RS_TY_U32), get(l, cp).w));
    }
    if (idf->kind == RS_ITER_SLICE) {
        Type elem = type(idf->base_elem_type, idf->base_elem_sid);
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
        Binding startb = temporary(l, scalar(RS_TY_USIZE));
        Binding endb = temporary(l, scalar(RS_TY_USIZE));
        set(l, posb, value(scalar(RS_TY_USIZE), num(0)));
        set(l, ord, value(scalar(RS_TY_USIZE), num(0)));
        set(l, startb, value(scalar(RS_TY_USIZE), num(0)));
        set(l, endb, value(scalar(RS_TY_USIZE), num(0)));
        unsigned loop = label(), skipws = label(), skipws_adv = label(),
                 found_start = label(), scan = label(), scan_adv = label(),
                 word_done = label(), all_done = label();
        mark(loop);
        mark(skipws);
        branch(OP_BRNZ, cmp(CC_GE, get(l, posb).w, lenw), all_done);
        {
            Wire b = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, get(l, posb).w), 0);
            Wire ws = op2(OP_OR, cmp(CC_EQ, b, num(32)),
                          op2(OP_OR, cmp(CC_EQ, b, num(9)),
                              op2(OP_OR, cmp(CC_EQ, b, num(10)),
                                  op2(OP_OR, cmp(CC_EQ, b, num(13)),
                                      op2(OP_OR, cmp(CC_EQ, b, num(11)),
                                          cmp(CC_EQ, b, num(12)))))));
            branch(OP_BRZ, ws, found_start);
            set(l, posb, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, posb).w, num(1))));
            jump(skipws_adv);
        }
        mark(skipws_adv);
        jump(skipws);
        mark(found_start);
        set(l, startb, value(scalar(RS_TY_USIZE), get(l, posb).w));
        mark(scan);
        branch(OP_BRNZ, cmp(CC_GE, get(l, posb).w, lenw), word_done);
        {
            Wire b = load(scalar(RS_TY_U8), op2(OP_ADD, ptr, get(l, posb).w), 0);
            Wire ws = op2(OP_OR, cmp(CC_EQ, b, num(32)),
                          op2(OP_OR, cmp(CC_EQ, b, num(9)),
                              op2(OP_OR, cmp(CC_EQ, b, num(10)),
                                  op2(OP_OR, cmp(CC_EQ, b, num(13)),
                                      op2(OP_OR, cmp(CC_EQ, b, num(11)),
                                          cmp(CC_EQ, b, num(12)))))));
            branch(OP_BRNZ, ws, word_done);
        }
        set(l, posb, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, posb).w, num(1))));
        jump(scan_adv);
        mark(scan_adv);
        jump(scan);
        mark(word_done);
        set(l, endb, value(scalar(RS_TY_USIZE), get(l, posb).w));
        branch(OP_BRNZ, cmp(CC_EQ, get(l, ord).w, idx), all_done);
        set(l, ord, value(scalar(RS_TY_USIZE), op2(OP_ADD, get(l, ord).w, num(1))));
        jump(loop);
        mark(all_done);
        Type slit = type(idf->item_type, idf->item_sid);
        return (Value){slit, op2(OP_ADD, ptr, get(l, startb).w),
                       op2(OP_SUB, get(l, endb).w, get(l, startb).w)};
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
    Type it = type(idf->item_type, idf->item_sid);
    if (record(l, it) || (it.kind == RS_TY_ENUM && it.id >= 0)) {
        Wire dest = frame(l, it);
        copy_bytes(dest, WIRE_NONE, layout(l, it).size);
        return value(it, dest);
    }
    return value(it, num(0));
}

