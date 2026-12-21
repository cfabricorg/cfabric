static Value conditional(Lower *l, const RsExpr *e, Type t);
static Value match_expr(Lower *l, const RsExpr *e, Type t);

/* A fixed array made from consecutive reads of the same byte slice can
 * use one unaligned load on these targets. Only accept side-effect-free,
 * identical bindings and consecutive offsets. Evaluate at initialization
 * so later writes to the original slice cannot change the copied value. */
static Wire contiguous_bytes(Lower *l, Type t, const RsExpr *e) {
    if (t.kind != RS_TY_ARRAY || t.elem != RS_TY_U8 || (t.len != 4 && t.len != 8) ||
        e->kind != RS_EXPR_ARRAY_LIT || e->array_len != t.len ||
        (g_cf.cli_flags & CLI_VERILOG) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64)) return WIRE_NONE;
    unsigned base = 0, index = 0;
    uint64_t first = 0;
    for (size_t i = 0; i < t.len; i++) {
        const RsExpr *item = e->u.array_lit.elems.items[i];
        if (item->kind != RS_EXPR_INDEX || item->type != RS_TY_U8) return WIRE_NONE;
        const RsExpr *src = item->u.index.base, *idx = item->u.index.index;
        if (src->kind != RS_EXPR_VAR || src->constant || !idx) return WIRE_NONE;
        uint64_t off = 0;
        if (idx->kind == RS_EXPR_BINARY && idx->u.binary.op == RS_BIN_ADD &&
            idx->u.binary.rhs->kind == RS_EXPR_INT) {
            off = idx->u.binary.rhs->u.int_lit.val;
            idx = idx->u.binary.lhs;
        }
        if (idx->kind != RS_EXPR_VAR || idx->constant || (idx->type != RS_TY_USIZE && idx->type != RS_TY_U64 && idx->type != RS_TY_I64))
            return WIRE_NONE;
        if (!i) {
            base = src->binding;
            index = idx->binding;
            first = off;
        } else if (src->binding != base || idx->binding != index || off != first + i) return WIRE_NONE;
    }
    Wire ptr = get(l->locals[base]).w, pos = get(l->locals[index]).w;
    Wire addr = op2(OP_ADD, ptr, first ? op2(OP_ADD, pos, num(first)) : pos);
    return load(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), addr, 0);
}

static Value default_value(Lower *l, Type t) {
    if (t.kind == RS_TY_VOID) return unit();
    if (t.kind == RS_TY_STRUCT && t.id >= 0 &&
        (size_t)t.id < l->mod->struct_count) {
        const RsStructDef *sd = &l->mod->structs[t.id];
        char dname[192];
        int dn = snprintf(dname, sizeof(dname), "%.*s__default",
                          (int)sd->name_len, sd->name);
        if (dn > 0 && (size_t)dn < sizeof(dname)) {
            for (size_t fi = 0; fi < l->mod->fn_count; fi++) {
                const RsFn *fn = &l->mod->fns[fi];
                if (fn->name_len == (size_t)dn &&
                    memcmp(fn->name, dname, (size_t)dn) == 0) {
                    bool hidden = indirect_result(l, t);
                    Wire dest = hidden ? frame(l, t) : WIRE_NONE;
                    Wire argv[1];
                    unsigned n = 0;
                    if (hidden) argv[n++] = dest;
                    Wire w = call(l, false, (int)fi,
                                  hidden ? scalar(RS_TY_VOID) : t, argv, n);
                    if (hidden) return fetch(l, t, dest, 0);
                    return value(t, fp(t) ? w : narrow(t, w));
                }
            }
        }
        if (sd->derive_default) {
            Wire dest = frame(l, t);
            Layout r = layout(l, t);
            for (size_t i = 0; i < sd->field_count; i++) {
                Type ft = field_type(&sd->fields[i]);
                Value fv = default_value(l, ft);
                put(l, dest, (int)r.offsets[i], fv);
            }
            return value(t, dest);
        }
        if (sd->field_count == 1 && sd->fields[0].type == RS_TY_PTR &&
            (sd->name_len >= 3 &&
             (memcmp(sd->name, "Box", 3) == 0 ||
              memcmp(sd->name, "Vec", 3) == 0 ||
              memcmp(sd->name, "Rc", 2) == 0 ||
              memcmp(sd->name, "Arc", 3) == 0 ||
              memcmp(sd->name, "String", 6) == 0 ||
              memcmp(sd->name, "Mutex", 5) == 0 ||
              memcmp(sd->name, "RefCell", 7) == 0))) {
            Wire dest = frame(l, t);
            store(scalar(RS_TY_PTR), dest, 0, num(0));
            return value(t, dest);
        }
        cf_micro_diag_error_at(l->span.line, l->span.col,
                               "type '%.*s' does not implement Default",
                               (int)sd->name_len, sd->name);
        return unit();
    }
    if (t.kind == RS_TY_ENUM && t.id >= 0 &&
        (size_t)t.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int vid = -1;
        if (ed->derive_default && ed->default_variant >= 0 &&
            (size_t)ed->default_variant < ed->variant_count)
            vid = ed->default_variant;
        else
            vid = rs_find_enum_variant(ed, "None", 4);
        if (vid < 0) {
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "enum '%.*s' does not implement Default",
                                   (int)ed->name_len, ed->name);
            return unit();
        }
        if (record(l, t)) {
            Wire dest = frame(l, t);
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
            store(scalar(RS_TY_I32), dest, 0, num(vid));
            return value(t, dest);
        }
        return value(t, num(vid));
    }
    if (t.kind == RS_TY_TUPLE && t.id >= 0 &&
        (size_t)t.id < l->mod->tuple_count) {
        const RsTupleDef *td = &l->mod->tuples[t.id];
        Wire dest = frame(l, t);
        Layout r = layout(l, t);
        for (size_t i = 0; i < td->count; i++) {
            Type ft = type(td->types[i], td->struct_ids[i]);
            put(l, dest, (int)r.offsets[i], default_value(l, ft));
        }
        return value(t, dest);
    }
    if (t.kind == RS_TY_ARRAY) {
        Wire dest = frame(l, t);
        copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        return value(t, dest);
    }
    if (pair(t)) return (Value){t, num(0), num(0)};
    return value(t, num(0));
}

static Value typed_expr(Lower *l, const RsExpr *e, Type t) {
    if (e->kind == RS_EXPR_DEFAULT) return default_value(l, t);
    if (e->kind == RS_EXPR_IF) return conditional(l, e, t);
    if (e->kind == RS_EXPR_MATCH) return match_expr(l, e, t);
    if (e->kind == RS_EXPR_TUPLE_LIT && e->u.tuple_lit.elems.count == 0)
        return unit();
    if (e->kind == RS_EXPR_ARRAY_LIT || e->kind == RS_EXPR_ARRAY_REPEAT ||
        e->kind == RS_EXPR_TUPLE_LIT) {
        if (t.kind != e->type)
            cf_micro_diag_error_at(e->span.line, e->span.col, "incompatible literal type");
        Wire dest = frame(l, t);
        if (t.kind == RS_TY_TUPLE) {
            const RsTupleDef *td = &l->mod->tuples[t.id];
            if (td->count != e->u.tuple_lit.elems.count)
                cf_micro_diag_error_at(e->span.line, e->span.col, "tuple length mismatch");
            Layout r = layout(l, t);
            for (size_t i = 0; i < td->count; i++) {
                Type field = type(td->types[i], td->struct_ids[i]);
                put(l, dest, r.offsets[i], typed_expr(l, e->u.tuple_lit.elems.items[i], field));
            }
        } else {
            if (e->array_len != t.len)
                cf_micro_diag_error_at(e->span.line, e->span.col, "array length mismatch");
            if (t.len == 0) return value(t, dest);
            Type el = element(l, t);
            unsigned size = layout(l, el).size;
            if (e->kind == RS_EXPR_ARRAY_REPEAT) {
                const RsExpr *init = e->u.array_repeat.val;
                if (init->kind == RS_EXPR_INT && !init->u.int_lit.val && !record(l, el)) {
                    copy_bytes(dest, WIRE_NONE, size * t.len);
                } else {
                    Value item = typed_expr(l, init, el);
                    if (t.len > 16) {
                        Type idx = scalar(RS_TY_USIZE);
                        Wire slot = new_slot(l, idx);
                        write_slot(slot, num(0));
                        unsigned loop = label();
                        mark(loop);
                        Wire i = read_slot(idx, slot);
                        put(l, indexed(l, dest, el, i), 0, item);
                        Wire next = op2(OP_ADD, i, num(1));
                        write_slot(slot, next);
                        branch(OP_BRNZ, cmp(CC_LO, next, num(t.len)), loop);
                    } else {
                        for (size_t i = 0; i < t.len; i++) put(l, dest, i * size, item);
                    }
                }
            } else {
                const RsExprList *items = &e->u.array_lit.elems;
                for (size_t i = 0; i < t.len; i++) {
                    /* Pack runs of literal elements in large, mutable arrays
                     * into word stores, keeping register pressure bounded. */
                    if (t.len >= 16 && el.kind >= RS_TY_I8 && el.kind <= RS_TY_USIZE &&
                        size < 8 && i + 8 / size <= t.len && cf_ptr_size() == 8 &&
                        !(g_cf.cli_flags & CLI_VERILOG)) {
                        unsigned count = 8 / size, j = 0;
                        uint64_t bits = 0, mask = UINT64_MAX >> (64 - size * 8);
                        while (j < count && items->items[i + j]->kind == RS_EXPR_INT) {
                            unsigned k = cf_target_big_endian() ? count - j - 1 : j;
                            bits |= (items->items[i + j]->u.int_lit.val & mask) << (8 * k * size);
                            j++;
                        }
                        if (j == count) {
                            store(scalar(RS_TY_U64), dest, i * size, num(bits));
                            i += count - 1;
                            continue;
                        }
                    }
                    put(l, dest, i * size, typed_expr(l, items->items[i], el));
                }
            }
        }
        return value(t, dest);
    }
    return convert(l, t, expression(l, e));
}

static Wire tag(Lower *l, Value v) {
    return record(l, v.type) ? load(scalar(RS_TY_I32), v.w, 0) : v.w;
}
static Value payload(Lower *l, Value v, int variant) {
    const RsEnumVariant *ev = &l->mod->enums[v.type.id].variants[variant];
    if (!ev->has_payload)
        cf_micro_diag_error_at(l->span.line, l->span.col, "variant has no payload");
    Type t = variant_type(ev);
    return fetch(l, t, v.w, layout(l, v.type).offsets[0]);
}
static Value path_expr(Lower *l, const RsExpr *e) {
    if (e->callee) return invoke(l, e->callee, NULL, &e->u.path.args);
    Type t = expr_type(e);
    bool box_path = (e->u.path.type_len == 3 &&
                     memcmp(e->u.path.type_name, "Box", 3) == 0) ||
                    (e->u.path.type_len > 5 &&
                     memcmp(e->u.path.type_name, "Box__", 5) == 0);
    if (e->u.path.is_call && box_path &&
        e->u.path.args.count == 1 &&
        e->u.path.member_len == 3 && memcmp(e->u.path.member, "new", 3) == 0) {
        if (g_cf.cli_flags & CLI_VERILOG)
            cf_micro_diag_error_at(e->span.line, e->span.col,
                                   "Box::new is not supported with --verilog");
        Value val = expression(l, e->u.path.args.items[0]);
        const RsStructField *hf = &l->mod->structs[t.id].fields[0];
        if (hf->elem_type == RS_TY_DYN && hf->elem_struct_id >= 0) {
            uint32_t bytes = layout(l, val.type).size;
            if (!bytes) bytes = 1;
            Wire sz = num(bytes);
            Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true),
                            scalar(RS_TY_PTR), &sz, 1);
            put(l, mem, 0, val);
            Value dynv = convert(l, type(RS_TY_DYN, hf->elem_struct_id),
                                 value(val.type, mem));
            Wire dest = frame(l, t);
            put(l, dest, 0, dynv);
            return value(t, dest);
        }
        Type elem = type(hf->elem_type, hf->elem_struct_id);
        uint32_t bytes = layout(l, elem).size;
        if (!bytes) bytes = 1;
        Wire sz = num(bytes);
        Wire mem = call(l, true, runtime_alloc_fn("malloc", 1, true), scalar(RS_TY_PTR), &sz, 1);
        put(l, mem, 0, val);
        Wire dest = frame(l, t);
        store(scalar(RS_TY_PTR), dest, 0, mem);
        return value(t, dest);
    }
    if (e->u.path.is_call && box_path &&
        e->u.path.args.count == 1 &&
        e->u.path.member_len == 8 && memcmp(e->u.path.member, "into_raw", 8) == 0) {
        Value boxv = expression(l, e->u.path.args.items[0]);
        Wire ptr = load(scalar(RS_TY_PTR), boxv.w, 0);
        return value(t, ptr);
    }
    if (t.kind != RS_TY_ENUM) {
        if (!e->u.path.is_call || e->u.path.args.count != 1)
            return default_value(l, t);
        Value bytes = expression(l, e->u.path.args.items[0]);
        unsigned n = width(t) / 8;
        if (bytes.type.kind != RS_TY_ARRAY || bytes.type.len != n)
            cf_micro_diag_error_at(e->span.line, e->span.col, "expected %u bytes", n);
        if (bytes.hi != WIRE_NONE) {
            Wire w = e->u.path.member[5] == 'l' ? bytes.hi : swap_bytes(bytes.hi, n * 8);
            return value(t, w);
        }
        Wire result = WIRE_NONE;
        for (unsigned i = 0; i < n; i++) {
            Type el = element(l, bytes.type);
            Value byte = fetch(l, el, bytes.w, i * layout(l, el).size);
            unsigned k = e->u.path.member[5] == 'l' ? i : n - 1 - i;
            Wire w = shift(OP_SHL_IMM, convert(l, scalar(RS_TY_U8), byte).w, k * 8);
            result = i ? op2(OP_OR, result, w) : w;
        }
        return value(t, result);
    }
    const RsEnumDef *ed = &l->mod->enums[t.id];
    int vid = rs_find_enum_variant(ed, e->u.path.member, e->u.path.member_len);
    if (!ed->has_any_payload) return value(t, num(vid));
    Wire dest = frame(l, t);
    store(scalar(RS_TY_I32), dest, 0, num(vid));
    const RsEnumVariant *v = &ed->variants[vid];
    bool payload_struct = v->has_payload && v->payload_type == RS_TY_STRUCT &&
                          v->payload_struct_id >= 0 &&
                          (size_t)v->payload_struct_id < l->mod->struct_count &&
                          (v->is_struct_variant || v->field_count > 1);
    if (payload_struct) {
        Type pt = variant_type(v);
        const RsStructDef *psd = &l->mod->structs[pt.id];
        Wire pframe = frame(l, pt);
        Layout pr = layout(l, pt);
        if (e->u.path.is_struct_lit) {
            if (e->u.path.field_count < psd->field_count)
                copy_bytes(pframe, WIRE_NONE, pr.size);
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                const RsFieldInit *f = &e->u.path.fields[i];
                unsigned fid = f->index;
                if (fid >= psd->field_count)
                    cf_micro_diag_error_at(f->span.line, f->span.col, "invalid variant field");
                Type ft = field_type(&psd->fields[fid]);
                put(l, pframe, (int)pr.offsets[fid], typed_expr(l, f->value, ft));
            }
        } else if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count && i < psd->field_count; i++) {
                Type ft = field_type(&psd->fields[i]);
                put(l, pframe, (int)pr.offsets[i], typed_expr(l, e->u.path.args.items[i], ft));
            }
        }
        put(l, dest, (int)layout(l, t).offsets[0], value(pt, pframe));
    } else if (e->u.path.is_call) {
        Type pt = variant_type(v);
        put(l, dest, layout(l, t).offsets[0], typed_expr(l, e->u.path.args.items[0], pt));
    } else if (layout(l, t).size == 8) {
        store(scalar(RS_TY_U32), dest, 4, num(0));
    }
    return value(t, dest);
}

static Value slice_method(Lower *l, const RsExpr *e, Value s, Value *args) {
    const char *name = e->u.method_call.name;
    size_t n = e->u.method_call.name_len;
    Type t = expr_type(e), el = element(l, s.type);
    if (named(name, n, "len")) return value(t, s.hi);
    if (named(name, n, "is_empty")) return value(t, cmp(CC_EQ, s.hi, num(0)));
    if (named(name, n, "iter") || named(name, n, "iter_mut") ||
        named(name, n, "map") || named(name, n, "drain"))
        return s;
    if ((named(name, n, "get") || named(name, n, "get_mut")) &&
        e->u.method_call.args.count == 1 && t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[t.id];
        int none_v = rs_find_enum_variant(ed, "None", 4);
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        Wire dest = frame(l, t);
        unsigned done = label();
        store(scalar(RS_TY_I32), dest, 0, num(none_v));
        branch(OP_BRNZ, cmp(CC_HS, args[0].w, s.hi), done);
        store(scalar(RS_TY_I32), dest, 0, num(some_v));
        Wire ptr = indexed(l, s.w, el, args[0].w);
        put(l, dest, layout(l, t).offsets[0], value(variant_type(&ed->variants[some_v]), ptr));
        mark(done);
        return value(t, dest);
    }
    if ((named(name, n, "split_at") || named(name, n, "split_at_mut")) &&
        e->u.method_call.args.count == 1 && t.kind == RS_TY_TUPLE) {
        Wire at = args[0].w;
        Wire dest = frame(l, t);
        Layout r = layout(l, t);
        put(l, dest, r.offsets[0], (Value){s.type, s.w, at});
        put(l, dest, r.offsets[1], (Value){s.type, indexed(l, s.w, el, at), op2(OP_SUB, s.hi, at)});
        return value(t, dest);
    }
    if (t.kind == RS_TY_PTR) return value(t, s.w);
    if (named(name, n, "swap")) {
        Wire a = indexed(l, s.w, el, args[0].w);
        Wire b = indexed(l, s.w, el, args[1].w);
        Value x = fetch(l, el, a, 0);
        if (record(l, el)) {
            Wire tmp = frame(l, el);
            put(l, tmp, 0, x);
            x.w = tmp;
        }
        put(l, a, 0, fetch(l, el, b, 0));
        put(l, b, 0, x);
        return unit();
    }
    bool last = named(name, n, "last");
    if (t.kind != RS_TY_ENUM) {
        Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
        return fetch(l, el, ptr, 0);
    }
    const RsEnumDef *ed = &l->mod->enums[t.id];
    Wire dest = frame(l, t);
    unsigned done = label();
    store(scalar(RS_TY_I32), dest, 0, num(rs_find_enum_variant(ed, "None", 4)));
    branch(OP_BRZ, s.hi, done);
    store(scalar(RS_TY_I32), dest, 0, num(rs_find_enum_variant(ed, "Some", 4)));
    Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
    put(l, dest, layout(l, t).offsets[0], fetch(l, el, ptr, 0));
    mark(done);
    return value(t, dest);
}

static Value dyn_method(Lower *l, const RsExpr *e, Value recv, Value *args, size_t argc) {
    const RsDynDef *dd = &l->mod->dyns[recv.type.id];
    const char *mname = e->u.method_call.name;
    size_t mlen = e->u.method_call.name_len;
    Type ret = expr_type(e);
    bool hidden = indirect_result(l, ret);
    Wire dest = hidden ? frame(l, ret) : WIRE_NONE;
    Binding result = (ret.kind == RS_TY_VOID || hidden) ? (Binding){0} : temporary(l, ret);
    unsigned end = label();
    size_t matched = 0;

    for (size_t i = 0; i < l->mod->trait_impl_count; i++) {
        const RsTraitImpl *ti = &l->mod->trait_impls[i];
        if (ti->trait_len != dd->trait_len ||
            memcmp(ti->trait_name, dd->trait_name, dd->trait_len) != 0)
            continue;
        char mangled[192];
        size_t tlen = ti->type_len < 80 ? ti->type_len : 80;
        size_t nlen = mlen < 80 ? mlen : 80;
        memcpy(mangled, ti->type_name, tlen);
        mangled[tlen] = '_';
        mangled[tlen + 1] = '_';
        memcpy(mangled + tlen + 2, mname, nlen);
        const RsFn *fn = NULL;
        for (size_t k = 0; k < l->mod->fn_count; k++) {
            if (l->mod->fns[k].name_len == tlen + 2 + nlen &&
                memcmp(l->mod->fns[k].name, mangled, tlen + 2 + nlen) == 0) {
                fn = &l->mod->fns[k];
                break;
            }
        }
        if (!fn) continue;
        matched++;
        unsigned next = label();
        branch(OP_BRNZ, cmp(CC_NE, recv.hi, num((uint64_t)i)), next);

        Wire argv[MAX_CALL_ARGS];
        unsigned n = 0;
        if (hidden) argv[n++] = dest;
        argv[n++] = recv.w;
        for (size_t j = 0; j < argc; j++) {
            Type pt = param_type(&fn->params[j + 1]);
            Value v = convert(l, pt, args[j]);
            argv[n++] = v.w;
            if (pair(pt)) argv[n++] = v.hi;
        }
        Wire w = call(l, false, (int)(fn - l->mod->fns),
                      hidden ? scalar(RS_TY_VOID) : ret, argv, n);
        if (ret.kind != RS_TY_VOID && !hidden) {
            set(l, result, value(ret, fp(ret) ? w : narrow(ret, w)));
        }
        branch(OP_JMP, WIRE_NONE, end);
        mark(next);
    }
    if (matched == 0)
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "no impls found for dyn trait '%.*s'",
                               (int)dd->trait_len, dd->trait_name);
    fail(l, e->span.line);
    mark(end);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return get(result);
}

static int find_fn_idx(const RsModule *mod, const RsExpr *fn_e) {
    if (!fn_e || fn_e->kind != RS_EXPR_VAR) return -1;
    for (size_t k = 0; k < mod->fn_count; k++) {
        if (mod->fns[k].name_len == fn_e->u.var.len &&
            memcmp(mod->fns[k].name, fn_e->u.var.name, fn_e->u.var.len) == 0) {
            return (int)k;
        }
    }
    return -1;
}

static int find_local_binding(Lower *l, const char *name, size_t len) {
    for (unsigned i = l->count; i > 0; i--) {
        if (l->local_name_lens[i - 1] == len &&
            memcmp(l->local_names[i - 1], name, len) == 0)
            return (int)(i - 1);
    }
    return -1;
}

/* Call a normal function or an inline closure. Parse-time closures append
 * their captured variables as trailing parameters, so forward the current
 * lexical bindings for those parameters at the call site. */
static Value call_fn_value(Lower *l, int fid, Type ret, Wire *argv, unsigned n) {
    const RsFn *fn = &l->mod->fns[fid];
    Wire full[MAX_CALL_ARGS];
    unsigned fnargs = 0;
    bool hidden = indirect_result(l, ret);
    Wire dest = WIRE_NONE;
    if (hidden) full[fnargs++] = dest = frame(l, ret);
    if (n > MAX_CALL_ARGS) cf_micro_diag_error_at(l->span.line, l->span.col, "too many arguments");
    for (unsigned i = 0; i < n; i++) full[fnargs++] = argv[i];
    size_t call_arity = (fn->param_count >= fn->closure_cap_count)
                            ? (fn->param_count - fn->closure_cap_count)
                            : 0;
    for (size_t i = call_arity; i < fn->param_count; i++) {
        const RsParam *p = &fn->params[i];
        int li = find_local_binding(l, p->name, p->name_len);
        if (li < 0) {
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "unresolved closure capture '%.*s'",
                                   (int)p->name_len, p->name);
            return unit();
        }
        Type t = param_type(p);
        Value v = convert(l, t, get(l->locals[li]));
        if (p->is_ref && !record(l, t)) {
            Wire tmp = frame(l, t);
            put(l, tmp, 0, v);
            v.w = tmp;
        }
        if (fnargs + 1 + pair(t) > MAX_CALL_ARGS)
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "too many closure arguments");
        full[fnargs++] = v.w;
        if (pair(t)) full[fnargs++] = v.hi;
    }
    Wire w = call(l, false, fid, hidden ? scalar(RS_TY_VOID) : ret, full, fnargs);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return value(ret, fp(ret) ? w : narrow(ret, w));
}

static Value poll_fn_eager(Lower *l, const RsExpr *e, Type out) {
    if (e->u.call.args.count != 1)
        cf_micro_diag_error_at(e->span.line, e->span.col,
                               "poll_fn expects 1 argument");
    const RsExpr *arg = e->u.call.args.items[0];
    int fid = -1;
    if (arg && arg->kind == RS_EXPR_VAR) {
        for (size_t k = 0; k < l->mod->fn_count; k++) {
            const RsFn *fn = &l->mod->fns[k];
            if (fn->name_len == arg->u.var.len &&
                memcmp(fn->name, arg->u.var.name, arg->u.var.len) == 0) {
                fid = (int)k;
                break;
            }
        }
    }
    if (fid < 0) return default_value(l, out);
    const RsFn *fn = &l->mod->fns[fid];
    size_t call_arity = fn->param_count >= fn->closure_cap_count
                            ? fn->param_count - fn->closure_cap_count : 0;
    Wire argv[MAX_CALL_ARGS];
    unsigned n = 0;
    for (size_t i = 0; i < call_arity; i++) {
        Type at = param_type(&fn->params[i]);
        Value av = default_value(l, at);
        if (fn->params[i].is_ref && !record(l, at)) {
            Wire tmp = frame(l, at);
            put(l, tmp, 0, av);
            argv[n++] = tmp;
        } else {
            argv[n++] = av.w;
            if (pair(at)) argv[n++] = av.hi;
        }
    }
    Type pret = type(fn->ret_type, fn->ret_struct_id);
    Value pv = call_fn_value(l, fid, pret, argv, n);
    if (out.kind == RS_TY_VOID) return unit();
    if (pret.kind == RS_TY_ENUM && pret.id >= 0 &&
        (size_t)pret.id < l->mod->enum_count) {
        const RsEnumDef *ed = &l->mod->enums[pret.id];
        int ready = rs_find_enum_variant(ed, "Ready", 5);
        if (ready >= 0 && ed->variants[ready].has_payload)
            return convert(l, out, payload(l, pv, ready));
    }
    return default_value(l, out);
}

/* Compiler-internal iterator chains are stack-resident state frames. */
#define ITER_OFF_PTR 0
#define ITER_OFF_LEN 8
#define ITER_OFF_POS 16
#define ITER_OFF_FLAGS 24
#define ITER_OFF_SECOND 32
#define ITER_OFF_DESC 40
#define ITER_OFF_STATE 64
#define ITER_OFF_CAPS 128
#define ITER_CAP_STRIDE 16
#define ITER_FLAG_REV 1
#define ITER_FLAG_DONE 2
#define ITER_FLAG_INCL 4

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

static Value iter_option(Lower *l, int oeid, bool some, Value payload_v) {
    Type ot = type(RS_TY_ENUM, oeid);
    const RsEnumDef *ed = &l->mod->enums[oeid];
    int vid = rs_find_enum_variant(ed, some ? "Some" : "None", 4);
    Wire dest = frame(l, ot);
    store(scalar(RS_TY_I32), dest, 0, num(vid));
    if (some)
        put(l, dest, layout(l, ot).offsets[0], payload_v);
    return value(ot, dest);
}

static Value iter_utf8_decode(Lower *l, Wire ptr, Wire pos, Binding next_out, bool want_next) {
    (void)want_next;
    Wire addr0 = op2(OP_ADD, ptr, pos);
    Wire b = load(scalar(RS_TY_U8), addr0, 0);
    Wire u = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), b)).w;
    Binding cp = temporary(l, scalar(RS_TY_U32));
    Binding next = temporary(l, scalar(RS_TY_USIZE));
    unsigned not_ascii = label(), two = label(), three = label(), four = label(), done = label();
    branch(OP_BRZ, cmp(CC_LT, u, num(0x80)), not_ascii);
    set(l, cp, value(scalar(RS_TY_U32), u));
    set(l, next, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(1))));
    jump(done);
    mark(not_ascii);
    branch(OP_BRNZ, cmp(CC_LT, u, num(0xE0)), two);
    branch(OP_BRNZ, cmp(CC_LT, u, num(0xF0)), three);
    branch(OP_BRNZ, cmp(CC_LT, u, num(0xF8)), four);
    /* Invalid lead byte: consume one byte conservatively. */
    set(l, cp, value(scalar(RS_TY_U32), u));
    set(l, next, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(1))));
    jump(done);
    mark(two);
    {
        Wire b1 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(1))), 0))).w;
        Wire v = op2(OP_OR, op2(OP_SHL, op2(OP_AND, u, num(0x1F)), num(6)),
                     op2(OP_AND, b1, num(0x3F)));
        set(l, cp, value(scalar(RS_TY_U32), v));
        set(l, next, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(2))));
    }
    jump(done);
    mark(three);
    {
        Wire b1 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(1))), 0))).w;
        Wire b2 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(2))), 0))).w;
        Wire v = op2(OP_OR, op2(OP_SHL, op2(OP_AND, u, num(0x0F)), num(12)),
                     op2(OP_OR, op2(OP_SHL, op2(OP_AND, b1, num(0x3F)), num(6)),
                         op2(OP_AND, b2, num(0x3F))));
        set(l, cp, value(scalar(RS_TY_U32), v));
        set(l, next, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(3))));
    }
    jump(done);
    mark(four);
    {
        Wire b1 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(1))), 0))).w;
        Wire b2 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(2))), 0))).w;
        Wire b3 = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8), load(scalar(RS_TY_U8), op2(OP_ADD, ptr, op2(OP_ADD, pos, num(3))), 0))).w;
        Wire v = op2(OP_OR, op2(OP_SHL, op2(OP_AND, u, num(0x07)), num(18)),
                     op2(OP_OR, op2(OP_SHL, op2(OP_AND, b1, num(0x3F)), num(12)),
                         op2(OP_OR, op2(OP_SHL, op2(OP_AND, b2, num(0x3F)), num(6)),
                             op2(OP_AND, b3, num(0x3F)))));
        set(l, cp, value(scalar(RS_TY_U32), v));
        set(l, next, value(scalar(RS_TY_USIZE), op2(OP_ADD, pos, num(4))));
    }
    mark(done);
    set(l, next_out, get(next));
    return get(cp);
}

static void iter_append_item_args(Lower *l, Value item, const RsFn *fn,
                                  size_t pstart, size_t pcount,
                                  Wire *argv, unsigned *n) {
    if (item.type.kind == RS_TY_TUPLE && item.type.id >= 0 &&
        (size_t)item.type.id < l->mod->tuple_count &&
        l->mod->tuples[item.type.id].count == pcount) {
        const RsTupleDef *td = &l->mod->tuples[item.type.id];
        Layout r = layout(l, item.type);
        for (size_t i = 0; i < pcount; i++) {
            Type ct = type(td->types[i], td->struct_ids[i]);
            Value cv = fetch(l, ct, item.w, (int)r.offsets[i]);
            Type pt = param_type(&fn->params[pstart + i]);
            cv = convert(l, pt, cv);
            if (*n + 1 + pair(pt) > MAX_CALL_ARGS)
                cf_micro_diag_error_at(l->span.line, l->span.col, "too many iterator callback arguments");
            argv[(*n)++] = cv.w;
            if (pair(pt)) argv[(*n)++] = cv.hi;
        }
        return;
    }
    Type pt = param_type(&fn->params[pstart]);
    Value cv = convert(l, pt, item);
    if (*n + 1 + pair(pt) > MAX_CALL_ARGS)
        cf_micro_diag_error_at(l->span.line, l->span.col, "too many iterator callback arguments");
    argv[(*n)++] = cv.w;
    if (pair(pt)) argv[(*n)++] = cv.hi;
}

static Value iter_invoke(Lower *l, int fid, Type ret, Wire *argv, unsigned n) {
    Wire full[MAX_CALL_ARGS];
    unsigned fnargs = 0;
    bool hidden = indirect_result(l, ret);
    Wire dest = WIRE_NONE;
    if (hidden) full[fnargs++] = dest = frame(l, ret);
    for (unsigned i = 0; i < n && fnargs < MAX_CALL_ARGS; i++) full[fnargs++] = argv[i];
    Wire w = call(l, false, fid, hidden ? scalar(RS_TY_VOID) : ret, full, fnargs);
    if (hidden) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return value(ret, fp(ret) ? w : narrow(ret, w));
}

static Value iter_next_option(Lower *l, int iter_def_id, Wire iter_base);

static Value iter_convert_option(Lower *l, Value src, int dst_eid) {
    if (src.type.id == dst_eid) return src;
    const RsEnumDef *sed = &l->mod->enums[src.type.id];
    const RsEnumDef *ded = &l->mod->enums[dst_eid];
    int ssome = rs_find_enum_variant(sed, "Some", 4);
    int dsome = rs_find_enum_variant(ded, "Some", 4);
    int snone = rs_find_enum_variant(sed, "None", 4);
    int dnone = rs_find_enum_variant(ded, "None", 4);
    Type dt = type(RS_TY_ENUM, dst_eid);
    Wire dest = frame(l, dt);
    unsigned empty = label(), have = label(), done = label();
    branch(OP_BRNZ, cmp(CC_EQ, tag(l, src), num(ssome)), have);
    store(scalar(RS_TY_I32), dest, 0, num(dnone));
    (void)snone;
    jump(done);
    mark(have);
    store(scalar(RS_TY_I32), dest, 0, num(dsome));
    Value sp = payload(l, src, ssome);
    Type dpt = variant_type(&ded->variants[dsome]);
    Value dp;
    if (record(l, dpt) && record(l, sp.type)) {
        Layout dl = layout(l, dpt);
        Layout sl = layout(l, sp.type);
        Wire dst_addr = frame(l, dpt);
        if (dl.size == sl.size) copy_bytes(dst_addr, sp.w, dl.size);
        else put(l, dst_addr, 0, convert(l, dpt, sp));
        dp = value(dpt, dst_addr);
    } else {
        dp = convert(l, dpt, sp);
    }
    put(l, dest, layout(l, dt).offsets[0], dp);
    jump(done);
    mark(done);
    return value(dt, dest);
}

static bool iter_def_is_concrete(const RsModule *mod, int id) {
    if (id < 0 || (size_t)id >= mod->iter_count) return false;
    const RsIterDef *d = &mod->iters[id];
    switch (d->kind) {
    case RS_ITER_CHAR_INDICES:
    case RS_ITER_ONCE:
    case RS_ITER_RANGE:
        return true;
    case RS_ITER_MAP:
    case RS_ITER_FILTER_MAP:
    case RS_ITER_SCAN:
        return iter_def_is_concrete(mod, d->base1);
    case RS_ITER_CHAIN:
        return iter_def_is_concrete(mod, d->base1) &&
               iter_def_is_concrete(mod, d->base2);
    default:
        return false;
    }
}

static bool iter_item_compatible(Lower *l, const RsIterDef *a, const RsIterDef *b) {
    if (a->item_type == b->item_type && a->item_sid == b->item_sid) return true;
    Type ta = type(a->item_type, a->item_sid);
    Type tb = type(b->item_type, b->item_sid);
    if (record(l, ta) != record(l, tb) || pair(ta) != pair(tb)) return false;
    Layout la = layout(l, ta), lb = layout(l, tb);
    if (la.size != lb.size) return false;
    if (a->item_type == RS_TY_TUPLE && b->item_type == RS_TY_TUPLE &&
        a->item_sid >= 0 && b->item_sid >= 0 &&
        (size_t)a->item_sid < l->mod->tuple_count &&
        (size_t)b->item_sid < l->mod->tuple_count) {
        const RsTupleDef *ta_d = &l->mod->tuples[a->item_sid];
        const RsTupleDef *tb_d = &l->mod->tuples[b->item_sid];
        if (ta_d->count != tb_d->count) return false;
        for (size_t i = 0; i < ta_d->count; i++) {
            Type fa = type(ta_d->types[i], ta_d->struct_ids[i]);
            Type fb = type(tb_d->types[i], tb_d->struct_ids[i]);
            if (record(l, fa) != record(l, fb) || pair(fa) != pair(fb) ||
                layout(l, fa).size != layout(l, fb).size)
                return false;
        }
    }
    return true;
}

static Value iter_call_stateful(Lower *l, const RsIterDef *def, Wire iter_base,
                                Value item, bool has_item) {
    const RsFn *fn = &l->mod->fns[def->fn_idx];
    size_t call_arity = (fn->param_count >= fn->closure_cap_count)
                            ? (fn->param_count - fn->closure_cap_count)
                            : 0;
    Wire argv[MAX_CALL_ARGS];
    unsigned n = 0;
    size_t pstart = 0;
    if (def->kind == RS_ITER_SCAN) {
        Type st = type(def->state_type, def->state_sid);
        Wire state_ptr = record(l, st) ? load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_STATE), 0)
                                      : offset(iter_base, ITER_OFF_STATE);
        argv[n++] = state_ptr;
        pstart = 1;
    }
    if (has_item && pstart < call_arity)
        iter_append_item_args(l, item, fn, pstart, call_arity - pstart, argv, &n);
    for (size_t j = 0; j < fn->closure_cap_count; j++) {
        const RsParam *p = &fn->params[call_arity + j];
        Type ct = param_type(p);
        Value cv = iter_load_value(l, iter_base, ITER_OFF_CAPS + (unsigned)j * ITER_CAP_STRIDE, ct);
        if (n + 1 + pair(ct) > MAX_CALL_ARGS)
            cf_micro_diag_error_at(l->span.line, l->span.col, "too many closure capture arguments");
        argv[n++] = cv.w;
        if (pair(ct)) argv[n++] = cv.hi;
    }
    return iter_invoke(l, def->fn_idx, type(fn->ret_type, fn->ret_struct_id), argv, n);
}

static Value iter_next_option(Lower *l, int iter_def_id, Wire iter_base) {
    const RsIterDef *def = &l->mod->iters[iter_def_id];
    Binding result = temporary(l, type(RS_TY_ENUM, def->option_enum));
    unsigned end = label();
#define ITER_SET(v) do { set(l, result, (v)); jump(end); } while (0)
    if (def->kind == RS_ITER_CHAR_INDICES) {
        Wire ptr = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Wire len = load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_LEN), 0);
        Binding pos = temporary(l, scalar(RS_TY_USIZE));
        set(l, pos, value(scalar(RS_TY_USIZE), load(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0)));
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        Wire is_done = op2(OP_AND, flags, num(ITER_FLAG_DONE));
        unsigned empty = label(), rev_lbl = label(), fwd_lbl = label();
        branch(OP_BRNZ, is_done, empty);
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        branch(OP_BRNZ, is_rev, rev_lbl);
        jump(fwd_lbl);
        mark(empty);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(rev_lbl);
        {
            unsigned have = label(), prev_done = label(), scan = label();
            branch(OP_BRZ, cmp(CC_EQ, get(pos).w, num(0)), have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Binding start = temporary(l, scalar(RS_TY_USIZE));
            set(l, start, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(pos).w, num(1))));
            mark(scan);
            branch(OP_BRNZ, cmp(CC_LE, get(start).w, num(0)), prev_done);
            Wire b = convert(l, scalar(RS_TY_U32), value(scalar(RS_TY_U8),
                load(scalar(RS_TY_U8), op2(OP_ADD, ptr, get(start).w), 0))).w;
            Wire cont = cmp(CC_EQ, op2(OP_AND, b, num(0xC0)), num(0x80));
            unsigned not_cont = label();
            branch(OP_BRZ, cont, not_cont);
            set(l, start, value(scalar(RS_TY_USIZE), op2(OP_SUB, get(start).w, num(1))));
            jump(scan);
            mark(not_cont);
            mark(prev_done);
            Wire old = get(start).w;
            set(l, pos, value(scalar(RS_TY_USIZE), old));
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, old);
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, old, next_out, false).w;
            Type tt = type(def->item_type, def->item_sid);
            const RsTupleDef *td = &l->mod->tuples[def->item_sid];
            Wire item = frame(l, tt);
            Layout r = layout(l, tt);
            put(l, item, (int)r.offsets[0], value(type(td->types[0], td->struct_ids[0]), old));
            put(l, item, (int)r.offsets[1], convert(l, type(td->types[1], td->struct_ids[1]),
                                                      value(scalar(RS_TY_U32), cp)));
            ITER_SET(iter_option(l, def->option_enum, true, value(tt, item)));
        }
        mark(fwd_lbl);
        {
            unsigned have = label();
            branch(OP_BRZ, cmp(CC_GE, get(pos).w, len), have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Wire old = get(pos).w;
            Binding next_out = temporary(l, scalar(RS_TY_USIZE));
            Wire cp = iter_utf8_decode(l, ptr, old, next_out, true).w;
            Wire next_pos = get(next_out).w;
            store(scalar(RS_TY_USIZE), offset(iter_base, ITER_OFF_POS), 0, next_pos);
            Type tt = type(def->item_type, def->item_sid);
            const RsTupleDef *td = &l->mod->tuples[def->item_sid];
            Wire item = frame(l, tt);
            Layout r = layout(l, tt);
            put(l, item, (int)r.offsets[0], value(type(td->types[0], td->struct_ids[0]), old));
            put(l, item, (int)r.offsets[1], convert(l, type(td->types[1], td->struct_ids[1]),
                                                      value(scalar(RS_TY_U32), cp)));
            ITER_SET(iter_option(l, def->option_enum, true, value(tt, item)));
        }
    } else if (def->kind == RS_ITER_MAP) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(bed, "Some", 4);
        unsigned good = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), good);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(good);
        Value item = payload(l, next, some_v);
        Value mapped = iter_call_stateful(l, def, iter_base, item, true);
        ITER_SET(iter_option(l, def->option_enum, true, mapped));
    } else if (def->kind == RS_ITER_FILTER_MAP) {
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        unsigned loop = label(), got = label(), finish = label();
        mark(loop);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), got);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value item = payload(l, next, bsome);
        Value mapped = iter_call_stateful(l, def, iter_base, item, true);
        const RsEnumDef *med = &l->mod->enums[mapped.type.id];
        int msome = rs_find_enum_variant(med, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, mapped), num(msome)), finish);
        jump(loop);
        mark(finish);
        Value out = payload(l, mapped, msome);
        ITER_SET(iter_option(l, def->option_enum, true, out));
    } else if (def->kind == RS_ITER_SCAN) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned not_done = label();
        branch(OP_BRZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), not_done);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(not_done);
        Wire base = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Value next = iter_next_option(l, def->base1, base);
        const RsEnumDef *bed = &l->mod->enums[next.type.id];
        int bsome = rs_find_enum_variant(bed, "Some", 4);
        unsigned have = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(bsome)), have);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(have);
        Value item = payload(l, next, bsome);
        Value mapped = iter_call_stateful(l, def, iter_base, item, true);
        const RsEnumDef *med = &l->mod->enums[mapped.type.id];
        int msome = rs_find_enum_variant(med, "Some", 4);
        unsigned got = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, mapped), num(msome)), got);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(got);
        Value out = payload(l, mapped, msome);
        ITER_SET(iter_option(l, def->option_enum, true, out));
    } else if (def->kind == RS_ITER_CHAIN) {
        Wire base1 = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_PTR), 0);
        Value n1 = iter_next_option(l, def->base1, base1);
        const RsEnumDef *ed = &l->mod->enums[n1.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        unsigned second = label(), have = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, n1), num(some_v)), have);
        jump(second);
        mark(second);
        Wire base2 = load(scalar(RS_TY_PTR), offset(iter_base, ITER_OFF_SECOND), 0);
        ITER_SET(iter_next_option(l, def->base2, base2));
        mark(have);
        ITER_SET(n1);
    } else if (def->kind == RS_ITER_RANGE) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned not_done = label();
        branch(OP_BRZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), not_done);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(not_done);
        Type it = type(def->item_type, def->item_sid);
        Value cur = iter_load_value(l, iter_base, ITER_OFF_POS, it);
        Value lo = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
        Value hi = iter_load_value(l, iter_base, ITER_OFF_SECOND, it);
        bool rev = false; /* runtime flag handled below */
        (void)rev;
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        Wire is_incl = op2(OP_AND, flags, num(ITER_FLAG_INCL));
        unsigned fwd = label(), ret = label();
        branch(OP_BRZ, is_rev, fwd);
        /* reverse: done when cur < lo */
        {
            unsigned have = label();
            branch(OP_BRNZ, cmp(CC_LT, cur.w, lo.w), have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            /* yield cur then decrement */
            unsigned was0 = label();
            branch(OP_BRNZ, cmp(CC_EQ, cur.w, num(0)), was0);
            ITER_SET(iter_option(l, def->option_enum, true, cur));
            mark(was0);
            Value nextv = convert(l, it, binary(l, RS_BIN_SUB, cur,
                                 value(it, num(1))));
            iter_store_value(l, iter_base, ITER_OFF_POS, it, nextv);
            ITER_SET(iter_option(l, def->option_enum, true, cur));
        }
        mark(fwd);
        {
            /* forward: inclusive? cur <= hi : cur < hi */
            Binding past_b = temporary(l, scalar(RS_TY_BOOL));
            unsigned incl_lbl = label(), past_done = label();
            branch(OP_BRNZ, is_incl, incl_lbl);
            set(l, past_b, value(scalar(RS_TY_BOOL), cmp(CC_GE, cur.w, hi.w)));
            jump(past_done);
            mark(incl_lbl);
            set(l, past_b, value(scalar(RS_TY_BOOL), cmp(CC_GT, cur.w, hi.w)));
            mark(past_done);
            Wire past = get(past_b).w;
            unsigned have = label();
            branch(OP_BRNZ, past, have);
            store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
                  op2(OP_OR, flags, num(ITER_FLAG_DONE)));
            ITER_SET(iter_option(l, def->option_enum, false, unit()));
            mark(have);
            Value nextv = convert(l, it, binary(l, RS_BIN_ADD, cur,
                                 value(it, num(1))));
            iter_store_value(l, iter_base, ITER_OFF_POS, it, nextv);
            ITER_SET(iter_option(l, def->option_enum, true, cur));
        }
        mark(ret);
    } else if (def->kind == RS_ITER_ONCE) {
        Wire flags = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0);
        unsigned fresh = label();
        branch(OP_BRZ, op2(OP_AND, flags, num(ITER_FLAG_DONE)), fresh);
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
        mark(fresh);
        store(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_DONE)));
        Type it = type(def->item_type, def->item_sid);
        Value item = iter_load_value(l, iter_base, ITER_OFF_STATE, it);
        ITER_SET(iter_option(l, def->option_enum, true, item));
    } else if (def->kind == RS_ITER_ABSTRACT) {
        Wire desc = load(scalar(RS_TY_U32), offset(iter_base, ITER_OFF_DESC), 0);
        for (size_t di = 0; di < l->mod->iter_count; di++) {
            if ((int)di == iter_def_id ||
                !iter_def_is_concrete(l->mod, (int)di) ||
                !iter_item_compatible(l, &l->mod->iters[di], def))
                continue;
            unsigned next = label();
            branch(OP_BRZ, cmp(CC_EQ, desc, num((uint64_t)di + 1)), next);
            Value n = iter_next_option(l, (int)di, iter_base);
            Value conv = iter_convert_option(l, n, def->option_enum);
            ITER_SET(conv);
            mark(next);
        }
        ITER_SET(iter_option(l, def->option_enum, false, unit()));
    } else {
        cf_micro_diag_error_at(l->span.line, l->span.col,
                               "iterator has no concrete runtime implementation");
    }
    mark(end);
#undef ITER_SET
    return get(result);
}

static void iter_store_captures(Lower *l, int fid, Wire dest) {
    const RsFn *fn = &l->mod->fns[fid];
    size_t call_arity = (fn->param_count >= fn->closure_cap_count)
                            ? (fn->param_count - fn->closure_cap_count)
                            : 0;
    for (size_t i = call_arity, j = 0; i < fn->param_count; i++, j++) {
        const RsParam *p = &fn->params[i];
        int li = find_local_binding(l, p->name, p->name_len);
        if (li < 0) {
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "unresolved iterator closure capture '%.*s'",
                                   (int)p->name_len, p->name);
            return;
        }
        Type t = param_type(p);
        Value v = convert(l, t, get(l->locals[li]));
        iter_store_value(l, dest, ITER_OFF_CAPS + (unsigned)j * ITER_CAP_STRIDE, t, v);
    }
}

static Value iter_method(Lower *l, const RsExpr *e, Value recv, const RsExprList *args) {
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    int recv_sid = recv.type.id;
    int recv_def_id = l->mod->structs[recv_sid].iter_def - 1;
    int sid = e->struct_id;
    int def_id = e->type == RS_TY_STRUCT
                     ? l->mod->structs[sid].iter_def - 1 : recv_def_id;
    const RsIterDef *def = &l->mod->iters[def_id];
    const RsIterDef *rdef = &l->mod->iters[recv_def_id];
    if (named(name, len, "rev") && !args->count) {
        Wire flags = load(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0);
        Wire is_rev = op2(OP_AND, flags, num(ITER_FLAG_REV));
        unsigned was_rev = label(), was_fwd = label(), done = label();
        branch(OP_BRNZ, is_rev, was_rev);
        jump(was_fwd);
        mark(was_rev);
        store(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0,
              op2(OP_AND, flags, num(~(unsigned)ITER_FLAG_REV)));
        store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, num(0));
        jump(done);
        mark(was_fwd);
        store(scalar(RS_TY_U32), offset(recv.w, ITER_OFF_FLAGS), 0,
              op2(OP_OR, flags, num(ITER_FLAG_REV)));
        {
            Wire len = load(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_LEN), 0);
            store(scalar(RS_TY_USIZE), offset(recv.w, ITER_OFF_POS), 0, len);
        }
        mark(done);
        return recv;
    }
    if (named(name, len, "next") && !args->count)
        return iter_next_option(l, recv_def_id, recv.w);
    if (named(name, len, "find") && args->count == 1) {
        int fid = find_fn_idx(l->mod, args->items[0]);
        const RsFn *pred = fid >= 0 ? &l->mod->fns[fid] : NULL;
        unsigned loop = label(), have = label(), found = label(), done = label();
        Binding fresult = temporary(l, type(RS_TY_ENUM, rdef->option_enum));
        mark(loop);
        Value next = iter_next_option(l, recv_def_id, recv.w);
        const RsEnumDef *ed = &l->mod->enums[next.type.id];
        int some_v = rs_find_enum_variant(ed, "Some", 4);
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, next), num(some_v)), have);
        set(l, fresult, iter_option(l, rdef->option_enum, false, unit()));
        jump(done);
        mark(have);
        Value item = payload(l, next, some_v);
        Wire argv[MAX_CALL_ARGS];
        unsigned n = 0;
        if (pred) {
            size_t call_arity = pred->param_count >= pred->closure_cap_count
                                    ? pred->param_count - pred->closure_cap_count : 0;
            iter_append_item_args(l, item, pred, 0, call_arity, argv, &n);
        }
        Value ok = fid >= 0 ? call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n)
                            : value(scalar(RS_TY_BOOL), num(0));
        branch(OP_BRNZ, ok.w, found);
        jump(loop);
        mark(found);
        set(l, fresult, iter_option(l, rdef->option_enum, true, item));
        jump(done);
        mark(done);
        return get(fresult);
    }
    Type rt = type(RS_TY_STRUCT, sid);
    Wire dest = frame(l, rt);
    /* Trap-like default is never reached; every adapter below fills state. */
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)def_id + 1));
    if (def->kind == RS_ITER_MAP || def->kind == RS_ITER_FILTER_MAP) {
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        iter_store_captures(l, def->fn_idx, dest);
        return value(rt, dest);
    }
    if (def->kind == RS_ITER_SCAN) {
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        Value st = expression(l, args->items[0]);
        Type stt = type(def->state_type, def->state_sid);
        iter_store_value(l, dest, ITER_OFF_STATE, stt, convert(l, stt, st));
        iter_store_captures(l, def->fn_idx, dest);
        return value(rt, dest);
    }
    if (def->kind == RS_ITER_CHAIN) {
        Value second = expression(l, args->items[0]);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
        store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_SECOND), 0, second.w);
        return value(rt, dest);
    }
    return value(rt, dest);
}

static Value iter_once(Lower *l, const RsExpr *e) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    const RsIterDef *def = &l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1];
    Wire dest = frame(l, rt);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    Value val = expression(l, e->u.call.args.items[0]);
    Type it = type(def->item_type, def->item_sid);
    iter_store_value(l, dest, ITER_OFF_STATE, it, convert(l, it, val));
    return value(rt, dest);
}

static Value iter_char_indices(Lower *l, const RsExpr *e, Value recv) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    Wire dest = frame(l, rt);
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    store(scalar(RS_TY_PTR), offset(dest, ITER_OFF_PTR), 0, recv.w);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_LEN), 0, recv.hi);
    store(scalar(RS_TY_USIZE), offset(dest, ITER_OFF_POS), 0, num(0));
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, num(0));
    return value(rt, dest);
}

static Value iter_range(Lower *l, const RsExpr *e) {
    Type rt = type(RS_TY_STRUCT, e->struct_id);
    const RsIterDef *def = &l->mod->iters[l->mod->structs[e->struct_id].iter_def - 1];
    Type it = type(def->item_type, def->item_sid);
    Wire dest = frame(l, rt);
    int did = l->mod->structs[e->struct_id].iter_def - 1;
    Wire flags = e->u.range_expr.inclusive ? num(ITER_FLAG_INCL) : num(0);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_FLAGS), 0, flags);
    store(scalar(RS_TY_U32), offset(dest, ITER_OFF_DESC), 0, num((uint64_t)did + 1));
    Value lo = e->u.range_expr.lo ? expression(l, e->u.range_expr.lo) : value(it, num(0));
    Value hi = e->u.range_expr.hi ? expression(l, e->u.range_expr.hi) : value(it, num(0));
    lo = convert(l, it, lo);
    hi = convert(l, it, hi);
    iter_store_value(l, dest, ITER_OFF_STATE, it, lo);
    iter_store_value(l, dest, ITER_OFF_SECOND, it, hi);
    iter_store_value(l, dest, ITER_OFF_POS, it, lo);
    return value(rt, dest);
}

static bool lower_container_name_starts(const char *name, size_t len,
                                        const char *prefix) {
    size_t pl = strlen(prefix);
    if (len == pl && memcmp(name, prefix, pl) == 0) return true;
    return len > pl + 1 && memcmp(name, prefix, pl) == 0 &&
           name[pl] == '_' && name[pl + 1] == '_';
}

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

static Value method(Lower *l, const RsExpr *e) {
    const RsExprList *list = &e->u.method_call.args;
    if (e->callee) return invoke(l, e->callee, e->u.method_call.receiver, list);
    Value a = expression(l, e->u.method_call.receiver);
    if (a.type.kind == RS_TY_SLICE && !list->count &&
        named(e->u.method_call.name, e->u.method_call.name_len, "char_indices"))
        return iter_char_indices(l, e, a);
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count && l->mod->structs[a.type.id].iter_def > 0)
        return iter_method(l, e, a, list);
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *bsd = &l->mod->structs[a.type.id];
        if (bsd->field_count == 1 && bsd->fields[0].type == RS_TY_DYN &&
            bsd->name_len >= 5 && memcmp(bsd->name, "Box__", 5) == 0 &&
            bsd->fields[0].struct_id >= 0 &&
            (size_t)bsd->fields[0].struct_id < l->mod->dyn_count) {
            Value inner = fetch(l, type(RS_TY_DYN, bsd->fields[0].struct_id), a.w, 0);
            Value args[MAX_CALL_ARGS];
            if (list->count > MAX_CALL_ARGS)
                cf_micro_diag_error_at(e->span.line, e->span.col, "too many dyn method arguments");
            Value any_out;
            if (any_dyn_method(l, e, &any_out)) return any_out;
            for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
            return dyn_method(l, e, inner, args, list->count);
        }
    }
    if (a.type.kind == RS_TY_DYN) {
        Value any_out;
        if (any_dyn_method(l, e, &any_out)) return any_out;
        Value args[MAX_CALL_ARGS];
        if (list->count > MAX_CALL_ARGS)
            cf_micro_diag_error_at(e->span.line, e->span.col, "too many dyn method arguments");
        for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
        return dyn_method(l, e, a, args, list->count);
    }
    Value args[8];
    if (list->count > 8) cf_micro_diag_error_at(e->span.line, e->span.col, "invalid builtin method");
    for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
    if (a.type.kind == RS_TY_STRUCT && a.type.id >= 0 &&
        (size_t)a.type.id < l->mod->struct_count) {
        const RsStructDef *csd = &l->mod->structs[a.type.id];
        bool container =
            lower_container_name_starts(csd->name, csd->name_len, "Vec") ||
            lower_container_name_starts(csd->name, csd->name_len, "VecDeque") ||
            lower_container_name_starts(csd->name, csd->name_len, "HashMap") ||
            lower_container_name_starts(csd->name, csd->name_len, "BTreeMap") ||
            lower_container_name_starts(csd->name, csd->name_len, "String");
        if (container) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if ((ml == 4 && memcmp(mn, "push", 4) == 0) ||
                (ml == 9 && memcmp(mn, "push_back", 9) == 0) ||
                (ml == 10 && memcmp(mn, "push_front", 10) == 0) ||
                (ml == 5 && memcmp(mn, "clear", 5) == 0) ||
                (ml == 6 && memcmp(mn, "insert", 6) == 0) ||
                (ml == 6 && memcmp(mn, "remove", 6) == 0) ||
                (ml == 6 && memcmp(mn, "retain", 6) == 0) ||
                (ml == 7 && memcmp(mn, "reserve", 7) == 0) ||
                (ml == 8 && memcmp(mn, "truncate", 8) == 0) ||
                (ml == 6 && memcmp(mn, "resize", 6) == 0) ||
                (ml == 7 && memcmp(mn, "reverse", 7) == 0) ||
                (ml == 4 && memcmp(mn, "sort", 4) == 0) ||
                (ml == 8 && memcmp(mn, "push_str", 8) == 0)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return unit();
            }
            if ((ml == 3 && memcmp(mn, "pop", 3) == 0) ||
                (ml == 8 && memcmp(mn, "pop_back", 8) == 0) ||
                (ml == 9 && memcmp(mn, "pop_front", 9) == 0) ||
                (ml == 5 && memcmp(mn, "first", 5) == 0) ||
                (ml == 4 && memcmp(mn, "last", 4) == 0) ||
                (ml == 3 && memcmp(mn, "get", 3) == 0) ||
                (ml == 7 && memcmp(mn, "get_mut", 7) == 0) ||
                (ml == 9 && memcmp(mn, "first_mut", 9) == 0) ||
                (ml == 8 && memcmp(mn, "last_mut", 8) == 0)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return default_value(l, expr_type(e));
            }
            if ((ml == 3 && memcmp(mn, "len", 3) == 0) ||
                (ml == 5 && memcmp(mn, "count", 5) == 0) ||
                (ml == 8 && memcmp(mn, "capacity", 8) == 0)) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(scalar(RS_TY_USIZE), num(0));
            }
            if (ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                RS_SHIM(RS_SHIM_LOWER_CONTAINER_METHODS, e->span);
                return value(scalar(RS_TY_BOOL), num(1));
            }
            if (ml == 5 && memcmp(mn, "clone", 5) == 0) return a;
        }
    }
    if (a.type.kind == RS_TY_PTR) {
        if (!list->count) return a;
        return value(a.type, indexed(l, a.w, element(l, a.type), args[0].w));
    }
    if (a.type.kind == RS_TY_ARRAY && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_slice") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_slice_mut")))
        return (Value){expr_type(e), a.w, num(a.type.len)};
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        a.type.id >= 0 && (size_t)a.type.id < l->mod->struct_count &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_slice") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_slice_mut") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_mut_slice"))) {
        const RsStructDef *sd = &l->mod->structs[a.type.id];
        if (sd->field_count == 1 && sd->fields[0].type == RS_TY_PTR) {
            RS_SHIM(RS_SHIM_LOWER_CONTAINER_SLICE, e->span);
            Wire ptr = load(scalar(RS_TY_PTR), a.w, 0);
            return (Value){expr_type(e), ptr, num(0)};
        }
    }
    if (a.type.kind == RS_TY_SLICE) return slice_method(l, e, a, args);
    if (a.type.kind == RS_TY_STRUCT && list->count == 0 &&
        named(e->u.method_call.name, e->u.method_call.name_len, "clone"))
        return a;
    if (a.type.kind != RS_TY_ENUM) return numeric_method(l, e, a, args);

    const RsEnumDef *ed = &l->mod->enums[a.type.id];
    int ok = rs_find_enum_variant(ed, "Some", 4);
    if (ok < 0) ok = rs_find_enum_variant(ed, "Ok", 2);
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    if (named(name, len, "clone") && !list->count) return a;
    if (named(name, len, "take") && !list->count) {
        int none_v = rs_find_enum_variant(ed, "None", 4);
        if (none_v >= 0) {
            Binding prev = temporary(l, a.type);
            set(l, prev, a);
            if (record(l, a.type)) store(scalar(RS_TY_I32), a.w, 0, num(none_v));
            return get(prev);
        }
    }
    if (named(name, len, "replace") && list->count == 1) {
        int none_v = rs_find_enum_variant(ed, "None", 4);
        if (ok >= 0 && none_v >= 0) {
            Binding prev = temporary(l, a.type);
            set(l, prev, a);
            if (record(l, a.type)) {
                store(scalar(RS_TY_I32), a.w, 0, num(ok));
                Type pt = variant_type(&ed->variants[ok]);
                put(l, a.w, layout(l, a.type).offsets[0], convert(l, pt, args[0]));
            }
            return get(prev);
        }
    }
    if ((named(name, len, "as_ref") || named(name, len, "as_mut")) && !list->count) {
        return a;
    }
    if ((named(name, len, "is_some_and") || named(name, len, "is_ok_and")) &&
        list->count == 1) {
        const RsExpr *fn_e = list->items[0];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (l->mod->fns[k].name_len == fn_e->u.var.len &&
                    memcmp(l->mod->fns[k].name, fn_e->u.var.name, fn_e->u.var.len) == 0) {
                    fid = (int)k;
                    break;
                }
            }
            if (fid >= 0) {
                Wire test = cmp(CC_EQ, tag(l, a), num(ok));
                Binding result = temporary(l, scalar(RS_TY_BOOL));
                unsigned good = label(), end = label();
                branch(OP_BRNZ, test, good);
                set(l, result, value(scalar(RS_TY_BOOL), num(0)));
                jump(end);
                mark(good);
                Value pv = payload(l, a, ok);
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = pv.w;
                if (pair(pv.type)) argv[n++] = pv.hi;
                set(l, result, call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n));
                mark(end);
                return get(result);
            }
        }
    }
    if (named(name, len, "unwrap_or_else") && list->count == 1) {
        const RsExpr *fn_e = list->items[0];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (l->mod->fns[k].name_len == fn_e->u.var.len &&
                    memcmp(l->mod->fns[k].name, fn_e->u.var.name, fn_e->u.var.len) == 0) {
                    fid = (int)k;
                    break;
                }
            }
            if (fid >= 0) {
                Wire test = cmp(CC_EQ, tag(l, a), num(ok));
                Type t = expr_type(e);
                Binding result = temporary(l, t);
                unsigned good = label(), end = label();
                branch(OP_BRNZ, test, good);
                Wire noargs[1];
                set(l, result, call_fn_value(l, fid, t, noargs, 0));
                jump(end);
                mark(good);
                set(l, result, payload(l, a, ok));
                mark(end);
                return get(result);
            }
        }
    }
    if (named(name, len, "map_or") && list->count == 2) {
        const RsExpr *fn_e = list->items[1];
        if (fn_e && fn_e->kind == RS_EXPR_VAR) {
            int fid = -1;
            for (size_t k = 0; k < l->mod->fn_count; k++) {
                if (l->mod->fns[k].name_len == fn_e->u.var.len &&
                    memcmp(l->mod->fns[k].name, fn_e->u.var.name, fn_e->u.var.len) == 0) {
                    fid = (int)k;
                    break;
                }
            }
            if (fid >= 0) {
                Wire test = cmp(CC_EQ, tag(l, a), num(ok));
                Type t = expr_type(e);
                Binding result = temporary(l, t);
                unsigned good = label(), end = label();
                branch(OP_BRNZ, test, good);
                set(l, result, convert(l, t, args[0]));
                jump(end);
                mark(good);
                Value pv = payload(l, a, ok);
                Wire argv[2];
                unsigned n = 0;
                argv[n++] = pv.w;
                if (pair(pv.type)) argv[n++] = pv.hi;
                set(l, result, call_fn_value(l, fid, t, argv, n));
                mark(end);
                return get(result);
            }
        }
    }
    if (named(name, len, "map") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid >= 0) {
            Type rt = expr_type(e);
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int r_none = rs_find_enum_variant(red, "None", 4);
            int r_some = rs_find_enum_variant(red, "Some", 4);
            Wire dest = frame(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            store(scalar(RS_TY_I32), dest, 0, num(r_none));
            jump(end);
            mark(good);
            Value pv = payload(l, a, ok);
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            Type pt = variant_type(&red->variants[r_some]);
            Value mapped = call_fn_value(l, fid, pt, argv, n);
            store(scalar(RS_TY_I32), dest, 0, num(r_some));
            put(l, dest, layout(l, rt).offsets[0], mapped);
            mark(end);
            return value(rt, dest);
        }
    }
    if (named(name, len, "and_then") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid >= 0) {
            Type rt = expr_type(e);
            const RsEnumDef *red = &l->mod->enums[rt.id];
            int r_none = rs_find_enum_variant(red, "None", 4);
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire nd = frame(l, rt);
            store(scalar(RS_TY_I32), nd, 0, num(r_none));
            set(l, result, value(rt, nd));
            jump(end);
            mark(good);
            Value pv = payload(l, a, ok);
            Wire argv[3];
            unsigned n = 0;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            set(l, result, call_fn_value(l, fid, rt, argv, n));
            mark(end);
            return get(result);
        }
    }
    if (named(name, len, "and") && list->count == 1) {
        Type rt = expr_type(e);
        const RsEnumDef *red = &l->mod->enums[rt.id];
        int rnone = rs_find_enum_variant(red, "None", 4);
        Binding result = temporary(l, rt);
        Wire test = cmp(CC_EQ, tag(l, a), num(ok));
        unsigned miss = label(), good = label(), end = label();
        branch(OP_BRNZ, test, good);
        mark(miss);
        if (rnone >= 0) {
            Wire nd = frame(l, rt);
            store(scalar(RS_TY_I32), nd, 0, num(rnone));
            set(l, result, value(rt, nd));
        } else {
            int lerr = rs_find_enum_variant(ed, "Err", 3);
            int rerr = rs_find_enum_variant(red, "Err", 3);
            if (lerr >= 0 && rerr >= 0) {
                Wire nd = frame(l, rt);
                store(scalar(RS_TY_I32), nd, 0, num(rerr));
                Type rpt = variant_type(&red->variants[rerr]);
                put(l, nd, layout(l, rt).offsets[0],
                    convert(l, rpt, payload(l, a, lerr)));
                set(l, result, value(rt, nd));
            } else {
                set(l, result, convert(l, rt, a));
            }
        }
        jump(end);
        mark(good);
        set(l, result, convert(l, rt, args[0]));
        mark(end);
        return get(result);
    }
    if (named(name, len, "or") && list->count == 1) {
        Type rt = expr_type(e);
        Binding result = temporary(l, rt);
        Wire test = cmp(CC_EQ, tag(l, a), num(ok));
        unsigned good = label(), end = label();
        branch(OP_BRNZ, test, good);
        set(l, result, convert(l, rt, args[0]));
        jump(end);
        mark(good);
        set(l, result, a);
        mark(end);
        return get(result);
    }
    if (named(name, len, "or_else") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        if (fid >= 0) {
            Type rt = expr_type(e);
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire argv[1];
            unsigned n = 0;
            set(l, result, call_fn_value(l, fid, rt, argv, n));
            jump(end);
            mark(good);
            set(l, result, a);
            mark(end);
            return get(result);
        }
    }
    if (named(name, len, "filter") && list->count == 1) {
        int fid = find_fn_idx(l->mod, list->items[0]);
        int none_v = rs_find_enum_variant(ed, "None", 4);
        if (fid >= 0 && none_v >= 0) {
            Type rt = expr_type(e);
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), keep = label(), mk_none = label(), end = label();
            branch(OP_BRNZ, test, good);
            mark(mk_none);
            Wire nd = frame(l, rt);
            store(scalar(RS_TY_I32), nd, 0, num(none_v));
            set(l, result, value(rt, nd));
            jump(end);
            mark(good);
            Value pv = payload(l, a, ok);
            Wire argv[2];
            unsigned n = 0;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            Value pred = call_fn_value(l, fid, scalar(RS_TY_BOOL), argv, n);
            branch(OP_BRNZ, pred.w, keep);
            jump(mk_none);
            mark(keep);
            set(l, result, a);
            mark(end);
            return get(result);
        }
    }
    if (named(name, len, "unwrap_or_default") && !list->count) {
        Type t = expr_type(e);
        Binding result = temporary(l, t);
        Wire test = cmp(CC_EQ, tag(l, a), num(ok));
        unsigned good = label(), end = label();
        branch(OP_BRNZ, test, good);
        if (record(l, t)) {
            Wire zf = frame(l, t);
            store(scalar(RS_TY_I64), zf, 0, num(0));
            set(l, result, value(t, zf));
        } else {
            set(l, result, value(t, num(0)));
        }
        jump(end);
        mark(good);
        set(l, result, payload(l, a, ok));
        mark(end);
        return get(result);
    }
    if (named(name, len, "ok") && !list->count) {
        Type rt = expr_type(e);
        const RsEnumDef *red = &l->mod->enums[rt.id];
        int r_none = rs_find_enum_variant(red, "None", 4);
        int r_some = rs_find_enum_variant(red, "Some", 4);
        Wire dest = frame(l, rt);
        Wire test = cmp(CC_EQ, tag(l, a), num(ok));
        unsigned good = label(), end = label();
        branch(OP_BRNZ, test, good);
        store(scalar(RS_TY_I32), dest, 0, num(r_none));
        jump(end);
        mark(good);
        store(scalar(RS_TY_I32), dest, 0, num(r_some));
        put(l, dest, layout(l, rt).offsets[0], payload(l, a, ok));
        mark(end);
        return value(rt, dest);
    }
    if ((named(name, len, "unwrap_err") || named(name, len, "expect_err")) &&
        (named(name, len, "unwrap_err") ? list->count == 0 : list->count == 1)) {
        int err_v = rs_find_enum_variant(ed, "Err", 3);
        if (err_v >= 0) {
            Wire etest = cmp(CC_EQ, tag(l, a), num(err_v));
            unsigned good_err = label();
            branch(OP_BRNZ, etest, good_err);
            fail(l, e->span.line);
            mark(good_err);
            return payload(l, a, err_v);
        }
    }
    Wire test = cmp(CC_EQ, tag(l, a), num(ok));
    if (len >= 3 && !memcmp(name, "is_", 3)) {
        if (named(name, len, "is_none") || named(name, len, "is_err")) test = op1(OP_LNOT, test);
        return value(scalar(RS_TY_BOOL), test);
    }
    unsigned good = label();
    branch(OP_BRNZ, test, good);
    if (!list->count) {
        fail(l, e->span.line);
        mark(good);
        return payload(l, a, ok);
    }
    Type t = expr_type(e);
    Binding result = temporary(l, t);
    set(l, result, convert(l, t, args[0]));
    unsigned end = label();
    jump(end);
    mark(good);
    set(l, result, payload(l, a, ok));
    mark(end);
    return get(result);
}

static Wire pattern_value(Lower *l, Value subject, const RsExpr *lo) {
    if (!lo) return num(1);
    if (lo->kind == RS_EXPR_AT_PATTERN)
        return pattern_value(l, subject, lo->u.at_pattern.subpat);
    if (lo->kind == RS_EXPR_VAR) return num(1);
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0)
            cf_micro_diag_error_at(lo->span.line, lo->span.col, "invalid variant pattern");
        Wire test = cmp(CC_EQ, tag(l, subject), num(vid));
        const RsEnumVariant *ev = &ed->variants[vid];
        if (!ev->has_payload) return test;
        bool payload_struct = ev->payload_type == RS_TY_STRUCT &&
                              ev->payload_struct_id >= 0 &&
                              (size_t)ev->payload_struct_id < l->mod->struct_count &&
                              (ev->is_struct_variant || ev->field_count > 1);
        if (payload_struct) {
            Type pt = variant_type(ev);
            const RsStructDef *psd = &l->mod->structs[pt.id];
            Layout pr = layout(l, pt);
            Value pv = fetch(l, pt, subject.w, layout(l, subject.type).offsets[0]);
            if (lo->u.path.is_struct_lit) {
                for (size_t i = 0; i < lo->u.path.field_count; i++) {
                    const RsFieldInit *f = &lo->u.path.fields[i];
                    if (f->value->kind == RS_EXPR_VAR) continue;
                    unsigned fid = f->index;
                    if (fid >= psd->field_count) continue;
                    Type ft = field_type(&psd->fields[fid]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    Wire cond = pattern_value(l, fv, f->value);
                    test = op2(OP_AND, test, cond);
                }
            } else if (lo->u.path.is_call) {
                for (size_t i = 0; i < lo->u.path.args.count && i < psd->field_count; i++) {
                    const RsExpr *el = lo->u.path.args.items[i];
                    if (el->kind == RS_EXPR_VAR) continue;
                    Type ft = field_type(&psd->fields[i]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[i]);
                    Wire cond = pattern_value(l, fv, el);
                    test = op2(OP_AND, test, cond);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1 &&
                   lo->u.path.args.items[0]->kind != RS_EXPR_VAR) {
            Type pt = variant_type(ev);
            Value pv = fetch(l, pt, subject.w, layout(l, subject.type).offsets[0]);
            Wire cond = pattern_value(l, pv, lo->u.path.args.items[0]);
            test = op2(OP_AND, test, cond);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT && subject.type.kind == RS_TY_STRUCT) {
        Layout sr = layout(l, subject.type);
        const RsStructDef *psd = &l->mod->structs[subject.type.id];
        Wire test = num(1);
        for (size_t i = 0; i < lo->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &lo->u.struct_lit.fields[i];
            if (f->value->kind == RS_EXPR_VAR) continue;
            unsigned fid = f->index;
            if (fid >= psd->field_count) continue;
            Type ft = field_type(&psd->fields[fid]);
            Value fv = fetch(l, ft, subject.w, (int)sr.offsets[fid]);
            Wire cond = pattern_value(l, fv, f->value);
            test = op2(OP_AND, test, cond);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        Wire test = num(1);
        for (size_t i = 0; i < td->count && i < lo->u.tuple_lit.elems.count; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            if (el->kind == RS_EXPR_VAR) continue;
            Type ft = type(td->types[i], td->struct_ids[i]);
            Value fv = fetch(l, ft, subject.w, r.offsets[i]);
            Wire cond = pattern_value(l, fv, el);
            test = op2(OP_AND, test, cond);
        }
        return test;
    }
    Value lower = expression(l, lo);
    return binary(l, RS_BIN_EQ, subject, lower).w;
}

static void bind_pattern_value(Lower *l, Value subject, bool is_mut,
                               const char *name, size_t name_len) {
    if (named(name, name_len, "_")) return;
    if (is_mut) {
        Binding b = temporary(l, subject.type);
        set(l, b, subject);
        bind(l, b, false, true, name, name_len);
    } else {
        bind(l, direct(subject), false, true, name, name_len);
    }
}

static void bind_pattern_vars(Lower *l, Value subject, const RsExpr *lo) {
    if (!lo) return;
    if (lo->kind == RS_EXPR_AT_PATTERN) {
        bind_pattern_value(l, subject,
                           lo->binding_mut || lo->u.at_pattern.is_mut,
                           lo->u.at_pattern.name, lo->u.at_pattern.name_len);
        bind_pattern_vars(l, subject, lo->u.at_pattern.subpat);
        return;
    }
    if (lo->kind == RS_EXPR_VAR) {
        bind_pattern_value(l, subject, lo->binding_mut,
                           lo->u.var.name, lo->u.var.len);
        return;
    }
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0) return;
        const RsEnumVariant *ev = &ed->variants[vid];
        if (!ev->has_payload) return;
        bool payload_struct = ev->payload_type == RS_TY_STRUCT &&
                              ev->payload_struct_id >= 0 &&
                              (size_t)ev->payload_struct_id < l->mod->struct_count &&
                              (ev->is_struct_variant || ev->field_count > 1);
        if (payload_struct) {
            Value pv = payload(l, subject, vid);
            const RsStructDef *psd = &l->mod->structs[pv.type.id];
            Layout pr = layout(l, pv.type);
            if (lo->u.path.is_struct_lit) {
                for (size_t fi = 0; fi < lo->u.path.field_count; fi++) {
                    const RsFieldInit *f = &lo->u.path.fields[fi];
                    unsigned fid = f->index;
                    if (fid >= psd->field_count) continue;
                    Type ft = field_type(&psd->fields[fid]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    bind_pattern_vars(l, fv, f->value);
                }
            } else if (lo->u.path.is_call) {
                for (size_t ai = 0; ai < lo->u.path.args.count && ai < psd->field_count; ai++) {
                    Type ft = field_type(&psd->fields[ai]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[ai]);
                    bind_pattern_vars(l, fv, lo->u.path.args.items[ai]);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1) {
            Type pt = variant_type(ev);
            Value pv = fetch(l, pt, subject.w, layout(l, subject.type).offsets[0]);
            bind_pattern_vars(l, pv, lo->u.path.args.items[0]);
        }
        return;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT && subject.type.kind == RS_TY_STRUCT) {
        const RsStructDef *psd = &l->mod->structs[subject.type.id];
        Layout sr = layout(l, subject.type);
        for (size_t fi = 0; fi < lo->u.struct_lit.field_count; fi++) {
            const RsFieldInit *f = &lo->u.struct_lit.fields[fi];
            unsigned fid = f->index;
            if (fid >= psd->field_count) continue;
            Type ft = field_type(&psd->fields[fid]);
            Value fv = fetch(l, ft, subject.w, (int)sr.offsets[fid]);
            bind_pattern_vars(l, fv, f->value);
        }
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        for (size_t i = 0; i < td->count && i < lo->u.tuple_lit.elems.count; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            Type ft = type(td->types[i], td->struct_ids[i]);
            Value fv = fetch(l, ft, subject.w, r.offsets[i]);
            bind_pattern_vars(l, fv, el);
        }
    }
}

static Wire pattern(Lower *l, Value subject, const RsMatchPat *p) {
    if (p->is_wildcard) return num(1);
    const RsExpr *lo = p->lo;
    if (lo && lo->kind == RS_EXPR_AT_PATTERN)
        return pattern_value(l, subject, lo->u.at_pattern.subpat);
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0) cf_micro_diag_error_at(lo->span.line, lo->span.col, "invalid variant pattern");
        Wire test = cmp(CC_EQ, tag(l, subject), num(vid));
        const RsEnumVariant *ev = &ed->variants[vid];
        if (ev->has_payload && ev->payload_type == RS_TY_STRUCT &&
            ev->payload_struct_id >= 0 &&
            (size_t)ev->payload_struct_id < l->mod->struct_count &&
            (ev->is_struct_variant || ev->field_count > 1)) {
            Type pt = variant_type(ev);
            const RsStructDef *psd = &l->mod->structs[pt.id];
            Layout pr = layout(l, pt);
            Value pv = fetch(l, pt, subject.w, layout(l, subject.type).offsets[0]);
            if (lo->u.path.is_struct_lit) {
                for (size_t i = 0; i < lo->u.path.field_count; i++) {
                    const RsFieldInit *f = &lo->u.path.fields[i];
                    if (f->value->kind == RS_EXPR_VAR) continue;
                    unsigned fid = f->index;
                    if (fid >= psd->field_count) continue;
                    Type ft = field_type(&psd->fields[fid]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[fid]);
                    Wire eq = pattern_value(l, fv, f->value);
                    test = op2(OP_AND, test, eq);
                }
            } else if (lo->u.path.is_call) {
                for (size_t i = 0; i < lo->u.path.args.count && i < psd->field_count; i++) {
                    const RsExpr *el = lo->u.path.args.items[i];
                    if (el->kind == RS_EXPR_VAR) continue;
                    Type ft = field_type(&psd->fields[i]);
                    Value fv = fetch(l, ft, pv.w, (int)pr.offsets[i]);
                    Wire eq = pattern_value(l, fv, el);
                    test = op2(OP_AND, test, eq);
                }
            }
        } else if (lo->u.path.is_call && lo->u.path.args.count == 1 &&
                   lo->u.path.args.items[0]->kind != RS_EXPR_VAR) {
            Type pt = variant_type(ev);
            Value pv = fetch(l, pt, subject.w, layout(l, subject.type).offsets[0]);
            Wire cond = pattern_value(l, pv, lo->u.path.args.items[0]);
            test = op2(OP_AND, test, cond);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT && subject.type.kind == RS_TY_STRUCT) {
        Layout sr = layout(l, subject.type);
        const RsStructDef *psd = &l->mod->structs[subject.type.id];
        Wire test = num(1);
        for (size_t i = 0; i < lo->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &lo->u.struct_lit.fields[i];
            if (f->value->kind == RS_EXPR_VAR) continue;
            unsigned fid = f->index;
            if (fid >= psd->field_count) continue;
            Type ft = field_type(&psd->fields[fid]);
            Value fv = fetch(l, ft, subject.w, (int)sr.offsets[fid]);
            Wire eq = pattern_value(l, fv, f->value);
            test = op2(OP_AND, test, eq);
        }
        return test;
    }
    if (lo->kind == RS_EXPR_ARRAY_LIT &&
        (subject.type.kind == RS_TY_ARRAY || subject.type.kind == RS_TY_SLICE)) {
        const RsExprList *elems = &lo->u.array_lit.elems;
        Type et = subject.type.kind == RS_TY_SLICE
                  ? type(l->mod->slices[subject.type.id].elem_type,
                         l->mod->slices[subject.type.id].elem_struct_id)
                  : scalar(subject.type.elem);
        if (subject.type.kind == RS_TY_ARRAY && subject.type.elem_id >= 0)
            et.id = subject.type.elem_id;
        Wire test = subject.type.kind == RS_TY_SLICE
                    ? cmp(CC_EQ, subject.hi, num(elems->count))
                    : num(elems->count == subject.type.len);
        unsigned esz = layout(l, et).size;
        for (size_t i = 0; i < elems->count; i++) {
            const RsExpr *el = elems->items[i];
            Value v = fetch(l, et, subject.w, (int)(i * esz));
            if (el->kind == RS_EXPR_VAR) {
                if (!named(el->u.var.name, el->u.var.len, "_"))
                    bind_pattern_value(l, v, el->binding_mut,
                                       el->u.var.name, el->u.var.len);
            } else {
                Wire eq = binary(l, RS_BIN_EQ, v, expression(l, el)).w;
                test = op2(OP_AND, test, eq);
            }
        }
        return test;
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        if (td->count != lo->u.tuple_lit.elems.count)
            cf_micro_diag_error_at(lo->span.line, lo->span.col, "tuple pattern length mismatch");
        Wire test = num(1);
        for (size_t i = 0; i < td->count; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            Type t = type(td->types[i], td->struct_ids[i]);
            Value v = fetch(l, t, subject.w, r.offsets[i]);
            if (el->kind == RS_EXPR_VAR) {
                if (!named(el->u.var.name, el->u.var.len, "_"))
                    bind_pattern_value(l, v, el->binding_mut,
                                       el->u.var.name, el->u.var.len);
            } else {
                Wire eq = binary(l, RS_BIN_EQ, v, expression(l, el)).w;
                test = op2(OP_AND, test, eq);
            }
        }
        return test;
    }
    Value lower = expression(l, lo);
    if (!p->is_range) return binary(l, RS_BIN_EQ, subject, lower).w;
    Wire ge = binary(l, RS_BIN_GE, subject, lower).w;
    Wire le = binary(l, RS_BIN_LE, subject, expression(l, p->hi)).w;
    return op2(OP_AND, ge, le);
}

static Value match_expr(Lower *l, const RsExpr *e, Type t) {
    Value subject = expression(l, e->u.match_expr.subject);
    Binding result = temporary(l, t);
    unsigned end = label();
    for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
        const RsMatchArm *arm = &e->u.match_expr.arms[i];
        unsigned saved = l->count, next = label();
        Wire test = WIRE_NONE;
        bool wildcard = false;
        for (size_t j = 0; j < arm->pat_count; j++) {
            Wire cond = pattern(l, subject, &arm->pats[j]);
            test = j ? op2(OP_OR, test, cond) : cond;
            wildcard |= arm->pats[j].is_wildcard;
        }
        if (!wildcard) branch(OP_BRZ, test, next);
        for (size_t j = 0; j < arm->pat_count; j++) {
            const RsMatchPat *p = &arm->pats[j];
            const RsExpr *lo = p->lo;
            if (!lo) continue;
            if (p->bind_name) {
                if (subject.type.kind != RS_TY_ENUM)
                    cf_micro_diag_error_at(lo->span.line, lo->span.col, "expected enum subject");
                const RsEnumDef *ed = &l->mod->enums[subject.type.id];
                int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
                bind_pattern_value(l, payload(l, subject, vid), p->bind_mut,
                                   p->bind_name, p->bind_len);
            } else {
                bind_pattern_vars(l, subject, lo);
            }
        }
        if (arm->guard) branch(OP_BRZ, expression(l, arm->guard).w, next);
        if (arm->body->type == RS_TY_VOID && t.kind != RS_TY_VOID)
            (void)expression(l, arm->body);
        else if (e->u.match_expr.arm_count == 2 && i == 1 && wildcard && !arm->guard &&
                 arm->body->kind == RS_EXPR_INT && arm->body->u.int_lit.val == 0 &&
                 (record(l, t) || t.kind == RS_TY_SLICE))
            (void)0; /* unreachable fallback arm from if-let / while-let extraction */
        else
            set(l, result, typed_expr(l, arm->body, t));
        l->count = saved;
        jump(end);
        mark(next);
        if (wildcard && !arm->guard) break;
    }
    mark(end);
    return get(result);
}

static Value conditional(Lower *l, const RsExpr *e, Type t) {
    if (e->u.if_expr.cond->kind == RS_EXPR_BOOL && e->u.if_expr.cond->u.bool_val) {
        return block(l, &e->u.if_expr.then_blk, t);
    }
    Wire cond = expression(l, e->u.if_expr.cond).w;
    Binding result = temporary(l, t);
    unsigned otherwise = label(), end = label();
    branch(OP_BRZ, cond, otherwise);
    Value a = block(l, &e->u.if_expr.then_blk, t);
    if (a.type.kind != RS_TY_VOID) set(l, result, a);
    jump(end);
    mark(otherwise);
    if (e->u.if_expr.has_else) {
        Value b = block(l, &e->u.if_expr.else_blk, t);
        if (b.type.kind != RS_TY_VOID) set(l, result, b);
    } else if (t.kind != RS_TY_VOID) {
        cf_micro_diag_error_at(e->span.line, e->span.col, "value-producing if requires else");
    }
    mark(end);
    return get(result);
}

static Value expression(Lower *l, const RsExpr *e) {
    if (!e) return unit();
    l->span = e->span;
    if (CF_DEBUG) CF_DEBUG->current.line = e->span.line;
    Type t = expr_type(e);
    if (e->constant) {
        unsigned i = e->constant - 1;
        if (l->evaluating[i]) cf_micro_diag_error_at(e->span.line, e->span.col, "cyclic constant");
        l->evaluating[i] = true;
        const RsExpr *cv = l->mod->consts[i].value;
        Wire table = t.kind == RS_TY_ARRAY ? constant_array(l, t, cv) : WIRE_NONE;
        Value v = table != WIRE_NONE ? value(t, table) : typed_expr(l, cv, t);
        l->evaluating[i] = false;
        return v;
    }
    switch (e->kind) {
    case RS_EXPR_INT: {
        Wire w = num(e->u.int_lit.val);
        if (wide(t)) return (Value){t, w, num(0)};
        return value(t, narrow(t, w));
    }
    case RS_EXPR_FLOAT: {
        uint64_t bits = 0;
        if (t.kind == RS_TY_F32) {
            float x = e->u.float_lit.val;
            uint32_t u;
            memcpy(&u, &x, sizeof(u));
            bits = u;
        } else memcpy(&bits, &e->u.float_lit.val, sizeof(bits));
        return value(t, node(OP_CONST, FLAG_PURE | flags(t), 0,
                             WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(bits)));
    }
    case RS_EXPR_BOOL: return value(t, num(e->u.bool_val));
    case RS_EXPR_STR:
    case RS_EXPR_BSTR: {
        bool bytes = e->kind == RS_EXPR_BSTR;
        const char *s = bytes ? e->u.bstr_lit.ptr : e->u.str_lit.ptr;
        size_t n = bytes ? e->u.bstr_lit.len : e->u.str_lit.len;
        char *data = rs_alloc(&l->mod->arena, n + 1);
        size_t len = 0;
        for (size_t i = 0; i < n; i++) data[len++] = unescape(l, s, n, &i);
        Wire ptr = literal(data, len);
        if (!bytes) return value(scalar(RS_TY_PTR), ptr);
        return (Value){t, ptr, num(len)};
    }
    case RS_EXPR_VAR: {
        Binding b = l->locals[e->binding];
        if (e->moves && b.live != WIRE_NONE) write_slot(b.live, num(0));
        return get(b);
    }
    case RS_EXPR_UNARY: {
        Value v = expression(l, e->u.unary.operand);
        if (e->u.unary.op == RS_UN_DEREF) {
            if (v.type.kind != RS_TY_PTR) return v;
            return fetch(l, t, v.w, 0);
        }
        bool neg = e->u.unary.op == RS_UN_NEG;
        if (wide(t)) {
            if (neg) return wide_neg(v);
            return (Value){t, op1(OP_BITNOT, v.w), op1(OP_BITNOT, v.hi)};
        }
        if (fp(t) && neg) return value(t, node(OP_FNEG, FLAG_PURE | flags(t), 0, v.w, WIRE_NONE, WIRE_NONE, 0));
        if (v.w == WIRE_NONE || record(l, t) || pair(t) || fp(t))
            cf_micro_diag_error_at(e->span.line, e->span.col, "invalid unary operand");
        if (t.kind == RS_TY_BOOL) return value(t, op1(OP_LNOT, v.w));
        return value(t, narrow(t, op1(neg ? OP_NEG : OP_BITNOT, v.w)));
    }
    case RS_EXPR_BINARY: {
        RsBinaryOp op = e->u.binary.op;
        Value a = expression(l, e->u.binary.lhs);
        if (op == RS_BIN_AND || op == RS_BIN_OR) {
            Binding result = temporary(l, t);
            unsigned done = label();
            set(l, result, convert(l, t, a));
            branch(op == RS_BIN_AND ? OP_BRZ : OP_BRNZ, get(result).w, done);
            set(l, result, typed_expr(l, e->u.binary.rhs, t));
            mark(done);
            return get(result);
        }
        Value b = expression(l, e->u.binary.rhs);
        if ((op == RS_BIN_EQ || op == RS_BIN_NEQ) &&
            (e->u.binary.lhs->kind == RS_EXPR_STR ||
             e->u.binary.rhs->kind == RS_EXPR_STR)) {
            Wire args[2] = {a.w, b.w};
            Wire diff = call(l, true, runtime_strcmp(), scalar(RS_TY_I32), args, 2);
            return value(scalar(RS_TY_BOOL),
                         cmp(op == RS_BIN_EQ ? CC_EQ : CC_NE, diff, num(0)));
        }
        return binary(l, op, a, b);
    }
    case RS_EXPR_CAST: return typed_expr(l, e->u.cast.expr, t);
    case RS_EXPR_CALL:
        if (e->u.call.callee_expr) {
            for (size_t i = 0; i < e->u.call.args.count; i++)
                (void)expression(l, e->u.call.args.items[i]);
            if (t.kind == RS_TY_VOID) return unit();
            return default_value(l, t);
        }
        if (!e->callee && e->u.call.name_len == 4 &&
            memcmp(e->u.call.name, "once", 4) == 0 && e->u.call.args.count == 1)
            return iter_once(l, e);
        if (!e->callee && e->u.call.name_len == 7 &&
            memcmp(e->u.call.name, "poll_fn", 7) == 0 &&
            e->u.call.args.count == 1)
            return poll_fn_eager(l, e, t);
        return e->callee ? invoke(l, e->callee, NULL, &e->u.call.args) : fixed_point(l, e);
    case RS_EXPR_PRINTLN: return print_expr(l, e);
    case RS_EXPR_IF: return conditional(l, e, t);
    case RS_EXPR_STRUCT_LIT: {
        Wire dest = frame(l, t);
        if (e->u.struct_lit.field_count < l->mod->structs[t.id].field_count)
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &e->u.struct_lit.fields[i];
            Type ft = field_type(&l->mod->structs[t.id].fields[f->index]);
            unsigned off = layout(l, t).offsets[f->index];
            put(l, dest, off, typed_expr(l, f->value, ft));
        }
        return value(t, dest);
    }
    case RS_EXPR_FIELD: {
        Value base = expression(l, e->u.field.base);
        Type bt = base.type;
        if (bt.kind == RS_TY_PTR && bt.id >= 0 && (size_t)bt.id < l->mod->ptr_count) {
            const RsPtrDef *pd = &l->mod->ptrs[bt.id];
            if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_ENUM)
                bt = type(pd->elem_type, pd->elem_struct_id);
        }
        if (bt.kind == RS_TY_STRUCT && bt.id >= 0 &&
            (size_t)bt.id < l->mod->struct_count) {
            const RsStructDef *bsd = &l->mod->structs[bt.id];
            if (bsd->name_len >= 3 && memcmp(bsd->name, "Box", 3) == 0 &&
                bsd->field_count >= 1 &&
                bsd->fields[0].elem_type == RS_TY_STRUCT &&
                bsd->fields[0].elem_struct_id >= 0 &&
                (size_t)bsd->fields[0].elem_struct_id < l->mod->struct_count) {
                Wire inner = load(scalar(RS_TY_PTR), base.w, 0);
                bt = type(bsd->fields[0].elem_type, bsd->fields[0].elem_struct_id);
                base = value(bt, inner);
            }
        }
        return fetch(l, t, base.w, layout(l, bt).offsets[e->u.field.index]);
    }
    case RS_EXPR_TUPLE_LIT:
    case RS_EXPR_ARRAY_LIT:
    case RS_EXPR_ARRAY_REPEAT:
        return typed_expr(l, e, t);
    case RS_EXPR_TUPLE_INDEX: {
        Value base = expression(l, e->u.tuple_index.base);
        Type bt = base.type;
        if (bt.kind == RS_TY_PTR && bt.id >= 0 && (size_t)bt.id < l->mod->ptr_count) {
            const RsPtrDef *pd = &l->mod->ptrs[bt.id];
            if (pd->elem_type == RS_TY_STRUCT || pd->elem_type == RS_TY_ENUM ||
                pd->elem_type == RS_TY_TUPLE)
                bt = type(pd->elem_type, pd->elem_struct_id);
        }
        return fetch(l, t, base.w, layout(l, bt).offsets[e->u.tuple_index.index]);
    }
    case RS_EXPR_INDEX: {
        Value base = expression(l, e->u.index.base);
        Wire i = e->u.index.index ? expression(l, e->u.index.index).w : num(0);
        Type el = element(l, base.type);
        bool flat_row = e->u.index.base->array_inner_len > 0 &&
                        base.type.kind == RS_TY_ARRAY;
        Wire addr;
        if (flat_row) {
            unsigned stride = layout(l, el).size * (unsigned)e->u.index.base->array_inner_len;
            addr = op2(OP_ADD, base.w, op2(OP_MUL, i, num(stride)));
        } else {
            addr = indexed(l, base.w, el, i);
        }
        if (!e->u.index.is_range && flat_row) return value(t, addr);
        if (!e->u.index.is_range) {
            if (e->u.index.implicit_for && t.kind == RS_TY_PTR &&
                (el.kind != RS_TY_PTR || t.id != el.id))
                return value(t, addr);
            return fetch(l, el, addr, 0);
        }
        Wire hi = e->u.index.hi ? expression(l, e->u.index.hi).w :
                  base.type.kind == RS_TY_SLICE ? base.hi : num(base.type.len);
        return (Value){t, addr, op2(OP_SUB, hi, i)};
    }
    case RS_EXPR_BORROW: {
        const RsExpr *inner = e->u.borrow.expr;
        if (inner->kind == RS_EXPR_INDEX && !inner->u.index.is_range) {
            Value base = expression(l, inner->u.index.base);
            Wire i = inner->u.index.index ? expression(l, inner->u.index.index).w : num(0);
            Type el = element(l, base.type);
            Wire addr = indexed(l, base.w, el, i);
            return value(t, addr);
        }
        Value v = expression(l, inner);
        return (Value){t, v.w, v.type.kind == RS_TY_ARRAY ? num(v.type.len) : v.hi};
    }
    case RS_EXPR_PATH: return path_expr(l, e);
    case RS_EXPR_MATCH: return match_expr(l, e, t);
    case RS_EXPR_METHOD_CALL: return method(l, e);
    case RS_EXPR_AWAIT: return typed_expr(l, e->u.await_expr.expr, t);
    case RS_EXPR_TRY: {
        if (e->u.try_expr.expr->type != RS_TY_ENUM)
            return default_value(l, t);
        Value v = expression(l, e->u.try_expr.expr);
        int ok = e->u.try_expr.ok_variant;
        unsigned good = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, v), num(ok)), good);
        return_value(l, v);
        mark(good);
        return payload(l, v, ok);
    }
    case RS_EXPR_ASSERT: {
        unsigned good = label();
        branch(OP_BRNZ, expression(l, e->u.assert_expr.cond).w, good);
        fail(l, e->span.line);
        mark(good);
        return unit();
    }
    case RS_EXPR_DEFAULT:
        return default_value(l, t);
    case RS_EXPR_RANGE:
        return iter_range(l, e);
    case RS_EXPR_AT_PATTERN:
        return unit();
    case RS_EXPR_SIZEOF:
        return value(t, num(layout(l, (Type){e->elem_type, e->struct_id, e->u.sizeof_elem,
                                               e->elem_struct_id, e->array_len}).size));
    }
    cf_micro_diag_error_at(e->span.line, e->span.col, "unhandled expression");
}
