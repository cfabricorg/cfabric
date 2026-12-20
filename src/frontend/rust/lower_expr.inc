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

static Value typed_expr(Lower *l, const RsExpr *e, Type t) {
    if (e->kind == RS_EXPR_IF) return conditional(l, e, t);
    if (e->kind == RS_EXPR_MATCH) return match_expr(l, e, t);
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
    if (t.kind != RS_TY_ENUM) {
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
    if (e->u.path.is_call) {
        const RsEnumVariant *v = &ed->variants[vid];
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
static Wire call_fn(Lower *l, int fid, Type ret, Wire *argv, unsigned n) {
    const RsFn *fn = &l->mod->fns[fid];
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
            return WIRE_NONE;
        }
        Type t = param_type(p);
        Value v = convert(l, t, get(l->locals[li]));
        if (p->is_ref && !record(l, t)) {
            Wire tmp = frame(l, t);
            put(l, tmp, 0, v);
            v.w = tmp;
        }
        if (n + 1 + pair(t) > MAX_CALL_ARGS)
            cf_micro_diag_error_at(l->span.line, l->span.col,
                                   "too many closure arguments");
        argv[n++] = v.w;
        if (pair(t)) argv[n++] = v.hi;
    }
    return call(l, false, fid, ret, argv, n);
}

static Value method(Lower *l, const RsExpr *e) {
    const RsExprList *list = &e->u.method_call.args;
    if (e->callee) return invoke(l, e->callee, e->u.method_call.receiver, list);
    Value a = expression(l, e->u.method_call.receiver);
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
            for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
            return dyn_method(l, e, inner, args, list->count);
        }
    }
    if (a.type.kind == RS_TY_DYN) {
        Value args[MAX_CALL_ARGS];
        if (list->count > MAX_CALL_ARGS)
            cf_micro_diag_error_at(e->span.line, e->span.col, "too many dyn method arguments");
        for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
        return dyn_method(l, e, a, args, list->count);
    }
    Value args[2];
    if (list->count > 2) cf_micro_diag_error_at(e->span.line, e->span.col, "invalid builtin method");
    for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
    if (a.type.kind == RS_TY_PTR)
        return value(a.type, indexed(l, a.w, element(l, a.type), args[0].w));
    if (a.type.kind == RS_TY_ARRAY && list->count == 0 &&
        (named(e->u.method_call.name, e->u.method_call.name_len, "as_slice") ||
         named(e->u.method_call.name, e->u.method_call.name_len, "as_slice_mut")))
        return (Value){expr_type(e), a.w, num(a.type.len)};
    if (a.type.kind == RS_TY_SLICE) return slice_method(l, e, a, args);
    if (a.type.kind != RS_TY_ENUM) return numeric_method(l, e, a, args);

    const RsEnumDef *ed = &l->mod->enums[a.type.id];
    int ok = rs_find_enum_variant(ed, "Some", 4);
    if (ok < 0) ok = rs_find_enum_variant(ed, "Ok", 2);
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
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
    if (named(name, len, "is_some_and") && list->count == 1) {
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
                set(l, result, value(scalar(RS_TY_BOOL), call_fn(l, fid, scalar(RS_TY_BOOL), argv, n)));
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
                Wire w = call_fn(l, fid, t, noargs, 0);
                set(l, result, value(t, fp(t) ? w : narrow(t, w)));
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
                Wire w = call_fn(l, fid, t, argv, n);
                set(l, result, value(t, fp(t) ? w : narrow(t, w)));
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
            Wire w = call_fn(l, fid, pt, argv, n);
            store(scalar(RS_TY_I32), dest, 0, num(r_some));
            put(l, dest, layout(l, rt).offsets[0], value(pt, fp(pt) ? w : narrow(pt, w)));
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
            bool hidden = indirect_result(l, rt);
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
            Wire dest = hidden ? frame(l, rt) : WIRE_NONE;
            if (hidden) argv[n++] = dest;
            argv[n++] = pv.w;
            if (pair(pv.type)) argv[n++] = pv.hi;
            Wire w = call_fn(l, fid, hidden ? scalar(RS_TY_VOID) : rt, argv, n);
            set(l, result, value(rt, hidden ? dest : w));
            mark(end);
            return get(result);
        }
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
            bool hidden = indirect_result(l, rt);
            Binding result = temporary(l, rt);
            Wire test = cmp(CC_EQ, tag(l, a), num(ok));
            unsigned good = label(), end = label();
            branch(OP_BRNZ, test, good);
            Wire dest = hidden ? frame(l, rt) : WIRE_NONE;
            Wire argv[1];
            unsigned n = 0;
            if (hidden) argv[n++] = dest;
            Wire w = call_fn(l, fid, hidden ? scalar(RS_TY_VOID) : rt, argv, n);
            set(l, result, value(rt, hidden ? dest : w));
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
            Wire pred = call_fn(l, fid, scalar(RS_TY_BOOL), argv, n);
            branch(OP_BRNZ, pred, keep);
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

static Wire pattern(Lower *l, Value subject, const RsMatchPat *p) {
    if (p->is_wildcard) return num(1);
    const RsExpr *lo = p->lo;
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0) cf_micro_diag_error_at(lo->span.line, lo->span.col, "invalid variant pattern");
        return cmp(CC_EQ, tag(l, subject), num(vid));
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
                    bind(l, direct(v), false, true, el->u.var.name, el->u.var.len);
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
                    bind(l, direct(v), false, true, el->u.var.name, el->u.var.len);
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
            if (!p->bind_name) continue;
            const RsExpr *lo = p->lo;
            if (subject.type.kind != RS_TY_ENUM)
                cf_micro_diag_error_at(lo->span.line, lo->span.col, "expected enum subject");
            const RsEnumDef *ed = &l->mod->enums[subject.type.id];
            int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
            bind(l, direct(payload(l, subject, vid)), false, true,
                 p->bind_name, p->bind_len);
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
        Value v = typed_expr(l, l->mod->consts[i].value, t);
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
            if (v.type.kind == RS_TY_SLICE) return v;
            if (v.type.kind != RS_TY_PTR)
                cf_micro_diag_error_at(e->span.line, e->span.col, "expected pointer");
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
        return fetch(l, t, base.w, layout(l, base.type).offsets[e->u.field.index]);
    }
    case RS_EXPR_TUPLE_LIT:
    case RS_EXPR_ARRAY_LIT:
    case RS_EXPR_ARRAY_REPEAT:
        return typed_expr(l, e, t);
    case RS_EXPR_TUPLE_INDEX: {
        Value base = expression(l, e->u.tuple_index.base);
        return fetch(l, t, base.w, layout(l, base.type).offsets[e->u.tuple_index.index]);
    }
    case RS_EXPR_INDEX: {
        Value base = expression(l, e->u.index.base);
        Wire i = e->u.index.index ? expression(l, e->u.index.index).w : num(0);
        Type el = element(l, base.type);
        Wire addr = indexed(l, base.w, el, i);
        if (!e->u.index.is_range) return fetch(l, el, addr, 0);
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
    case RS_EXPR_SIZEOF:
        return value(t, num(layout(l, (Type){e->elem_type, e->struct_id, e->u.sizeof_elem,
                                               e->elem_struct_id, e->array_len}).size));
    }
    cf_micro_diag_error_at(e->span.line, e->span.col, "unhandled expression");
}
